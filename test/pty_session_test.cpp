#include <QScopeGuard>
#include <QImage>
#include <QSignalSpy>
#include <QtTest>
#include <QTemporaryDir>

#include <QProcess>
#include <QStandardPaths>
#include <QTemporaryDir>

#include "model/multiplexer.h"
#include "model/profile.h"
#include "model/session.h"
#include "term/emulator.h"
#include "platform/platform.h"
#include "ssh/pty_session.h"
#include "ssh/shell_environment.h"
#include "ssh/working_directory.h"
#include "input/input_router.h"

#include <QKeyEvent>
#include <fcntl.h>
#include <unistd.h>
#include <QRegularExpression>
#include "pty_session_test.h"

namespace {

/*
 * Waits for the shell to say something containing `wanted`.
 *
 * Output arrives in whatever chunks the kernel hands over, so a test that
 * asserted on one signal would be asserting on a buffer boundary. The
 * bytes are accumulated and the whole is searched, which is also what the
 * emulator does with them.
 */
bool wait_for_output(bssh_pty_session *session, const QByteArray &wanted, QByteArray *seen) {
	QSignalSpy output(session, &bssh_ssh_session::bytes_received);

	QElapsedTimer timer;
	timer.start();
	while (timer.elapsed() < 5000) {
		QCoreApplication::processEvents(QEventLoop::WaitForMoreEvents, 50);
		while (!output.isEmpty()) seen->append(output.takeFirst().at(0).toByteArray());
		if (seen->contains(wanted)) return true;
	}
	return false;
}

} /* namespace */

void pty_session_test::a_shell_starts_and_echoes_what_it_is_given() {
	bssh_pty_session session;
	session.set_shell(QStringLiteral("/bin/sh"));

	QSignalSpy states(&session, &bssh_ssh_session::state_changed);
	session.connect_to_host(QString(), 0, QString());

	/*
	 * CONNECTED without resolving, authenticating or asking anything --
	 * there is nothing to connect to. The state still moves, because the
	 * status line, the tab dot and the reconnection machine all read it
	 * and would otherwise show a working shell as disconnected.
	 */
	QCOMPARE(session.state(), bssh_ssh_session::CONNECTED);
	QVERIFY(!states.isEmpty());

	session.open_shell(80, 24);

	/* A command, and its output coming back through the same interface
	 * the SSH transport uses. */
	session.send(QByteArrayLiteral("echo bssh-pty-works\n"));

	QByteArray seen;
	QVERIFY2(wait_for_output(&session, QByteArrayLiteral("bssh-pty-works"), &seen),
	          qPrintable(QStringLiteral("the shell never echoed; saw: %1")
	                             .arg(QString::fromLocal8Bit(seen.left(200)))));

	session.disconnect_from_host();
}

void pty_session_test::exiting_the_shell_is_not_a_dropped_connection() {
	/*
	 * sec 5.3's distinction, and the reason the pty reports EIO as an
	 * exit rather than a failure: a reconnection machine that cannot tell
	 * them apart reopens a shell somebody deliberately typed `exit` into,
	 * forever.
	 */
	bssh_pty_session session;
	session.set_shell(QStringLiteral("/bin/sh"));

	QSignalSpy exited(&session, &bssh_ssh_session::shell_exited);
	QSignalSpy failures(&session, &bssh_ssh_session::failed);

	session.connect_to_host(QString(), 0, QString());
	session.open_shell(80, 24);
	session.send(QByteArrayLiteral("exit 3\n"));

	QElapsedTimer timer;
	timer.start();
	while (exited.isEmpty() && timer.elapsed() < 5000) {
		QCoreApplication::processEvents(QEventLoop::WaitForMoreEvents, 50);
	}

	QVERIFY2(!exited.isEmpty(), "the shell exiting must be reported as an exit");
	QCOMPARE(exited.first().at(0).toInt(), 3);

	/* And NOT as a failure, which is what would trigger a reconnect. */
	QVERIFY2(failures.isEmpty(), "a deliberate exit must not look like a dropped link");
	QCOMPARE(session.state(), bssh_ssh_session::DISCONNECTED);
}

void pty_session_test::a_resize_reaches_the_shell() {
	/*
	 * The local equivalent of sec 7's window-change: TIOCSWINSZ, which
	 * the kernel turns into SIGWINCH for the foreground process group.
	 * Asked of the shell itself rather than of the ioctl's return value,
	 * because what matters is that the program on the far side sees it.
	 */
	bssh_pty_session session;
	session.set_shell(QStringLiteral("/bin/sh"));

	session.connect_to_host(QString(), 0, QString());
	session.open_shell(80, 24);
	session.resize(132, 40);

	session.send(QByteArrayLiteral("stty size\n"));

	QByteArray seen;
	QVERIFY2(wait_for_output(&session, QByteArrayLiteral("40 132"), &seen),
	          qPrintable(QStringLiteral("the shell did not see 40x132; saw: %1")
	                             .arg(QString::fromLocal8Bit(seen.left(200)))));

	session.disconnect_from_host();
}

void pty_session_test::a_command_runs_instead_of_the_shell() {
	/*
	 * sec 8.6's -e, and the half of it that cannot be got from a shell:
	 * the words are EXECED as given, with nothing between them and the
	 * kernel. `-e echo one two` therefore prints "one two" and not
	 * whatever a shell would have made of it.
	 */
	bssh_pty_session session;
	session.set_command({
		QStringLiteral("/bin/echo"), QStringLiteral("bssh-e-works"), QStringLiteral("*"),
	});

	session.connect_to_host(QString(), 0, QString());
	session.open_shell(80, 24);

	QByteArray seen;
	QVERIFY2(wait_for_output(&session, QByteArrayLiteral("bssh-e-works *"), &seen),
	          qPrintable(QStringLiteral("the command did not run unexpanded; saw: %1")
	                             .arg(QString::fromLocal8Bit(seen.left(200)))));

	/*
	 * The star is the assertion, not decoration. A command handed to a
	 * shell would have had it expanded against the working directory --
	 * which is precisely what xterm's -e does not do, and what a caller
	 * passing a filename with a bracket in it is relying on.
	 */
	session.disconnect_from_host();
}

void pty_session_test::a_command_starts_where_it_was_told_to() {
	/* sec 8.6's --workdir. */
	bssh_pty_session session;
	session.set_command(QStringList(QStringLiteral("/bin/pwd")));
	session.set_working_directory(QStringLiteral("/tmp"));

	session.connect_to_host(QString(), 0, QString());
	session.open_shell(80, 24);

	QByteArray seen;
	QVERIFY2(wait_for_output(&session, QByteArrayLiteral("/tmp"), &seen),
	          qPrintable(QStringLiteral("the child did not start in /tmp; saw: %1")
	                             .arg(QString::fromLocal8Bit(seen.left(200)))));

	session.disconnect_from_host();
}

void pty_session_test::a_command_that_cannot_be_run_says_so() {
	/*
	 * A mistyped -e is the ordinary way to get here, and the child has
	 * already replaced this process's view of the world by the time it
	 * finds out. It writes to the pty -- which is the terminal that asked
	 * -- and exits with the shell's own 127, so a pane that opens and
	 * closes is not the only evidence.
	 */
	bssh_pty_session session;
	session.set_command(QStringList(QStringLiteral("/nonexistent/bssh-not-a-command")));

	QSignalSpy exited(&session, &bssh_ssh_session::shell_exited);

	session.connect_to_host(QString(), 0, QString());
	session.open_shell(80, 24);

	QByteArray seen;
	QVERIFY2(wait_for_output(&session, QByteArrayLiteral("cannot run"), &seen),
	          qPrintable(QStringLiteral("a command that will not run said nothing; saw: %1")
	                             .arg(QString::fromLocal8Bit(seen.left(200)))));

	QElapsedTimer timer;
	timer.start();
	while (exited.isEmpty() && timer.elapsed() < 5000) {
		QCoreApplication::processEvents(QEventLoop::WaitForMoreEvents, 50);
	}

	QVERIFY2(!exited.isEmpty(), "a child that could not exec must still be reaped");
	QCOMPARE(exited.first().at(0).toInt(), 127);
}

void pty_session_test::a_big_send_does_not_block_the_ui_thread() {
	/*
	 * send() used to loop on EAGAIN with a usleep and no bound, on the UI
	 * thread -- the thing collect() a few hundred lines up is carefully
	 * written NOT to do, and for the reason stated there: "This runs on
	 * the UI thread ... would otherwise hang the window."
	 *
	 * The master is O_NONBLOCK and only a READ notifier existed, so
	 * nothing ever said when there was room to write and spinning was the
	 * only recourse. Measured with a standalone probe: with the slave in
	 * RAW mode and nothing draining it, 15,360 bytes of a 1 MB write land
	 * and the loop is still going 3,500ms later. In CANONICAL mode it
	 * completes, because the line discipline discards on overflow -- so
	 * the configuration that hangs is the one every full-screen program
	 * puts its pty into, and the one that hides it is a bare shell.
	 *
	 * Two things are asserted, because either alone is satisfiable by a
	 * broken implementation: send() RETURNS, and everything it was given
	 * still arrives. Dropping the overflow would pass the first; the old
	 * spin would eventually pass the second.
	 */
	bssh_pty_session session;
	session.set_command(QStringList(QStringLiteral("/bin/cat")));

	session.connect_to_host(QString(), 0, QString());
	session.open_shell(80, 24);

	/*
	 * Comfortably past any pty buffer, in lines short enough that the
	 * canonical line discipline is not the thing under test.
	 */
	QByteArray payload;
	for (int i = 0; i < 4000; ++i) {
		payload.append(QByteArrayLiteral("filler-line-of-some-length\n"));
	}
	payload.append(QByteArrayLiteral("bssh-tail-marker\n"));

	QElapsedTimer timer;
	timer.start();
	session.send(payload);
	const qint64 elapsed = timer.elapsed();

	/*
	 * Returns rather than waiting for the child. Generous, because this
	 * is asserting "does not sit in a retry loop" and not a latency
	 * budget -- the old code was still spinning after seconds.
	 */
	QVERIFY2(elapsed < 1000,
	          qPrintable(QStringLiteral("send() took %1ms, which is a wait, not a hand-off")
	                             .arg(elapsed)));

	/*
	 * And the TAIL comes back, which it can only do if the remainder that
	 * did not fit was flushed later from the write notifier.
	 */
	QByteArray seen;
	QVERIFY2(wait_for_output(&session, QByteArrayLiteral("bssh-tail-marker"), &seen),
	          qPrintable(QStringLiteral("the queued remainder never reached the child; "
	                                     "saw %1 bytes").arg(seen.size())));

	session.disconnect_from_host();
}

void pty_session_test::a_local_profile_is_valid_without_a_host() {
	/*
	 * is_valid() gates whether anything will open a profile at all, and
	 * it asked for a host. A local shell has none, so without this the
	 * desktop's default session could be constructed and never opened.
	 */
	bssh_profile_t local;
	local.local = true;
	local.name = QStringLiteral("Local shell");

	QVERIFY2(local.is_valid(), "a local profile has no host and must still be valid");

	/* And an SSH profile with no host is still invalid, which is the
	 * check this one must not have weakened. */
	bssh_profile_t remote;
	QVERIFY2(!remote.is_valid(), "an SSH profile still needs a host");
}

void pty_session_test::the_factory_asks_the_platform_for_the_terminfo_directory() {
	/*
	 * sec 12.3q recorded this half as untestable: `create_local()` asks
	 * the platform for the terminfo directory, and on a desktop the
	 * answer is empty BY DESIGN -- so a factory that asks correctly and
	 * one that never asks produce the same session. "Closing that needs
	 * a platform test double, which this tree does not have."
	 *
	 * It needed one ANSWER forced rather than a whole double, which is
	 * the shape force_touch_primary() has had since sec 6.2 wanted the
	 * idiom decided in a test. That is this file's own lesson about an
	 * untestable condition: the differences are usually smaller than the
	 * label.
	 */
	const QString forced = QStringLiteral("/nonexistent/terminfo-for-a-test");
	bssh_platform::force_terminfo_directory(forced);

	bssh_ssh_session *made = bssh_ssh_session::create_local(QString(), QString());
	QVERIFY(made);

	bssh_pty_session *pty = qobject_cast<bssh_pty_session *>(made);
	QVERIFY2(pty, "create_local did not build a pty session");

	QCOMPARE(pty->terminfo_directory(), forced);

	/*
	 * And the EMPTY answer, which is the desktop's real one and means
	 * "say nothing, let the library look where it always looks". It is a
	 * different state from "nothing is forcing this", which is why the
	 * hook takes a QString and tests isNull -- and a test that only ever
	 * forced a path would not have exercised the distinction the
	 * sentinel exists for.
	 */
	bssh_platform::force_terminfo_directory(QString(QLatin1String("")));

	bssh_ssh_session *quiet = bssh_ssh_session::create_local(QString(), QString());
	QVERIFY(quiet);

	bssh_pty_session *quiet_pty = qobject_cast<bssh_pty_session *>(quiet);
	QVERIFY(quiet_pty);
	QVERIFY2(quiet_pty->terminfo_directory().isEmpty(),
	          "an empty platform answer arrived as something else");

	bssh_platform::force_terminfo_directory(QString());

	delete made;
	delete quiet;
}

void pty_session_test::a_server_is_told_the_locale_and_the_colours() {
	const auto sent = [](const QString &term, const QList<QPair<QString, QString>> &own) {
		QProcessEnvironment environment;
		for (const auto &each : own) environment.insert(each.first, each.second);
		QStringList out;
		for (const auto &each : bssh_environment_for_server(term, environment))
			out << QString::fromLatin1(each.first + '=' + each.second);
		return out;
	};
	const QString ours = QStringLiteral("xterm-256color");
	QCOMPARE(sent(ours, { { "LANG", "sv_SE.UTF-8" }, { "LC_TIME", "en_DK.utf8" }, { "LC_COLLATE", "C" },
	                      { "HOME", "/home/me" }, { "LANGUAGE", "sv" } }),
	         QStringList({ "COLORTERM=truecolor", "LANG=sv_SE.UTF-8", "LC_COLLATE=C", "LC_TIME=en_DK.utf8" }));

	/* What would take a server's own UTF-8 away, a Mac's name that is no
	 * locale elsewhere, and what is no locale's name at all. */
	QCOMPARE(sent(ours, { { "LANG", "C" }, { "LC_ALL", "sv_SE.ISO-8859-1" }, { "LC_CTYPE", "UTF-8" },
	                      { "LC_TIME", "a b" }, { "LC_PAPER", "" } }),
	         QStringList({ "COLORTERM=truecolor" }));
	QCOMPARE(sent(ours, { { "LANG", "C.UTF-8" }, { "LC_CTYPE", "ca_ES.UTF-8@valencia" } }),
	         QStringList({ "COLORTERM=truecolor", "LANG=C.UTF-8", "LC_CTYPE=ca_ES.UTF-8@valencia" }));

	/* Less colour is a TERM without it. */
	QCOMPARE(sent(QStringLiteral("vt100"), {}), QStringList());
	QCOMPARE(sent(QStringLiteral("xterm"), {}), QStringList());
	QCOMPARE(sent(QStringLiteral("xterm-direct"), {}), QStringList({ "COLORTERM=truecolor" }));
}

/* And not of the one BeerSSH was started from. */
void pty_session_test::a_shell_knows_the_terminal_it_is_in() {
	if (QStandardPaths::findExecutable(QStringLiteral("sh")).isEmpty()) QSKIP("no sh to ask");
	const QByteArray konsole = qgetenv("KONSOLE_VERSION"), colour = qgetenv("COLORTERM");
	qputenv("KONSOLE_VERSION", "230804");
	qputenv("COLORTERM", "other");
	const auto back = qScopeGuard([&] {
		if (konsole.isNull()) qunsetenv("KONSOLE_VERSION");
		else qputenv("KONSOLE_VERSION", konsole);
		if (colour.isNull()) qunsetenv("COLORTERM");
		else qputenv("COLORTERM", colour);
	});
	const struct { const char *term; const char *says; } cases[] = {
		{ "xterm-256color", "truecolor//xterm-256color" }, { "vt100", "//vt100" },
	};
	for (const auto &one : cases) {
		bssh_pty_session session;
		QByteArray seen;
		connect(&session, &bssh_ssh_session::bytes_received, this,
		        [&seen](const QByteArray &bytes) { seen += bytes; });
		session.set_command({ QStringLiteral("sh"), QStringLiteral("-c"),
		                      QStringLiteral("echo \"<$COLORTERM/$KONSOLE_VERSION/$TERM>\"") });
		session.set_term(QString::fromLatin1(one.term));
		session.open_shell(80, 24);
		QTRY_VERIFY_WITH_TIMEOUT(seen.contains('>'), 15000);
		QCOMPARE(seen.mid(seen.indexOf('<') + 1, seen.indexOf('>') - seen.indexOf('<') - 1), QByteArray(one.says));
	}
}

void pty_session_test::a_shipped_terminfo_reaches_the_shell() {
	if (QStandardPaths::findExecutable(QStringLiteral("sh")).isEmpty()) {
		QSKIP("no sh, and the child's environment is the point");
	}

	/*
	 * sec 12.3p: Android has no terminfo database, so a local shell
	 * there is handed a TERM naming an entry nothing on the device can
	 * look up. The platform may ship one; this is the wiring that hands
	 * it to the child.
	 *
	 * Asked of the CHILD's environment rather than of the setter,
	 * because the setter agreeing with itself proves nothing about
	 * whether anything reaches an exec'd process -- and the whole
	 * mechanism is one setenv between fork and exec, which is exactly
	 * the code a unit test cannot see.
	 */
	QTemporaryDir shipped;
	QVERIFY(shipped.isValid());

	struct { QString directory; bool expected; } cases[] = {
		{ shipped.path(), true },
		{ QString(),      false },   /* what a desktop's platform returns */
	};

	for (const auto &one : cases) {
		bssh_pty_session session;
		session.set_shell(QStringLiteral("sh"));
		session.set_terminfo_directory(one.directory);

		session.connect_to_host(QString(), 0, QString());
		QCOMPARE(session.state(), bssh_ssh_session::CONNECTED);

		QByteArray seen;
		connect(&session, &bssh_ssh_session::bytes_received,
		         &session, [&seen](const QByteArray &bytes) { seen.append(bytes); });

		session.open_shell(80, 24);

		/*
		 * A marker split so the echoed command cannot satisfy the wait
		 * -- the shell prints what it was given before it runs it, and
		 * a test that matched that would pass without the child ever
		 * having been exec'd.
		 */
		session.send(QByteArrayLiteral(
		        "printf 'TI''=[%s]\\n' \"$TERMINFO\"\n"));

		QTRY_VERIFY_WITH_TIMEOUT(seen.contains(QByteArrayLiteral("TI=[")), 15000);
		QTRY_VERIFY_WITH_TIMEOUT(seen.contains(QByteArrayLiteral("]")), 15000);

		const int open_at = seen.lastIndexOf(QByteArrayLiteral("TI=["));
		const int close_at = seen.indexOf(']', open_at);
		QVERIFY(close_at > open_at);
		const QByteArray value = seen.mid(open_at + 4, close_at - open_at - 4);

		if (one.expected) {
			QCOMPARE(value, one.directory.toLocal8Bit());
		} else {
			QVERIFY2(value.isEmpty(),
			          qPrintable(QStringLiteral("TERMINFO was set to \"%1\" when the "
			                                     "platform ships nothing")
			                             .arg(QString::fromLocal8Bit(value))));
		}
	}
}

void pty_session_test::backspace_crosses_a_wrapped_line() {
	if (QStandardPaths::findExecutable(QStringLiteral("bash")).isEmpty()) {
		QSKIP("bash is not installed, and the line editor is the point");
	}

	/*
	 * Narrow on purpose: 40 columns makes a 60-character line wrap once
	 * whatever the prompt costs, and the assertion below counts what is
	 * left rather than where it sits, so the prompt's length cannot
	 * decide the verdict.
	 */
	const int cols = 40, rows = 10;

	bssh_pty_session session;
	session.set_shell(QStringLiteral("bash"));

	/*
	 * TERM IS SET HERE, and leaving it to the environment is what made
	 * this fail in the container while passing on a desktop.
	 *
	 * readline's redraw across a wrap is built from terminfo: with TERM
	 * unset it has no cursor movement to emit and does not attempt one.
	 * The runner's own TERM is `screen` on the machine this was written
	 * on and UNSET in the CI image, so the test was silently asking two
	 * different questions -- and the one it asked in the container had a
	 * shell that could not have passed.
	 *
	 * xterm rather than the richer values: it is the terminfo every
	 * machine has, and this test is about the line editor rather than
	 * about any capability beyond cursor addressing.
	 *
	 * Measured in the CI image itself rather than inferred. The same
	 * bash 5.2.21, with TERM unset, emits the CANONICAL pattern -- 104
	 * backspaces, `\b \b`, zero cursor-up -- where this machine's emits
	 * `\b ESC[K` and two cursor-ups. Readline is running in both; with
	 * no terminfo it has no cursor movement to emit and no clear-to-end
	 * of line, so it cannot cross the wrap and shows a window of the
	 * line rather than wrapping it. Same shell, same version, and the
	 * environment decides.
	 *
	 * SEEN TO FAIL with this line removed and TERM cleared: the run dies
	 * on the typed count, which is the container's exact failure. That
	 * control was got wrong once -- rebuilt with plain `make`, which
	 * does not build the test binary, so it ran a stale one with this
	 * line still in it and "proved" the opposite.
	 */
	session.set_term(QStringLiteral("xterm"));

	session.connect_to_host(QString(), 0, QString());
	QCOMPARE(session.state(), bssh_ssh_session::CONNECTED);

	/*
	 * Everything the shell says goes through the emulator, which is what
	 * bssh_session does -- the question is whether OUR screen follows
	 * bash's redraw, so a test reading the raw bytes would answer a
	 * different question.
	 */
	bssh_emulator emulator(cols, rows);
	connect(&session, &bssh_ssh_session::bytes_received,
	         &emulator, [&emulator](const QByteArray &bytes) { emulator.feed(bytes); });

	session.open_shell(cols, rows);

	/*
	 * WAIT FOR THE LINE EDITOR, not for a number of milliseconds.
	 *
	 * Both halves of this were got wrong once. The first version slept a
	 * fixed 1200ms and passed here and failed in the CI container at
	 * "only 25 of 60 characters arrived" -- a slower machine turned into
	 * a false verdict about the code. Replacing the sleeps with condition
	 * waits then dropped the wait for the PROMPT, so the characters were
	 * typed before bash reached readline, the kernel's canonical mode
	 * echoed them instead, and the test reproduced the very failure it
	 * exists to rule out. Both mistakes look like flakiness and neither
	 * is: one is a machine speed, the other is a missing precondition.
	 *
	 * So the shell announces itself with a PROMPT, and the marker is
	 * split by quoting -- `PS1="RE""ADY> "` types as RE""ADY> and draws
	 * as READY>, so the string waited for can only be the prompt bash
	 * printed, never the command line echoing back as it is typed. That
	 * distinction cost a run: waiting for `echo bssh-up` matched the
	 * ECHO, which happens before the command has run, so the characters
	 * still went to a busy shell. A marker that a terminal shows twice
	 * is not a marker.
	 *
	 * It also cannot pass vacuously: a bash that came up non-interactive
	 * prints no prompt at all, so the wait expires and this fails rather
	 * than measuring the line discipline and calling it a line editor.
	 * The marker carries no 'z', which is what the count below uses.
	 */
	session.send(QByteArrayLiteral("PS1=\"RE\"\"ADY> \"\n"));
	QTRY_VERIFY_WITH_TIMEOUT(
	        emulator.screen().to_text().contains(QStringLiteral("READY>")), 15000);

	/*
	 * Counted after the prompt only. The prompt line carries a hostname and
	 * a path, and what is above it may hold the counted character too and
	 * scroll away as the typing wraps: macOS's bash opens with a notice
	 * naming zsh twice, and a delta from the whole screen came up two
	 * short when that notice left it. The marker itself carries no 'z'.
	 */
	const auto typed = [&emulator] {
		const QString text = emulator.screen().to_text();
		return text.mid(text.lastIndexOf(QStringLiteral("READY>"))).count(QLatin1Char('z'));
	};

	session.send(QByteArray(60, 'z'));
	QTRY_VERIFY2_WITH_TIMEOUT(typed() >= 60,
	        qPrintable(QStringLiteral("the screen:\n") + emulator.screen().to_text()), 15000);

	/* 55 of the 60, so the erase has to cross the wrap rather than stop at it. */
	session.send(QByteArray(55, '\x7f'));
	QTRY_VERIFY_WITH_TIMEOUT(typed() <= 5, 15000);

	const int left = typed();
	QVERIFY2(left <= 5,
	          qPrintable(QStringLiteral("%1 characters still on screen after deleting 55 of "
	                                     "60 -- the erase stopped at the wrap")
	                             .arg(left)));

	session.disconnect_from_host();
}

/*
 * A second witness for the kitty graphics protocol, as kitten transfer is for
 * file transfer: what the image tests send was written from the
 * specification here, so a misreading would be on both sides and pass. kitty's
 * own `kitten icat` asks the terminal what it can do and sends a picture, in
 * each of its ways of sending one, and the picture has to arrive whole, the
 * size it is.
 */
void pty_session_test::kittens_icat_draws_its_picture_here() {
	const QString kitten = QStandardPaths::findExecutable(QStringLiteral("kitten"));
	if (kitten.isEmpty()) QSKIP("kitty's kitten is not installed here, so it cannot be asked");

	QTemporaryDir dir;
	QImage picture(40, 20, QImage::Format_RGB32);
	picture.fill(QColor(200, 30, 40));
	for (int x = 0; x < 20; ++x)
		for (int y = 0; y < 20; ++y) picture.setPixelColor(x, y, QColor(10, 160, 60));
	const QString file = dir.filePath(QStringLiteral("picture.png"));
	QVERIFY(picture.save(file));

	for (const char *mode : { "detect", "stream", "file" }) {
		bssh_emulator emulator(80, 24);
		emulator.set_cell_pixels(10, 20);
		/* A program here may name a file for the terminal to read. */
		emulator.set_local_media(true);
		bssh_pty_session session;
		session.set_term(QStringLiteral("xterm-kitty"));
		/* As bssh_session does: the window's size in pixels goes with its cells. */
		session.set_cell_pixels(emulator.cell_pixel_width(), emulator.cell_pixel_height());
		session.set_command({ kitten, QStringLiteral("icat"), QStringLiteral("--transfer-mode=") + QLatin1String(mode),
		                      QStringLiteral("--align=left"), file });
		QByteArray seen;
		QObject::connect(&session, &bssh_ssh_session::bytes_received, &emulator, [&](const QByteArray &bytes) {
			seen.append(bytes);
			emulator.feed(bytes);
		});
		QObject::connect(&emulator, &bssh_emulator::output_ready, &session,
		                 [&] { session.send(emulator.take_output()); });
		QSignalSpy ended(&session, &bssh_ssh_session::shell_exited);
		session.connect_to_host(QString(), 0, QString());
		session.open_shell(80, 24);

		const bool done = QTest::qWaitFor([&] { return ended.count() > 0; }, 20000);
		const QByteArray said = mode + QByteArray(": ") + seen.right(600).toPercentEncoding(" ;=:/,");
		QVERIFY2(done, said.constData());
		QVERIFY2(ended.first().first().toInt() == 0, said.constData());
		/* Decoded off the drawing thread, so placed a moment after. */
		QVERIFY2(QTest::qWaitFor([&] { return emulator.images().count() == 1; }, 5000), said.constData());
		const bssh_image_placement_t &placed = emulator.images().placements().first();
		const QImage shown = emulator.images().image(placed);
		QCOMPARE(shown.size(), QSize(40, 20));
		QCOMPARE(shown.pixelColor(5, 5).rgb(), QColor(10, 160, 60).rgb());
		QCOMPARE(shown.pixelColor(35, 15).rgb(), QColor(200, 30, 40).rgb());
		QCOMPARE(placed.cols, 4);
		QCOMPARE(placed.rows, 1);
	}
}

/*
 * The window's size in pixels as the program reads it (TIOCGWINSZ), which
 * kitten icat needs: at the start and after a resize. Python reads it here,
 * where kitten may not be installed.
 */
void pty_session_test::the_program_is_told_the_size_in_pixels() {
	const QString python = QStandardPaths::findExecutable(QStringLiteral("python3"));
	if (python.isEmpty()) QSKIP("python3 is not installed here to read the size");
	bssh_pty_session session;
	session.set_term(QStringLiteral("xterm-256color"));
	session.set_cell_pixels(10, 20);
	session.set_command({ python, QStringLiteral("-c"),
	                      QStringLiteral("import fcntl, struct, sys, termios, time\n"
	                                     "def say():\n"
	                                     "    print('size', struct.unpack('HHHH', fcntl.ioctl(0, termios.TIOCGWINSZ, b'0' * 8)), flush=True)\n"
	                                     "say()\n"
	                                     "sys.stdin.readline()\n"
	                                     "say()\n") });
	QByteArray heard;
	QObject::connect(&session, &bssh_ssh_session::bytes_received, &session,
	                 [&](const QByteArray &bytes) { heard += bytes; });
	session.connect_to_host(QString(), 0, QString());
	session.open_shell(80, 24);
	QVERIFY2(QTest::qWaitFor([&] { return heard.contains("(24, 80, 800, 480)"); }, 10000), heard.constData());

	session.set_cell_pixels(9, 18);
	session.resize(100, 30);
	session.send("\n");
	QVERIFY2(QTest::qWaitFor([&] { return heard.contains("(30, 100, 900, 540)"); }, 10000), heard.constData());
}

/*
 * kitty's own `kitten notify` (OSC 99) against the emulator, with the
 * support the app declares where the platform shows plain notifications:
 * a title, a body, and an answer kitten accepts.
 */
void pty_session_test::kittens_notify_is_shown_here() {
	const QString kitten = QStandardPaths::findExecutable(QStringLiteral("kitten"));
	if (kitten.isEmpty()) QSKIP("kitty's kitten is not installed here, so it cannot be asked");
	bssh_emulator emulator(80, 24);
	emulator.set_kitty_notification_support("p=title,body,?:o=always,unfocused,invisible");
	QList<bssh_kitty_notification_t> shown;
	QObject::connect(&emulator, &bssh_emulator::kitty_notification_requested, &emulator,
	                 [&](const bssh_kitty_notification_t &one) { shown.append(one); });
	bssh_pty_session session;
	session.set_term(QStringLiteral("xterm-kitty"));
	session.set_command({ kitten, QStringLiteral("notify"), QStringLiteral("Built"),
	                      QStringLiteral("All 1425 passed, on the NAS") });
	QByteArray seen;
	QObject::connect(&session, &bssh_ssh_session::bytes_received, &emulator, [&](const QByteArray &bytes) {
		seen.append(bytes);
		emulator.feed(bytes);
	});
	QObject::connect(&emulator, &bssh_emulator::output_ready, &session, [&] { session.send(emulator.take_output()); });
	QSignalSpy ended(&session, &bssh_ssh_session::shell_exited);
	session.connect_to_host(QString(), 0, QString());
	session.open_shell(80, 24);
	QVERIFY2(QTest::qWaitFor([&] { return ended.count() > 0; }, 20000), seen.right(600).toPercentEncoding(" ;=:/,").constData());
	QVERIFY2(ended.first().first().toInt() == 0, seen.right(600).toPercentEncoding(" ;=:/,").constData());
	QCOMPARE(shown.size(), 1);
	QCOMPARE(shown.first().title, QStringLiteral("Built"));
	QCOMPARE(shown.first().body, QStringLiteral("All 1425 passed, on the NAS"));
}

/*
 * kitty's own `kitten clipboard` setting the clipboard, the half of OSC 52 a
 * host may be allowed (sec 7.1). Whether the write is made is the window's,
 * per host; here, that the request arrives whole.
 */
void pty_session_test::kittens_clipboard_copies_where_the_host_may() {
	const QString kitten = QStandardPaths::findExecutable(QStringLiteral("kitten"));
	if (kitten.isEmpty()) QSKIP("kitty's kitten is not installed here, so it cannot be asked");
	{
		bssh_emulator emulator(80, 24);
		emulator.set_clipboard_writable(true);
		QStringList copied;
		QObject::connect(&emulator, &bssh_emulator::clipboard_write_requested, &emulator,
		                 [&](const QString &text) { copied.append(text); });
		bssh_pty_session session;
		session.set_term(QStringLiteral("xterm-kitty"));
		session.set_command({ QStringLiteral("sh"), QStringLiteral("-c"),
		                      QStringLiteral("printf 'copied \\303\\244 by kitten' | \"$0\" clipboard"), kitten });
		QByteArray seen;
		QObject::connect(&session, &bssh_ssh_session::bytes_received, &emulator, [&](const QByteArray &bytes) {
			seen.append(bytes);
			emulator.feed(bytes);
		});
		QObject::connect(&emulator, &bssh_emulator::output_ready, &session,
		                 [&] { session.send(emulator.take_output()); });
		QSignalSpy ended(&session, &bssh_ssh_session::shell_exited);
		session.connect_to_host(QString(), 0, QString());
		session.open_shell(80, 24);
		QVERIFY2(QTest::qWaitFor([&] { return ended.count() > 0; }, 20000), seen.right(600).toPercentEncoding(" ;=:/,").constData());
		QVERIFY2(QTest::qWaitFor([&] { return copied.size() == 1; }, 2000), seen.right(600).toPercentEncoding(" ;=:/,").constData());
		QCOMPARE(copied.first(), QString::fromUtf8("copied \xc3\xa4 by kitten"));
	}
}

void pty_session_test::kitty_itself_decodes_what_the_router_sends() {
	/*
	 * A second witness for the kitty keyboard protocol (sec 7.1, tier 2).
	 * The router's tests compare against sequences written from the
	 * specification; a misreading of the specification would be in both
	 * halves and pass. So the keys go through the real router and emulator
	 * into kitty's own `kitten show-key`, on a pty, and what kitty's
	 * decoder says it received is the assertion. Where kitty is not
	 * installed there is no second witness to ask, and it says so.
	 */
	const QString kitten = QStandardPaths::findExecutable(QStringLiteral("kitten"));
	if (kitten.isEmpty()) QSKIP("kitty's kitten is not installed here, so it cannot be asked");

	bssh_emulator emulator(120, 40);
	bssh_input_router router(&emulator);
	bssh_pty_session session;
	session.set_command({ kitten, QStringLiteral("show-key"), QStringLiteral("-m"),
	                      QStringLiteral("kitty") });

	QByteArray seen;
	QObject::connect(&session, &bssh_ssh_session::bytes_received, &emulator,
	                 [&](const QByteArray &bytes) {
		seen.append(bytes);
		emulator.feed(bytes);
	});
	QObject::connect(&emulator, &bssh_emulator::output_ready, &session,
	                 [&] { session.send(emulator.take_output()); });

	session.connect_to_host(QString(), 0, QString());
	session.open_shell(120, 40);

	/* show-key pushes all five flags before it reads a key. */
	QElapsedTimer timer;
	timer.start();
	while (emulator.kitty_keyboard_flags() != 31 && timer.elapsed() < 10000)
		QCoreApplication::processEvents(QEventLoop::WaitForMoreEvents, 50);
	QCOMPARE(emulator.kitty_keyboard_flags(), 31);

	/* Its report, formatting stripped, as a person would read it. */
	auto decoded = [&](const QString &wanted) {
		QElapsedTimer wait;
		wait.start();
		while (wait.elapsed() < 5000) {
			QString text = QString::fromUtf8(seen);
			text.remove(QRegularExpression(QStringLiteral("\x1b\\[[0-9;?]*[A-Za-z]")));
			text.replace(QRegularExpression(QStringLiteral("\\s+")), QStringLiteral(" "));
			if (text.contains(wanted)) return true;
			QCoreApplication::processEvents(QEventLoop::WaitForMoreEvents, 50);
		}
		return false;
	};
	auto key = [&](QEvent::Type type, int code, Qt::KeyboardModifiers modifiers, const QString &text) {
		QKeyEvent event(type, code, modifiers, text);
		if (type == QEvent::KeyPress) router.handle_key(&event);
		else router.handle_key_release(&event);
	};

	key(QEvent::KeyPress, Qt::Key_A, Qt::ShiftModifier, QStringLiteral("A"));
	QVERIFY2(decoded(QStringLiteral("shift+a PRESS A")), seen.right(400).constData());
	key(QEvent::KeyRelease, Qt::Key_A, Qt::ShiftModifier, QStringLiteral("A"));
	QVERIFY2(decoded(QStringLiteral("shift+a RELEASE")), seen.right(400).constData());

	key(QEvent::KeyPress, Qt::Key_Up, Qt::NoModifier, QString());
	key(QEvent::KeyRelease, Qt::Key_Up, Qt::NoModifier, QString());
	QVERIFY2(decoded(QStringLiteral("UP RELEASE")), seen.right(400).constData());

	key(QEvent::KeyPress, Qt::Key_A, Qt::MetaModifier, QStringLiteral("a"));
	QVERIFY2(decoded(QStringLiteral("super+a PRESS")), seen.right(400).constData());

	key(QEvent::KeyPress, Qt::Key_Enter, Qt::KeypadModifier, QString());
	QVERIFY2(decoded(QStringLiteral("KP_ENTER PRESS")), seen.right(400).constData());

	key(QEvent::KeyPress, Qt::Key_Return, Qt::NoModifier, QStringLiteral("\r"));
	QVERIFY2(decoded(QStringLiteral("ENTER PRESS")), seen.right(400).constData());

	session.disconnect_from_host();
}

/*
 * A live session moved to another session object (project.md sec 8.4),
 * the way it moves to another process: export, the descriptor duplicated
 * as SCM_RIGHTS would, import, release. The shell keeps running -- the
 * moved session runs a command in it and sees the answer, and the screen
 * from before the move came along.
 */
namespace {

bssh_profile_t local_shell_profile() {
	bssh_profile_t profile = bssh_profile_t::local_shell();
	profile.shell = QStringLiteral("/bin/sh");
	return profile;
}

bool screen_shows(bssh_session *session, const QString &wanted, int timeout_ms = 5000) {
	QElapsedTimer timer;
	timer.start();
	while (timer.elapsed() < timeout_ms) {
		if (session->emulator()->screen().to_text().contains(wanted)) return true;
		QCoreApplication::processEvents(QEventLoop::WaitForMoreEvents, 50);
	}
	return session->emulator()->screen().to_text().contains(wanted);
}

}  // namespace

void pty_session_test::a_live_local_session_moves_to_another_session() {
	bssh_session *from = new bssh_session(local_shell_profile());
	from->resize(60, 12);
	from->connect_to_host();
	QTRY_COMPARE(from->state(), bssh_ssh_session::CONNECTED);
	from->input_router()->send_text(QStringLiteral("echo before-move\n"));
	QVERIFY(screen_shows(from, QStringLiteral("before-move")));
	QVERIFY(from->transport());
	QCOMPARE(from->transport()->kind(), QStringLiteral("local"));

	QByteArray state;
	QList<int> fds;
	QString why;
	QVERIFY2(from->export_handoff(state, fds, &why), qPrintable(why));
	QCOMPARE(fds.size(), 1);
	QVERIFY(from->is_moving());

	/* What SCM_RIGHTS would have done: a descriptor of the receiver's own. */
	QList<int> received = { ::dup(fds.first()) };
	QVERIFY(received.first() >= 0);

	bssh_session *to = bssh_session::import_handoff(state, received, nullptr, &why);
	QVERIFY2(to, qPrintable(why));
	QCOMPARE(to->state(), bssh_ssh_session::CONNECTED);

	/* The giving side lets go without a hangup -- the shell answering
	 * below, after this session is gone, is the proof it got none. */
	from->release_handoff();
	delete from;

	/* The terminal came with it, and the shell answers the new owner. */
	QVERIFY2(to->emulator()->screen().to_text().contains(QStringLiteral("before-move")),
	          "the screen from before the move did not come along");
	to->input_router()->send_text(QStringLiteral("echo after-$((6*7))\n"));
	QVERIFY2(screen_shows(to, QStringLiteral("after-42")),
	          qPrintable(to->emulator()->screen().to_text()));

	to->disconnect_from_host();
	delete to;
}

/*
 * Asked for while its pane is being laid out again -- the size held, the
 * new one recorded and not yet on the screen -- a session still moves, at
 * the size its screen has. Taking several at once asks exactly then: the
 * panes close up behind the first, and two of four were refused as "not
 * fitting this BeerSSH" (the holder, 2026-11-20).
 */
void pty_session_test::a_session_mid_resize_still_moves() {
	bssh_session *from = new bssh_session(local_shell_profile());
	from->resize(60, 12);
	from->connect_to_host();
	QTRY_COMPARE(from->state(), bssh_ssh_session::CONNECTED);
	from->input_router()->send_text(QStringLiteral("echo before-move\n"));
	QVERIFY(screen_shows(from, QStringLiteral("before-move")));

	from->hold_size(true);
	from->resize(90, 20);
	QCOMPARE(from->emulator()->screen().cols(), 60);

	QByteArray state;
	QList<int> fds;
	QString why;
	QVERIFY2(from->export_handoff(state, fds, &why), qPrintable(why));
	QList<int> received = { ::dup(fds.first()) };
	bssh_session *to = bssh_session::import_handoff(state, received, nullptr, &why);
	QVERIFY2(to, qPrintable(why));
	from->release_handoff();
	delete from;

	QCOMPARE(to->emulator()->screen().cols(), 60);
	QCOMPARE(to->emulator()->screen().rows(), 12);
	QVERIFY(to->emulator()->screen().to_text().contains(QStringLiteral("before-move")));
	to->disconnect_from_host();
	delete to;
}

/*
 * A terminal state this build cannot read -- another version's, its
 * format number not this one's -- still moves the session: the shell
 * comes, drawn again from the rendering that rides behind the state, or,
 * from a giver too old to send one (1.02-014 and before), on a fresh
 * screen that says why. Refused, a 1.02-008 window could never restart
 * into 1.02-013 (the holder, 2026-12-15).
 */
void pty_session_test::a_screen_from_another_build_moves_the_session_without_it() {
	for (const bool old_giver : { false, true }) {
		bssh_session *from = new bssh_session(local_shell_profile());
		from->resize(60, 12);
		from->connect_to_host();
		QTRY_COMPARE(from->state(), bssh_ssh_session::CONNECTED);
		from->input_router()->send_text(QStringLiteral("echo before-move\n"));
		QVERIFY(screen_shows(from, QStringLiteral("before-move")));

		QByteArray state;
		QList<int> fds;
		QString why;
		QVERIFY2(from->export_handoff(state, fds, &why), qPrintable(why));

		/* The terminal's format number, just after its magic, made another's. */
		const QByteArray magic("bssh-emulator-state");
		const int at = state.indexOf(magic);
		QVERIFY(at >= 0);
		QCOMPARE(state.indexOf(magic, at + 1), -1);
		state[at + magic.size() + 3] = char(state.at(at + magic.size() + 3) + 1);

		/* A giver from before the rendering: the state without its last field. */
		if (old_giver) {
			const QByteArray rendering = from->emulator()->export_rendering();
			QVERIFY(state.endsWith(rendering));
			state.chop(rendering.size() + 4);
		}

		QList<int> received = { ::dup(fds.first()) };
		QTest::ignoreMessage(QtInfoMsg, QRegularExpression(QStringLiteral("does not fit this build")));
		bssh_session *to = bssh_session::import_handoff(state, received, nullptr, &why);
		QVERIFY2(to, qPrintable(why));
		from->release_handoff();
		delete from;

		const QString screen = to->emulator()->screen().to_text();
		QCOMPARE(screen.contains(QStringLiteral("before-move")), !old_giver);
		QCOMPARE(screen.contains(QStringLiteral("could not be carried over")), old_giver);
		to->input_router()->send_text(QStringLiteral("echo after-$((6*7))\n"));
		QVERIFY2(screen_shows(to, QStringLiteral("after-42")), qPrintable(to->emulator()->screen().to_text()));

		to->disconnect_from_host();
		delete to;
	}
}

void pty_session_test::a_refused_move_leaves_the_session_running() {
	bssh_session *from = new bssh_session(local_shell_profile());
	from->resize(60, 12);
	from->connect_to_host();
	QTRY_COMPARE(from->state(), bssh_ssh_session::CONNECTED);

	QByteArray state;
	QList<int> fds;
	QString why;
	QVERIFY2(from->export_handoff(state, fds, &why), qPrintable(why));

	/* A receiver that cannot read it: refused, and the descriptor still
	 * the caller's to close. */
	QList<int> received = { ::dup(fds.first()) };
	state.chop(state.size() / 2);
	QVERIFY(!bssh_session::import_handoff(state, received, nullptr, &why));
	QVERIFY(!why.isEmpty());
	QVERIFY(::fcntl(received.first(), F_GETFD) >= 0);
	::close(received.first());

	/* The move called off: the session carries on as before. */
	from->resume_handoff();
	QVERIFY(!from->is_moving());
	from->input_router()->send_text(QStringLiteral("echo still-$((2*3))\n"));
	QVERIFY2(screen_shows(from, QStringLiteral("still-6")),
	          qPrintable(from->emulator()->screen().to_text()));

	from->disconnect_from_host();
	delete from;
}

void pty_session_test::a_local_shell_lists_tmux_and_screen_beside_itself() {
	/*
	 * sec 10.2a, locally: the listing runs as a process through /bin/sh,
	 * the same command line an SSH exec request carries. tmux and screen
	 * here are stand-ins on PATH printing what the real ones print, so
	 * the test does not depend on what is installed or running.
	 */
	QTemporaryDir bin;
	QVERIFY(bin.isValid());
	const auto stand_in = [&bin](const QString &name, const QByteArray &body) {
		QFile file(bin.filePath(name));
		QVERIFY(file.open(QIODevice::WriteOnly));
		file.write("#!/bin/sh\n" + body);
		file.close();
		file.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
	};
	stand_in(QStringLiteral("tmux"), "case \" $* \" in *\" list-sessions \"*) printf 'dev\\t2\\t0\\n';; esac\n");
	stand_in(QStringLiteral("screen"), "printf 'There is a screen on:\\n\\t4242.notes\\t(Detached)\\n'\n");

	const QByteArray path = qgetenv("PATH");
	qputenv("PATH", bin.path().toUtf8() + ':' + path);

	bssh_pty_session session;
	QSignalSpy listed(&session, &bssh_ssh_session::side_output_ready);
	session.run_on_the_side(bssh_mux_listing_command());
	QVERIFY(listed.wait(10000));
	qputenv("PATH", path);

	const QList<bssh_mux_session_t> found =
	        bssh_mux_parse(listed.first().first().toByteArray());
	QCOMPARE(found.size(), 2);
	QCOMPARE(found.at(0).name, QStringLiteral("dev"));
	QCOMPARE(found.at(1).name, QStringLiteral("4242.notes"));
}

/*
 * The real tmux, in the C locale an exec request's shell often has: sshd sets
 * none and the phone sends no LANG. tmux then printed each tab of the listing's
 * format as "_", so no tmux session was ever offered (seen on the API 36
 * emulator, 2026-12-12) -- which the stand-in above, printing tabs whatever the
 * locale, could not show. A server of its own, in a directory of its own, so
 * nothing running here is listed or touched.
 */
void pty_session_test::the_tmux_listing_survives_a_c_locale() {
	const QString tmux = QStandardPaths::findExecutable(QStringLiteral("tmux"));
	if (tmux.isEmpty()) QSKIP("tmux is not installed");
	QTemporaryDir sockets;
	QVERIFY(sockets.isValid());

	QProcessEnvironment plain;
	plain.insert(QStringLiteral("PATH"), QString::fromLocal8Bit(qgetenv("PATH")));
	plain.insert(QStringLiteral("HOME"), sockets.path());
	plain.insert(QStringLiteral("TMUX_TMPDIR"), sockets.path());
	/* What tmux runs, or the account's own, which for one made to run
	 * tests ends at once and takes the session with it. */
	plain.insert(QStringLiteral("SHELL"), QStringLiteral("/bin/sh"));
	/* Its exit status, or -1 for one that did not end by itself. */
	const auto run = [&](const QStringList &arguments, QByteArray *out) {
		QProcess process;
		process.setProcessEnvironment(plain);
		process.start(arguments.first(), arguments.mid(1));
		if (!process.waitForFinished(10000)) {
			process.kill();
			process.waitForFinished(2000);
			return -1;
		}
		if (out) *out = process.readAllStandardOutput();
		return process.exitStatus() == QProcess::NormalExit ? process.exitCode() : -1;
	};
	const auto stop = qScopeGuard([&] { run({ tmux, QStringLiteral("kill-server") }, nullptr); });

	QVERIFY(run({ tmux, QStringLiteral("-f"), QStringLiteral("/dev/null"), QStringLiteral("new-session"),
	              QStringLiteral("-d"), QStringLiteral("-s"), QStringLiteral("work") }, nullptr) == 0);

	/*
	 * Its status is screen's, the listing's last command, which is not 0
	 * where screen has nothing running or is not installed: ended is
	 * enough. The CI runner has no screen session, and failed here.
	 */
	QByteArray listed;
	QVERIFY(run({ QStringLiteral("/bin/sh"), QStringLiteral("-c"), bssh_mux_listing_script() }, &listed) >= 0);

	const QList<bssh_mux_session_t> found = bssh_mux_parse(listed);
	QVERIFY2(!found.isEmpty() && found.first().kind == bssh_mux_session_t::TMUX,
	         listed.constData());
	QCOMPARE(found.first().name, QStringLiteral("work"));
}

/*
 * An ordered window's terminal (sec 8.1a) against the real screen and tmux,
 * their sockets in a directory of the test's own: joined where the name is
 * whole, started where it is not there, and the terminal ended with it.
 */
void pty_session_test::a_named_session_is_joined_by_its_whole_name_or_started() {
	QTemporaryDir sockets;
	QVERIFY(sockets.isValid());
	const QByteArray screen_dir = qgetenv("SCREENDIR");
	const QByteArray tmux_dir = qgetenv("TMUX_TMPDIR");
	const QByteArray shell = qgetenv("SHELL");
	qputenv("SCREENDIR", sockets.path().toLocal8Bit());
	qputenv("TMUX_TMPDIR", sockets.path().toLocal8Bit());
	qputenv("SHELL", "/bin/sh");
	const auto back = qScopeGuard([&] {
		for (const auto &each : { std::pair<const char *, QByteArray>("SCREENDIR", screen_dir),
		                          { "TMUX_TMPDIR", tmux_dir }, { "SHELL", shell } }) {
			if (each.second.isEmpty()) qunsetenv(each.first);
			else qputenv(each.first, each.second);
		}
	});

	int tried = 0;
	for (const bool screen : { true, false }) {
		if (QStandardPaths::findExecutable(screen ? QStringLiteral("screen") : QStringLiteral("tmux")).isEmpty())
			continue;
		++tried;
		const auto open = [screen](const char *name) {
			auto session = std::make_unique<bssh_pty_session>();
			session->set_term(QStringLiteral("xterm-256color"));   /* CI has none */
			session->set_command(bssh_mux_named_command(QString::fromLatin1(name), screen, !screen, true));
			session->connect_to_host(QString(), 0, QString());
			session->open_shell(80, 24);
			return session;
		};
		const auto running = [screen, &sockets] {
			QProcess listing;
			listing.start(QStringLiteral("/bin/sh"), { QStringLiteral("-c"), bssh_mux_listing_script() });
			listing.waitForFinished(10000);
			QStringList names;
			for (const bssh_mux_session_t &each : bssh_mux_parse(listing.readAllStandardOutput()))
				names.append(screen ? each.name.section(QLatin1Char('.'), 1) : each.name);
			names.sort();
			return names.join(QLatin1Char(' '));
		};
		const auto longer = open("workshop");
		QByteArray said;
		QObject::connect(longer.get(), &bssh_ssh_session::bytes_received, this,
		                 [&said](const QByteArray &bytes) { said += bytes; });
		QObject::connect(longer.get(), &bssh_ssh_session::shell_exited, this,
		                 [&said](int status) { said += "[ended, " + QByteArray::number(status) + ']'; });
		/* What it said is the only clue to one that will not start (CI, 2026-12-20). */
		const auto up = [&] { return running() == QLatin1String("workshop"); };
		if (!QTest::qWaitFor(up, 15000))
			QFAIL(("no session of " + QByteArray(screen ? "screen" : "tmux") + " came up; it said: "
			       + said.left(2000).toPercentEncoding(" ()[];:,./'\"-=")).constData());
		const auto first = open("work");
		QTRY_COMPARE_WITH_TIMEOUT(running(), QStringLiteral("work workshop"), 15000);

		/* The same again joins it: what one types, the other shows. */
		const auto second = open("work");
		QByteArray seen;
		QObject::connect(second.get(), &bssh_ssh_session::bytes_received, this,
		                 [&seen](const QByteArray &bytes) { seen += bytes; });
		QTRY_VERIFY_WITH_TIMEOUT(!seen.isEmpty(), 15000);
		QTest::qWait(300);
		first->send("echo one$((1+1))three\r");
		QTRY_VERIFY_WITH_TIMEOUT(seen.contains("one2three"), 15000);
		QCOMPARE(running(), QStringLiteral("work workshop"));

		/* The shell in it ended: both terminals end, and the other does not. */
		QSignalSpy ended(first.get(), &bssh_ssh_session::shell_exited);
		QSignalSpy ended_too(second.get(), &bssh_ssh_session::shell_exited);
		QSignalSpy other(longer.get(), &bssh_ssh_session::shell_exited);
		first->send("exit\r");
		QTRY_COMPARE_WITH_TIMEOUT(ended.count(), 1, 15000);
		QTRY_COMPARE_WITH_TIMEOUT(ended_too.count(), 1, 15000);
		QCOMPARE(running(), QStringLiteral("workshop"));
		QCOMPARE(other.count(), 0);
		longer->send("exit\r");
		QTRY_COMPARE_WITH_TIMEOUT(other.count(), 1, 15000);
	}
	if (tried == 0) QSKIP("neither screen nor tmux is installed");
}

void pty_session_test::the_working_directory_rules_hold() {
	/* The foreground's directory over the shell's, where it can be read. */
	bssh_working_directory_t found = bssh_parse_working_directory(
	        "host\tbox\nproc\t1\nshell\t/home/u\nfg\tvim\t/home/u/src\n");
	QCOMPARE(found.host, QStringLiteral("box"));
	QVERIFY(found.proc && !found.elsewhere);
	QCOMPARE(found.path, QStringLiteral("/home/u/src"));

	/* After sudo -i the foreground is not ours to read: the shell's. */
	found = bssh_parse_working_directory("host\tbox\nproc\t1\nshell\t/home/u\nfg\tbash\t\n");
	QCOMPARE(found.path, QStringLiteral("/home/u"));

	/* ssh onward: "here" is another machine, and is said to be. */
	found = bssh_parse_working_directory("host\tbox\nproc\t1\nshell\t/home/u\nfg\tssh\t/home/u\n");
	QVERIFY(found.elsewhere);

	/* No /proc: nothing but the host, for OSC 7 to be checked against. */
	found = bssh_parse_working_directory("host\tmac\n");
	QVERIFY(!found.proc);
	QVERIFY(found.path.isEmpty());

	/* OSC 7 counts only when it names this host. */
	QCOMPARE(bssh_reported_directory(QStringLiteral("file://mac/Users/u/x"), QStringLiteral("mac")),
	         QStringLiteral("/Users/u/x"));
	QCOMPARE(bssh_reported_directory(QStringLiteral("file:///tmp/x"), QStringLiteral("mac")),
	         QStringLiteral("/tmp/x"));
	QVERIFY(bssh_reported_directory(QStringLiteral("file://inner/srv"), QStringLiteral("mac")).isEmpty());
	QVERIFY(bssh_reported_directory(QStringLiteral("http://mac/x"), QStringLiteral("mac")).isEmpty());

	/* Free names: never the one taken, a predictable one instead. */
	const QStringList taken = { QStringLiteral("a.txt"), QStringLiteral("a (1).txt"),
	                            QStringLiteral(".bashrc"), QStringLiteral("dir") };
	const auto is_taken = [&taken](const QString &name) { return taken.contains(name); };
	QCOMPARE(bssh_free_name(QStringLiteral("new.txt"), is_taken), QStringLiteral("new.txt"));
	QCOMPARE(bssh_free_name(QStringLiteral("a.txt"), is_taken), QStringLiteral("a (2).txt"));
	QCOMPARE(bssh_free_name(QStringLiteral(".bashrc"), is_taken), QStringLiteral(".bashrc (1)"));
	QCOMPARE(bssh_free_name(QStringLiteral("dir"), is_taken), QStringLiteral("dir (1)"));
}

void pty_session_test::the_probe_finds_the_shell_on_its_connections_terminal() {
	/*
	 * The remote half, run here for real: a process leading a terminal
	 * with SSH_CONNECTION in its environment and a directory of its own,
	 * as sshd leaves a login shell -- and the probe, run as an exec
	 * request would be with the same SSH_CONNECTION, must find it.
	 */
	if (!QFileInfo::exists(QStringLiteral("/proc/self"))) QSKIP("no /proc here");
	QTemporaryDir where;
	QVERIFY(where.isValid());
	const QString marker = QStringLiteral("bssh-probe-%1").arg(QCoreApplication::applicationPid());

	bssh_pty_session session;
	session.set_command({ QStringLiteral("sh"), QStringLiteral("-c"),
	                      QStringLiteral("cd %1 && exec env SSH_CONNECTION=%2 sleep 30")
	                              .arg(where.path(), marker) });
	session.connect_to_host(QString(), 0, QString());
	session.open_shell(80, 24);
	QTest::qWait(300);

	QProcess probe;
	QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
	env.insert(QStringLiteral("SSH_CONNECTION"), marker);
	probe.setProcessEnvironment(env);
	probe.start(QStringLiteral("/bin/sh"), { QStringLiteral("-c"), bssh_working_directory_probe() });
	QVERIFY(probe.waitForFinished(10000));
	const bssh_working_directory_t found = bssh_parse_working_directory(probe.readAllStandardOutput());
	session.disconnect_from_host();

	QVERIFY(found.proc);
	QVERIFY(!found.host.isEmpty());
	QCOMPARE(found.foreground, QStringLiteral("sleep"));
	QCOMPARE(QFileInfo(found.path).canonicalFilePath(), QFileInfo(where.path()).canonicalFilePath());
	QVERIFY(!found.elsewhere);
}

void pty_session_test::a_local_shells_directory_is_read_from_proc() {
	if (!QFileInfo::exists(QStringLiteral("/proc/self"))) QSKIP("no /proc here");
	QTemporaryDir where;
	QVERIFY(where.isValid());

	bssh_pty_session session;
	session.set_command({ QStringLiteral("sh"), QStringLiteral("-c"),
	                      QStringLiteral("cd %1 && exec sleep 30").arg(where.path()) });
	session.connect_to_host(QString(), 0, QString());
	session.open_shell(80, 24);
	QTest::qWait(300);

	QSignalSpy found(&session, &bssh_ssh_session::working_directory_found);
	session.find_working_directory();
	QVERIFY(found.wait(5000));
	const bssh_working_directory_t answer = found.first().first().value<bssh_working_directory_t>();
	session.disconnect_from_host();
	QCOMPARE(QFileInfo(answer.path).canonicalFilePath(), QFileInfo(where.path()).canonicalFilePath());
}

void pty_session_test::the_file_panel_works_on_a_local_shell_too() {
	/*
	 * The file panel on a local shell (sec 6.4, the holder 2026-11-12):
	 * this machine's files through the same calls as a host's. A listing
	 * says what each entry is, a link to a directory included; a missing
	 * directory is said so; a copy back keeps what is there; a rename
	 * never replaces; a new folder; and a removal takes a tree, its link
	 * to a directory outside removed as a link, what it led to left.
	 */
	QTemporaryDir here;
	QTemporaryDir into;
	QTemporaryDir outside;
	QVERIFY(here.isValid() && into.isValid() && outside.isValid());
	const auto write = [](const QString &path, const QByteArray &bytes) {
		QFile file(path);
		QVERIFY(file.open(QIODevice::WriteOnly));
		file.write(bytes);
	};
	write(here.filePath(QStringLiteral("notes.txt")), "notes");
	write(here.filePath(QStringLiteral("taken.txt")), "taken");
	QVERIFY(QDir(here.path()).mkpath(QStringLiteral("tree/deep")));
	write(here.filePath(QStringLiteral("tree/deep/leaf")), "leaf");
	write(outside.filePath(QStringLiteral("keep")), "keep");
	QVERIFY(QFile::link(outside.path(), here.filePath(QStringLiteral("tree/out"))));
	QVERIFY(QFile::link(here.filePath(QStringLiteral("tree")), here.filePath(QStringLiteral("to-tree"))));
	write(into.filePath(QStringLiteral("notes.txt")), "already here");

	bssh_pty_session session;
	QSignalSpy listed(&session, &bssh_ssh_session::directory_listed);
	session.list_directory(here.path());
	QVERIFY(listed.wait(5000));
	QCOMPARE(listed.at(0).at(0).toString(), QFileInfo(here.path()).canonicalFilePath());
	const auto entries = listed.at(0).at(1).value<QList<bssh_remote_entry_t>>();
	QCOMPARE(entries.size(), 4);
	for (const bssh_remote_entry_t &entry : entries) {
		if (entry.name == QStringLiteral("tree")) QCOMPARE(entry.kind, bssh_remote_entry_t::DIRECTORY);
		if (entry.name == QStringLiteral("to-tree")) {
			QCOMPARE(entry.kind, bssh_remote_entry_t::LINK);
			QVERIFY(entry.leads_to_directory);
		}
		if (entry.name == QStringLiteral("notes.txt")) QCOMPARE(entry.size, qint64(5));
	}
	session.list_directory(here.filePath(QStringLiteral("not-here")));
	QVERIFY(listed.wait(5000));
	QVERIFY(!listed.at(1).at(2).toString().isEmpty());

	QSignalSpy copied(&session, &bssh_ssh_session::download_finished);
	session.download({ here.filePath(QStringLiteral("notes.txt")) }, into.path());
	QVERIFY(copied.wait(10000));
	QVERIFY2(copied.first().at(0).toBool(), qPrintable(copied.first().at(3).toString()));
	QCOMPARE(copied.first().at(2).toStringList(), QStringList({ QStringLiteral("notes (1).txt") }));

	QSignalSpy changed(&session, &bssh_ssh_session::remote_changed);
	session.change_remote(bssh_ssh_session::RENAME, here.filePath(QStringLiteral("notes.txt")),
	                      here.filePath(QStringLiteral("taken.txt")));
	QVERIFY(changed.wait(5000));
	QVERIFY2(!changed.last().at(0).toBool(), "a rename replaced what was there");
	session.change_remote(bssh_ssh_session::RENAME, here.filePath(QStringLiteral("notes.txt")),
	                      here.filePath(QStringLiteral("renamed.txt")));
	QVERIFY(changed.wait(5000));
	QVERIFY(changed.last().at(0).toBool());
	QVERIFY(QFileInfo::exists(here.filePath(QStringLiteral("renamed.txt"))));
	session.change_remote(bssh_ssh_session::MAKE_DIRECTORY, here.filePath(QStringLiteral("made")));
	QVERIFY(changed.wait(5000));
	QVERIFY(QFileInfo(here.filePath(QStringLiteral("made"))).isDir());
	session.change_remote(bssh_ssh_session::REMOVE, here.filePath(QStringLiteral("tree")));
	QVERIFY(changed.wait(10000));
	QVERIFY2(changed.last().at(0).toBool(), qPrintable(changed.last().at(2).toString()));
	QVERIFY(!QFileInfo::exists(here.filePath(QStringLiteral("tree"))));
	QVERIFY2(QFileInfo::exists(outside.filePath(QStringLiteral("keep"))), "a removal followed a link out");
}

void pty_session_test::a_local_copy_keeps_both_when_a_name_is_taken() {
	QTemporaryDir from;
	QTemporaryDir into;
	QVERIFY(from.isValid() && into.isValid());
	const auto write = [](const QString &path, const QByteArray &bytes) {
		QFile file(path);
		QVERIFY(file.open(QIODevice::WriteOnly));
		file.write(bytes);
	};
	write(from.filePath(QStringLiteral("notes.txt")), "dropped");
	QVERIFY(QDir(from.path()).mkpath(QStringLiteral("tree/inner")));
	write(from.filePath(QStringLiteral("tree/inner/leaf")), "leaf");
	write(into.filePath(QStringLiteral("notes.txt")), "already here");

	bssh_pty_session session;
	QSignalSpy done(&session, &bssh_ssh_session::upload_finished);
	session.upload({ from.filePath(QStringLiteral("notes.txt")), from.filePath(QStringLiteral("tree")) },
	               into.path());
	QVERIFY(done.wait(10000));
	QVERIFY2(done.first().at(0).toBool(), qPrintable(done.first().at(3).toString()));
	QCOMPARE(done.first().at(2).toStringList(),
	         QStringList({ QStringLiteral("notes (1).txt"), QStringLiteral("tree") }));

	const auto read = [](const QString &path) {
		QFile file(path);
		return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray("<missing>");
	};
	QCOMPARE(read(into.filePath(QStringLiteral("notes.txt"))), QByteArray("already here"));
	QCOMPARE(read(into.filePath(QStringLiteral("notes (1).txt"))), QByteArray("dropped"));
	QCOMPARE(read(into.filePath(QStringLiteral("tree/inner/leaf"))), QByteArray("leaf"));
}

void pty_session_test::a_local_copy_can_be_stopped() {
	/*
	 * Stopped before its first piece -- the check runs between every two
	 * -- so the answer is the same however fast the machine is: stopped,
	 * and nothing half-written left under the free name.
	 */
	QTemporaryDir from;
	QTemporaryDir into;
	QVERIFY(from.isValid() && into.isValid());
	{
		QFile big(from.filePath(QStringLiteral("big.bin")));
		QVERIFY(big.open(QIODevice::WriteOnly));
		big.write(QByteArray(4 * 1024 * 1024, 'z'));
	}
	bssh_pty_session session;
	QSignalSpy done(&session, &bssh_ssh_session::upload_finished);
	session.upload({ from.filePath(QStringLiteral("big.bin")) }, into.path());
	session.cancel_upload();
	QVERIFY(done.wait(10000));
	QVERIFY(!done.first().at(0).toBool());
	QCOMPARE(done.first().at(3).toString(), QString::fromLatin1(BSSH_COPY_STOPPED));
	QVERIFY2(!QFileInfo::exists(into.filePath(QStringLiteral("big.bin"))), "a stopped copy left its file");
}

void pty_session_test::a_closed_local_session_leaves_no_half_copied_file() {
	/*
	 * The tab closed, or the program quit, straight after the drop: by the
	 * time the session is gone the file is whole or absent. Large enough
	 * that the copy is under way when the session goes; were it already
	 * done, whole is the right answer too.
	 */
	QTemporaryDir from;
	QTemporaryDir into;
	QVERIFY(from.isValid() && into.isValid());
	const qint64 size = 64 * 1024 * 1024;
	{
		QFile big(from.filePath(QStringLiteral("big.bin")));
		QVERIFY(big.open(QIODevice::WriteOnly));
		QVERIFY(big.resize(size));
	}
	auto *session = new bssh_pty_session;
	session->upload({ from.filePath(QStringLiteral("big.bin")) }, into.path());
	QTest::qWait(1);
	delete session;
	const QFileInfo left(into.filePath(QStringLiteral("big.bin")));
	QVERIFY2(!left.exists() || left.size() == size,
	         qPrintable(QStringLiteral("half a file left: %1 of %2 bytes").arg(left.size()).arg(size)));
}

void pty_session_test::a_copy_cut_off_by_a_reconnect_is_reported_once() {
	/*
	 * A reconnect replaces the transport, and a copy on the old one ends
	 * with it. Its own report would arrive after the transport is gone --
	 * and a local copy's is dropped then -- so the session says so itself,
	 * at once, and only once: no copy left "running" with nothing behind
	 * it.
	 */
	QTemporaryDir from;
	QTemporaryDir into;
	QVERIFY(from.isValid() && into.isValid());
	const qint64 size = 64 * 1024 * 1024;
	{
		QFile big(from.filePath(QStringLiteral("big.bin")));
		QVERIFY(big.open(QIODevice::WriteOnly));
		QVERIFY(big.resize(size));
	}
	bssh_profile_t local;
	local.local = true;
	local.name = QStringLiteral("Local shell");
	bssh_session session(local);
	session.connect_to_host();
	QTest::qWait(200);

	QSignalSpy done(&session, &bssh_session::upload_finished);
	session.upload({ from.filePath(QStringLiteral("big.bin")) }, into.path());
	QVERIFY(session.upload_in_progress());
	session.reconnect();
	QVERIFY2(!session.upload_in_progress(), "a reconnect left the copy running with no transport");
	QCOMPARE(done.size(), 1);
	QVERIFY(!done.first().at(0).toBool());

	QTest::qWait(500);
	QCOMPARE(done.size(), 1);
	const QFileInfo left(into.filePath(QStringLiteral("big.bin")));
	QVERIFY2(!left.exists() || left.size() == size, "half a file left");
}

void pty_session_test::a_local_session_copying_a_file_is_not_moved() {
	/*
	 * The copy's end is reported on this thread, a turn after it is done,
	 * so straight after upload() it is still under way whatever the
	 * machine's speed: the move is refused, naming it, and allowed once
	 * the copy has reported.
	 */
	QTemporaryDir from;
	QTemporaryDir into;
	QVERIFY(from.isValid() && into.isValid());
	{
		QFile file(from.filePath(QStringLiteral("a.txt")));
		QVERIFY(file.open(QIODevice::WriteOnly));
		file.write("a");
	}
	bssh_pty_session session;
	session.connect_to_host(QString(), 0, QString());
	session.open_shell(80, 24);
	QTest::qWait(200);

	QSignalSpy done(&session, &bssh_ssh_session::upload_finished);
	session.upload({ from.filePath(QStringLiteral("a.txt")) }, into.path());
	QByteArray state;
	QList<int> fds;
	QString why;
	QVERIFY2(!session.export_transport(state, fds, &why), "moved with a copy running");
	QVERIFY2(why.contains(QStringLiteral("copy")), qPrintable(why));

	QVERIFY(done.wait(10000));
	QVERIFY2(session.export_transport(state, fds, &why), qPrintable(why));
	session.resume_transport();
	session.disconnect_from_host();
}

void pty_session_test::a_restarted_shell_is_replaced_without_an_exit() {
	/*
	 * How a tab switches to another tmux or screen session (sec 10.2a):
	 * the shell is ended and a command started in its place, at the same
	 * size. No exit is announced, because an announced exit closes the
	 * tab -- and the new command's output arrives through the same
	 * session. The size is checked from inside, by stty.
	 */
	bssh_pty_session session;
	session.set_shell(QStringLiteral("/bin/sh"));
	session.connect_to_host(QString(), 0, QString());
	session.open_shell(91, 27);
	session.send(QByteArrayLiteral("echo bssh-before\n"));
	QByteArray seen;
	QVERIFY(wait_for_output(&session, QByteArrayLiteral("bssh-before"), &seen));

	QSignalSpy exited(&session, &bssh_ssh_session::shell_exited);
	QSignalSpy states(&session, &bssh_ssh_session::state_changed);
	session.restart_shell({ QStringLiteral("/bin/sh"), QStringLiteral("-c"),
	                        QStringLiteral("echo bssh-switched $(stty size); exec sleep 30") });

	seen.clear();
	QVERIFY2(wait_for_output(&session, QByteArrayLiteral("bssh-switched 27 91"), &seen),
	         qPrintable(QStringLiteral("the new command did not run at the old size; saw: %1")
	                            .arg(QString::fromLocal8Bit(seen.left(200)))));
	QCOMPARE(exited.count(), 0);
	QCOMPARE(states.count(), 0);
	QCOMPARE(session.state(), bssh_ssh_session::CONNECTED);

	session.disconnect_from_host();
}
