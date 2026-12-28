#include "sshd_window_test.h"

#include <QCheckBox>
#include <QDir>
#include <QFileInfo>
#include <QFile>
#include <QLabel>
#include <QLineEdit>
#include <QScrollArea>
#include <QScroller>
#include <QSettings>
#include <QPlainTextEdit>
#include <QProcess>
#include <QPushButton>
#include <QSpinBox>
#include <QStandardPaths>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QTest>

#include <functional>
#include <limits>
#include <memory>
#include <thread>

#include "sshd/sshd_platform.h"
#include "sshd/sshd_demo.h"
#include "sshd/sshd_keeper.h"
#include "sshd/sshd_remote.h"
#include "sshd/sshd_window.h"
#ifdef BSSH_FUZZNET
#include "ssh/fuzznet_session.h"
#endif
#include <QApplication>
#include <QSignalSpy>

namespace {

class fake_platform : public bssh_sshd_platform {
public:
	explicit fake_platform(const QString &directory)
	    : m_root(directory + QStringLiteral("/root")), m_data(directory + QStringLiteral("/data")) {
		QDir().mkpath(m_root);
	}

	QString storage_root() const override { return m_root; }
	bool has_storage_access() const override { return access; }
	void request_storage_access() override { ++requests; }
	QHostAddress listen_address() const override { return address; }
	QString data_directory() const override { return m_data; }

	void request_notifications() override { ++notification_requests; }

	bool switched_on() const override { return on; }
	void set_switched_on(bool now) override { on = now; }

	bool battery_restricted() const override { return restricted; }
	void request_battery_exemption() override { ++battery_requests; }

	QString session_helper() const override { return helper; }
	QString fuzznet_node() const override { return node; }
	bool has_device_tools() const override { return tools; }
	bool can_start_at_boot() const override { return boot; }

	void start_server_process() override { ++process_starts; }
	void stop_server_process() override { ++process_stops; }

	/* Android's answer where a test gives one; any live process otherwise. */
	bool server_process_alive(qint64 pid) const override {
		return alive ? alive(pid) : bssh_sshd_platform::server_process_alive(pid);
	}

	void set_serving(bool now, const QString &status) override {
		serving = now;
		last_status = status;
	}

	void watch_default_network(bool on) override { watching = on; }

	/* As Android does it: the hook on its own thread, the signal queued to Qt's. */
	void time_out_from(std::thread &thread) {
		thread = std::thread([this] { run_stop_hook(); });
		thread.join();
		QMetaObject::invokeMethod(this, [this] { emit time_limit_reached(); }, Qt::QueuedConnection);
	}

	bool access = true;
	QHostAddress address = QHostAddress(QHostAddress::LocalHost);
	int requests = 0;
	int notification_requests = 0;
	bool serving = false;
	bool watching = false;
	bool on = false;
	bool restricted = false;
	int battery_requests = 0;
	int process_starts = 0;
	int process_stops = 0;
	QString last_status;
	bool tools = false;
	bool boot = false;
	QString helper;
	QString node;
	std::function<bool(qint64)> alive;

private:
	QString m_root;
	QString m_data;
};

/* A port nothing is using right now: bound by the system, then let go. */
int free_port() {
	QTcpServer probe;
	probe.listen(QHostAddress::LocalHost, 0);
	return probe.serverPort();
}

template <typename widget_t>
widget_t *child(QWidget &window, const char *name) {
	return window.findChild<widget_t *>(QString::fromLatin1(name));
}

} /* namespace */

void sshd_window_test::without_access_it_asks_and_does_not_start() {
	QTemporaryDir dir;
	fake_platform platform(dir.path());
	platform.access = false;

	bssh_sshd_window window(&platform);
	QVERIFY(!child<QWidget>(window, "sshd-access")->isHidden());
	QVERIFY(!child<QPushButton>(window, "sshd-toggle")->isEnabled());

	/* Taller than a phone: a finger has to be able to move it. */
	QVERIFY(QScroller::hasScroller(window.findChild<QScrollArea *>()->viewport()));

	child<QPushButton>(window, "sshd-grant")->click();
	QCOMPARE(platform.requests, 1);

	/* Called directly too: a disabled button is not the only door. */
	window.start();
	QVERIFY(!window.serving());
	QVERIFY(!platform.serving);

	/* Granted in Settings; coming back is what the window looks again on. */
	platform.access = true;
	window.refresh();
	QVERIFY(child<QWidget>(window, "sshd-access")->isHidden());
	QVERIFY(child<QPushButton>(window, "sshd-toggle")->isEnabled());
}

void sshd_window_test::it_serves_the_platform_root_on_the_platform_address() {
	QTemporaryDir dir;
	fake_platform platform(dir.path());

	bssh_sshd_window window(&platform);
	child<QSpinBox>(window, "sshd-port")->setValue(free_port());
	child<QPushButton>(window, "sshd-toggle")->click();
	QVERIFY(window.serving());

	QCOMPARE(QFile::decodeName(window.server().config().root), platform.storage_root());
	QCOMPARE(window.server().config().bind_address, QByteArray("127.0.0.1"));

	/* The host key and the keys stay in the data directory, never under the root served. */
	QVERIFY(window.server().config().host_key_path.startsWith(platform.data_directory()));
	QVERIFY(QFile::exists(window.server().config().host_key_path));
	QVERIFY(!window.server().config().host_key_path.startsWith(platform.storage_root()));

	QVERIFY(platform.serving);
	QVERIFY(platform.last_status.contains(QStringLiteral("127.0.0.1")));

	/* Asked at Start, which is when the notification first has something to say. */
	QCOMPARE(platform.notification_requests, 1);
	QVERIFY(!child<QSpinBox>(window, "sshd-port")->isEnabled());
	QCOMPARE(child<QLineEdit>(window, "sshd-fingerprint")->text(), window.server().host_key_fingerprint());
	QVERIFY(window.server().host_key_fingerprint().startsWith(QStringLiteral("SHA256:")));

	/*
	 * And the page still fits a phone. The fingerprint as a label set the
	 * minimum width of everything under the scroll area, and on a Fold's
	 * cover screen the Stop button went past the edge. 360 is the narrow
	 * end of phone widths in dp, which is what Qt's pixels are there.
	 */
	auto *scroll = window.findChild<QScrollArea *>();
	QVERIFY(scroll && scroll->widget());
	QVERIFY2(scroll->widget()->minimumSizeHint().width() <= 360,
	         qPrintable(QString::number(scroll->widget()->minimumSizeHint().width())));

	child<QPushButton>(window, "sshd-toggle")->click();
	QVERIFY(!window.serving());
	QVERIFY(!platform.serving);
}

/*
 * As on Android, where every row is offered. A checkbox does not wrap, so one
 * long label makes the whole page wider than the phone; the desktop's page,
 * which the test above measures, leaves the longest ones out.
 */
void sshd_window_test::with_every_row_the_page_fits_a_phone() {
	QTemporaryDir dir;
	fake_platform platform(dir.path());
	platform.tools = true;
	platform.boot = true;
	platform.restricted = true;
	platform.access = false;
	platform.helper = dir.filePath(QStringLiteral("libbeerssh_session.so"));

	bssh_sshd_window window(&platform);
	QVERIFY(child<QCheckBox>(window, "sshd-device-tools"));
	QVERIFY(child<QCheckBox>(window, "sshd-sessions"));
	QVERIFY(child<QCheckBox>(window, "sshd-start-at-boot"));

	for (const QWidget *row : window.findChildren<QCheckBox *>()) {
		QVERIFY2(row->minimumSizeHint().width() <= 340,
		         qPrintable(row->objectName() + QStringLiteral(" is %1 wide")
		                                                .arg(row->minimumSizeHint().width())));
	}
	auto *scroll = window.findChild<QScrollArea *>();
	QVERIFY(scroll && scroll->widget());
	QVERIFY2(scroll->widget()->minimumSizeHint().width() <= 360,
	         qPrintable(QString::number(scroll->widget()->minimumSizeHint().width())));
}

void sshd_window_test::the_time_limit_stops_the_server_and_says_why() {
	QTemporaryDir dir;
	fake_platform platform(dir.path());

	bssh_sshd_window window(&platform);
	child<QSpinBox>(window, "sshd-port")->setValue(free_port());
	window.start();
	QVERIFY(window.serving());

	/*
	 * Stopped by the hook alone, before Qt's thread has run anything: on a
	 * phone that thread may not run again until the app is reopened, and
	 * Android freezes the process in the meantime.
	 */
	std::thread android_thread;
	platform.time_out_from(android_thread);
	QVERIFY(!window.serving());
	/*
	 * Not served is no banner, not a refused connect: on macOS a connect
	 * to the port the server just closed was once reported made, while
	 * lsof showed it CLOSED and nothing listening anywhere (CI run
	 * 42636780896).
	 */
	QTcpSocket probe;
	probe.connectToHost(QHostAddress::LocalHost, quint16(window.server().port()));
	if (probe.waitForConnected(2000)) {
		probe.waitForReadyRead(2000);
		QVERIFY2(!probe.readAll().startsWith("SSH-2.0-"), "the server answered after it was stopped");
	}

	/* The screen catches up when Qt does. */
	QVERIFY(platform.serving);
	QTRY_VERIFY(!platform.serving);
	QVERIFY(child<QSpinBox>(window, "sshd-port")->isEnabled());
	QVERIFY(child<QPlainTextEdit>(window, "sshd-log")->toPlainText().contains(QStringLiteral("would not keep the file server running")));
}

void sshd_window_test::losing_wifi_waits_and_a_new_address_restarts() {
	QTemporaryDir dir;
	fake_platform platform(dir.path());

	bssh_sshd_window window(&platform);
	child<QSpinBox>(window, "sshd-port")->setValue(free_port());
	window.start();
	QVERIFY(window.serving());

	/* Unchanged: nothing happens, and in particular no restart. */
	const int port = window.server().port();
	window.follow_address();
	QVERIFY(window.serving());
	QCOMPARE(window.server().port(), port);

	/*
	 * Another address of this machine's, standing in for a new network.
	 * Linux answers on all of 127/8; macOS only on 127.0.0.1 unless an
	 * alias is added, which a test has no business doing.
	 */
	{
		QTcpServer second;
		if (!second.listen(QHostAddress(QStringLiteral("127.0.0.2")), 0))
			QSKIP("127.0.0.2 is not this machine's address here");
	}
	platform.address = QHostAddress(QStringLiteral("127.0.0.2"));
	window.follow_address();
	QVERIFY(window.serving());
	QCOMPARE(window.server().config().bind_address, QByteArray("127.0.0.2"));

	/*
	 * Wi-Fi gone: still on, because the user switched it on and it is to
	 * be reachable when the phone is back (sec 19.6). Stop stays offered.
	 */
	platform.address = QHostAddress();
	window.follow_address();
	QVERIFY(window.serving());
	QVERIFY(platform.serving);
	QVERIFY(child<QPushButton>(window, "sshd-toggle")->isEnabled());

	/* And back on another network: followed there. */
	platform.address = QHostAddress(QStringLiteral("127.0.0.1"));
	window.follow_address();
	QVERIFY(window.serving());
	QCOMPARE(window.server().config().bind_address, QByteArray("127.0.0.1"));

	child<QPushButton>(window, "sshd-toggle")->click();
	QVERIFY(!window.serving());
	QVERIFY(!platform.serving);
}

void sshd_window_test::saved_keys_are_counted_by_the_login_parse() {
	QTemporaryDir dir;
	fake_platform platform(dir.path());
	bssh_sshd_window window(&platform);

	const QByteArray key =
	        "ssh-ed25519 AAAAC3NzaC1lZDI1NTE5AAAAIHbnA/tFqV7FQBuhHUrneXu68d4fql+jwb1LshPNYTyw test";
	const QByteArray text = "# a comment\n" + key + "\n"
	                        "from=\"10.0.0.1\" " + key + "\n"
	                        "not a key at all\n";

	child<QPlainTextEdit>(window, "sshd-keys")->setPlainText(QString::fromUtf8(text));
	child<QPushButton>(window, "sshd-save-keys")->click();

	QFile saved(window.authorized_keys_path());
	QVERIFY(saved.open(QIODevice::ReadOnly));
	QCOMPARE(saved.readAll(), text);
	QVERIFY(window.authorized_keys_path().startsWith(platform.data_directory()));

	/* One, not two: the restricted line is skipped at login, so it is not counted here. */
	QCOMPARE(bssh_sshd::usable_keys(text), 1);
	QVERIFY2(child<QLabel>(window, "sshd-key-count")->text().startsWith(QStringLiteral("1 ")),
	         qPrintable(child<QLabel>(window, "sshd-key-count")->text()));
}

void sshd_window_test::the_keys_box_follows_the_file_but_not_over_edits() {
	QTemporaryDir dir;
	fake_platform platform(dir.path());
	bssh_sshd_window window(&platform);
	auto *keys = child<QPlainTextEdit>(window, "sshd-keys");

	/* Changed from outside -- adb, a file manager, another copy of the app. */
	const QByteArray key =
	        "ssh-ed25519 AAAAC3NzaC1lZDI1NTE5AAAAIHbnA/tFqV7FQBuhHUrneXu68d4fql+jwb1LshPNYTyw test\n";
	QDir().mkpath(platform.data_directory());
	{
		QFile file(window.authorized_keys_path());
		QVERIFY(file.open(QIODevice::WriteOnly));
		file.write(key);
	}
	window.reload_keys();
	QCOMPARE(keys->toPlainText(), QString::fromUtf8(key));
	QVERIFY(child<QLabel>(window, "sshd-key-count")->text().startsWith(QStringLiteral("1 ")));

	/* An unsaved edit is the user's, and the file does not replace it. */
	keys->setPlainText(QStringLiteral("half-typed"));
	keys->document()->setModified(true);
	window.reload_keys();
	QCOMPARE(keys->toPlainText(), QStringLiteral("half-typed"));
}

/*
 * Only Start and Stop change whether it is switched on, and a window
 * opened while it is on serves again -- at once, or once Wi-Fi is back,
 * since an app Android ended or a phone that rebooted should not need
 * Start pressed a second time to be reachable (sec 19.6).
 */
void sshd_window_test::switched_on_lasts_and_serves_again_when_it_can() {
	QTemporaryDir dir;
	fake_platform platform(dir.path());
	const int port = free_port();

	{
		bssh_sshd_window window(&platform);
		child<QSpinBox>(window, "sshd-port")->setValue(port);
		QVERIFY(!platform.on);
		child<QPushButton>(window, "sshd-toggle")->click();
		QVERIFY(window.serving());
		QVERIFY(platform.on);
	}

	/* A new window, as after Android ended the app: on, so serving. */
	{
		bssh_sshd_window window(&platform);
		QVERIFY(window.serving());

		/* The system stopping it leaves it switched on. */
		std::thread android_thread;
		platform.time_out_from(android_thread);
		QTRY_VERIFY(!platform.serving);
		QVERIFY(platform.on);
	}

	/* Opened with no Wi-Fi: waits, then serves once an address comes. */
	platform.address = QHostAddress();
	{
		bssh_sshd_window window(&platform);
		QVERIFY(!window.serving());
		platform.address = QHostAddress(QHostAddress::LocalHost);
		window.follow_address();
		QVERIFY(window.serving());

		child<QPushButton>(window, "sshd-toggle")->click();
		QVERIFY(!window.serving());
		QVERIFY(!platform.on);
	}

	/* Switched off: a new window stays off. */
	bssh_sshd_window window(&platform);
	QVERIFY(!window.serving());
	window.follow_address();
	QVERIFY(!window.serving());
}

/*
 * The window over the server in another process, as on Android (sec
 * 19.6): Start and Stop go to the process, and what is shown comes from
 * the two files that process writes. Here the "process" is a keeper in
 * this one, reporting the way the :server process does, and the process
 * check is the platform's default: any live process will do.
 */
void sshd_window_test::the_remote_window_shows_what_the_server_process_reports() {
	/* Android's alone (sshd/main_android.cpp), and it asks /proc whether the process lives. */
	if (!QFileInfo::exists(QStringLiteral("/proc/self/cmdline")))
		QSKIP("the remote window is Android's and reads /proc, which this system lacks");
	QTemporaryDir dir;
	fake_platform platform(dir.path());
	QSettings().setValue(QStringLiteral("port"), free_port());

	auto *remote = new bssh_sshd_remote(&platform);
	bssh_sshd_window window(&platform, remote);
	QVERIFY(!window.serving());
	QCOMPARE(child<QPushButton>(window, "sshd-toggle")->text(), QStringLiteral("Start"));

	child<QPushButton>(window, "sshd-toggle")->click();
	QVERIFY(platform.on);
	QCOMPARE(platform.process_starts, 1);
	QVERIFY(window.serving());
	QVERIFY(child<QLabel>(window, "sshd-status")->text().contains(QStringLiteral("Starting")));

	/* The process comes up, and serves because it is switched on. */
	auto server = std::make_unique<bssh_sshd_keeper>(&platform);
	bssh_sshd_remote::report_from(server.get(), &platform);
	server->start_if_switched_on();
	QVERIFY(server->serving());

	QTRY_VERIFY(child<QLabel>(window, "sshd-status")->text().startsWith(QStringLiteral("Serving")));
	QCOMPARE(child<QLineEdit>(window, "sshd-fingerprint")->text(), server->fingerprint());
	QTRY_VERIFY(child<QPlainTextEdit>(window, "sshd-log")->toPlainText().contains(QStringLiteral("Listening on")));
	QVERIFY(!child<QSpinBox>(window, "sshd-port")->isEnabled());

	/* Stop goes to the process, which ends. */
	child<QPushButton>(window, "sshd-toggle")->click();
	QVERIFY(!platform.on);
	QCOMPARE(platform.process_stops, 1);
	server.reset();
	QTRY_VERIFY(!child<QLabel>(window, "sshd-status")->text().startsWith(QStringLiteral("Serving")));
	QCOMPARE(child<QPushButton>(window, "sshd-toggle")->text(), QStringLiteral("Start"));
	QCOMPARE(platform.process_starts, 1);
}

/*
 * Switched on and the process gone -- Android ended it -- is asked to
 * start again, and a status naming a process that is not alive is not
 * believed.
 */
void sshd_window_test::a_dead_server_process_is_started_again_while_switched_on() {
	QTemporaryDir dir;
	fake_platform platform(dir.path());
	platform.on = true;
	QDir().mkpath(platform.data_directory());

	/* A status left behind by a process that is gone: pid 0 is nobody. */
	QFile stale(bssh_sshd_remote::status_path(&platform));
	QVERIFY(stale.open(QIODevice::WriteOnly));
	stale.write("pid=0\nserving=1\nstatus=Serving /x at 1.2.3.4, port 1 -- 0 connection(s)\n");
	stale.close();

	bssh_sshd_remote remote(&platform);
	QCOMPARE(platform.process_starts, 1);
	QCOMPARE(remote.status_line(), QStringLiteral("Starting..."));

	/* Not asked again while that start is on its way. */
	remote.follow();
	QCOMPARE(platform.process_starts, 1);
}

/*
 * Whether the server process lives is the platform's to say, not /proc's.
 * On Android a release build's processes are not dumpable, and /proc,
 * mounted hidepid=invisible, hid the :server from the window although
 * both were the app's: the window said "Starting..." for as long as the
 * server ran (sec 19.6, 2026-12-23). Here the platform names a pid /proc
 * has no entry for as the server, and the test's own, which /proc does
 * have, as not.
 */
void sshd_window_test::the_server_process_is_believed_as_the_platform_says() {
	QTemporaryDir dir;
	fake_platform platform(dir.path());
	platform.on = true;
	QDir().mkpath(platform.data_directory());
	const qint64 hidden = std::numeric_limits<int>::max();   /* above any pid_max */
	QVERIFY(!QFileInfo::exists(QStringLiteral("/proc/%1").arg(hidden)));
	platform.alive = [hidden](qint64 pid) { return pid == hidden; };

	const QString serving = QStringLiteral("Serving /x at 1.2.3.4, port 1 -- 0 connection(s)");
	auto report = [&platform, &serving](qint64 pid) {
		QFile file(bssh_sshd_remote::status_path(&platform));
		QVERIFY(file.open(QIODevice::WriteOnly));
		file.write("pid=" + QByteArray::number(pid) + "\nserving=1\nstatus=" + serving.toUtf8()
		           + "\nfingerprint=SHA256:x\n");
	};

	report(hidden);
	bssh_sshd_remote remote(&platform);
	QCOMPARE(remote.status_line(), serving);
	QCOMPARE(platform.process_starts, 0);

	report(QCoreApplication::applicationPid());
	remote.follow();
	QCOMPARE(remote.status_line(), QStringLiteral("Starting..."));
	QCOMPARE(platform.process_starts, 1);
}

/*
 * The battery line (sec 5.4): shown while the platform may pause the app,
 * asking only from its button, and gone once allowed -- looked at again
 * when the app comes back from the system's dialog, as refresh() does.
 */
void sshd_window_test::the_battery_line_shows_until_the_app_is_allowed() {
	QTemporaryDir dir;
	fake_platform platform(dir.path());
	platform.restricted = true;

	bssh_sshd_window window(&platform);
	QWidget *line = window.findChild<QWidget *>(QStringLiteral("sshd-battery"));
	QVERIFY(line);
	QVERIFY(!line->isHidden());
	QCOMPARE(platform.battery_requests, 0);

	child<QPushButton>(window, "sshd-battery-allow")->click();
	QCOMPARE(platform.battery_requests, 1);

	platform.restricted = false;
	window.refresh();
	QVERIFY(line->isHidden());
}

/*
 * The store screenshots' window (main_android.cpp, the play-store skill):
 * made-up content throughout -- the demo's address, host key and two
 * keys that parse -- from a data directory of its own, so the listing
 * can never show the user's keys or log.
 */
void sshd_window_test::the_store_demo_shows_only_made_up_content() {
	bssh_sshd_demo_platform platform;
	auto *control = new bssh_sshd_demo_control;
	bssh_sshd_window window(&platform, control);
	control->tell();

	QVERIFY(window.serving());
	QVERIFY(child<QLabel>(window, "sshd-status")->text().contains(QStringLiteral("192.168.1.23")));
	QVERIFY(child<QLineEdit>(window, "sshd-fingerprint")->text().startsWith(QStringLiteral("SHA256:")));
	QCOMPARE(child<QLabel>(window, "sshd-key-count")->text(), QStringLiteral("2 usable key(s)."));
	QVERIFY(child<QPlainTextEdit>(window, "sshd-log")->toPlainText().contains(QStringLiteral("started SFTP")));
	QVERIFY(window.authorized_keys_path().startsWith(platform.data_directory()));
}

/*
 * The way in from home (sec 19.9): away from Wi-Fi the server still runs,
 * on the loopback alone, so that the link has something to hand its
 * logins to; and Wi-Fi coming back is listened on as before.
 */
/*
 * An empty field's hint must not read as a value: on Android's palette it
 * was drawn as the text was, and "vibes.se" in an empty Home looked set.
 */
/*
 * Stopped with no Wi-Fi, the window of another process says what it would
 * need: Wi-Fi where there is no way in from home, and nothing where there
 * is one, since then it serves anyway.
 */
void sshd_window_test::the_stopped_window_asks_for_wifi_only_without_a_home() {
	QTemporaryDir dir;
	fake_platform platform(dir.path());
	platform.address = QHostAddress();
	struct restore_t {
		~restore_t() {
			QSettings().remove(QStringLiteral("reverse_host"));
			QSettings().remove(QStringLiteral("reverse_user"));
		}
	} restore;
	auto *remote = new bssh_sshd_remote(&platform);
	bssh_sshd_window window(&platform, remote);
	QCOMPARE(remote->status_line(), QStringLiteral("Stopped. Connect to Wi-Fi to serve files."));
	QSettings().setValue(QStringLiteral("reverse_host"), QStringLiteral("home.example"));
	QSettings().setValue(QStringLiteral("reverse_user"), QStringLiteral("phone"));
	QCOMPARE(remote->status_line(), QStringLiteral("Stopped."));
}

void sshd_window_test::a_hint_is_drawn_fainter_than_what_is_typed() {
	QTemporaryDir dir;
	fake_platform platform(dir.path());
	bssh_sshd_window window(&platform);
	for (const char *name : {"sshd-reverse-host", "sshd-password", "sshd-fingerprint"}) {
		const QPalette palette = child<QLineEdit>(window, name)->palette();
		QVERIFY2(palette.color(QPalette::PlaceholderText).alphaF() < palette.color(QPalette::Text).alphaF(), name);
		QCOMPARE(palette.color(QPalette::PlaceholderText).rgb(), palette.color(QPalette::Text).rgb());
	}
}

void sshd_window_test::the_way_home_is_typed_as_it_is() {
	QTemporaryDir dir;
	fake_platform platform(dir.path());
	bssh_sshd_window window(&platform);
	for (const char *name : {"sshd-reverse-host", "sshd-reverse-user"}) {
		const Qt::InputMethodHints hints = child<QLineEdit>(window, name)->inputMethodHints();
		QVERIFY2(hints.testFlag(Qt::ImhNoAutoUppercase), name);
		QVERIFY2(hints.testFlag(Qt::ImhNoPredictiveText), name);
	}
}

void sshd_window_test::with_a_way_in_from_home_it_serves_without_wifi() {
	QTemporaryDir dir;
	const QStringList keys = {QStringLiteral("reverse_host"), QStringLiteral("reverse_user"),
	                          QStringLiteral("reverse_port"), QStringLiteral("reverse_listen")};
	struct restore_t {
		QStringList keys;
		~restore_t() { for (const QString &key : keys) QSettings().remove(key); }
	} restore{keys};
	/* A home nobody answers at: the link dials and waits, which is all this needs of it. */
	QSettings().setValue(QStringLiteral("reverse_host"), QStringLiteral("127.0.0.1"));
	QSettings().setValue(QStringLiteral("reverse_user"), QStringLiteral("phone"));
	QSettings().setValue(QStringLiteral("reverse_port"), free_port());
	QSettings().setValue(QStringLiteral("reverse_listen"), 22201);

	fake_platform platform(dir.path());
	platform.address = QHostAddress();
	bssh_sshd_window window(&platform);
	child<QSpinBox>(window, "sshd-port")->setValue(free_port());

	/* The line for home is there before anything starts, and allows the one port. */
	const QString line = child<QLineEdit>(window, "sshd-reverse-line")->text();
	QVERIFY2(line.startsWith(QStringLiteral("restrict,port-forwarding,permitlisten=\"localhost:22201\",permitopen=")),
	         qPrintable(line));
	QVERIFY(QFile::exists(platform.data_directory() + QStringLiteral("/reverse_ed25519_key")));

	QVERIFY(child<QPushButton>(window, "sshd-toggle")->isEnabled());
	child<QPushButton>(window, "sshd-toggle")->click();
	QVERIFY(window.serving());
	QCOMPARE(window.server().config().bind_address, QByteArray("127.0.0.1"));
	QCOMPARE(platform.last_status, QStringLiteral("Dialling home"));
	QVERIFY(!child<QWidget>(window, "sshd-reverse")->isEnabled());

	{
		QTcpServer second;
		if (!second.listen(QHostAddress(QStringLiteral("127.0.0.2")), 0))
			QSKIP("127.0.0.2 is not this machine's address here");
	}
	platform.address = QHostAddress(QStringLiteral("127.0.0.2"));
	window.follow_address();
	QVERIFY(window.serving());
	QCOMPARE(window.server().config().bind_address, QByteArray("127.0.0.2"));
	QVERIFY(platform.last_status.startsWith(QStringLiteral("Serving at 127.0.0.2")));

	child<QPushButton>(window, "sshd-toggle")->click();
	QVERIFY(!window.serving());

	/* With no home, no Wi-Fi is no server, as before. */
	for (const QString &key : keys) QSettings().remove(key);
	platform.address = QHostAddress();
	window.refresh();
	QVERIFY(!child<QPushButton>(window, "sshd-toggle")->isEnabled());
}

/*
 * The phone on another network (sec 19.9): the platform says so, and a
 * link that is down dials home at once instead of at the end of its wait
 * -- which the Wi-Fi poll cannot see when the move is between mobile
 * networks. Watched only while serving.
 */
void sshd_window_test::a_new_default_network_dials_home_at_once() {
	QTemporaryDir dir;
	const QStringList keys = {QStringLiteral("reverse_host"), QStringLiteral("reverse_user"),
	                          QStringLiteral("reverse_port"), QStringLiteral("reverse_listen"),
	                          QStringLiteral("port")};
	struct restore_t {
		QStringList keys;
		~restore_t() { for (const QString &key : keys) QSettings().remove(key); }
	} restore{keys};
	/* A home that refuses at once: each dial fails and the wait doubles, 2, 4, 8 s. */
	QSettings().setValue(QStringLiteral("reverse_host"), QStringLiteral("127.0.0.1"));
	QSettings().setValue(QStringLiteral("reverse_user"), QStringLiteral("phone"));
	QSettings().setValue(QStringLiteral("reverse_port"), free_port());
	QSettings().setValue(QStringLiteral("reverse_listen"), 22201);
	QSettings().setValue(QStringLiteral("port"), free_port());

	fake_platform platform(dir.path());
	bssh_sshd_keeper keeper(&platform);
	QStringList lines;
	connect(&keeper, &bssh_sshd_keeper::logged, this,
	        [&lines](const QTime &, const QString &line) { lines << line; });
	auto said = [&lines](const QString &part) {
		for (const QString &line : lines) {
			if (line.contains(part)) return true;
		}
		return false;
	};

	/* Nothing to say while not serving, and nothing watched. */
	emit platform.default_network_changed(QStringLiteral("mobile data, network 101"));
	QVERIFY(!said(QStringLiteral("network 101")));
	QVERIFY(!platform.watching);

	keeper.start();
	QVERIFY(keeper.serving());
	QVERIFY(platform.watching);

	/* Into the second wait, 4 s long. */
	QTRY_VERIFY_WITH_TIMEOUT(said(QStringLiteral("again in 4 s")), 10000);
	QVERIFY(!said(QStringLiteral("again in 8 s")));

	/* A new network: the next dial comes now, its failure well inside those 4 s. */
	emit platform.default_network_changed(QStringLiteral("mobile data, network 102"));
	QVERIFY(said(QStringLiteral("The network is now mobile data, network 102; dialling home now.")));
	QTRY_VERIFY_WITH_TIMEOUT(said(QStringLiteral("again in 8 s")), 2500);

	/* No network is said, and not dialled for: it would only fail and lengthen the wait. */
	emit platform.default_network_changed(QString());
	QVERIFY(said(QStringLiteral("No network now.")));

	keeper.stop();
	QVERIFY(!platform.watching);
}

/*
 * Kept sessions on the phone (sec 5.6, sec 19.1): the switch is offered only
 * where the build carries the helper, it is off until turned on, and turned
 * on it gives the server the helper with an environment a shell can use --
 * the runtime directory especially, whose /tmp fallback Android lacks.
 */
void sshd_window_test::sessions_are_offered_only_with_a_helper_and_off_until_asked() {
	QTemporaryDir dir;
	QSettings().remove(QStringLiteral("sessions"));
	struct restore_t {
		QByteArray runtime = qgetenv("XDG_RUNTIME_DIR");
		~restore_t() {
			qputenv("XDG_RUNTIME_DIR", runtime);
			QSettings().remove(QStringLiteral("sessions"));
		}
	} restore;
	qunsetenv("XDG_RUNTIME_DIR");

	{
		fake_platform without(dir.path());
		bssh_sshd_window window(&without);
		QVERIFY(!child<QCheckBox>(window, "sshd-sessions"));
	}

	fake_platform platform(dir.path());
	platform.helper = dir.filePath(QStringLiteral("libbeerssh_session.so"));
	bssh_sshd_window window(&platform);
	QCheckBox *sessions = child<QCheckBox>(window, "sshd-sessions");
	QVERIFY(sessions);
	QVERIFY(!sessions->isChecked());

	child<QSpinBox>(window, "sshd-port")->setValue(free_port());
	child<QPushButton>(window, "sshd-toggle")->click();
	QVERIFY(window.serving());
	QVERIFY(window.server().config().session_helper.isEmpty());
	child<QPushButton>(window, "sshd-toggle")->click();
	QVERIFY(!window.serving());

	sessions->setChecked(true);
	child<QPushButton>(window, "sshd-toggle")->click();
	QVERIFY(window.serving());
	QCOMPARE(window.server().config().session_helper, QFile::encodeName(platform.helper));

	const QString runtime = qEnvironmentVariable("XDG_RUNTIME_DIR");
	QVERIFY(runtime.startsWith(platform.data_directory()));
	QCOMPARE(QFileInfo(runtime).permissions() & (QFileDevice::ReadGroup | QFileDevice::ReadOther),
	         QFileDevice::Permissions());
}

void sshd_window_test::with_sessions_the_fuzznet_host_runs_and_pairs_a_device() {
#ifndef BSSH_FUZZNET
	QSKIP("fuzznet is not built here");
#else
	/*
	 * beersshd's app over fuzznet (sec 5.6), with the desktop beersshd
	 * standing in for the app's libbeersshd_fuzznet.so -- the same command
	 * line, `PATH --fuzznet ...` -- and the helper beside it, as the app's
	 * native library directory holds both: serving with sessions on starts
	 * the host, the window pairs a device, and BeerSSH's transport reaches
	 * the helper through it.
	 */
	const QString sshd = qEnvironmentVariable("BSSH_TEST_SSHD_BIN");
	const QString helper = qEnvironmentVariable("BSSH_TEST_SESSION_BIN");
	if (!QFile::exists(sshd) || !QFile::exists(helper))
		QSKIP("needs BSSH_TEST_SSHD_BIN and BSSH_TEST_SESSION_BIN, as make test gives");

	QTemporaryDir dir;
	QVERIFY(dir.isValid());
	struct restore_t {
		QByteArray runtime = qgetenv("XDG_RUNTIME_DIR");
		~restore_t() {
			qputenv("XDG_RUNTIME_DIR", runtime);
			QSettings().remove(QStringLiteral("sessions"));
		}
	} restore;
	qunsetenv("XDG_RUNTIME_DIR");
	QSettings().setValue(QStringLiteral("sessions"), true);

	const QString bin = dir.filePath(QStringLiteral("lib"));
	QVERIFY(QDir().mkpath(bin));
	QVERIFY(QFile::copy(sshd, bin + QStringLiteral("/libbeersshd_fuzznet.so")));
	QVERIFY(QFile::copy(helper, bin + QStringLiteral("/libbeerssh_session.so")));
	for (const char *name : { "/libbeersshd_fuzznet.so", "/libbeerssh_session.so" })
		QFile::setPermissions(bin + QLatin1String(name),
		                      QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);

	fake_platform platform(dir.filePath(QStringLiteral("data")));
	platform.helper = bin + QStringLiteral("/libbeerssh_session.so");
	platform.node = bin + QStringLiteral("/libbeersshd_fuzznet.so");
	bssh_sshd_window window(&platform);
	QVERIFY2(child<QPushButton>(window, "sshd-pair"), "no pairing where the build carries the host");

	const int port = free_port();
	child<QSpinBox>(window, "sshd-port")->setValue(port);
	child<QPushButton>(window, "sshd-toggle")->click();
	QVERIFY(window.serving());
	const QString socket = qEnvironmentVariable("XDG_RUNTIME_DIR") + QStringLiteral("/fuzznet.sock");
	QTRY_VERIFY2_WITH_TIMEOUT(QFile::exists(socket), "the fuzznet host did not start", 10000);

	window.pair_device();
	const QString image = window.paired();
	QVERIFY2(image.startsWith(QLatin1String("FZD1:")), "no device image from the pairing");
	if (QWidget *shown = window.findChild<QWidget *>(QStringLiteral("sshd-paired"))) shown->close();

	bssh_fuzznet_session session(image);
	QByteArray heard;
	connect(&session, &bssh_ssh_session::bytes_received, &session,
	        [&heard](const QByteArray &bytes) { heard += bytes; });
	session.connect_to_host(QStringLiteral("127.0.0.1"), quint16(port), QString());
	QTRY_COMPARE_WITH_TIMEOUT(session.state(), bssh_ssh_session::CONNECTED, 15000);
	session.set_raw_channel(true);
	session.set_command({ QStringLiteral("beerssh-session"), QStringLiteral("version") });
	session.open_shell(80, 24);
	QTRY_VERIFY_WITH_TIMEOUT(heard.startsWith("beerssh-session 1\nbuild "), 15000);
	session.disconnect_from_host();

	/*
	 * And paired over a login, as BeerSSH's Pair Over Fuzznet asks: the
	 * keeper answers `beersshd --fuzznet-pair` on its own thread, which
	 * runs here only while the event loop does -- so ssh is waited for
	 * with QTRY, not blocked on -- and the host started again knows the
	 * new device.
	 */
	if (!QStandardPaths::findExecutable(QStringLiteral("ssh")).isEmpty()
	    && !QStandardPaths::findExecutable(QStringLiteral("ssh-keygen")).isEmpty()) {
		const QString key = dir.filePath(QStringLiteral("client"));
		QCOMPARE(QProcess::execute(QStringLiteral("ssh-keygen"),
		                           { QStringLiteral("-q"), QStringLiteral("-t"), QStringLiteral("ed25519"),
		                             QStringLiteral("-N"), QString(), QStringLiteral("-f"), key }),
		         0);
		QFile::remove(window.authorized_keys_path());
		QVERIFY(QFile::copy(key + QStringLiteral(".pub"), window.authorized_keys_path()));
		QProcess ssh;
		ssh.start(QStringLiteral("ssh"),
		          { QStringLiteral("-i"), key, QStringLiteral("-o"), QStringLiteral("IdentitiesOnly=yes"),
		            QStringLiteral("-o"), QStringLiteral("StrictHostKeyChecking=no"), QStringLiteral("-o"),
		            QStringLiteral("UserKnownHostsFile=/dev/null"), QStringLiteral("-o"),
		            QStringLiteral("BatchMode=yes"), QStringLiteral("-p"), QString::number(port),
		            QStringLiteral("127.0.0.1"), QStringLiteral("beersshd --fuzznet-pair") });
		ssh.closeWriteChannel();
		QTRY_VERIFY_WITH_TIMEOUT(ssh.state() == QProcess::NotRunning, 60000);
		const QByteArray answer = ssh.readAllStandardOutput().trimmed();
		QVERIFY2(ssh.exitCode() == 0 && answer.startsWith("FZD1:"),
		         ssh.readAllStandardError().constData());
		QVERIFY2(QString::fromLatin1(answer) != image, "the same device twice");

		bssh_fuzznet_session again(QString::fromLatin1(answer));
		QByteArray heard_again;
		connect(&again, &bssh_ssh_session::bytes_received, &again,
		        [&heard_again](const QByteArray &bytes) { heard_again += bytes; });
		again.connect_to_host(QStringLiteral("127.0.0.1"), quint16(port), QString());
		QTRY_COMPARE_WITH_TIMEOUT(again.state(), bssh_ssh_session::CONNECTED, 15000);
		again.set_raw_channel(true);
		again.set_command({ QStringLiteral("beerssh-session"), QStringLiteral("version") });
		again.open_shell(80, 24);
		QTRY_VERIFY_WITH_TIMEOUT(heard_again.startsWith("beerssh-session 1\nbuild "), 15000);
		again.disconnect_from_host();
	}

	/* Stopping the server stops the host: nothing of it outlives the switch. */
	child<QPushButton>(window, "sshd-toggle")->click();
	QVERIFY(!window.serving());
	QTRY_VERIFY_WITH_TIMEOUT(!QFile::exists(socket), 5000);
#endif
}
