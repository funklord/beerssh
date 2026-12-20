#include <QApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QTemporaryDir>
#include <QStandardPaths>
#include <QThread>
#include <QtTest>

#ifndef _WIN32
#include "pty_host.h"
#endif

#include <signal.h>
#include <sys/stat.h>
#include <unistd.h>

#include <chrono>
#include <climits>
#include <condition_variable>
#include <cstdio>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include "model/app_settings.h"
#include "model/profile_store.h"
#include "model/size_hold.h"
#include "platform/headless.h"
#include "platform/platform.h"
#include "platform/secret_store.h"
#include "command_line_test.h"
#include "conn_manager_test.h"
#include "output_log_test.h"
#include "line_gaps_test.h"
#include "stream_test.h"
#include "tty_transfer_test.h"
#include "tty_drag_test.h"
#include "fuzznet_session_test.h"
#ifndef _WIN32
#include "session_host_test.h"
#endif
#include "emulator_bench.h"
#ifndef _WIN32
#include "live_ssh_test.h"
#include "login_test.h"
#endif
#include "ui_shots.h"
#include "emulator_test.h"
#include "conformance_test.h"
#include "graphics_test.h"
#include "platform_test.h"
#include "preset_test.h"
#include "secret_store_test.h"
#include "profile_store_test.h"
#include "session_registry_test.h"
#include "tab_status_test.h"
#include "host_key_test.h"
#include "key_ring_test.h"
#include "input_router_test.h"
#ifndef _WIN32
#include "pty_session_test.h"
#else
#include "conpty_test.h"
#endif
#include "layout_test.h"
#include "font_catalog_test.h"
#include "font_download_test.h"
#ifndef _WIN32
#include "handoff_test.h"
#endif
#include "font_picker_test.h"
#include "preset_editor_test.h"
#include "screen_test.h"
#include "spoken_output_test.h"
#include "ssh_config_test.h"
#ifndef _WIN32
#include "sshd_test.h"
#include "sshd_window_test.h"
#endif
#include "terminal_view_test.h"

/*
 * One binary, every test class (project.md sec 12.3).
 *
 * QTEST_MAIN would generate a main() per class, which means one binary per
 * class and a build file that grows a target every time a test file
 * appears. Running them from one main keeps adding a test class down to
 * two lines: a header include and a run_test call below.
 *
 * QApplication rather than QCoreApplication because the widget tests need
 * one; under the offscreen QPA plugin it costs nothing and needs no
 * display.
 */
/*
 * A test that does not return must not be able to fill the disk, and that
 * is an incident rather than a precaution.
 *
 * Three copies of this binary were found orphaned to init in state R,
 * seven to ten hours old, with stdout and stderr redirected into log files
 * that had since been deleted. An unlinked file that is still open belongs
 * to no directory, so `du` could not see them and deleting them freed
 * nothing -- the space returns only when the last descriptor closes.
 * Between them they held 693 GB and took a 905 GB filesystem to 100% full,
 * which is what made the suite start reporting failures that were really
 * "no room to write".
 *
 * None of the three was started by `make test`; they were run directly.
 * That is why the bound lives here rather than in the Makefile. A wrapper
 * only guards the way somebody did not run it.
 *
 * Two limits, because the failure has two shapes. A test that spins in
 * silence is caught by the clock. One that spins printing is caught by the
 * output cap first and much sooner -- 530 GB of that 693 was one process
 * writing about 15 MB/s for nine hours, which passes any sane cap within
 * seconds.
 *
 * The cap reads the SIZE of stdout and stderr rather than counting what
 * gets written, so it costs nothing per line and still sees a test that
 * writes to the descriptor behind libc's back. It applies only when they
 * are regular files: a terminal has no size to blow, and a pipe's reader
 * is somebody else's problem.
 *
 * Either limit is off with 0, for running under a debugger, where a
 * process sitting still is the whole point.
 */
static const int watchdog_default_seconds = 300;
static const long long watchdog_default_output_mb = 256;

static std::mutex watchdog_lock;
static std::condition_variable watchdog_wake;
static std::thread watchdog_thread;
static std::string watchdog_class;
static std::chrono::steady_clock::time_point watchdog_deadline;
static bool watchdog_running = false;
static int watchdog_seconds = 0;

/*
 * A sanitized build runs several times slower, and layout_test took 334 s
 * under ASan against the 300 s budget (2026-11-14), so `make SANITIZE=1
 * test` failed on the budget alone. Five times the budget there; still a
 * bound, still overridden by BSSH_TEST_TIMEOUT.
 */
#if defined(__SANITIZE_ADDRESS__)
static const int watchdog_build_factor = 5;
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
static const int watchdog_build_factor = 5;
#else
static const int watchdog_build_factor = 1;
#endif
#else
static const int watchdog_build_factor = 1;
#endif

static int watchdog_env_seconds() {
	bool ok = false;
	const int value = qEnvironmentVariableIntValue("BSSH_TEST_TIMEOUT", &ok);
	return ok ? value : watchdog_default_seconds * watchdog_build_factor;
}

static long long watchdog_env_output_bytes() {
	bool ok = false;
	const int value = qEnvironmentVariableIntValue("BSSH_TEST_MAX_OUTPUT", &ok);
	const long long megabytes = ok ? value : watchdog_default_output_mb;
	return megabytes <= 0 ? 0 : megabytes * 1024 * 1024;
}

/*
 * Exits 124, the code timeout(1) uses, so anything that already tells a
 * timeout apart from a test failure needs no second rule for this one.
 *
 * _exit rather than abort: abort raises SIGABRT, and QtTest's handler for
 * a fatal signal forks gdb against itself -- the behaviour that stranded
 * five processes in state `t` and is switched off in `make test` for it.
 * A watchdog that reproduced one incident while preventing the other
 * would be no bargain.
 *
 * It does leave the sandbox QTemporaryDir behind, since no destructor
 * runs. That is a few INI files, weighed against the filesystem this
 * exists to protect.
 */
static void watchdog_abort(const char *why, const std::string &which) {
	std::fprintf(stderr, "\ntest: %s\n", why);
	if (!which.empty()) {
		std::fprintf(stderr, "test:   while running %s\n", which.c_str());
	}
	std::fprintf(stderr,
	              "test:   BSSH_TEST_TIMEOUT (seconds per class) and "
	              "BSSH_TEST_MAX_OUTPUT (MB) set the budgets; 0 disables\n");
	std::fflush(stderr);
	_exit(124);
}

static bool watchdog_output_over(long long cap_bytes) {
	if (cap_bytes <= 0) {
		return false;
	}
	const int watched[] = { STDOUT_FILENO, STDERR_FILENO };
	for (int fd : watched) {
		struct stat info;
		if (fstat(fd, &info) != 0 || !S_ISREG(info.st_mode)) {
			continue;
		}
		if (info.st_size > cap_bytes) {
			return true;
		}
	}
	return false;
}

static void watchdog_main(long long cap_bytes) {
	std::unique_lock<std::mutex> lock(watchdog_lock);
	while (watchdog_running) {
		/*
		 * A second, not the whole budget: the output cap is the limit
		 * that matters for the disk, and it has to be noticed while a
		 * class is still inside its time.
		 */
		watchdog_wake.wait_for(lock, std::chrono::seconds(1));
		if (!watchdog_running) {
			break;
		}
		const std::string which = watchdog_class;
		const bool expired = !which.empty()
		                     && std::chrono::steady_clock::now() > watchdog_deadline;
		lock.unlock();
		if (expired) {
			watchdog_abort("a test class ran past its time budget", which);
		}
		if (watchdog_output_over(cap_bytes)) {
			watchdog_abort("a test wrote past its output cap", which);
		}
		lock.lock();
	}
}

static void watchdog_start() {
	watchdog_seconds = watchdog_env_seconds();
	const long long cap_bytes = watchdog_env_output_bytes();

	/*
	 * QtTest's own per-function limit, five minutes unless told, must not
	 * fire before this one. It ends the run with qFatal and an abort, which
	 * QtTest's fatal-signal handler took for ever to report until
	 * run_test() put the handlers back between classes ("Received signal
	 * 6" two million times, 270 MB); ours ends with _exit and one message,
	 * and does not depend on that. Its budget starts with the class and QtTest's
	 * with the function, so ours already came first at the defaults; this
	 * keeps it first when BSSH_TEST_TIMEOUT is raised or set to 0, which
	 * is when a long run meets it. A QTEST_FUNCTION_TIMEOUT given
	 * explicitly is left alone.
	 */
	if (qEnvironmentVariableIsEmpty("QTEST_FUNCTION_TIMEOUT")) {
		const long long ms = watchdog_seconds > 0 ? (watchdog_seconds + 60) * 1000LL : INT_MAX;
		qputenv("QTEST_FUNCTION_TIMEOUT", QByteArray::number(qMin<long long>(ms, INT_MAX)));
	}
	if (watchdog_seconds <= 0 && cap_bytes <= 0) {
		return;
	}
	watchdog_running = true;
	watchdog_thread = std::thread(watchdog_main, cap_bytes);
}

static void watchdog_stop() {
	if (!watchdog_thread.joinable()) {
		return;
	}
	{
		std::lock_guard<std::mutex> lock(watchdog_lock);
		watchdog_running = false;
	}
	watchdog_wake.notify_all();
	watchdog_thread.join();
}

static void watchdog_enter(const char *name) {
	if (watchdog_seconds <= 0) {
		return;
	}
	std::lock_guard<std::mutex> lock(watchdog_lock);
	watchdog_class = name;
	watchdog_deadline = std::chrono::steady_clock::now()
	                    + std::chrono::seconds(watchdog_seconds);
}

static void watchdog_leave() {
	std::lock_guard<std::mutex> lock(watchdog_lock);
	watchdog_class.clear();
}

/* Started and stopped with the run, so every return below is covered. */
struct watchdog_guard {
	watchdog_guard() { watchdog_start(); }
	~watchdog_guard() { watchdog_stop(); }
};

template <typename test_t>
static int run_test(int argc, char *argv[]) {
	/*
	 * BSSH_TEST_CLASSES=a,b runs those classes and no others. A sabotage
	 * spec names what should notice, and the rest of a ten-minute suite
	 * per edit answers nothing it asked.
	 */
	const QByteArray only = qgetenv("BSSH_TEST_CLASSES");
	if (!only.isEmpty() && !only.split(',').contains(test_t::staticMetaObject.className())) return 0;

	/*
	 * From a settled size hold: one an earlier class's window left
	 * settling holds the sessions this class makes, and a resize then
	 * waits (bssh_size_hold; pty_session_test on macOS, 2026-12-13).
	 */
	QTest::qWaitFor([] { return !bssh_size_hold::instance()->held(); }, 5000);

	test_t instance;
	/*
	 * The class names itself through QMetaObject, so the budget covers
	 * every class with no second list to keep in step with the calls in
	 * main -- and a run that dies says which class it died in, which is
	 * the thing nobody could tell from 693 GB of deleted log.
	 */
	watchdog_enter(instance.metaObject()->className());

	/*
	 * QtTest's fatal-signal handler is put back as it was found after
	 * every class. Qt 6.8 does not do it for a signal that was at its
	 * default when qExec began -- its destructor skips those as "already
	 * the default" -- so the first class's handler stays installed, and
	 * every later class records it as the action to restore. On a crash
	 * the handler then restores itself and returns, the faulting
	 * instruction runs again, and it reports the signal for ever: 1.78
	 * million "Received signal 11" and 274 MB, measured, until the output
	 * cap ended the run, for any crash in any class after the first. The
	 * list is QtTest's own (qtestcrashhandler_p.h).
	 */
#ifndef _WIN32
	static const int fatal[] = { SIGHUP, SIGINT, SIGQUIT, SIGABRT, SIGILL,
	                             SIGBUS, SIGFPE, SIGSEGV, SIGPIPE, SIGTERM };
	struct sigaction before[sizeof(fatal) / sizeof(fatal[0])];
	for (size_t i = 0; i < sizeof(fatal) / sizeof(fatal[0]); ++i) sigaction(fatal[i], nullptr, &before[i]);
	const int failed = QTest::qExec(&instance, argc, argv);
	for (size_t i = 0; i < sizeof(fatal) / sizeof(fatal[0]); ++i) sigaction(fatal[i], &before[i], nullptr);
#else
	/*
	 * No sigaction on Windows. And QtTest's report did not reach a piped
	 * stdout there -- the first runs printed only what tests write
	 * themselves -- so each class reports to a file, copied out after.
	 */
	const QString report = QDir::temp().filePath(
	        QString::fromLatin1(instance.metaObject()->className()) + QStringLiteral(".txt"));
	QByteArray report_arg = (report + QStringLiteral(",txt")).toLocal8Bit();
	QList<char *> with_report;
	for (int i = 0; i < argc; ++i) with_report.append(argv[i]);
	char o_flag[] = "-o";
	with_report.append(o_flag);
	with_report.append(report_arg.data());
	const int failed = QTest::qExec(&instance, int(with_report.size()), with_report.data());
	QFile report_file(report);
	if (report_file.open(QIODevice::ReadOnly)) {
		const QByteArray text = report_file.readAll();
		std::fwrite(text.constData(), 1, size_t(text.size()), stdout);
		std::fflush(stdout);
		report_file.close();
		report_file.remove();
	}
#endif

	watchdog_leave();
	return failed;
}

/*
 * A second real process for the store tests: BSSH_TEST_STORE_WRITER says
 * kind|dir|prefix|count, kind being hosts or secrets. Windows are
 * processes (sec 8.4), and a store's guarantee across them cannot be
 * measured from inside one -- two stores in one process take turns
 * however they are written.
 *
 * Started together rather than merely started: without the wait the first
 * writer finished before the last had got through QApplication, and the
 * test passed by taking turns. Bounded, as everything is here.
 */
static int run_store_writer(const QString &spec) {
	const QStringList parts = spec.split(QLatin1Char('|'));
	if (parts.size() != 4) return 2;
	const bool hosts = parts.at(0) == QStringLiteral("hosts");
	const QString dir = parts.at(1);
	const QString prefix = parts.at(2);
	const int count = parts.at(3).toInt();

	std::unique_ptr<bssh_profile_store> store;
	std::unique_ptr<bssh_secret_store> secrets;
	if (hosts) {
		store.reset(new bssh_profile_store(dir + QStringLiteral("/test.db")));
		if (!store->is_open()) return 3;
	} else {
		qputenv("XDG_DATA_HOME", dir.toUtf8());
		secrets.reset(bssh_make_separate_file_secret_store());
	}

	QFile(dir + QStringLiteral("/ready-") + prefix).open(QIODevice::WriteOnly);
	QElapsedTimer waited;
	waited.start();
	while (!QFile::exists(dir + QStringLiteral("/go"))) {
		if (waited.elapsed() > 30000) return 5;
		QThread::msleep(1);
	}

	if (secrets && !secrets->unlock(QStringLiteral("correct horse"))) return 6;

	for (int i = 0; i < count; ++i) {
		const QString name = QStringLiteral("%1-%2").arg(prefix).arg(i);
		if (secrets) {
			if (!secrets->store(name, name)) return 4;
			continue;
		}
		bssh_profile_t profile;
		profile.name = name;
		profile.host = name + QStringLiteral(".example");
		profile.user = QStringLiteral("user");
		if (store->save(profile) <= 0) return 4;
	}
	return 0;
}

/*
 * What the suite left in its temporary directory besides its own home,
 * counted as a failure and named. The sandbox goes with this process, so
 * nothing here reaches /tmp; a test that leaves one would leave it there
 * run by itself, and a program doing it would on somebody's machine.
 */
static int temporaries_left(const QString &directory) {
#ifndef Q_OS_LINUX
	Q_UNUSED(directory);
	return 0;
#else
	if (qgetenv("TMPDIR") != directory.toUtf8()) return 0;
	QStringList left = QDir(directory).entryList(QDir::AllEntries | QDir::Hidden | QDir::System
	                                             | QDir::NoDotAndDotDot);
	left.removeAll(QStringLiteral("home"));
	/* Qt's own, where no XDG_RUNTIME_DIR says where it may go: an account
	 * made for running tests has none. Empty, or something of ours is in it. */
	for (const QString &name : QStringList(left))
		if (name.startsWith(QStringLiteral("runtime-"))
		    && QDir(directory + QLatin1Char('/') + name).entryList(QDir::AllEntries | QDir::Hidden | QDir::NoDotAndDotDot).isEmpty())
			left.removeAll(name);
	if (left.isEmpty()) return 0;
	std::fprintf(stderr, "test: %d left in the temporary directory:\n", int(left.size()));
	for (const QString &name : left) {
		const QStringList inside = QDir(directory + QLatin1Char('/') + name)
		                                   .entryList(QDir::AllEntries | QDir::Hidden | QDir::NoDotAndDotDot);
		std::fprintf(stderr, "test:   %s: %s\n", qPrintable(name),
		             qPrintable(inside.mid(0, 8).join(QStringLiteral(", "))));
	}
	return 1;
#endif
}

int main(int argc, char *argv[]) {
#ifdef _WIN32
	/*
	 * A pipe is fully buffered there, and a crash took QtTest's whole
	 * report with it: the first Windows run printed three lines and an
	 * exit status. Unbuffered, the report is there up to the crash.
	 */
	setvbuf(stdout, nullptr, _IONBF, 0);
	setvbuf(stderr, nullptr, _IONBF, 0);
#endif
	/*
	 * Point every standard location at a throwaway tree, BEFORE
	 * QApplication resolves any of them.
	 *
	 * Several tests build a bssh_main_window, which owns a
	 * bssh_profile_store constructed with no directory -- the app's real
	 * one. So the suite has been writing hosts, layout and device
	 * settings into whoever ran it. That was invisible while everything
	 * lived under ~/.config/beerssh; it stopped being invisible the day
	 * the host list moved to ~/.ssh, which is not a directory a test
	 * suite may write to under any circumstances.
	 *
	 * The live-SSH harness (tool/check-ssh.sh) sets up its own HOME and
	 * needs to keep it, so it says so and this leaves it alone.
	 */
#ifndef _WIN32
	/*
	 * The crash trace's child dies of a signal, so a sandbox of its own
	 * would outlive it. It writes only where it is told and has its
	 * parent's HOME, so it goes first.
	 */
	if (argc > 3 && qstrcmp(argv[1], "--crash-trace") == 0)
		return bssh_crash_trace_mode(argv[2], argv[3]);
#endif

	/*
	 * A short name, since sockets are made under it and a socket's path
	 * has 108 bytes.
	 */
	static QTemporaryDir sandbox(QDir::tempPath() + QStringLiteral("/bssh-XXXXXX"));

	/* A child that will be killed is lent a directory by the test that
	 * starts it, which is there afterwards to remove it. */
	const QString lent = qEnvironmentVariable("BSSH_TEST_LENT_HOME");
	if (!lent.isEmpty()) {
		sandbox.remove();
		qputenv("HOME", lent.toUtf8());
		qputenv("XDG_CONFIG_HOME", (lent + QStringLiteral("/config")).toUtf8());
		qputenv("XDG_DATA_HOME", (lent + QStringLiteral("/data")).toUtf8());
	} else if (qEnvironmentVariableIsEmpty("BSSH_TEST_SSH_PORT") && sandbox.isValid()) {
		const QString home = sandbox.path() + QStringLiteral("/home");
		QDir().mkpath(home);
		qputenv("HOME", home.toUtf8());
		qputenv("XDG_CONFIG_HOME", (home + QStringLiteral("/config")).toUtf8());
		qputenv("XDG_DATA_HOME", (home + QStringLiteral("/data")).toUtf8());

#ifdef Q_OS_LINUX
		/*
		 * Every temporary file too, the children's with them. So a run
		 * takes what it made away with it, and temporaries_left() can
		 * say what a test forgot: 1874 directories were in /tmp on
		 * 2026-12-08, three a run for months, and nothing had failed.
		 *
		 * On Linux only: macOS hands out a TMPDIR of 49 characters, and
		 * this directory on top of it leaves a test's socket no room in
		 * the 104 bytes its path has there. A TMPDIR as long on Linux
		 * fails the same tests ("the fuzznet host did not start").
		 */
		qputenv("TMPDIR", sandbox.path().toUtf8());
#endif
	}

#ifdef _WIN32
	/*
	 * Out of the account's own AppData, which on Windows no environment
	 * variable moves: the HOME and XDG_* sandbox above means nothing
	 * there, and the first runs put the suite's secret store in the
	 * runner's real one -- on a developer's machine, their own. Test mode
	 * puts every writable location under a qttest folder instead, in
	 * this process and in the writers it starts. A store a killed run
	 * left there is removed by name, or the next run's passphrase meets
	 * it.
	 */
	QStandardPaths::setTestModeEnabled(true);
#endif
	bssh_drop_theme_when_offscreen();
	QApplication app(argc, argv);
#ifdef _WIN32
	if (!qEnvironmentVariableIsSet("BSSH_TEST_STORE_WRITER")) {
		const QString data = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
		QFile::remove(data + QStringLiteral("/secrets.enc"));
		QFile::remove(data + QStringLiteral("/secrets.enc.lock"));
	}
#endif

#ifndef _WIN32
	if (qEnvironmentVariableIsSet("BSSH_TEST_PTY_HOST")) {
		return run_pty_host(qgetenv("BSSH_TEST_PTY_HOST"), argv + 1);
	}
#endif

	if (qEnvironmentVariableIsSet("BSSH_TEST_STORE_WRITER")) {
		return run_store_writer(qEnvironmentVariable("BSSH_TEST_STORE_WRITER"));
	}

	/*
	 * In front, as an app being used is: the offscreen platform never
	 * activates anything, and with "behind another program" counting as
	 * away (sec 8.3) every pane would otherwise be away for the whole run.
	 * The one test about that answer changes it and puts it back.
	 */
	bssh_platform::force_application_active(1);

	/*
	 * No tmux or screen menus (sec 10.2a) unless a test asks for one: the
	 * suite's local shells would otherwise list whatever sessions the
	 * person running it has, and a menu would appear in some windows and
	 * not others depending on whose machine it is.
	 */
	bssh_app_settings().set_offer_multiplexer_sessions(false);

	/*
	 * Before any test runs and after QApplication, which is the only
	 * thing above that can block: --bench, --live-ssh and --shots all
	 * run test classes too, and a runaway is not fussy about which
	 * entry point produced it.
	 */
	watchdog_guard watchdog;

	/*
	 * `--bench` runs the throughput measurements INSTEAD of the suite
	 * (sec 12.3). They take seconds rather than milliseconds and report
	 * numbers that depend on what else the machine is doing, so they are
	 * asked for rather than run by default -- but they are compiled and
	 * linked either way, because a benchmark that has quietly stopped
	 * building is found at exactly the wrong moment.
	 *
	 * Stripped from argv before qExec sees it, which rejects options it
	 * does not know rather than ignoring them.
	 */
	QList<char *> forwarded;
	bool bench = false;
	bool live_ssh = false;
	bool shots = false;
	for (int i = 0; i < argc; ++i) {
		/*
		 * The taking side of a session moving between processes (sec
		 * 8.4): handoff_test runs this binary again with it, so the move
		 * really crosses a process boundary. Answered here, before the
		 * suite, and nothing else runs.
		 */
#ifndef _WIN32
		if (qstrcmp(argv[i], "--handoff-give") == 0) return bssh_handoff_give_mode();
		if (qstrcmp(argv[i], "--handoff-arranged") == 0) return bssh_handoff_arranged_mode();
		if (qstrcmp(argv[i], "--handoff-swap") == 0) return bssh_handoff_swap_mode();
		if (qstrcmp(argv[i], "--handoff-terminals") == 0 && i + 1 < argc)
			return bssh_handoff_terminals_mode(QString::fromLocal8Bit(argv[i + 1]));
		if (qstrcmp(argv[i], "--handoff-take") == 0 && i + 2 < argc) {
			return bssh_handoff_take_mode(QString::fromLocal8Bit(argv[i + 1]),
			                              QString::fromLocal8Bit(argv[i + 2]));
		}
#endif
		if (qstrcmp(argv[i], "--bench") == 0) {
			bench = true;
			continue;
		}
		/*
		 * The transport against a real server (sec 12.3). Opt-in for the
		 * same reason as --bench and for a stronger one: it needs an
		 * sshd, which tool/check-ssh.sh supplies. Everything else here
		 * runs against the fake.
		 */
		if (qstrcmp(argv[i], "--live-ssh") == 0) {
			live_ssh = true;
			continue;
		}
		/*
		 * `--shots` renders every screen to a PNG instead of running the
		 * suite (sec 12.3). Opt-in like the others, and for the same
		 * reason they are: it writes files and answers a question nobody
		 * asked on an ordinary `make test`.
		 */
		if (qstrcmp(argv[i], "--shots") == 0) {
			shots = true;
			continue;
		}
		forwarded.append(argv[i]);
	}

	int forwarded_argc = int(forwarded.size());
	char **forwarded_argv = forwarded.data();

	if (bench) {
		return run_test<emulator_bench>(forwarded_argc, forwarded_argv) == 0 ? 0 : 1;
	}

#ifndef _WIN32
	if (live_ssh) {
		return run_test<live_ssh_test>(forwarded_argc, forwarded_argv) == 0 ? 0 : 1;
	}
#else
	/* Against a real sshd from tool/check-ssh.sh, which is POSIX shell. */
	if (live_ssh) return 1;
#endif

	if (shots) {
		return run_test<bssh_ui_shots>(forwarded_argc, forwarded_argv) == 0 ? 0 : 1;
	}

	argc = forwarded_argc;
	argv = forwarded_argv;

	int failures = 0;
	failures += run_test<font_catalog_test>(argc, argv);
	failures += run_test<font_download_test>(argc, argv);
	failures += run_test<font_picker_test>(argc, argv);
	failures += run_test<preset_editor_test>(argc, argv);
	failures += run_test<screen_test>(argc, argv);
	failures += run_test<spoken_output_test>(argc, argv);
	failures += run_test<ssh_config_test>(argc, argv);
#ifndef _WIN32
	failures += run_test<sshd_test>(argc, argv);
	failures += run_test<login_test>(argc, argv);
	failures += run_test<sshd_window_test>(argc, argv);
#endif
	failures += run_test<command_line_test>(argc, argv);
	failures += run_test<conn_manager_test>(argc, argv);
	failures += run_test<output_log_test>(argc, argv);
	failures += run_test<line_gaps_test>(argc, argv);
	failures += run_test<stream_test>(argc, argv);
	failures += run_test<tty_transfer_test>(argc, argv);
	failures += run_test<tty_drag_test>(argc, argv);
	failures += run_test<fuzznet_session_test>(argc, argv);
#ifndef _WIN32
	failures += run_test<session_host_test>(argc, argv);
#endif
	failures += run_test<conformance_test>(argc, argv);
	failures += run_test<emulator_test>(argc, argv);
	failures += run_test<graphics_test>(argc, argv);
	failures += run_test<platform_test>(argc, argv);
	failures += run_test<preset_test>(argc, argv);
	failures += run_test<secret_store_test>(argc, argv);
	failures += run_test<profile_store_test>(argc, argv);
	failures += run_test<session_registry_test>(argc, argv);
	failures += run_test<tab_status_test>(argc, argv);
	failures += run_test<host_key_test>(argc, argv);
	failures += run_test<key_ring_test>(argc, argv);
#ifndef _WIN32
	failures += run_test<pty_session_test>(argc, argv);
	failures += run_test<handoff_test>(argc, argv);
#else
	failures += run_test<conpty_test>(argc, argv);
#endif
	failures += run_test<input_router_test>(argc, argv);
	failures += run_test<layout_test>(argc, argv);
	failures += run_test<terminal_view_test>(argc, argv);

	failures += temporaries_left(sandbox.path());

	/*
	 * Collapsed to 1: the count is the number of failed test FUNCTIONS
	 * summed across classes, and a total that happened to land on 256
	 * would exit 0 through a POSIX shell. Anything non-zero is a failure.
	 */
	return failures == 0 ? 0 : 1;
}
