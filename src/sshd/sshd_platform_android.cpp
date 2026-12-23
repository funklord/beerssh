#include "sshd/sshd_platform.h"

#include <QCoreApplication>
#include <QJniEnvironment>
#include <QFileInfo>
#include <QJniObject>
#include <QNetworkInterface>

#include <limits>
#include <map>
#include <mutex>

namespace {

const char *const SERVICE_CLASS = "se/vibes/beersshd/SshdService";
const char *const STORAGE_CLASS = "se/vibes/beersshd/SshdStorage";
const char *const BOOT_CLASS = "se/vibes/beersshd/SshdBoot";
const char *const INSTALL_CLASS = "se/vibes/beersshd/SshdInstall";
const char *const ADB_CLASS = "se/vibes/beersshd/SshdAdb";
const char *const NETWORK_CLASS = "se/vibes/beersshd/SshdNetwork";

/*
 * Installs under way (sec 19.8), by the token SshdInstall answers with:
 * each `done` called once, by whichever answer comes first -- the
 * installer's, or SshdInstall giving up on a confirmation nobody gave.
 */
std::mutex g_installs_lock;
std::map<jlong, bssh_sshd_platform::install_done_t> g_installs;
jlong g_next_install = 1;

void installed(JNIEnv *, jclass, jlong token, jboolean done, jstring message) {
	const QString text = QJniObject(message).toString();
	bssh_sshd_platform::install_done_t answer;
	{
		std::lock_guard<std::mutex> held(g_installs_lock);
		const auto found = g_installs.find(token);
		if (found == g_installs.end()) return;
		answer = found->second;
		g_installs.erase(found);
	}
	answer(done == JNI_TRUE, text);
}

QJniObject android_context() {
	return QNativeInterface::QAndroidApplication::context();
}

class android_platform;
android_platform *g_platform = nullptr;

/*
 * From SshdService.onTimeout, on Android's main thread. The window lives
 * on Qt's, so the news is queued across rather than acted on here.
 */
void timed_out(JNIEnv *, jclass);

/* From SshdNetwork's callback, on ConnectivityManager's thread; queued likewise. */
void network_changed(JNIEnv *, jclass, jstring network);

class android_platform : public bssh_sshd_platform {
public:
	android_platform() {
		g_platform = this;

		const JNINativeMethod method = {
			"nativeTimedOut", "()V", reinterpret_cast<void *>(timed_out)
		};
		QJniEnvironment env;
		env.registerNativeMethods(SERVICE_CLASS, &method, 1);
		const JNINativeMethod answer = {
			"nativeInstalled", "(JZLjava/lang/String;)V", reinterpret_cast<void *>(installed)
		};
		env.registerNativeMethods(INSTALL_CLASS, &answer, 1);
		const JNINativeMethod network = {
			"nativeDefaultNetworkChanged", "(Ljava/lang/String;)V",
			reinterpret_cast<void *>(network_changed)
		};
		env.registerNativeMethods(NETWORK_CLASS, &network, 1);
	}

	QString storage_root() const override {
		return QJniObject::callStaticObjectMethod(STORAGE_CLASS, "root", "()Ljava/lang/String;")
		        .toString();
	}

	bool has_storage_access() const override {
		return QJniObject::callStaticMethod<jboolean>(STORAGE_CLASS, "hasAccess", "()Z") == JNI_TRUE;
	}

	void request_storage_access() override {
		const QJniObject context = android_context();
		if (!context.isValid()) return;
		QJniObject::callStaticMethod<void>(STORAGE_CLASS, "requestAccess",
		                                   "(Landroid/content/Context;)V", context.object());
		QJniEnvironment().checkAndClearExceptions();
	}

	/*
	 * The Wi-Fi interface's IPv4 address. Android names it wlan0 on every
	 * phone this was looked at on; Qt's interface type is not used to
	 * find it, since on Android it reports Ethernet for Wi-Fi as often as
	 * not. A hotspot the phone itself provides is a different interface
	 * and is deliberately not matched -- serving to everyone on a tether
	 * is a separate decision.
	 */
	QHostAddress listen_address() const override {
		for (const QNetworkInterface &interface : QNetworkInterface::allInterfaces()) {
			if (!interface.name().startsWith(QStringLiteral("wlan"))) continue;
			const auto flags = interface.flags();
			if (!(flags & QNetworkInterface::IsUp) || !(flags & QNetworkInterface::IsRunning)) continue;
			for (const QNetworkAddressEntry &entry : interface.addressEntries()) {
				if (entry.ip().protocol() == QAbstractSocket::IPv4Protocol) return entry.ip();
			}
		}
		return QHostAddress();
	}

	/*
	 * In a file SshdBoot keeps rather than QSettings, because SshdBoot reads it
	 * at boot from Java, with no Qt loaded.
	 */
	bool switched_on() const override {
		const QJniObject context = android_context();
		if (!context.isValid()) return false;
		const bool on = QJniObject::callStaticMethod<jboolean>(
		        BOOT_CLASS, "switchedOn", "(Landroid/content/Context;)Z", context.object()) == JNI_TRUE;
		QJniEnvironment().checkAndClearExceptions();
		return on;
	}

	void set_switched_on(bool on) override {
		const QJniObject context = android_context();
		if (!context.isValid()) return;
		QJniObject::callStaticMethod<void>(BOOT_CLASS, "setSwitchedOn", "(Landroid/content/Context;Z)V",
		                                   context.object(), jboolean(on));
		QJniEnvironment().checkAndClearExceptions();
	}

	void request_notifications() override {
		const QJniObject context = android_context();
		if (!context.isValid()) return;
		QJniObject::callStaticMethod<void>(SERVICE_CLASS, "askToNotify",
		                                   "(Landroid/content/Context;)V", context.object());
		QJniEnvironment().checkAndClearExceptions();
	}

	void set_serving(bool serving, const QString &status) override {
		const QJniObject context = android_context();
		if (!context.isValid()) return;

		if (serving == m_serving) {
			if (serving) {
				QJniObject::callStaticMethod<void>(
				        SERVICE_CLASS, "updateStatus", "(Landroid/content/Context;Ljava/lang/String;)V",
				        context.object(), QJniObject::fromString(status).object<jstring>());
			}
		} else if (serving) {
			QJniObject::callStaticMethod<void>(
			        SERVICE_CLASS, "start", "(Landroid/content/Context;Ljava/lang/String;)V",
			        context.object(), QJniObject::fromString(status).object<jstring>());
		} else {
			QJniObject::callStaticMethod<void>(SERVICE_CLASS, "stop", "(Landroid/content/Context;)V",
			                                   context.object());
		}
		m_serving = serving;
		QJniEnvironment().checkAndClearExceptions();
	}

	/*
	 * The :server process, through the same service it runs as: starting
	 * it there loads Qt in that process and runs main with --serve
	 * (AndroidManifest.xml), and the keeper there serves because it is
	 * switched on.
	 */
	void start_server_process() override {
		const QJniObject context = android_context();
		if (!context.isValid()) return;
		QJniObject::callStaticMethod<void>(
		        SERVICE_CLASS, "start", "(Landroid/content/Context;Ljava/lang/String;)V", context.object(),
		        QJniObject::fromString(QStringLiteral("Starting")).object<jstring>());
		QJniEnvironment().checkAndClearExceptions();
	}

	void stop_server_process() override {
		const QJniObject context = android_context();
		if (!context.isValid()) return;
		QJniObject::callStaticMethod<void>(SERVICE_CLASS, "stop", "(Landroid/content/Context;)V",
		                                   context.object());
		QJniEnvironment().checkAndClearExceptions();
	}

	/*
	 * Asked of Android, not of /proc: a release build's processes are not
	 * dumpable, and /proc, mounted hidepid=invisible, shows a process that
	 * is not dumpable only to its readproc group, which an app is not in.
	 * So the :server's entry was missing to the window although the two
	 * share a uid, and the window said "Starting..." for as long as the
	 * server ran (seen 2026-12-23 on the API 36 emulator, a release build).
	 */
	bool server_process_alive(qint64 pid) const override {
		if (pid <= 0 || pid > std::numeric_limits<jint>::max()) return false;
		const QJniObject context = android_context();
		if (!context.isValid()) return false;
		const bool alive = QJniObject::callStaticMethod<jboolean>(
		                           SERVICE_CLASS, "isServerProcess", "(Landroid/content/Context;I)Z",
		                           context.object(), jint(pid)) == JNI_TRUE;
		QJniEnvironment().checkAndClearExceptions();
		return alive;
	}

	bool battery_restricted() const override {
		const QJniObject context = android_context();
		if (!context.isValid()) return false;
		const bool exempt = QJniObject::callStaticMethod<jboolean>(
		        STORAGE_CLASS, "batteryExempt", "(Landroid/content/Context;)Z", context.object()) == JNI_TRUE;
		QJniEnvironment().checkAndClearExceptions();
		return !exempt;
	}

	void request_battery_exemption() override {
		const QJniObject context = android_context();
		if (!context.isValid()) return;
		QJniObject::callStaticMethod<void>(STORAGE_CLASS, "requestBatteryExemption",
		                                   "(Landroid/content/Context;)V", context.object());
		QJniEnvironment().checkAndClearExceptions();
	}

	/*
	 * Packaged as libbeerssh_session.so and unpacked on install (the
	 * android-legacy-packaging the Makefile sets for this app): an app may
	 * execute a file in its native library directory and nowhere it can
	 * write, so it cannot be copied out and run instead.
	 */
	bool has_device_tools() const override { return true; }

	/* SshdAdb: adbd's mDNS advertisements, watched once asked. */
	int adb_port(bool pairing) const override {
		const QJniObject context = android_context();
		if (!context.isValid()) return -1;
		QJniObject::callStaticMethod<void>(ADB_CLASS, "watch", "(Landroid/content/Context;)V", context.object());
		const jint port = QJniObject::callStaticMethod<jint>(ADB_CLASS, "port", "(Z)I",
		                                                     pairing ? JNI_TRUE : JNI_FALSE);
		if (QJniEnvironment().checkAndClearExceptions()) return -1;
		return int(port);
	}

	/* SshdInstall: Android's PackageInstaller, from a thread of its own. */
	bool can_install() const override { return true; }
	void install_package(const QString &apk, install_done_t done) override {
		const QJniObject context = android_context();
		if (!context.isValid()) {
			done(false, QStringLiteral("no Android context to install from"));
			return;
		}
		jlong token = 0;
		{
			std::lock_guard<std::mutex> held(g_installs_lock);
			token = g_next_install++;
			g_installs[token] = done;
		}
		QJniObject::callStaticMethod<void>(INSTALL_CLASS, "install",
		                                   "(Landroid/content/Context;Ljava/lang/String;J)V",
		                                   context.object(), QJniObject::fromString(apk).object<jstring>(),
		                                   token);
		if (QJniEnvironment().checkAndClearExceptions())
			installed(nullptr, nullptr, token, JNI_FALSE,
			          QJniObject::fromString(QStringLiteral("the installer could not be asked")).object<jstring>());
	}

	QString session_helper() const override {
		return native_program(QStringLiteral("libbeerssh_session.so"));
	}

	void file_changed(const QString &path) override {
		const QJniObject context = android_context();
		if (!context.isValid()) return;
		QJniObject::callStaticMethod<void>(STORAGE_CLASS, "announce",
		                                   "(Landroid/content/Context;Ljava/lang/String;)V",
		                                   context.object(), QJniObject::fromString(path).object<jstring>());
		QJniEnvironment().checkAndClearExceptions();
	}

	/*
	 * SshdNetwork: ConnectivityManager's default-network callback, in the
	 * process the keeper is in -- :server, since only the keeper calls
	 * this -- registered while it serves.
	 */
	void watch_default_network(bool on) override {
		const QJniObject context = android_context();
		if (!context.isValid()) return;
		QJniObject::callStaticMethod<void>(NETWORK_CLASS, on ? "watch" : "unwatch",
		                                   "(Landroid/content/Context;)V", context.object());
		QJniEnvironment().checkAndClearExceptions();
	}

	void report_network(const QString &network) { emit default_network_changed(network); }

	/* The fuzznet host, shipped the same way beside it (sec 5.6). */
	QString fuzznet_node() const override {
		return native_program(QStringLiteral("libbeersshd_fuzznet.so"));
	}

	/* A program in the native library directory, or empty where it is not there to run. */
	static QString native_program(const QString &name) {
		const QJniObject context = android_context();
		if (!context.isValid()) return QString();
		const QJniObject info = context.callObjectMethod("getApplicationInfo",
		                                                 "()Landroid/content/pm/ApplicationInfo;");
		QJniEnvironment().checkAndClearExceptions();
		if (!info.isValid()) return QString();
		const QString directory = info.getObjectField<jstring>("nativeLibraryDir").toString();
		const QString program = directory + QLatin1Char('/') + name;
		return QFileInfo(program).isExecutable() ? program : QString();
	}

	bool can_start_at_boot() const override { return true; }

	bool start_at_boot() const override {
		const QJniObject context = android_context();
		if (!context.isValid()) return false;
		const bool on = QJniObject::callStaticMethod<jboolean>(
		        BOOT_CLASS, "startAtBoot", "(Landroid/content/Context;)Z", context.object()) == JNI_TRUE;
		QJniEnvironment().checkAndClearExceptions();
		return on;
	}

	void set_start_at_boot(bool on) override {
		const QJniObject context = android_context();
		if (!context.isValid()) return;
		QJniObject::callStaticMethod<void>(BOOT_CLASS, "setStartAtBoot", "(Landroid/content/Context;Z)V",
		                                   context.object(), jboolean(on));
		QJniEnvironment().checkAndClearExceptions();
	}

	void stop_now() { run_stop_hook(); }

	void report_timeout() {
		/* The service has already stopped itself; this only has to agree. */
		m_serving = false;
		emit time_limit_reached();
	}

private:
	bool m_serving = false;
};

void timed_out(JNIEnv *, jclass) {
	/* Here and now, on Android's thread: see set_stop_hook. */
	if (g_platform) g_platform->stop_now();

	QMetaObject::invokeMethod(qApp, [] {
		if (g_platform) g_platform->report_timeout();
	}, Qt::QueuedConnection);
}

void network_changed(JNIEnv *, jclass, jstring network) {
	const QString text = network ? QJniObject(network).toString() : QString();
	QMetaObject::invokeMethod(qApp, [text] {
		if (g_platform) g_platform->report_network(text);
	}, Qt::QueuedConnection);
}

} /* namespace */

bssh_sshd_platform *bssh_sshd_platform::instance() {
	static android_platform platform;
	return &platform;
}
