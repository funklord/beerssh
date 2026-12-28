#include "spoken_output_test.h"

#include <QAccessible>
#include <QTest>

#include "term/emulator.h"
#include "ui/spoken_output.h"
#include "ui/terminal_accessible.h"
#include "ui/terminal_view.h"

namespace {

bssh_spoken_rows_t screen(const QStringList &rows, qint64 cursor_row, qint64 first = 0,
                          bool alternate = false) {
	bssh_spoken_rows_t made;
	made.first = first;
	made.rows = rows;
	made.cursor_row = cursor_row;
	made.alternate = alternate;
	return made;
}

QString said(const bssh_spoken_rows_t &before, const bssh_spoken_rows_t &after, bool typed) {
	return bssh_spoken_change(before, after, typed).text;
}

} /* namespace */

void spoken_output_test::a_command_and_its_output_are_said() {
	QCOMPARE(said(screen({ "me@host:~$ ls", "", "", "" }, 0),
	              screen({ "me@host:~$ ls", "notes.txt   src", "me@host:~$", "" }, 2), true),
	         QStringLiteral("notes.txt src\nme@host:~$"));
	QCOMPARE(said(screen({ "$" }, 0), screen({ "$" }, 0), true), QString());
}

void spoken_output_test::typing_is_said_as_it_is_echoed() {
	QCOMPARE(said(screen({ "$ l" }, 0), screen({ "$ ls" }, 0), true), QStringLiteral("s"));
	QCOMPARE(said(screen({ "$ ls" }, 0), screen({ "$ l" }, 0), true), QStringLiteral("s deleted"));
}

void spoken_output_test::stepping_through_the_history_says_the_command() {
	QCOMPARE(said(screen({ "me@host:~$ make test" }, 0), screen({ "me@host:~$ make deb" }, 0), true),
	         QStringLiteral("deb"));
	QCOMPARE(said(screen({ "me@host:~$ ls -la" }, 0), screen({ "me@host:~$ git status" }, 0), true),
	         QStringLiteral("git status"));
}

void spoken_output_test::output_that_scrolled_away_is_not_lost() {
	/* Two rows on screen, and three lines came: the first is in the history. */
	QCOMPARE(said(screen({ "$ cat", "" }, 0, 10), screen({ "$ cat", "one", "two", "three" }, 13, 10), true),
	         QStringLiteral("one\ntwo\nthree"));
}

void spoken_output_test::much_output_is_counted_and_its_end_said() {
	QStringList rows{ "$ seq 40" };
	for (int i = 1; i <= 40; ++i) rows.append(QString::number(i));
	QCOMPARE(said(screen({ "$ seq 40" }, 0), screen(rows, 40), true),
	         QStringLiteral("40 line(s), ending:\n37\n38\n39\n40"));
}

void spoken_output_test::lines_drawn_for_the_eye_are_left_out() {
	const QString rule(20, QChar(0x2500));
	const QString side(QChar(0x2502));
	QCOMPARE(said(screen({ "", "", "" }, 0), screen({ rule, side + " Name  " + side, "--------" }, 0), false),
	         QStringLiteral("Name"));
}

void spoken_output_test::a_program_redrawing_itself_is_heard_only_in_answer() {
	const bssh_spoken_rows_t before = screen({ "load 1.0", "1 init", "2 sshd" }, 0, 0, true);
	const bssh_spoken_rows_t after = screen({ "load 1.5", "1 init", "2 sshd" }, 0, 0, true);
	QCOMPARE(said(before, after, false), QString());
	QVERIFY(said(before, after, true).contains(QStringLiteral("1.5")));
}

void spoken_output_test::a_shell_inside_tmux_is_heard() {
	const QString status = QStringLiteral("[0] 0:bash");

	/* Room left: the cursor goes down over what came, with nothing typed. */
	QCOMPARE(said(screen({ "$ make", "", "", "", status }, 1, 0, true),
	              screen({ "$ make", "cc a.c", "cc b.c", "", status }, 3, 0, true), false),
	         QStringLiteral("cc a.c\ncc b.c"));

	/* None left: everything moves up and the status line stays. */
	QCOMPARE(said(screen({ "one", "two", "three", "four", status }, 3, 0, true),
	              screen({ "two", "three", "four", "five", status }, 3, 0, true), false),
	         QStringLiteral("five"));
}

void spoken_output_test::taking_the_whole_screen_is_a_new_page() {
	const bssh_spoken_rows_t shell = screen({ "$ less notes", "", "" }, 0);
	const bssh_spoken_rows_t page = screen({ "Dear all,", "", "notes (END)" }, 2, 0, true);
	QCOMPARE(said(shell, page, true), QStringLiteral("Dear all,\nnotes (END)"));
	QCOMPARE(said(page, screen({ "$ less notes", "$", "" }, 1), true), QStringLiteral("$"));
}

void spoken_output_test::it_waits_for_a_pause_and_says_it_once() {
	bssh_spoken_rows_t now = screen({ "$", "", "" }, 0);
	QStringList heard;
	bssh_spoken_output output([&now](qint64) { return now; },
	                          [&heard](const QString &text) { if (!text.isEmpty()) heard.append(text); });
	output.start();

	now = screen({ "$", "one", "" }, 1);
	output.changed();
	now = screen({ "$", "one", "two" }, 2);
	output.changed();
	QVERIFY(heard.isEmpty());
	QTRY_COMPARE(heard, QStringList{ QStringLiteral("one\ntwo") });

	/* Told to stop, it neither says what came meanwhile nor keeps it. */
	output.stop();
	now = screen({ "$", "one", "two", "three" }, 3);
	output.start();
	now = screen({ "$", "one", "two", "three", "four" }, 4);
	output.changed();
	QTRY_COMPARE(heard.size(), 2);
	QCOMPARE(heard.last(), QStringLiteral("four"));
}

void spoken_output_test::a_progress_bar_is_not_said_at_every_step() {
	bssh_spoken_rows_t now = screen({ "10%" }, 0);
	QStringList heard;
	bssh_spoken_output output([&now](qint64) { return now; },
	                          [&heard](const QString &text) { if (!text.isEmpty()) heard.append(text); });
	output.start();

	/*
	 * The first step is said after its pause. Waited for rather than slept
	 * through: the pause is 250 ms, and a macOS runner's timer came later
	 * than the 350 ms between steps, so 12% was the first heard.
	 */
	now = screen({ QStringLiteral("11%") }, 0);
	output.changed();
	QTRY_COMPARE(heard, QStringList{ QStringLiteral("11%") });
	for (int percent = 12; percent < 15; ++percent) {
		now = screen({ QStringLiteral("%1%").arg(percent) }, 0);
		output.changed();
		QTest::qWait(350);
	}
	QCOMPARE(heard, QStringList{ QStringLiteral("11%") });

	/* Where it stands by then, not each step it took. */
	QTRY_COMPARE_WITH_TIMEOUT(heard.size(), 2, 8000);
	QCOMPARE(heard.last(), QStringLiteral("14%"));
}

void spoken_output_test::the_terminal_gives_its_rows_numbered_from_the_top_of_the_history() {
	bssh_emulator emulator(20, 3);
	emulator.feed(QByteArrayLiteral("one\r\ntwo\r\nthree\r\nfour\r\nfive"));
	bssh_terminal_view view;
	view.attach_screen(&emulator.screen());
	view.attach_scrollback(&emulator.scrollback());

	auto *terminal = dynamic_cast<bssh_terminal_accessible *>(QAccessible::queryAccessibleInterface(&view));
	QVERIFY(terminal);

	const bssh_spoken_rows_t shown = terminal->rows_from(-1);
	QCOMPARE(shown.rows, (QStringList{ "three", "four", "five" }));
	QCOMPARE(shown.cursor_row, shown.first + 2);
	QCOMPARE(terminal->visible_text(), QStringLiteral("three\nfour\nfive"));

	const bssh_spoken_rows_t since = terminal->rows_from(shown.first - 1);
	QCOMPARE(since.first, shown.first - 1);
	QCOMPARE(since.rows, (QStringList{ "two", "three", "four", "five" }));

	view.scroll_by(1);
	QCOMPARE(terminal->visible_text(), QStringLiteral("two\nthree\nfour"));

	/* Painted over the terminal, where only an eye would find it. */
	view.set_status_note(QStringLiteral("Connection failed"));
	QCOMPARE(terminal->visible_text(), QStringLiteral("Connection failed\ntwo\nthree\nfour"));
}
