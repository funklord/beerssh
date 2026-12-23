#ifndef BSSH_SSHD_PLATFORM_H
#define BSSH_SSHD_PLATFORM_H

#include <QHostAddress>
#include <QObject>
#include <QString>

#include <functional>

/*
 * What beersshd's window needs from the platform (project.md sec 19), and
 * nothing more: where shared storage is, whether the app may reach it,
 * which address to listen on, and keeping the process alive while it
 * does. One implementation for Android, over JNI, and one for the
 * desktop, where every answer is the trivial one -- which is what lets
 * the window be built and tested in the desktop suite.
 */
class bssh_sshd_platform : public QObject {
	Q_OBJECT

public:
	/* The one this build was made with. */
	static bssh_sshd_platform *instance();

	/* The folder served as "/". */
	virtual QString storage_root() const = 0;

	/* Whether storage_root() can be read and written. */
	virtual bool has_storage_access() const = 0;

	/* Sends the user to wherever access is granted; may return at once. */
	virtual void request_storage_access() = 0;

	/*
	 * Where to listen, or a null address when there is nowhere suitable.
	 * On a phone that is the Wi-Fi address and nothing else: mobile data
	 * sits behind the carrier's NAT, and listening on it would only offer
	 * the files to whoever shares that network.
	 */
	virtual QHostAddress listen_address() const = 0;

	/*
	 * Tells the platform the server is (or is no longer) listening. On
	 * Android this is the foreground service and its notification.
	 */
	virtual void set_serving(bool serving, const QString &status) = 0;

	/*
	 * Asks, where the platform makes it a question, to show the "serving"
	 * notification. Called at Start; does nothing where nothing is asked.
	 */
	virtual void request_notifications() {}

	/*
	 * Whether the user has the server switched on, kept across a restart
	 * of the app and of the phone: beersshd is to be reachable whenever
	 * it is on (sec 19.6), so an app that Android ended, or a phone that
	 * rebooted, starts serving again once it can rather than waiting for
	 * Start to be pressed a second time. Only the user's Start and Stop
	 * change it; the system stopping the server does not. Kept nowhere by
	 * default, which is the desktop's and the tests' answer.
	 */
	virtual bool switched_on() const { return false; }
	virtual void set_switched_on(bool) {}

	/*
	 * Where the server runs in a process of its own (Android's :server,
	 * for bssh_sshd_remote): start it, which also makes it serve because
	 * it is switched on, and stop it.
	 */
	virtual void start_server_process() {}
	virtual void stop_server_process() {}

	/*
	 * Whether `pid` is that process, alive: what bssh_sshd_remote believes
	 * the status it wrote by. Android answers from its own list of the
	 * app's processes, since /proc hides them (sshd_platform_android.cpp).
	 * Elsewhere any live process will do -- the tests, where the "server"
	 * is the test itself -- asked of /proc, and none where there is none.
	 */
	virtual bool server_process_alive(qint64 pid) const;

	/*
	 * Whether a phone that restarts with the server switched on serves
	 * again by itself, with no tap -- the holder, 2026-11-03: "it restarts
	 * if configured to do so. That is the whole point of an sshd." Off
	 * until the user turns it on; offered only where there is a boot to
	 * start at.
	 */
	virtual bool can_start_at_boot() const { return false; }
	virtual bool start_at_boot() const { return false; }
	virtual void set_start_at_boot(bool) {}

	/*
	 * Whether the platform may pause the app to save battery, and the way
	 * to ask it not to (sec 5.4). Nothing to ask on the desktop.
	 */
	virtual bool battery_restricted() const { return false; }
	virtual void request_battery_exemption() {}

	/* Where the host key and the authorized keys live: never inside the root. */
	virtual QString data_directory() const;

	/*
	 * The session helper this build carries (project.md sec 5.6), as a
	 * path that can be executed, or empty where there is none. Android
	 * ships it as a library, the one kind of file an app may run.
	 */
	virtual QString session_helper() const { return QString(); }

	/*
	 * Whether this platform has Android's logcat, dumpsys and getprop for
	 * a login to run (sec 19.8). The desktop has none: its owner has a
	 * shell already.
	 */
	virtual bool has_device_tools() const { return false; }

	/*
	 * An APK installed for a login's `install` (sec 19.8), where this
	 * platform can: handed to the installer, and `done` called once, from
	 * any thread, with whether it was installed and a line saying so or
	 * why. Must not block. Android only; the desktop says so.
	 */
	/*
	 * Where this machine's adbd listens for wireless debugging (sec 19.8,
	 * the tunnel to adb): its connecting service (false) or, while the
	 * pairing dialog is open, its pairing one (true); -1 where none is
	 * known. Asked from a connection's thread. Android only.
	 */
	virtual int adb_port(bool pairing) const {
		Q_UNUSED(pairing);
		return -1;
	}

	using install_done_t = std::function<void(bool installed, const QString &message)>;
	virtual bool can_install() const { return false; }
	virtual void install_package(const QString &apk, install_done_t done) {
		Q_UNUSED(apk);
		done(false, QStringLiteral("installing is for Android"));
	}

	/*
	 * The fuzznet host this build carries for kept sessions over fuzznet
	 * (project.md sec 5.6, src/sshd/fuzznet_main.c), as an executable path,
	 * or empty where it carries none. Run as `PATH --fuzznet OPTIONS...`,
	 * which beersshd's own command line also is.
	 */
	virtual QString fuzznet_node() const { return QString(); }

	/*
	 * A file a client wrote, removed or renamed (bssh_sshd::file_changed),
	 * told to whatever indexes the device's files. On Android that is
	 * MediaStore, which indexes nothing an app writes with all-files
	 * access: on the Fold an upload was in Download/ and missing from every
	 * view MediaStore feeds (sec 19.6). Any thread; nothing elsewhere.
	 */
	virtual void file_changed(const QString &path) { Q_UNUSED(path); }

	/*
	 * Whether to watch for the default network changing, and say so with
	 * default_network_changed: on while the server serves, off when it
	 * stops. Android only: its default network goes from Wi-Fi to mobile
	 * data, or from one carrier's network to another, with nothing the
	 * Wi-Fi address shows (sec 19.9). Nothing to watch elsewhere.
	 */
	virtual void watch_default_network(bool on) { Q_UNUSED(on); }

	/*
	 * What the platform calls, on whatever thread it is on, when it will
	 * no longer keep the server alive -- before time_limit_reached, which
	 * is only queued to Qt's thread.
	 *
	 * Both, because the queued signal alone was measured not to be enough:
	 * on the Fold the dataSync limit fired with the app in the background,
	 * Qt's thread did not run the queued stop, Android then froze the
	 * process, and the socket stayed in LISTEN with nothing behind it.
	 * The hook stops the server on the thread the news arrives on, before
	 * the service lets go; the signal tidies the screen whenever Qt runs.
	 */
	void set_stop_hook(std::function<void()> hook) { m_stop_hook = std::move(hook); }

protected:
	void run_stop_hook() {
		if (m_stop_hook) m_stop_hook();
	}

private:
	std::function<void()> m_stop_hook;

signals:
	/*
	 * The platform will no longer keep the server alive: Android's
	 * six-hour limit on file-transfer services has run out.
	 */
	void time_limit_reached();

	/*
	 * The default network is now another one, described for the log
	 * ("Wi-Fi, network 104"), or none at all where `network` is empty.
	 * Only a change of network: not its signal, not its capabilities,
	 * and not the one that was there when watching began.
	 */
	void default_network_changed(const QString &network);
};

#endif /* BSSH_SSHD_PLATFORM_H */
