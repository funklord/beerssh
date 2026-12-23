#include <memory>

#include <QFile>
#include <QFileInfo>
#include <QSignalSpy>
#include <QtTest>

#include "emulator_test.h"
#include "term/grapheme.h"
#include "term/text_size.h"
#include "model/kept_scrollback.h"
#include "term/emulator.h"
#include "term/program_colours.h"
#include "term/bidi.h"
#include "session/screen_model.h"
#ifndef _WIN32
#include "ssh/pty_session.h"
#endif
#include <QElapsedTimer>
#include "term/term_features.h"

#include <QStringDecoder>
#include <cstring>
#include <vterm.h>
#include "term/colour_scheme.h"

/* First row of the screen, which is what most of these assert on. */
static QString row(const bssh_emulator &emulator, int index) {
	return emulator.screen().to_text().section(QLatin1Char('\n'), index, index);
}

/*
 * One case each from what tool/check-xterm.py found (vterm-patch/0022), on
 * a 20 by 8 screen: what xterm did with the bytes, cursor and top two rows.
 */
void emulator_test::the_cursor_lands_where_xterm_puts_it_data() {
	QTest::addColumn<QByteArray>("bytes");
	QTest::addColumn<int>("cursor_row");
	QTest::addColumn<int>("cursor_col");
	QTest::addColumn<QString>("first");
	QTest::addColumn<QString>("second");

	const auto add = [](const char *name, const char *bytes, int r, int c, const char *first, const char *second) {
		QTest::newRow(name) << QByteArray(bytes) << r << c << QString::fromUtf8(first) << QString::fromUtf8(second);
	};
	add("CUD stops at the bottom margin", "\x1b[2;7r\x1b[8B", 6, 0, "", "");
	add("CUU stops at the top margin", "\x1b[3;7r\x1b[5;1H\x1b[8A", 2, 0, "", "");
	add("CUD past the margin has the screen", "\x1b[2;3r\x1b[5;1H\x1b[8B", 7, 0, "", "");
	add("VPR ignores the margin", "\x1b[2;3r\x1b[6e", 6, 0, "", "");
	add("DCH above the margin", "abcd\x1b[2;7r\x1b[1;1H\x1b[2P", 0, 0, "cd", "");
	add("ICH above the margin", "abcd\x1b[2;7r\x1b[1;1H\x1b[2@", 0, 0, "  abcd", "");
	add("CSI s and CSI u", "ab\x1b[scd\x1b[uX", 0, 3, "abXd", "");
	add("CSI s does not go home", "ab\x1b[s", 0, 2, "ab", "");
	add("REP wraps", "\t\tab\x1b[8;1H\x1b[1;17Hx\x1b[5b", 1, 2, "                xxxx", "xx");
	add("IL goes to the left margin", "\x1b[3a\x1b[1L", 0, 0, "", "");
	add("DL goes to the left margin", "\x1b[3a\x1b[1M", 0, 0, "", "");
	add("ED 1 takes the first cell", "ab\x1b[H\x1b[1J", 0, 0, " b", "");
	add("invalid DECSTBM changes nothing", "\x1b[4;5H\x1b[4;1r", 3, 4, "", "");
	add("a one line region is invalid", "\x1b[4;5H\x1b[5;5r", 3, 4, "", "");
	add("DECALN goes home", "\x1b[3;3H\x1b#8", 0, 0, "EEEEEEEEEEEEEEEEEEEE", "EEEEEEEEEEEEEEEEEEEE");
	add("DECRC after RIS goes home", "\x1b[3;3H\x1b" "7\x1b" "c\x1b" "8", 0, 0, "", "");
	add("DECRC keeps the pending wrap", "\x1b[1;20Hx\x1b" "7\x1b[H\x1b" "8y", 1, 1, "                   x", "y");
	add("EL cancels the pending wrap", "\x1b[1;20Hx\x1b[Ky", 0, 19, "                   y", "");
	add("RI that scrolls cancels the pending wrap", "\x1b[1;20Hx\x1bMy", 0, 19, "                   y", "                   x");
	add("DECSTR keeps the tab stops", "\x1b[3g\x1b[!p\t", 0, 19, "", "");
	add("a wide glyph at the edge", "\x1b[1;19H\xe6\x97\xa5", 0, 19, "                  \xe6\x97\xa5", "");
	add("half a wide glyph goes whole", "\xe6\x97\xa5\x1b[1;2Hx", 0, 2, " x", "");
	add("wide stays on the line with wrap off", "\x1b[?7l\x1b[1;20H\xe6\x97\xa5", 0, 19, "                  \xe6\x97\xa5", "");
}

void emulator_test::the_cursor_lands_where_xterm_puts_it() {
	QFETCH(QByteArray, bytes);
	QFETCH(int, cursor_row);
	QFETCH(int, cursor_col);
	QFETCH(QString, first);
	QFETCH(QString, second);

	bssh_emulator emulator(20, 8);
	emulator.feed(bytes);

	QCOMPARE(row(emulator, 0).trimmed(), first.trimmed());
	QCOMPARE(row(emulator, 1).trimmed(), second.trimmed());
	QCOMPARE(emulator.screen().cursor_row(), cursor_row);
	QCOMPARE(emulator.screen().cursor_col(), cursor_col);
}

/* DECSC in a full-screen program leaves the shell's cursor alone. */
void emulator_test::each_screen_keeps_its_own_saved_cursor() {
	bssh_emulator emulator(20, 8);
	emulator.feed(QByteArrayLiteral("abc\x1b[?1049h\x1b[5;5H\x1b" "7\x1b[?1049l"));
	QCOMPARE(emulator.screen().cursor_row(), 0);
	QCOMPARE(emulator.screen().cursor_col(), 3);
}

/* DSR's answer, which only a program can read: relative in origin mode. */
void emulator_test::a_position_report_is_relative_in_origin_mode() {
	bssh_emulator emulator(20, 8);
	emulator.take_output();
	emulator.feed(QByteArrayLiteral("\x1b[3;7r\x1b[?6h\x1b[2;2H\x1b[6n"));
	QCOMPARE(emulator.take_output(), QByteArrayLiteral("\x1b[2;2R"));
}

void emulator_test::mode_47_is_the_alternate_screen() {
	bssh_emulator emulator(20, 8);
	emulator.feed(QByteArrayLiteral("\x1b[?47h"));
	QVERIFY(emulator.alternate_screen());
	emulator.feed(QByteArrayLiteral("\x1b[?47l"));
	QVERIFY(!emulator.alternate_screen());
}

/* DECSTR from a program keeps its screen; a reconnect's reset does not. */
void emulator_test::a_soft_reset_keeps_the_alternate_screen() {
	bssh_emulator emulator(20, 8);
	emulator.feed(QByteArrayLiteral("\x1b[?1049h\x1b[!p"));
	QVERIFY(emulator.alternate_screen());
	emulator.reset_modes();
	QVERIFY(!emulator.alternate_screen());
}

/* A program's bare ESC 8 must not hide the cursor or bring back old colours. */
void emulator_test::decrc_with_nothing_saved_is_a_clean_cursor() {
	bssh_emulator fresh(20, 8);
	fresh.feed(QByteArrayLiteral("\x1b" "8"));
	QVERIFY(fresh.screen().cursor_visible());

	bssh_emulator reset(20, 8);
	reset.feed(QByteArrayLiteral("\x1b[1m\x1b" "7\x1b" "c\x1b" "8x"));
	QVERIFY(!(reset.screen().cell(0, 0).attrs & bssh_cell_t::BOLD));
}

/* Saved with the cursor: a program restoring it gets its set back too. */
void emulator_test::decsc_keeps_the_line_drawing_set() {
	bssh_emulator emulator(20, 8);
	emulator.feed(QByteArrayLiteral("\x1b(0\x1b" "7\x1b(Bq\x1b" "8q"));
	QCOMPARE(emulator.screen().cell(0, 0).ch, char32_t(0x2500));

	/* And across a dump, where a charset is an index and not a pointer. */
	bssh_emulator kept(20, 8);
	kept.feed(QByteArrayLiteral("\x1b(0\x1b" "7\x1b(B"));
	bssh_emulator copy(20, 8);
	QVERIFY(copy.import_state(kept.export_state()));
	copy.feed(QByteArrayLiteral("\x1b" "8q"));
	QCOMPARE(copy.screen().cell(0, 0).ch, char32_t(0x2500));
}

/*
 * Combining marks (sec 9.3): e and U+0301 is one cell reading as both, as
 * are a keycap and a heart asking for its picture. libvterm kept them and
 * the cell took the base only, so the accent, the keycap's box and the
 * selector were gone. They stay through the scrollback, a rewrap and a
 * dump into another emulator, where the table's numbers mean nothing.
 */
void emulator_test::a_characters_marks_stay_with_it() {
	bssh_emulator emulator(20, 4);
	const QString accent = QStringLiteral("e\u0301");
	const QString keycap = QStringLiteral("1\uFE0F\u20E3");
	const QString heart = QStringLiteral("\u2764\uFE0F");
	emulator.feed((accent + QStringLiteral("x") + keycap + heart).toUtf8());

	QCOMPARE(bssh_grapheme_text(emulator.screen().cell(0, 0).ch), accent);
	QCOMPARE(bssh_grapheme_base(emulator.screen().cell(0, 0).ch), char32_t(U'e'));
	QCOMPARE(emulator.screen().cell(0, 1).ch, char32_t(U'x'));
	QCOMPARE(bssh_grapheme_text(emulator.screen().cell(0, 2).ch), keycap);
	QCOMPARE(bssh_grapheme_text(emulator.screen().cell(0, 3).ch), heart);
	QVERIFY(emulator.screen().to_text().startsWith(accent + QStringLiteral("x") + keycap + heart));

	/* The same sequence is one value. */
	emulator.feed(QByteArrayLiteral("\r\n") + accent.toUtf8());
	QCOMPARE(emulator.screen().cell(1, 0).ch, emulator.screen().cell(0, 0).ch);

	/* Into another emulator by a dump, which carries the code points: the
	 * table's numbers are this process's, and mean nothing to another. */
	bssh_emulator copy(20, 4);
	const QByteArray state = emulator.export_state();
	QVERIFY2(state.contains(QByteArray::fromHex("80000003" "00000031" "0000fe0f" "000020e3")),
	         "the dump holds the keycap by its number, not its characters");
	QVERIFY(copy.import_state(state));
	QCOMPARE(bssh_grapheme_text(copy.screen().cell(0, 2).ch), keycap);

	/* Narrowed, which hands the cells back to libvterm to rewrap. */
	emulator.resize(3, 4);
	emulator.resize(20, 4);
	QVERIFY2(emulator.screen().to_text().contains(accent + QStringLiteral("x") + keycap),
	         qPrintable(emulator.screen().to_text()));

	/* Up into the scrollback, and out of a kept scrollback's file. */
	for (int i = 0; i < 6; ++i) emulator.feed(QByteArrayLiteral("\r\n"));
	bool found = false;
	for (int i = 0; i < emulator.scrollback().count() && !found; ++i)
		for (const bssh_cell_t &cell : emulator.scrollback().line(i))
			found = found || bssh_grapheme_text(cell.ch) == keycap;
	QVERIFY2(found, "the keycap did not reach the scrollback whole");
	bssh_scrollback back;
	QVERIFY(bssh_scrollback_decode(bssh_scrollback_encode(emulator.scrollback()), &back));
	found = false;
	for (int i = 0; i < back.count() && !found; ++i)
		for (const bssh_cell_t &cell : back.line(i))
			found = found || bssh_grapheme_text(cell.ch) == keycap;
	QVERIFY2(found, "the keycap did not come back from a kept scrollback whole");

	/* Taller: libvterm takes the lines back from the scrollback. */
	emulator.resize(20, 12);
	QVERIFY2(emulator.screen().to_text().contains(accent + QStringLiteral("x") + keycap),
	         qPrintable(emulator.screen().to_text()));
}

/*
 * Mode 2027 (sec 9.3): set, an emoji sequence is one cell as wide as its
 * picture; unset, wcwidth()'s columns as before, since a program counting
 * with wcwidth() would otherwise be a column out after every one.
 */
void emulator_test::grapheme_clusters_are_one_cell_in_mode_2027() {
	const QString coder = QStringLiteral("\U0001F469\U0001F3FD‍\U0001F4BB");  /* woman, tone, ZWJ, laptop */
	const QString family = QStringLiteral("\U0001F468‍\U0001F469‍\U0001F467‍\U0001F466");
	const QString flag = QStringLiteral("\U0001F1F8\U0001F1EA");
	const QString heart = QStringLiteral("❤️");
	const QString line = coder + QStringLiteral("|") + family + QStringLiteral("|") + flag
	                     + QStringLiteral("|") + heart + QStringLiteral("|");

	/* Unset: the laptop and every family member a cell pair of its own. */
	{
		bssh_emulator emulator(40, 4);
		emulator.feed(QByteArrayLiteral("\x1b[?2027$p"));
		QCOMPARE(emulator.take_output(), QByteArrayLiteral("\x1b[?2027;2$y"));
		emulator.feed(line.toUtf8());
		QCOMPARE(emulator.screen().cell(0, 4).ch, char32_t(0x1F4BB));
		QCOMPARE(emulator.screen().cell(0, 6).ch, char32_t(U'|'));
	}

	bssh_emulator emulator(40, 4);
	emulator.feed(QByteArrayLiteral("\x1b[?2027h\x1b[?2027$p"));
	QCOMPARE(emulator.take_output(), QByteArrayLiteral("\x1b[?2027;1$y"));
	emulator.feed(line.toUtf8());
	const bssh_screen &screen = emulator.screen();
	QCOMPARE(bssh_grapheme_text(screen.cell(0, 0).ch), coder);
	QCOMPARE(screen.cell(0, 0).width, quint8(2));
	QCOMPARE(screen.cell(0, 2).ch, char32_t(U'|'));
	QCOMPARE(bssh_grapheme_text(screen.cell(0, 3).ch), family);
	QCOMPARE(screen.cell(0, 5).ch, char32_t(U'|'));
	QCOMPARE(bssh_grapheme_text(screen.cell(0, 6).ch), flag);
	QCOMPARE(screen.cell(0, 6).width, quint8(2));
	QCOMPARE(screen.cell(0, 8).ch, char32_t(U'|'));
	/* U+2764 is one column by wcwidth(); asked for as a picture, two. */
	QCOMPARE(bssh_grapheme_text(screen.cell(0, 9).ch), heart);
	QCOMPARE(screen.cell(0, 9).width, quint8(2));
	QCOMPARE(screen.cell(0, 11).ch, char32_t(U'|'));
	QCOMPARE(screen.cursor_col(), 12);

	/* A sequence split between two reads still ends as one cell. */
	const QByteArray bytes = heart.toUtf8();
	emulator.feed(QByteArrayLiteral("\r\n") + bytes.left(3));
	emulator.feed(bytes.mid(3) + QByteArrayLiteral("|"));
	QCOMPARE(bssh_grapheme_text(screen.cell(1, 0).ch), heart);
	QCOMPARE(screen.cell(1, 2).ch, char32_t(U'|'));

	/* Whole into another emulator, and through a rewrap. */
	bssh_emulator copy(40, 4);
	QVERIFY(copy.import_state(emulator.export_state()));
	QCOMPARE(bssh_grapheme_text(copy.screen().cell(0, 3).ch), family);
	emulator.resize(5, 4);
	emulator.resize(40, 4);
	QVERIFY2(emulator.screen().to_text().contains(coder + QStringLiteral("|") + family),
	         qPrintable(emulator.screen().to_text()));

	/* Reset by a reset, like the other modes. */
	emulator.feed(QByteArrayLiteral("\x1b" "c\x1b[?2027$p"));
	QCOMPARE(emulator.take_output(), QByteArrayLiteral("\x1b[?2027;2$y"));

	/* Switched off, the mode is refused and said to be unknown. */
	QString error;
	bssh_emulator plain(40, 4);
	plain.set_features(bssh_term_features_t::from_spec(QStringLiteral("-grapheme-clusters"), error));
	QVERIFY(error.isEmpty());
	plain.feed(QByteArrayLiteral("\x1b[?2027h\x1b[?2027$p"));
	QCOMPARE(plain.take_output(), QByteArrayLiteral("\x1b[?2027;0$y"));
	plain.feed(heart.toUtf8() + QByteArrayLiteral("|"));
	QCOMPARE(plain.screen().cell(0, 1).ch, char32_t(U'|'));
}

/*
 * A terminal handed over by the version before mode 2027, whose libvterm
 * cells held 6 characters, is taken over whole (sec 9.3): its export is
 * this build's, cells narrowed to that size, and read back.
 */
void emulator_test::a_terminal_from_six_character_cells_is_taken_over() {
	const int rows = 3, cols = 4;
	VTerm *from = vterm_new(rows, cols);
	vterm_set_utf8(from, 1);
	VTermScreen *from_screen = vterm_obtain_screen(from);
	vterm_screen_reset(from_screen, 1);
	const QByteArray text = QStringLiteral("éab").toUtf8();
	vterm_input_write(from, text.constData(), size_t(text.size()));
	QByteArray state(int(vterm_export_state(from, nullptr, 0)), Qt::Uninitialized);
	vterm_export_state(from, state.data(), size_t(state.size()));
	vterm_free(from);

	/* The screen comes last: the cell size, the primary cells, then four
	 * bytes each of has_alt, on_alt and global_reverse, and the pen. */
	const int cells = rows * cols;
	const int char_bytes = VTERM_MAX_CHARS_PER_CELL * 4;
	const int pen = [&] {
		for (int size = 4; size < 64; size += 4) {
			const int at = state.size() - 12 - size - cells * (char_bytes + size) - 4;
			if (at < 0) break;
			quint32 cell_size = 0;
			memcpy(&cell_size, state.constData() + at, 4);
			if (cell_size == quint32(char_bytes + size)) return size;
		}
		return 0;
	}();
	QVERIFY2(pen > 0, "no screen section where one should be");
	const int cell_size = char_bytes + pen;
	const int start = state.size() - 12 - pen - cells * cell_size - 4;
	QByteArray narrow = state.left(start);
	const quint32 old_size = quint32(6 * 4 + pen);
	narrow.append(reinterpret_cast<const char *>(&old_size), 4);
	for (int i = 0; i < cells; ++i) {
		const char *cell = state.constData() + start + 4 + i * cell_size;
		narrow.append(cell, 6 * 4);
		narrow.append(cell + char_bytes, pen);
	}
	narrow.append(state.right(12 + pen));

	VTerm *to = vterm_new(rows, cols);
	vterm_set_utf8(to, 1);
	VTermScreen *to_screen = vterm_obtain_screen(to);
	vterm_screen_reset(to_screen, 1);
	QVERIFY(vterm_import_state(to, narrow.constData(), size_t(narrow.size())));
	VTermScreenCell cell;
	VTermPos pos = { 0, 0 };
	QVERIFY(vterm_screen_get_cell(to_screen, pos, &cell));
	QCOMPARE(cell.chars[0], uint32_t(U'e'));
	QCOMPARE(cell.chars[1], uint32_t(0x0301));
	QCOMPARE(cell.chars[2], uint32_t(0));
	pos.col = 2;
	QVERIFY(vterm_screen_get_cell(to_screen, pos, &cell));
	QCOMPARE(cell.chars[0], uint32_t(U'b'));

	/* And a size that is neither is still refused. */
	QByteArray odd = narrow;
	const quint32 wrong = old_size + 2;
	memcpy(odd.data() + start, &wrong, 4);
	QVERIFY(!vterm_import_state(to, odd.constData(), size_t(odd.size())));
	vterm_free(to);
}

/* A program that asks waits for the answer, so an unknown mode gets one too. */
void emulator_test::the_ansi_modes_answer_decrqm() {
	bssh_emulator emulator(20, 8);
	emulator.feed(QByteArrayLiteral("\x1b[4h\x1b[4$p\x1b[20$p\x1b[99$p"));
	QCOMPARE(emulator.take_output(), QByteArrayLiteral("\x1b[4;1$y\x1b[20;2$y\x1b[99;0$y"));
}

/* A shell has no use for CSI 13;2u: it prints the tail of it at the prompt. */
void emulator_test::modified_plain_keys_need_a_protocol_for_csi_u() {
	const auto bytes = [](int key, int modifiers) {
		bssh_emulator emulator(20, 8);
		emulator.send_key(key, quint8(modifiers));
		return emulator.take_output();
	};
	QCOMPARE(bytes(bssh_emulator::KEY_ENTER, bssh_emulator::MOD_SHIFT), QByteArrayLiteral("\r"));
	QCOMPARE(bytes(bssh_emulator::KEY_ENTER, bssh_emulator::MOD_CTRL), QByteArrayLiteral("\r"));
	QCOMPARE(bytes(bssh_emulator::KEY_ESCAPE, bssh_emulator::MOD_SHIFT), QByteArrayLiteral("\x1b"));
	QCOMPARE(bytes(bssh_emulator::KEY_TAB, bssh_emulator::MOD_CTRL), QByteArrayLiteral("\t"));
	QCOMPARE(bytes(bssh_emulator::KEY_TAB, bssh_emulator::MOD_SHIFT), QByteArrayLiteral("\x1b[Z"));
	QCOMPARE(bytes(bssh_emulator::KEY_TAB, bssh_emulator::MOD_CTRL | bssh_emulator::MOD_SHIFT), QByteArrayLiteral("\x1b[Z"));
	QCOMPARE(bytes(bssh_emulator::KEY_BACKSPACE, bssh_emulator::MOD_SHIFT), QByteArrayLiteral("\x7f"));
	QCOMPARE(bytes(bssh_emulator::KEY_BACKSPACE, bssh_emulator::MOD_CTRL), QByteArrayLiteral("\x08"));
	QCOMPARE(bytes(bssh_emulator::KEY_BACKSPACE, bssh_emulator::MOD_CTRL | bssh_emulator::MOD_ALT), QByteArrayLiteral("\x1b\x08"));

	/* A program that asked for more still gets it. */
	bssh_emulator asked(20, 8);
	asked.feed(QByteArrayLiteral("\x1b[>4;2m"));
	asked.take_output();
	asked.send_key(bssh_emulator::KEY_ENTER, bssh_emulator::MOD_SHIFT);
	QVERIFY(asked.take_output() != QByteArrayLiteral("\r"));
}

void emulator_test::ctrl_makes_what_xterm_makes_of_a_character_data() {
	QTest::addColumn<uint>("ch");
	QTest::addColumn<int>("modifiers");
	QTest::addColumn<QByteArray>("bytes");
	const int ctrl = bssh_emulator::MOD_CTRL, alt = bssh_emulator::MOD_ALT, shift = bssh_emulator::MOD_SHIFT;
	const auto add = [](const char *name, char ch, int modifiers, QByteArray bytes) {
		QTest::newRow(name) << uint(uchar(ch)) << modifiers << bytes;
	};
	add("Ctrl+Space", ' ', ctrl, QByteArray(1, '\0'));
	add("Ctrl+2", '2', ctrl, QByteArray(1, '\0'));
	add("Ctrl+3", '3', ctrl, "\x1b");
	add("Ctrl+8", '8', ctrl, "\x7f");
	add("Ctrl+slash", '/', ctrl, "\x1f");
	add("Ctrl+grave", '`', ctrl, QByteArray(1, '\0'));
	add("Ctrl+Shift+brace", '{', ctrl | shift, "\x1b");
	add("Ctrl+Shift+question", '?', ctrl | shift, "\x7f");
	add("Ctrl+Alt+a", 'a', ctrl | alt, "\x1b\x01");
	add("Ctrl+Alt+Space", ' ', ctrl | alt, QByteArray("\x1b\0", 2));
	add("Ctrl+1 has no byte", '1', ctrl, "1");
	add("Ctrl+comma has no byte", ',', ctrl, ",");
	add("Ctrl+Alt+comma keeps Alt", ',', ctrl | alt, "\x1b,");
	add("Shift+Space", ' ', shift, " ");
	add("Alt+Shift+Space", ' ', alt | shift, "\x1b ");
}

void emulator_test::ctrl_makes_what_xterm_makes_of_a_character() {
	QFETCH(uint, ch);
	QFETCH(int, modifiers);
	QFETCH(QByteArray, bytes);
	bssh_emulator emulator(20, 8);
	emulator.send_char(char32_t(ch), quint8(modifiers));
	QCOMPARE(emulator.take_output(), bytes);
}

void emulator_test::urxvt_mouse_reports_carry_the_32() {
	bssh_emulator emulator(20, 8);
	emulator.feed(QByteArrayLiteral("\x1b[?1000h\x1b[?1015h"));
	emulator.take_output();
	emulator.send_mouse_move(4, 9, 0);
	emulator.send_mouse_button(1, true, 0);
	emulator.send_mouse_button(1, false, 0);
	QCOMPARE(emulator.take_output(), QByteArrayLiteral("\x1b[32;10;5M\x1b[35;10;5M"));
}

void emulator_test::plain_text_lands_on_the_first_row() {
	bssh_emulator emulator(20, 5);
	emulator.feed(QByteArrayLiteral("hello"));

	QCOMPARE(row(emulator, 0), QStringLiteral("hello"));
	QCOMPARE(emulator.screen().cursor_col(), 5);
	QCOMPARE(emulator.screen().cursor_row(), 0);
}

/*
 * A line wider than the grid, checked cell by cell rather than by eye.
 *
 * Written after a stray `<` appeared at the last column of a wrapped row
 * on the device (sec 12.3). The renderer cannot be the source -- its whole
 * paint path is background, text runs, cell backgrounds, underline, focus
 * border and cursor, and none of them draws that -- so whatever is there
 * is a cell the emulator placed. This asks the emulator directly, on the
 * host, where the grid can be read instead of photographed.
 *
 * 45 columns because that is what the phone reports at its default font
 * size, and the debris appeared at column 44.
 */
void emulator_test::a_line_longer_than_the_grid_wraps_without_debris() {
	bssh_emulator emulator(45, 5);

	emulator.feed(QByteArray(60, 'A'));

	/* 45 across, then the remaining 15 on the next row. */
	QCOMPARE(row(emulator, 0), QString(45, QLatin1Char('A')));
	QCOMPARE(row(emulator, 1), QString(15, QLatin1Char('A')));

	/* And nothing anywhere else -- the debris was on a row of its own. */
	QCOMPARE(row(emulator, 2), QString());
	QCOMPARE(row(emulator, 3), QString());
	QCOMPARE(row(emulator, 4), QString());
}

/*
 * The same question once the grid has SCROLLED, which the test above does
 * not reach: 60 characters in a 45x5 grid is two rows and never touches
 * the bottom.
 *
 * On the device the stray `<` (sec 12.3) always sits on a row that
 * continues a line whose beginning has scrolled off the top, and never on
 * a row printed whole. Scrolling is also where vterm-patch/0003 lives --
 * deferred damage flushed before a scroll -- so a stale cell surviving a
 * scroll is the shape worth asking about.
 *
 * Every row is checked for characters that were never sent. The feed is
 * only 'A', 'B' and newlines, so anything else on the grid is debris.
 */
void emulator_test::a_reset_from_the_remote_clears_the_modes_it_did_not_set() {
	bssh_emulator emulator(40, 6);

	emulator.feed(QByteArrayLiteral("\x1b[?1049h\x1b[?1000h\x1b[?1006h"));
	QVERIFY(emulator.mouse_reporting());
	QVERIFY(emulator.alternate_screen());

	/*
	 * RIS, which is what `reset` at a shell sends. libvterm cleared both
	 * of these by direct assignment, never through settermprop -- so the
	 * screen layer went on pointing at the alternate buffer while the
	 * state said primary, and this terminal kept a mouse mode libvterm no
	 * longer had, routing every click to a remote that would drop it.
	 * vterm-patch/0005 makes the reset announce what it clears.
	 */
	emulator.feed(QByteArrayLiteral("\033c"));

	QVERIFY(!emulator.mouse_reporting());
	QVERIFY(!emulator.alternate_screen());

	/*
	 * And the primary screen is really back, not merely claimed: text
	 * written now must be readable, which it would not be if the screen
	 * layer were still drawing into the alternate buffer.
	 */
	emulator.feed(QByteArrayLiteral("after the reset"));
	QCOMPARE(row(emulator, 0), QStringLiteral("after the reset"));
}

void emulator_test::decscusr_sets_the_cursor_shape_and_blink() {
	bssh_emulator emulator(40, 6);

	/*
	 * DECSCUSR (CSI Ps SP q): the remote asks for a cursor shape, the way
	 * vim does between its modes. The emulator reports it in the preset's
	 * own words so the view needs no translation. The spies are made after
	 * construction, so the shape libvterm announces at its initial reset is
	 * already past and only these deliberate changes are seen.
	 */
	QSignalSpy shape(&emulator, &bssh_emulator::cursor_shape_changed);
	QSignalSpy blink(&emulator, &bssh_emulator::cursor_blink_changed);

	/* Ps 4: steady underline. */
	emulator.feed(QByteArrayLiteral("\x1b[4 q"));
	QVERIFY2(!shape.isEmpty(), "DECSCUSR did not change the cursor shape");
	QCOMPARE(shape.takeLast().at(0).toString(), QStringLiteral("underline"));

	/* Ps 5: blinking bar -- shape and blink both move. */
	shape.clear();
	blink.clear();
	emulator.feed(QByteArrayLiteral("\x1b[5 q"));
	QVERIFY(!shape.isEmpty());
	QCOMPARE(shape.takeLast().at(0).toString(), QStringLiteral("bar"));
	QVERIFY2(!blink.isEmpty(), "DECSCUSR did not change the cursor blink");
	QCOMPARE(blink.takeLast().at(0).toBool(), true);

	/* Ps 2: steady block. */
	shape.clear();
	blink.clear();
	emulator.feed(QByteArrayLiteral("\x1b[2 q"));
	QVERIFY(!shape.isEmpty());
	QCOMPARE(shape.takeLast().at(0).toString(), QStringLiteral("block"));
	QVERIFY(!blink.isEmpty());
	QCOMPARE(blink.takeLast().at(0).toBool(), false);
}

void emulator_test::decscnm_toggles_reverse_video() {
	bssh_emulator emulator(40, 6);

	/*
	 * DECSCNM (CSI ?5h/l): the remote flips the whole screen. The emulator
	 * only reports it -- the swap is the view's -- so a spy on the signal
	 * is what there is to assert here.
	 */
	QSignalSpy reverse(&emulator, &bssh_emulator::reverse_video_changed);

	emulator.feed(QByteArrayLiteral("\x1b[?5h"));
	QVERIFY2(!reverse.isEmpty(), "DECSCNM on was not reported");
	QCOMPARE(reverse.takeLast().at(0).toBool(), true);

	reverse.clear();
	emulator.feed(QByteArrayLiteral("\x1b[?5l"));
	QVERIFY2(!reverse.isEmpty(), "DECSCNM off was not reported");
	QCOMPARE(reverse.takeLast().at(0).toBool(), false);
}

void emulator_test::a_reconnect_keeps_the_history_and_drops_the_modes() {
	bssh_emulator emulator(40, 6);

	emulator.feed(QByteArrayLiteral("history worth keeping\r\n"));

	/*
	 * What a full-screen program leaves behind when the link dies under
	 * it: it never got to disable any of this. sec 5.3 keeps the emulator
	 * across a reconnect so the user keeps that history -- which means
	 * the modes come too unless something takes them.
	 */
	emulator.feed(QByteArrayLiteral("\x1b[?1049h"));
	emulator.feed(QByteArrayLiteral("\x1b[?1000h\x1b[?1006h"));
	emulator.feed(QByteArrayLiteral("\x1b[?2004h"));
	QVERIFY(emulator.mouse_reporting());
	QVERIFY(emulator.alternate_screen());
	QVERIFY(emulator.bracketed_paste());
	emulator.take_output();

	emulator.reset_modes();

	QVERIFY(!emulator.mouse_reporting());
	QVERIFY(!emulator.alternate_screen());

	/*
	 * Bracketed paste too, and it matters beyond the bytes: the paste
	 * warning is skipped while the mode is on (sec 6.4), so a new shell
	 * that never asked for it must not inherit the old one's word.
	 */
	QVERIFY(!emulator.bracketed_paste());

	/*
	 * And the history survived, which is the whole reason the emulator is
	 * kept rather than rebuilt. Leaving the alternate screen is what
	 * brings it back into view: while that buffer was up it was there but
	 * not visible, so this checks the screen rather than the scrollback.
	 */
	QVERIFY2(emulator.screen().to_text().contains(QStringLiteral("history worth keeping")),
	          qPrintable(emulator.screen().to_text()));

	/*
	 * A paste is no longer wrapped in markers the new shell would print
	 * as text. Asked through send_paste rather than by reading a flag,
	 * because the flag is not what a shell sees.
	 */
	emulator.send_paste(QStringLiteral("ls"));
	QCOMPARE(emulator.take_output(), QByteArrayLiteral("ls"));
}

void emulator_test::a_wrapped_line_redrawn_shorter_leaves_no_debris() {
	/*
	 * What a line EDITOR does, which neither wrap test above does: it
	 * rewrites a line in place, and the rewrite is often shorter. sec
	 * 12.3's stray `<` sits at the last column of such a row with blanks
	 * between it and the new text, and the device says the character is
	 * in the GRID rather than on the glass -- so if it is reproducible at
	 * all it is reproducible here, with no device and no shell.
	 *
	 * The row is filled exactly to its last column, which is the case
	 * worth asking about: writing the last cell leaves the cursor there
	 * with autowrap PENDING rather than moving it, and an erase issued
	 * afterwards has to account for that.
	 *
	 * It passes, all four shapes -- the erase before the write, after it,
	 * whole-line, and issued from the pending position.
	 *
	 * The `<` it was written to hunt turned out to be mksh's own
	 * horizontal-scroll marker, sent as a literal character (sec 12.3),
	 * so there was never anything here to find. Kept anyway: a full row
	 * redrawn shorter is the shape every line editor produces, the
	 * pending-wrap state is the fiddliest thing on that path, and neither
	 * of the two wrap tests beside it covers either.
	 */
	const int cols = 45;

	struct { const char *name; QByteArray redraw; } cases[] = {
		{ "cr, write, erase to end", QByteArrayLiteral("\rSHORT\x1b[K") },
		{ "cr, erase to end, write", QByteArrayLiteral("\r\x1b[KSHORT") },
		{ "cr, write, erase whole",  QByteArrayLiteral("\rSHORT\x1b[2K") },
		{ "erase to end from here",  QByteArrayLiteral("\x1b[K") },
	};

	for (const auto &shape : cases) {
		bssh_emulator emulator(cols, 5);

		/* Exactly one row, ending in the character being hunted. */
		QByteArray line(cols - 1, 'A');
		line.append('<');
		emulator.feed(line);
		QCOMPARE(row(emulator, 0).size(), cols);
		QCOMPARE(row(emulator, 0).at(cols - 1), QLatin1Char('<'));

		emulator.feed(shape.redraw);

		const QString text = row(emulator, 0);
		QVERIFY2(!text.contains(QLatin1Char('<')),
		          qPrintable(QStringLiteral("%1: row 0 kept a '<': \"%2\"")
		                      .arg(QLatin1String(shape.name)).arg(text)));
	}
}

void emulator_test::wrapped_lines_scrolling_off_leave_no_debris() {
	bssh_emulator emulator(45, 5);

	/* Eight wrapped lines through a five-row grid: it scrolls repeatedly. */
	for (int i = 0; i < 8; ++i) {
		emulator.feed(QByteArray(60, char('A' + (i % 2))));
		emulator.feed(QByteArrayLiteral("\r\n"));
	}

	const QString grid = emulator.screen().to_text();
	for (int i = 0; i < grid.size(); ++i) {
		const QChar ch = grid.at(i);
		const bool sent = ch == QLatin1Char('A') || ch == QLatin1Char('B')
		                   || ch == QLatin1Char('\n') || ch == QLatin1Char(' ');
		QVERIFY2(sent, qPrintable(QStringLiteral("debris on the grid at %1: U+%2 in [%3]")
		                                   .arg(i)
		                                   .arg(uint(ch.unicode()), 4, 16, QLatin1Char('0'))
		                                   .arg(grid)));
	}
}

void emulator_test::newline_and_carriage_return_move_as_expected() {
	bssh_emulator emulator(20, 5);

	/*
	 * A bare LF moves down but NOT to column 0 -- that is the distinction
	 * between LF and CRLF, and getting it wrong produces the staircase
	 * output every terminal bug report includes a screenshot of.
	 */
	emulator.feed(QByteArrayLiteral("ab\ncd"));
	QCOMPARE(row(emulator, 0), QStringLiteral("ab"));
	QCOMPARE(row(emulator, 1), QStringLiteral("  cd"));

	emulator.feed(QByteArrayLiteral("\r\nefg"));
	QCOMPARE(row(emulator, 2), QStringLiteral("efg"));
}

void emulator_test::cursor_addressing_places_text() {
	bssh_emulator emulator(20, 5);

	/* CUP is 1-based on the wire, 0-based in the grid. */
	emulator.feed(QByteArrayLiteral("\x1b[3;5Hx"));

	QCOMPARE(row(emulator, 2), QStringLiteral("    x"));
	QCOMPARE(emulator.screen().cursor_row(), 2);
}

void emulator_test::erase_display_clears_everything() {
	bssh_emulator emulator(20, 5);
	emulator.feed(QByteArrayLiteral("keep\r\nthis\r\naround"));
	QCOMPARE(row(emulator, 1), QStringLiteral("this"));

	emulator.feed(QByteArrayLiteral("\x1b[2J"));

	QCOMPARE(emulator.screen().to_text(), QString(4, QLatin1Char('\n')));
}

void emulator_test::scrolling_drops_the_top_line() {
	bssh_emulator emulator(20, 3);

	emulator.feed(QByteArrayLiteral("one\r\ntwo\r\nthree\r\nfour"));

	/* The screen scrolled: "one" is gone, "four" is on the last row. */
	QCOMPARE(row(emulator, 0), QStringLiteral("two"));
	QCOMPARE(row(emulator, 2), QStringLiteral("four"));
}

namespace {

/* Where the two ends differ about a screen, said as the first cell that does;
 * empty when they agree. */
QString screen_difference(const bssh_emulator &client, const bssh_screen_model_t *server) {
	int rows = 0, columns = 0;
	bssh_screen_model_size(server, &rows, &columns);
	if (rows != client.screen().rows() || columns != client.screen().cols())
		return QStringLiteral("size %1x%2 against %3x%4").arg(columns).arg(rows)
		        .arg(client.screen().cols()).arg(client.screen().rows());
	const auto color = [](const bssh_screen_color_t &c) {
		bssh_color_t out;
		if (c.kind == BSSH_SCREEN_COLOR_INDEXED) {
			out.kind = bssh_color_t::INDEXED;
			out.index = c.index;
		} else if (c.kind == BSSH_SCREEN_COLOR_RGB) {
			out.kind = bssh_color_t::RGB;
			out.rgb = qRgb(c.red, c.green, c.blue);
		}
		return out;
	};
	for (int row = 0; row < rows; ++row) {
		for (int col = 0; col < columns; ++col) {
			const bssh_cell_t &mine = client.screen().cell(row, col);
			if (mine.width == 0) continue; /* the far half of a wide glyph */
			bssh_screen_cell_t theirs;
			if (!bssh_screen_model_cell(server, row, col, &theirs))
				return QStringLiteral("no cell at %1,%2").arg(row).arg(col);
			/* With its marks, which both keep (term/grapheme.h). */
			char32_t sequence[BSSH_SCREEN_CELL_CHARS];
			int length = 0;
			while (length < BSSH_SCREEN_CELL_CHARS && theirs.chars[length]) {
				sequence[length] = char32_t(theirs.chars[length]);
				++length;
			}
			const char32_t ch = length ? bssh_grapheme_intern(sequence, length) : U' ';
			quint8 attrs = 0;
			if (theirs.attrs & BSSH_SCREEN_BOLD) attrs |= bssh_cell_t::BOLD;
			if (theirs.attrs & BSSH_SCREEN_ITALIC) attrs |= bssh_cell_t::ITALIC;
			if (theirs.attrs & BSSH_SCREEN_UNDERLINE) attrs |= bssh_cell_t::UNDERLINE;
			if (theirs.attrs & BSSH_SCREEN_REVERSE) attrs |= bssh_cell_t::INVERSE;
			if (theirs.attrs & BSSH_SCREEN_BLINK) attrs |= bssh_cell_t::BLINK;
			if (theirs.attrs & BSSH_SCREEN_STRIKE) attrs |= bssh_cell_t::STRIKE;
			if (theirs.attrs & BSSH_SCREEN_DIM) attrs |= bssh_cell_t::DIM;
			if (!theirs.chars[0]) attrs |= bssh_cell_t::UNWRITTEN;
			const quint8 drawn = mine.attrs;
			if (bool(theirs.sized) != bssh_text_size_of(mine.ch, nullptr))
				return QStringLiteral("sized text at %1,%2 at one end only").arg(row).arg(col);
			/* The underline's style and colour, and conceal (vterm-patch/0029). */
			const bool concealed = theirs.attrs & BSSH_SCREEN_CONCEAL;
			if (theirs.underline != mine.underline() || !(color(theirs.underline_colour) == mine.underline_colour())
			    || concealed != bool(mine.style & bssh_cell_t::CONCEAL)) {
				return QStringLiteral("cell %1,%2: underline %3 conceal %4 against %5 %6")
				        .arg(row).arg(col).arg(theirs.underline).arg(concealed)
				        .arg(int(mine.underline())).arg(bool(mine.style & bssh_cell_t::CONCEAL));
			}
			/* Overline (vterm-patch/0031). */
			if (bool(theirs.overline) != bool(mine.style & bssh_cell_t::OVERLINE)) {
				return QStringLiteral("cell %1,%2: overline %3 against %4")
				        .arg(row).arg(col).arg(theirs.overline).arg(bool(mine.style & bssh_cell_t::OVERLINE));
			}
			if (ch != bssh_text_size_plain(mine.ch) || theirs.width != mine.width || attrs != drawn || !(color(theirs.fg) == mine.fg)
			    || !(color(theirs.bg) == mine.bg)) {
				return QStringLiteral("cell %1,%2: U+%3 w%4 a%5 against U+%6 w%7 a%8")
				        .arg(row).arg(col).arg(uint(ch), 0, 16).arg(theirs.width).arg(attrs)
				        .arg(uint(mine.ch), 0, 16).arg(mine.width).arg(drawn);
			}
		}
	}
	int row = 0, col = 0, visible = 0;
	bssh_screen_model_cursor(server, &row, &col, &visible);
	if (row != client.screen().cursor_row() || col != client.screen().cursor_col()
	    || bool(visible) != client.screen().cursor_visible())
		return QStringLiteral("cursor %1,%2 (%3) against %4,%5 (%6)").arg(row).arg(col).arg(visible)
		        .arg(client.screen().cursor_row()).arg(client.screen().cursor_col())
		        .arg(client.screen().cursor_visible());
	if (bool(bssh_screen_model_alternate(server)) != client.alternate_screen())
		return QStringLiteral("alternate screen %1 against %2").arg(bssh_screen_model_alternate(server))
		        .arg(client.alternate_screen());
	return QString();
}

} /* namespace */

void emulator_test::the_servers_screen_agrees_with_the_clients() {
	/*
	 * sec 5.6's live screen: the session host keeps its own copy of the
	 * screen, to send a client coming back the screen as it is now before
	 * the bytes behind it. That only works if both ends make the same
	 * screen of the same bytes, cell for cell -- so the same patched
	 * libvterm, set up the same way, and this checks it. The server is fed
	 * in pieces that split escapes and UTF-8 sequences, as a pty read does.
	 */
	const QList<QByteArray> parts = {
		QByteArrayLiteral("plain text, then \x1b[1;31mbold red\x1b[0m and \x1b[3;4;9mitalic under strike\x1b[0m\r\n"),
		QByteArrayLiteral("\x1b[38;5;208m256 orange\x1b[48;2;10;20;30m on truecolor\x1b[0m \x1b[2;5;7mdim blink rev\x1b[0m\r\n"),
		QByteArray("wide \xe4\xb8\xad\xe6\x96\x87 and combining e\xcc\x81 and \xf0\x9f\x98\x80\r\n"),
		QByteArrayLiteral("\x1b[5;10Hplaced\x1b[2;1H\x1b[K\x1b[3;3r\x1b[3;1Hscroll\nregion\n\x1b[r"),
		QByteArrayLiteral("\x1b[?25l\x1b[?1049h\x1b[2J\x1b[1;1Hin the alternate screen\x1b[7;7H\x1b[44m \x1b[0m"),
		QByteArrayLiteral("\x1b[?1049l\x1b[?25hback\r\n"),
	};
	for (int split : { 1, 3, 7, 64 }) {
		bssh_emulator client(40, 10);
		bssh_screen_model_t *server = bssh_screen_model_new(10, 40);
		QVERIFY(server);
		for (const QByteArray &part : parts) {
			client.feed(part);
			for (int at = 0; at < part.size(); at += split) {
				const int length = std::min<int>(split, part.size() - at);
				bssh_screen_model_feed(server, reinterpret_cast<const uint8_t *>(part.constData()) + at,
				                       size_t(length));
			}
			const QString difference = screen_difference(client, server);
			QVERIFY2(difference.isEmpty(), qPrintable(QStringLiteral("in pieces of %1, after %2: %3")
			                                          .arg(split).arg(QString::fromLatin1(part.left(12).toHex()))
			                                          .arg(difference)));
		}
		/* Narrower, which rewraps (reflow at both ends). */
		client.resize(25, 10);
		bssh_screen_model_resize(server, 10, 25);
		const QString difference = screen_difference(client, server);
		QVERIFY2(difference.isEmpty(), qPrintable(QStringLiteral("after the resize: %1").arg(difference)));
		bssh_screen_model_free(server);
	}
}

namespace {

/* Where the server's history and the client's scrollback differ, as the first
 * line that does; empty when they agree. */
QString history_difference(const bssh_emulator &client, const bssh_screen_model_t *server, bool numbered = true) {
	const bssh_scrollback &mine = client.scrollback();
	uint64_t first = 0, count = 0;
	bssh_screen_model_history(server, &first, &count);
	if (numbered && first + count != uint64_t(mine.base()) + uint64_t(mine.count()))
		return QStringLiteral("%1 lines gone past against %2").arg(first + count).arg(mine.base() + mine.count());
	if (count != uint64_t(mine.count()))
		return QStringLiteral("%1 lines held against %2").arg(count).arg(mine.count());
	QVector<bssh_screen_cell_t> cells(1024);
	for (int i = 0; i < mine.count(); ++i) {
		int continuation = 0;
		const int width = bssh_screen_model_history_line(server, first + uint64_t(i), cells.data(), cells.size(),
		                                                 &continuation);
		const QList<bssh_cell_t> &line = mine.line(i);
		if (width != line.size() || bool(continuation) != mine.is_continuation(i))
			return QStringLiteral("line %1: %2 cells%3 against %4%5").arg(i).arg(width)
			        .arg(continuation ? "+" : "").arg(line.size()).arg(mine.is_continuation(i) ? "+" : "");
		for (int col = 0; col < width; ++col) {
			const bssh_screen_cell_t &theirs = cells.at(col);
			const bssh_cell_t &ours = line.at(col);
			if (ours.width == 0) continue;
			/* With its marks; a sized cell's own are kept apart from them here. */
			char32_t sequence[BSSH_SCREEN_CELL_CHARS];
			int length = 0;
			for (; length < BSSH_SCREEN_CELL_CHARS && theirs.chars[length]; ++length)
				sequence[length] = char32_t(theirs.chars[length]);
			const char32_t ch = length ? bssh_grapheme_intern(sequence, length) : U' ';
			if (bool(theirs.sized) != bssh_text_size_of(ours.ch, nullptr))
				return QStringLiteral("line %1 col %2: sized at one end only").arg(i).arg(col);
			if (theirs.sized) continue;
			if (ch != ours.ch || theirs.width != ours.width)
				return QStringLiteral("line %1 col %2: U+%3 against U+%4").arg(i).arg(col)
				        .arg(uint(ch), 0, 16).arg(uint(ours.ch), 0, 16);
		}
	}
	return QString();
}

} /* namespace */

void emulator_test::the_servers_history_says_which_lines_a_client_lacks() {
	bssh_screen_model_t *model = bssh_screen_model_new(4, 20);
	QVERIFY(model);
	bssh_screen_model_set_history_limit(model, 8);

	/*
	 * Line n written, and where the output stood after it. Four rows, so the
	 * first line goes off the top as the fifth line's newline is written.
	 */
	QList<uint64_t> after;
	after.append(0);
	for (int n = 1; n <= 20; ++n) {
		const QByteArray line = QByteArray::number(n) + "\r\n";
		bssh_screen_model_feed(model, reinterpret_cast<const uint8_t *>(line.constData()), size_t(line.size()));
		after.append(bssh_screen_model_offset(model));
	}

	uint64_t first = 0, count = 0;
	bssh_screen_model_history(model, &first, &count);
	QCOMPARE(first, uint64_t(9));
	QCOMPARE(count, uint64_t(8));

	/*
	 * A client that has seen up to line n holds every line pushed by then:
	 * n - 3 of them once there are more than three. It lacks the rest, and
	 * once that reaches back past what is kept, how many is not known.
	 */
	for (int n = 0; n <= 20; ++n) {
		uint64_t from = 0;
		const int known = bssh_screen_model_history_after(model, after.at(n), &from);
		const uint64_t pushed = n > 3 ? uint64_t(n - 3) : 0;
		QCOMPARE(from, qMax(pushed, first));
		QCOMPARE(known, pushed >= first ? 1 : 0);
	}

	/* Part-way along a line: what its newline pushes is still lacked. */
	uint64_t from = 0;
	QVERIFY(bssh_screen_model_history_after(model, after.at(15) + 1, &from));
	QCOMPARE(from, uint64_t(12));

	/* A held UTF-8 lead is not yet on the screen, so not yet past it. */
	const uint8_t lead = 0xE4;
	const uint64_t before = bssh_screen_model_offset(model);
	bssh_screen_model_feed(model, &lead, 1);
	QCOMPARE(bssh_screen_model_offset(model), before);
	bssh_screen_model_free(model);
}

void emulator_test::the_servers_history_agrees_with_the_clients_scrollback() {
	/*
	 * The lines that scroll off the top (sec 5.6's history stream): kept by
	 * the server, numbered from the start of the session, to be sent to a
	 * client that missed them. They must be the client's own scrollback,
	 * line for line -- the same numbers, the same cells, the same lines
	 * marked as continuing the one above, trailing blanks dropped the same
	 * way -- and a resize that grows the screen must pull the same lines
	 * back down at both ends, which is what the screen check after it says.
	 */
	QByteArray output;
	for (int i = 0; i < 60; ++i) {
		output += QByteArray("line ") + QByteArray::number(i);
		if (i % 7 == 0) output += " \x1b[1;32mgreen\x1b[0m";
		if (i % 5 == 0) output += QByteArray(70, 'w'); /* wraps at 40 */
		if (i % 9 == 0) output += "  trailing   ";
		if (i % 11 == 0) output += " \xe4\xb8\xad";
		/* Marks on a character, and a size, which come back with the line. */
		if (i % 3 == 0) output += " e\xcc\x81 \x1b]66;w=2;A\x07";
		/* Blanks right where it wraps: text, not trailing ("ls -l " wrapped). */
		if (i % 13 == 0) output += QByteArray(30, 'x') + "        then more";
		output += "\r\n";
	}
	bssh_emulator client(40, 10);
	bssh_screen_model_t *server = bssh_screen_model_new(10, 40);
	QVERIFY(server);
	client.feed(output);
	bssh_screen_model_feed(server, reinterpret_cast<const uint8_t *>(output.constData()), size_t(output.size()));
	QString difference = history_difference(client, server);
	QVERIFY2(difference.isEmpty(), qPrintable(difference));
	QVERIFY(client.scrollback().count() > 50);

	/* Shorter, then taller again: the second pulls lines back down. */
	client.resize(40, 6);
	bssh_screen_model_resize(server, 6, 40);
	client.resize(40, 14);
	bssh_screen_model_resize(server, 14, 40);
	difference = screen_difference(client, server);
	QVERIFY2(difference.isEmpty(), qPrintable(QStringLiteral("screen after growing: %1").arg(difference)));
	difference = history_difference(client, server);
	QVERIFY2(difference.isEmpty(), qPrintable(QStringLiteral("history after growing: %1").arg(difference)));
	bssh_screen_model_free(server);
}

void emulator_test::several_lines_scrolled_at_once_are_all_kept() {
	/*
	 * CSI n S, which tmux and fzf send in place of n newlines: all n rows
	 * leave before any has moved, and the history took the top one n times.
	 */
	bssh_emulator emulator(20, 6);
	emulator.feed("one\r\ntwo\r\n" + QByteArray(25, 't') + "\r\nfour\r\nfive\x1b[4S");
	const bssh_scrollback &kept = emulator.scrollback();
	QCOMPARE(kept.count(), 4);
	const auto text = [&kept](int line) {
		QString out;
		for (const bssh_cell_t &cell : kept.line(line)) out += QChar::fromUcs4(cell.ch);
		return out.trimmed();
	};
	QCOMPARE(text(0), QStringLiteral("one"));
	QCOMPARE(text(1), QStringLiteral("two"));
	QCOMPARE(text(2), QString(20, QLatin1Char('t')));
	QCOMPARE(text(3), QStringLiteral("ttttt"));
	QVERIFY(kept.is_continuation(3));
	QCOMPARE(row(emulator, 0).trimmed(), QStringLiteral("four"));
}

void emulator_test::the_servers_history_rewraps_as_the_clients_does() {
	/*
	 * A resize that widens or grows pulls lines back out of the history. The
	 * server's came at the width they left with, cut at the edge of a
	 * narrower screen, and a client coming back was drawn them cut.
	 */
	QByteArray output;
	for (int i = 0; i < 70; ++i) {
		output += "line " + QByteArray::number(i) + ' ';
		if (i % 3 == 0) output += QByteArray(90, char('a' + i % 26));
		if (i % 4 == 0) output += "\x1b[1;3" + QByteArray::number(i % 8) + "m \xe4\xb8\xad\xe6\x96\x87\xe4\xb8\xad\xe6\x96\x87 wide\x1b[0m";
		if (i % 5 == 0) output += QByteArray(33, 'y') + "        after blanks   ";
		if (i % 6 == 0) output += "\r\n";
		output += "\r\n";
	}
	output += QByteArray(95, 'p'); /* a line still going on as the size changes */
	bssh_emulator client(40, 10);
	bssh_screen_model_t *server = bssh_screen_model_new(10, 40);
	QVERIFY(server);
	client.feed(output);
	bssh_screen_model_feed(server, reinterpret_cast<const uint8_t *>(output.constData()), size_t(output.size()));

	const QList<QSize> sizes = { { 25, 10 }, { 25, 24 }, { 61, 24 }, { 61, 6 }, { 13, 30 }, { 120, 40 }, { 1, 5 }, { 40, 10 } };
	for (const QSize &size : sizes) {
		client.resize(size.width(), size.height());
		bssh_screen_model_resize(server, size.height(), size.width());
		QString difference = screen_difference(client, server);
		QVERIFY2(difference.isEmpty(), qPrintable(QStringLiteral("screen at %1x%2: %3").arg(size.width())
		                                                  .arg(size.height()).arg(difference)));
		/* One column is more rows than the server keeps. */
		if (size.width() == 1) break;
		difference = history_difference(client, server, false);
		QVERIFY2(difference.isEmpty(), qPrintable(QStringLiteral("history at %1x%2: %3").arg(size.width())
		                                                  .arg(size.height()).arg(difference)));
	}
	bssh_screen_model_free(server);
}

void emulator_test::a_rewrapped_history_is_sent_on_from_where_it_was() {
	/*
	 * A window resized while the lines it missed are coming. They get other
	 * numbers, and a client passes over a number below what it has and calls
	 * one past the next a loss: so the line being sent is followed to its new
	 * number, and no text's number goes down.
	 */
	bssh_screen_model_t *model = bssh_screen_model_new(4, 40);
	QVERIFY(model);
	QByteArray output;
	for (int i = 0; i < 50; ++i) output += QByteArray::number(1000 + i) + QByteArray(70, 'x') + "\r\n"; /* two rows each */
	bssh_screen_model_feed(model, reinterpret_cast<const uint8_t *>(output.constData()), size_t(output.size()));

	const auto text = [model](uint64_t number) {
		bssh_screen_cell_t cells[128];
		const int width = bssh_screen_model_history_line(model, number, cells, 128, nullptr);
		QByteArray out;
		for (int i = 0; i < width; ++i) out += char(cells[i].chars[0]);
		return out;
	};
	uint64_t next = 60, end = 90; /* lines 1030 and 1045 */
	QVERIFY(text(next).startsWith("1030"));
	QVERIFY(text(end).startsWith("1045"));
	int width = 40;
	for (const int columns : { 20, 80, 25, 100, 40 }) {
		const uint64_t was_next = next, was_end = end;
		QVERIFY(bssh_screen_model_resize_sending(model, 4, columns, &next, &end));
		const QByteArray at = QByteArray::number(width) + " to " + QByteArray::number(columns) + ": " + text(next) + " and " + text(end);
		QVERIFY2(text(next).startsWith("1030"), at.constData());
		QVERIFY2(text(end).startsWith("1045"), at.constData());
		QVERIFY2(next >= was_next && end >= was_end, at.constData());
		width = columns;
	}
	/* Within a line, its row again rather than one missing. */
	next = next + 1;
	QVERIFY(text(next).startsWith("xxx"));
	bssh_screen_model_resize_sending(model, 4, 100, &next, &end);
	QVERIFY2(text(next).startsWith("1030"), text(next).constData());
	/* A new height alone renumbers nothing. */
	QVERIFY(!bssh_screen_model_resize_sending(model, 8, 100, &next, &end));
	bssh_screen_model_free(model);
}

void emulator_test::a_repaint_draws_the_servers_screen_on_a_fresh_client() {
	/*
	 * The keyframe (sec 5.6): the server's screen written as the bytes a
	 * terminal draws it from, so a client coming back is shown the screen
	 * as it is now by feeding them to the emulator it already has. A fresh
	 * client fed only the repaint must make the server's screen, cell for
	 * cell -- after each part of the same bytes the agreement test uses,
	 * the alternate screen and a hidden cursor among them.
	 */
	const QList<QByteArray> parts = {
		QByteArrayLiteral("plain text, then \x1b[1;31mbold red\x1b[0m and \x1b[3;4;9mitalic under strike\x1b[0m\r\n"),
		QByteArrayLiteral("\x1b[38;5;208m256 orange\x1b[48;2;10;20;30m on truecolor\x1b[0m \x1b[2;5;7mdim blink rev\x1b[0m\r\n"),
		QByteArrayLiteral("\x1b[4:3;58:2::200:0:0mcurly red\x1b[4:4;58;5;3m dotted\x1b[4:5;59m dashed\x1b[21m dbl"
		                  "\x1b[24;8m hidden\x1b[0m\r\n"),
		QByteArrayLiteral("\x1b[53mover\x1b[55m not\x1b[53;1m bold over\x1b[0m plain\r\n"),
		QByteArray("wide \xe4\xb8\xad\xe6\x96\x87 and combining e\xcc\x81 and \xf0\x9f\x98\x80\r\n"),
		QByteArrayLiteral("\x1b[5;10Hplaced\x1b[2;1H\x1b[K\x1b[3;3r\x1b[3;1Hscroll\nregion\n\x1b[r"),
		QByteArrayLiteral("\x1b[44m\x1b[8;1H\x1b[Kblue line to the edge\x1b[0m\x1b[9;40Hz"),
		QByteArrayLiteral("\x1b[?25l\x1b[?1049h\x1b[2J\x1b[1;1Hin the alternate screen\x1b[7;7H\x1b[44m \x1b[0m"),
		QByteArrayLiteral("\x1b[?1049l\x1b[?25hback\r\n"),
		QByteArray(95, 'w') + QByteArrayLiteral("\r\nwide at the edge: ") + QByteArray(20, 'x')
		        + QByteArray("\xe4\xb8\xad\xe4\xb8\xad\r\n"),
		/*
		 * A wrapped line whose upper row lost its last cell since. Deleted,
		 * not erased: libvterm takes an erase reaching the edge as the line
		 * ending there, and drops the next row's mark.
		 */
		QByteArray(45, 'q') + QByteArrayLiteral("\r\n\x1b[2A\x1b[40G\x1b[P\x1b[2B"),
	};
	bssh_screen_model_t *server = bssh_screen_model_new(10, 40);
	QVERIFY(server);
	for (const QByteArray &part : parts) {
		bssh_screen_model_feed(server, reinterpret_cast<const uint8_t *>(part.constData()), size_t(part.size()));
		const size_t length = bssh_screen_model_repaint(server, nullptr, 0);
		QByteArray repaint(int(length), Qt::Uninitialized);
		QCOMPARE(bssh_screen_model_repaint(server, reinterpret_cast<uint8_t *>(repaint.data()), length), length);
		bssh_emulator fresh(40, 10);
		fresh.feed(repaint);
		const QString difference = screen_difference(fresh, server);
		QVERIFY2(difference.isEmpty(), qPrintable(QStringLiteral("after %1: %2")
		                                          .arg(QString::fromLatin1(part.left(12).toHex()), difference)));

		/* And which rows run on from the row above, which a copy joins by. */
		for (int row = 0; row < 10; ++row)
			QVERIFY2(fresh.row_is_continuation(row) == (bssh_screen_model_row_continues(server, row) != 0),
			         qPrintable(QStringLiteral("row %1 after %2").arg(row).arg(QString::fromLatin1(part.left(12).toHex()))));
	}
	bssh_screen_model_free(server);
}

void emulator_test::a_repaint_carries_the_modes_a_program_set() {
	/*
	 * A keyframe is fed to a client that was somewhere else: its modes are
	 * whatever it had when the link went, the shell's say, while the
	 * program it is shown now -- an editor -- set others. So the repaint
	 * says every mode a key, a paste or a click is sent by, and every one
	 * that changes how later output lands, both ways: a client given only
	 * the repaint must behave as one that saw the whole stream, whatever it
	 * had set before.
	 */
	const QByteArray everything_on = QByteArrayLiteral(
	        "\x1b[?1h\x1b=\x1b[?2004h\x1b[?1004h\x1b[?1002h\x1b[?1006h\x1b[?7l\x1b[4h\x1b[20h\x1b[3;8r\x1b[?6h"
	        "\x1b[?2027h\x1b[?5h\x1b[1;7;38;2;1;2;3m\x1b[9;30H\x1b" "7"
	        "\x1b[>4;2m\x1b[>7u\x1b[>2u\x1b[?47h\x1b[>9u\x1b[?47l");
	const QByteArray everything_off = QByteArrayLiteral(
	        "\x1b[?1l\x1b>\x1b[?2004l\x1b[?1004l\x1b[?1000l\x1b[?1002l\x1b[?1003l\x1b[?1006l\x1b[?7h\x1b[4l"
	        "\x1b[20l\x1b[r\x1b[?6l\x1b[?2027l\x1b[?5l\x1b[0m\x1b[>4;0m\x1b[<64u\x1b[?47h\x1b[<64u\x1b[?47l");
	const QList<QByteArray> streams = {
		everything_on + QByteArrayLiteral("\x1b[2;3Hin the region"),
		everything_off + QByteArrayLiteral("plain"),
		QByteArrayLiteral("\x1b[?1003h\x1b[?1005h\x1b[5;20r\x1b[7;1Hx"),
		QByteArrayLiteral("\x1b[?1000h\x1b[?1015h"),
		/* Grapheme clusters, set before the heart the screen holds is drawn. */
		QByteArrayLiteral("\x1b[?2027h\xe2\x9d\xa4\xef\xb8\x8f|"),
		/* A pen left set, as a log coloured once is written on in. */
		QByteArrayLiteral("\x1b[3;4;38;5;200;48;2;9;8;7mcoloured"),
		/* A cursor style, as vim's in insert mode, and one saved with DECSC
		 * where a status line is drawn from, with its pen. */
		QByteArrayLiteral("\x1b[6 qinsert"),
		QByteArrayLiteral("\x1b[3;5H\x1b[1;31m\x1b[4 q\x1b[?25l\x1b" "7\x1b[0m\x1b[?25h\x1b[2 q\x1b[9;1Hz"),
		QByteArrayLiteral("\x1b[?1049h\x1b[2;2H\x1b[5 q\x1b" "7\x1b[1 q\x1b[6;6Halt"),
		/* Keyboard modes, a kitty stack on each screen: helix's, say,
		 * under an editor that asked for others. */
		QByteArrayLiteral("\x1b[>4;1m\x1b[>1u\x1b[=3;2u\x1b[?1049h\x1b[>8u\x1b[?1049lback"),
		QByteArrayLiteral("\x1b[=4u\x1b[>1u\x1b[?1049h\x1b[>2u\x1b[>4;2m\x1b[>4u"),
		/* And a reset clears them, as the client's does. */
		QByteArrayLiteral("\x1b[>1u\x1b[>4;2m\x1b" "c"),
	};

	/* What the view is told, from the start: a reset's cursor and screen. */
	struct told_t {
		QString shape = QStringLiteral("block");
		bool blink = true;
		bool reverse = false;
	};
	auto listen = [](bssh_emulator &client, told_t &told) {
		QObject::connect(&client, &bssh_emulator::cursor_shape_changed,
		                 [&told](const QString &shape) { told.shape = shape; });
		QObject::connect(&client, &bssh_emulator::cursor_blink_changed, [&told](bool blink) { told.blink = blink; });
		QObject::connect(&client, &bssh_emulator::reverse_video_changed,
		                 [&told](bool reverse) { told.reverse = reverse; });
	};
	auto style_of = [](const bssh_cell_t &cell) {
		return QByteArray::number(cell.attrs & ~bssh_cell_t::UNWRITTEN) + ',' + QByteArray::number(cell.fg.kind) + ','
		       + QByteArray::number(cell.fg.index) + ',' + QByteArray::number(cell.fg.rgb) + ','
		       + QByteArray::number(cell.bg.kind) + ',' + QByteArray::number(cell.bg.index) + ','
		       + QByteArray::number(cell.bg.rgb);
	};

	/* What a client does that depends on a mode, as the bytes it sends and draws. */
	auto behaviour = [&style_of](bssh_emulator &client, const told_t &told) {
		QByteArray said = told.shape.toUtf8() + QByteArray::number(told.blink) + QByteArray::number(told.reverse) + '|';
		client.take_output();
		client.send_key(bssh_emulator::KEY_UP, 0);
		said += client.take_output() + '|';
		client.send_paste(QStringLiteral("p"));
		said += client.take_output() + '|';
		client.set_focused(false);
		client.set_focused(true);
		said += client.take_output() + '|';
		client.send_mouse_button(1, true, 0);
		client.send_mouse_move(3, 4, 0);
		client.send_mouse_button(1, false, 0);
		said += client.take_output() + '|';
		said += QByteArray::number(client.mouse_reporting()) + QByteArray::number(client.mouse_wants_motion());

		/* Where the cursor stands, then where later output lands: past the
		 * edge, past the region's foot, and home. */
		const int at_row = client.screen().cursor_row(), at_col = client.screen().cursor_col();
		client.feed(QByteArrayLiteral("@"));
		said += '|' + client.screen().to_text().toUtf8();
		said += '|' + style_of(client.screen().cell(at_row, at_col));

		/* And what DECRC puts back: the place, the pen and the cursor. */
		client.feed(QByteArrayLiteral("\x1b" "8#"));
		said += '|' + QByteArray::number(client.screen().cursor_row()) + ','
		        + QByteArray::number(client.screen().cursor_col()) + ','
		        + QByteArray::number(client.screen().cursor_visible()) + ',' + told.shape.toUtf8()
		        + QByteArray::number(told.blink) + ',' + style_of(client.screen().cell(client.screen().cursor_row(),
		                                                                                 client.screen().cursor_col() - 1));
		client.feed(QByteArrayLiteral("\x1b[0m"));

		/* The keyboard modes, on the screen showing and then on each. */
		auto keyboard = [&client]() {
			return QByteArray::number(client.kitty_keyboard_flags()) + '/'
			       + QByteArray::number(client.kitty_stack_depth()) + '/'
			       + QByteArray::number(client.modify_other_keys_level()) + ';';
		};
		said += '|' + keyboard();
		client.feed(QByteArrayLiteral("\x1b[?1049l"));
		said += keyboard();
		client.feed(QByteArrayLiteral("\x1b[<u"));
		said += keyboard();
		client.feed(QByteArrayLiteral("\x1b[?1049h"));
		said += keyboard();
		client.feed(QByteArrayLiteral("0123456789012345678901234567890123456789XYZ\n\n\n\n\n\n\nend\x1b[1;1Hhome\nnl"));
		said += '|' + client.screen().to_text().toUtf8();

		/* And a red heart's columns, which mode 2027 decides. */
		client.feed(QByteArrayLiteral("\r\xe2\x9d\xa4\xef\xb8\x8f"));
		said += '|' + QByteArray::number(client.screen().cursor_col());
		return said;
	};

	for (const QByteArray &stream : streams) {
		bssh_screen_model_t *server = bssh_screen_model_new(10, 40);
		QVERIFY(server);
		bssh_screen_model_feed(server, reinterpret_cast<const uint8_t *>(stream.constData()), size_t(stream.size()));
		const size_t length = bssh_screen_model_repaint(server, nullptr, 0);
		QByteArray repaint(int(length), Qt::Uninitialized);
		bssh_screen_model_repaint(server, reinterpret_cast<uint8_t *>(repaint.data()), length);
		bssh_screen_model_free(server);

		bssh_emulator saw_it_all(40, 10);
		told_t saw_told;
		listen(saw_it_all, saw_told);
		saw_it_all.feed(stream);
		const QByteArray expected = behaviour(saw_it_all, saw_told);
		for (const QByteArray &before : { everything_on, everything_off }) {
			bssh_emulator came_back(40, 10);
			told_t came_told;
			listen(came_back, came_told);
			came_back.feed(before);
			came_back.feed(repaint);
			QCOMPARE(behaviour(came_back, came_told), expected);
		}
	}
}

void emulator_test::a_repaint_says_the_title_and_the_directory() {
	/*
	 * A client coming back to a kept shell may be a new one, Android
	 * having ended the last: the tab has no title then until the shell
	 * next sets one, and an editor's never. So the repaint says the last
	 * title and the last OSC 7 a program sent -- the title cut at a
	 * character when it is long, as the client cuts it, and a directory
	 * too long to keep not said at all, since half a path is another one.
	 */
	struct case_t {
		QByteArray stream;
		QString title;
		QString directory;
	};
	const QByteArray long_title = QByteArray(4095, 'a') + QByteArrayLiteral("\xc3\xa5\xc3\xa5");
	const QList<case_t> cases = {
		{ QByteArrayLiteral("\x1b]2;old\x07\x1b]0;vim: notes\x1b\\\x1b]7;file://h/old\x07\x1b]7;file://h/tmp\x1b\\"),
		  QStringLiteral("vim: notes"), QStringLiteral("file://h/tmp") },
		{ QByteArrayLiteral("plain"), QString(), QString() },
		{ QByteArrayLiteral("\x1b]2;") + long_title + QByteArrayLiteral("\x07"),
		  QString::fromUtf8(QByteArray(4095, 'a')), QString() },
		{ QByteArrayLiteral("\x1b]7;file://h/kept\x07\x1b]7;file://h/") + QByteArray(5000, 'd')
		          + QByteArrayLiteral("\x07"),
		  QString(), QStringLiteral("file://h/kept") },
	};
	for (const case_t &c : cases) {
		bssh_screen_model_t *server = bssh_screen_model_new(10, 40);
		QVERIFY(server);
		/* In pieces, as reads come: a string split across two feeds. */
		for (int at = 0; at < c.stream.size(); at += 7) {
			const QByteArray piece = c.stream.mid(at, 7);
			bssh_screen_model_feed(server, reinterpret_cast<const uint8_t *>(piece.constData()), size_t(piece.size()));
		}
		const size_t length = bssh_screen_model_repaint(server, nullptr, 0);
		QByteArray repaint(int(length), Qt::Uninitialized);
		bssh_screen_model_repaint(server, reinterpret_cast<uint8_t *>(repaint.data()), length);
		bssh_screen_model_free(server);
		/* Cut at a character, never inside one. */
		QStringDecoder utf8(QStringDecoder::Utf8);
		const QString decoded = utf8.decode(repaint);
		QVERIFY2(!utf8.hasError(), "the repaint is not UTF-8");

		bssh_emulator client(40, 10);
		QString title, directory;
		connect(&client, &bssh_emulator::title_changed, [&title](const QString &t) { title = t; });
		connect(&client, &bssh_emulator::working_directory_reported,
		        [&directory](const QString &url) { directory = url; });
		client.feed(repaint);
		QCOMPARE(title, c.title.left(1024));
		QCOMPARE(directory, c.directory);
	}
}

void emulator_test::a_repaint_keeps_the_screen_under_a_full_screen_program() {
	/*
	 * A client coming back while an editor is up is shown the editor -- and
	 * when the editor exits, the shell underneath: what the server's
	 * primary screen held, where the shell's cursor was, and which of its
	 * rows ran on from the row above -- the cursor short of the last text,
	 * as a shell's is under a status line. A client given only the repaint must
	 * leave the program onto the screen of one that saw the whole stream,
	 * whatever its own primary screen held before.
	 */
	const QByteArray stream = QByteArrayLiteral("$ ls\r\n\x1b[1;32mgreen\x1b[0m file\r\n") + QByteArray(55, 'L')
	                          + QByteArrayLiteral("\r\n$ vi\x1b[8;1Ha status line below\x1b[5;5H")
	                          + QByteArrayLiteral("\x1b[?1049h\x1b[2J\x1b[H~ editing\x1b[5;5Hhere");
	bssh_screen_model_t *server = bssh_screen_model_new(10, 40);
	QVERIFY(server);
	bssh_screen_model_feed(server, reinterpret_cast<const uint8_t *>(stream.constData()), size_t(stream.size()));
	QVERIFY(bssh_screen_model_alternate(server));
	const size_t length = bssh_screen_model_repaint(server, nullptr, 0);
	QByteArray repaint(int(length), Qt::Uninitialized);
	bssh_screen_model_repaint(server, reinterpret_cast<uint8_t *>(repaint.data()), length);

	bssh_emulator saw_it_all(40, 10);
	saw_it_all.feed(stream);
	bssh_emulator came_back(40, 10);
	came_back.feed(QByteArrayLiteral("what this client had before\r\n\x1b[44mblue\x1b[0m"));
	came_back.feed(repaint);

	/* The program's own screen first, as the existing test checks it. */
	QCOMPARE(came_back.screen().to_text(), saw_it_all.screen().to_text());

	/* Then the program exits, and the shell writes on. */
	const QByteArray after = QByteArrayLiteral("\x1b[?1049lafter");
	saw_it_all.feed(after);
	came_back.feed(after);
	QCOMPARE(came_back.screen().to_text(), saw_it_all.screen().to_text());
	for (int row = 0; row < 10; ++row) {
		QCOMPARE(came_back.row_is_continuation(row), saw_it_all.row_is_continuation(row));
		for (int col = 0; col < 40; ++col) {
			const bssh_cell_t &got = came_back.screen().cell(row, col);
			const bssh_cell_t &want = saw_it_all.screen().cell(row, col);
			QVERIFY2(got.ch == want.ch && got.attrs == want.attrs && got.width == want.width
			                 && got.fg.kind == want.fg.kind && got.fg.index == want.fg.index
			                 && got.bg.kind == want.bg.kind,
			         qPrintable(QStringLiteral("cell %1,%2").arg(row).arg(col)));
		}
	}
	bssh_screen_model_free(server);
}

void emulator_test::a_history_line_wider_than_the_terminal_is_wrapped_to_it() {
	/*
	 * A host's history line, pushed while the terminal was wider: 34 cells
	 * with a wide glyph across the 20th column, into 20 columns. Rows of 20
	 * at most, the glyph whole on the second, and the second continuing the
	 * first, so a copy reads one line.
	 */
	bssh_emulator terminal(20, 5);
	QList<bssh_screen_cell_t> cells;
	auto add = [&cells](char32_t ch, int width) {
		bssh_screen_cell_t cell;
		memset(&cell, 0, sizeof(cell));
		cell.chars[0] = uint32_t(ch);
		cell.width = uint8_t(width);
		cells.append(cell);
	};
	for (int i = 0; i < 19; ++i) add(U'a' + char32_t(i % 26), 1);
	add(U'\x4E2D', 2);
	for (int i = 0; i < 13; ++i) add(U'z', 1);
	QCOMPARE(cells.size(), 33); /* and 34 columns: the far half goes as the wire sends it, implied */
	terminal.push_history(cells.constData(), int(cells.size()), false);

	const bssh_scrollback &history = terminal.scrollback();
	QCOMPARE(history.count(), 2);
	QCOMPARE(history.line(0).size(), 19);
	QVERIFY(!history.is_continuation(0));
	QVERIFY(history.is_continuation(1));
	QCOMPARE(history.line(1).first().ch, U'\x4E2D');
	QCOMPARE(int(history.line(1).first().width), 2);
	QCOMPARE(history.line(1).size(), 15);
}

/*
 * Direct colour has three spellings: xterm's 38;2;r;g;b, the colon form
 * 38:2:r:g:b, and ITU T.416's own 38:2:id:r:g:b with the colour space id
 * usually empty. All three are the same colour (vterm-patch/0028; the
 * last was read with the empty id as red), for the background too, and
 * what follows the colon group is still read.
 */
void emulator_test::every_spelling_of_a_direct_colour_is_the_same_colour() {
	bssh_emulator emulator(20, 3);
	emulator.feed(QByteArrayLiteral("\x1b[38;2;10;20;30ma\x1b[0m"
	                                "\x1b[38:2:10:20:30;1mb\x1b[0m"
	                                "\x1b[38:2::10:20:30mc\x1b[0m"
	                                "\x1b[38:2:0:10:20:30;1md\x1b[0m"
	                                "\x1b[48:2::10:20:30me"));
	for (int col = 0; col < 5; ++col) {
		const bssh_cell_t &cell = emulator.screen().cell(0, col);
		const bssh_color_t &colour = col == 4 ? cell.bg : cell.fg;
		QCOMPARE(colour.kind, bssh_color_t::RGB);
		QCOMPARE(colour.rgb & 0xffffff, QRgb(0x0a141e));
	}
	QVERIFY(emulator.screen().cell(0, 1).attrs & bssh_cell_t::BOLD);
	QVERIFY(emulator.screen().cell(0, 3).attrs & bssh_cell_t::BOLD);
}

/*
 * SGR 4:2 to 4:5, 21, 58 and 59, and 8 (vterm-patch/0029): each reaches
 * the cell, and stays through what moves cells about -- a narrower screen
 * and back, which hands rows to libvterm's reflow and back, and a move to
 * another process. DECRQSS answers with the style and the colour, so a
 * program asking what the pen is gets it all. Erased cells after an
 * underline keep no colour: libvterm zeroes it, which reads as black.
 * The pen is reset and the line left before resizing, since a reflow
 * clears the cursor's line (vterm-patch/0021) with the pen as it is.
 */
void emulator_test::underline_styles_and_colours_reach_the_cell_and_stay() {
	bssh_emulator emulator(30, 3);
	emulator.feed(QByteArrayLiteral("\x1b[4:3;58:2::200:0:0mA\x1b[4:4;58;5;3mB\x1b[4:5;59mC\x1b[21mD"
	                                "\x1b[4mE\x1b[24;8mF\x1b[0mG\x1b[4;58;5;9m\x1b[K\x1b[0m\r\n"));

	const auto check = [](const bssh_emulator &e, const char *when) {
		const bssh_screen &screen = e.screen();
		struct want_t {
			bssh_cell_t::underline_t underline;
			bssh_color_t::kind_t kind;
			quint32 value;
			bool conceal;
		};
		const want_t want[] = {
			{ bssh_cell_t::UNDERLINE_CURLY, bssh_color_t::RGB, 0xc80000, false },
			{ bssh_cell_t::UNDERLINE_DOTTED, bssh_color_t::INDEXED, 3, false },
			{ bssh_cell_t::UNDERLINE_DASHED, bssh_color_t::DEFAULT, 0, false },
			{ bssh_cell_t::UNDERLINE_DOUBLE, bssh_color_t::DEFAULT, 0, false },
			{ bssh_cell_t::UNDERLINE_SINGLE, bssh_color_t::DEFAULT, 0, false },
			{ bssh_cell_t::UNDERLINE_NONE, bssh_color_t::DEFAULT, 0, true },
			{ bssh_cell_t::UNDERLINE_NONE, bssh_color_t::DEFAULT, 0, false },
		};
		for (int col = 0; col < 7; ++col) {
			const bssh_cell_t &cell = screen.cell(0, col);
			const QByteArray where = QByteArray(when) + " col " + QByteArray::number(col);
			QVERIFY2(cell.underline() == want[col].underline, where.constData());
			QVERIFY2(bool(cell.attrs & bssh_cell_t::UNDERLINE) == bool(want[col].underline), where.constData());
			const bssh_color_t colour = cell.underline_colour();
			QVERIFY2(colour.kind == want[col].kind, where.constData());
			if (colour.kind == bssh_color_t::RGB) QVERIFY2((colour.rgb & 0xffffff) == want[col].value, where.constData());
			if (colour.kind == bssh_color_t::INDEXED) QVERIFY2(colour.index == want[col].value, where.constData());
			QVERIFY2(bool(cell.style & bssh_cell_t::CONCEAL) == want[col].conceal, where.constData());
		}
		QVERIFY2(screen.cell(0, 20).underline_packed == 0, when);
	};
	check(emulator, "as fed");

	/* Two columns, so the line's head goes to the history and comes back
	 * from it: the path that hands cells back to libvterm. */
	emulator.resize(2, 3);
	emulator.resize(30, 3);
	check(emulator, "after a reflow");

	bssh_emulator copy(30, 3);
	QVERIFY(copy.import_state(emulator.export_state()));
	check(copy, "in another process");

	emulator.take_output();
	emulator.feed(QByteArrayLiteral("\x1b[0;4:3;58:2::1:2:3;8m\x1bP$qm\x1b\\"));
	const QByteArray reply = emulator.take_output();
	QVERIFY2(reply.contains("4:3") && reply.contains("58:2:1:2:3") && reply.contains(";8"), reply.constData());
}

/*
 * OSC 9 and OSC 777;notify (sec 7.0d). ConEmu's numbered commands under 9
 * (9;4 is its progress bar) are not messages, nor are 777's other
 * subcommands; a body may hold semicolons; control characters go and the
 * length is bounded, since this text reaches the notification shade; and
 * with the feature off, nothing is asked for.
 */
void emulator_test::a_program_can_ask_for_a_notification() {
	bssh_emulator emulator(20, 3);
	QSignalSpy spy(&emulator, &bssh_emulator::notification_requested);

	emulator.feed(QByteArrayLiteral("\x1b]9;build finished\x07"));
	emulator.feed(QByteArrayLiteral("\x1b]9;4;1;50\x07\x1b]9;9;\"C:\\\"\x07\x1b]9;12\x07"));
	emulator.feed(QByteArrayLiteral("\x1b]777;notify;make;done; 0 errors\x1b\\"));
	emulator.feed(QByteArrayLiteral("\x1b]777;precmd\x07\x1b]9;\x07"));
	/* libvterm drops a C0 inside the string itself; a C1 arrives as a
	 * character and is ours to remove -- CSI here, which, unlike NEL, no
	 * whitespace rule would take away by accident. */
	emulator.feed(QByteArrayLiteral("\x1b]9;a\tb\xc2\x9b" "c\x07"));
	emulator.feed("\x1b]9;" + QByteArray(5000, 'x') + "\x07");

	QCOMPARE(spy.size(), 4);
	QCOMPARE(spy.at(0).at(0).toString(), QString());
	QCOMPARE(spy.at(0).at(1).toString(), QStringLiteral("build finished"));
	QCOMPARE(spy.at(1).at(0).toString(), QStringLiteral("make"));
	QCOMPARE(spy.at(1).at(1).toString(), QStringLiteral("done; 0 errors"));
	QCOMPARE(spy.at(2).at(1).toString(), QStringLiteral("ab c"));
	QCOMPARE(spy.at(3).at(1).toString().size(), 500);

	QString error;
	bssh_emulator off(20, 3);
	off.set_features(bssh_term_features_t::from_spec(QStringLiteral("-notifications"), error));
	QSignalSpy off_spy(&off, &bssh_emulator::notification_requested);
	off.feed(QByteArrayLiteral("\x1b]9;build finished\x07"));
	QVERIFY(off_spy.isEmpty());
}

/*
 * DEC 2048, in-band resize (doc/terminal-standards.md): set, the size is
 * reported at once in the stream, CSI 48 ; rows ; cols ; height ; width t,
 * and at every change of it after -- in order with the output, where
 * SIGWINCH arrives whenever the signal does. DECRQM knows it; a reset and
 * the window-size switch take it away; it moves with the terminal.
 */
void emulator_test::in_band_resize_reports_in_the_stream() {
	bssh_emulator emulator(20, 4);
	emulator.set_cell_pixels(9, 20);
	emulator.take_output();

	emulator.feed(QByteArrayLiteral("\x1b[?2048$p"));
	QCOMPARE(emulator.take_output(), QByteArrayLiteral("\x1b[?2048;2$y"));

	emulator.feed(QByteArrayLiteral("\x1b[?2048h"));
	QCOMPARE(emulator.take_output(), QByteArrayLiteral("\x1b[48;4;20;80;180t"));
	emulator.feed(QByteArrayLiteral("\x1b[?2048$p"));
	QCOMPARE(emulator.take_output(), QByteArrayLiteral("\x1b[?2048;1$y"));

	emulator.resize(30, 5);
	QCOMPARE(emulator.take_output(), QByteArrayLiteral("\x1b[48;5;30;100;270t"));
	emulator.resize(30, 5);
	QCOMPARE(emulator.take_output(), QByteArray());

	bssh_emulator copy(30, 5);
	copy.set_cell_pixels(9, 20);
	QVERIFY(copy.import_state(emulator.export_state()));
	copy.take_output();
	copy.resize(31, 5);
	QCOMPARE(copy.take_output(), QByteArrayLiteral("\x1b[48;5;31;100;279t"));

	emulator.feed(QByteArrayLiteral("\x1b[?2048l"));
	emulator.resize(20, 4);
	QCOMPARE(emulator.take_output(), QByteArray());

	emulator.feed(QByteArrayLiteral("\x1b[?2048h\x1b" "c"));
	emulator.take_output();
	emulator.resize(25, 4);
	QCOMPARE(emulator.take_output(), QByteArray());

	QString error;
	bssh_emulator off(20, 4);
	off.set_features(bssh_term_features_t::from_spec(QStringLiteral("-window-size"), error));
	off.take_output();
	off.feed(QByteArrayLiteral("\x1b[?2048h\x1b[?2048$p"));
	QCOMPARE(off.take_output(), QByteArrayLiteral("\x1b[?2048;0$y"));
}

/*
 * OSC 133 (sec 7.0e): what a shell writes between A and B is marked as
 * prompt in its cells -- not the command typed after B, not the output
 * after C -- and SGR 0 inside a prompt does not end the mark, since
 * prompts reset their colours all the time. The marks go where the cells
 * go: through a reflow and the history and back, and to another process.
 * A reset ends a prompt left open.
 */
void emulator_test::a_shells_prompt_is_marked_in_its_cells() {
	bssh_emulator emulator(20, 3);
	emulator.feed(QByteArrayLiteral("\x1b]133;A\x07\x1b[32mme\x1b[0m$ \x1b]133;B\x07ls\r\n"
	                                "\x1b]133;C\x07out\r\n\x1b]133;D;0\x07"));
	const auto prompt = [](const bssh_emulator &e, int row, int col) {
		return bool(e.screen().cell(row, col).style & bssh_cell_t::PROMPT);
	};
	QVERIFY(prompt(emulator, 0, 0) && prompt(emulator, 0, 1));
	QVERIFY2(prompt(emulator, 0, 2), "SGR 0 ended the prompt");
	QVERIFY(!prompt(emulator, 0, 4));
	QVERIFY(!prompt(emulator, 1, 0));

	emulator.resize(2, 3);
	emulator.resize(20, 3);
	QVERIFY2(prompt(emulator, 0, 0) && !prompt(emulator, 0, 4), "the mark did not survive a reflow");

	bssh_emulator copy(20, 3);
	QVERIFY(copy.import_state(emulator.export_state()));
	QVERIFY(prompt(copy, 0, 0) && !prompt(copy, 0, 4));

	emulator.feed(QByteArrayLiteral("\x1b]133;A\x07\x1b" "cx"));
	QVERIFY2(!prompt(emulator, 0, 0), "a reset left the prompt open");
}

void emulator_test::sgr_sets_colour_and_attributes() {
	bssh_emulator emulator(20, 3);

	/* Bold + red foreground, then reset, then a plain cell. */
	emulator.feed(QByteArrayLiteral("\x1b[1;31mR\x1b[0mp"));

	const bssh_cell_t &red = emulator.screen().cell(0, 0);
	QVERIFY(red.attrs & bssh_cell_t::BOLD);
	QCOMPARE(red.fg.kind, bssh_color_t::INDEXED);
	QCOMPARE(int(red.fg.index), 1);

	const bssh_cell_t &plain = emulator.screen().cell(0, 1);
	QCOMPARE(plain.attrs, quint8(bssh_cell_t::NONE));

	/*
	 * The reset must restore DEFAULT, not "index 7 which looks white".
	 * A cell that remembers an explicit colour it was never given stops
	 * following the colour scheme (see bssh_color_t).
	 */
	QCOMPARE(plain.fg.kind, bssh_color_t::DEFAULT);
}

void emulator_test::wide_characters_take_two_cells() {
	bssh_emulator emulator(20, 3);

	emulator.feed(QString::fromUtf8("你好!").toUtf8());

	QCOMPARE(int(emulator.screen().cell(0, 0).width), 2);
	QCOMPARE(int(emulator.screen().cell(0, 1).width), 0);
	QCOMPARE(int(emulator.screen().cell(0, 2).width), 2);
	QCOMPARE(int(emulator.screen().cell(0, 4).width), 1);

	/* Two glyphs occupying four columns, then the exclamation mark. */
	QCOMPARE(row(emulator, 0), QString::fromUtf8("你好!"));
}

void emulator_test::utf8_split_across_chunks_still_composes() {
	bssh_emulator emulator(20, 3);

	/*
	 * A multi-byte character split between two reads is the normal case
	 * on a socket, not an edge case. Feeding the halves separately is
	 * exactly what broke the M1 naive view, which decoded each chunk on
	 * its own.
	 */
	const QByteArray utf8 = QString::fromUtf8("héllo").toUtf8();
	emulator.feed(utf8.left(2));
	emulator.feed(utf8.mid(2));

	QCOMPARE(row(emulator, 0), QString::fromUtf8("héllo"));
}

void emulator_test::device_status_report_produces_a_reply() {
	bssh_emulator emulator(20, 5);
	QSignalSpy spy(&emulator, &bssh_emulator::output_ready);

	emulator.feed(QByteArrayLiteral("\x1b[5;3H"));
	emulator.feed(QByteArrayLiteral("\x1b[6n")); /* report cursor position */

	QVERIFY(spy.count() > 0);

	/*
	 * A terminal that never answers this hangs any program that asks and
	 * waits -- which is most full-screen editors, during startup.
	 */
	QCOMPARE(emulator.take_output(), QByteArrayLiteral("\x1b[5;3R"));

	/* Drained, not duplicated on the next call. */
	QCOMPARE(emulator.take_output(), QByteArray());
}

void emulator_test::title_is_reported_from_osc() {
	bssh_emulator emulator(20, 5);
	QSignalSpy spy(&emulator, &bssh_emulator::title_changed);

	emulator.feed(QByteArrayLiteral("\x1b]0;user@host: ~\x07"));

	QCOMPARE(spy.count(), 1);
	QCOMPARE(spy.first().first().toString(), QStringLiteral("user@host: ~"));
}

/*
 * CSI 22 t pushes the title and CSI 23 t puts it back: what qtty does on
 * entry and exit, so the tab is labelled as before once the program has
 * gone. Ps 1 is the icon title alone, which is not kept here, so it must
 * pop nothing; a pop with nothing pushed changes nothing; the stack keeps
 * ten, as xterm's; and a pushed title survives a move to another process.
 */
void emulator_test::a_pushed_title_comes_back_when_popped() {
	bssh_emulator emulator(20, 5);
	QSignalSpy spy(&emulator, &bssh_emulator::title_changed);

	emulator.feed(QByteArrayLiteral("\x1b]2;shell\x07\x1b[22;2t\x1b]2;program\x07"));
	QCOMPARE(spy.last().first().toString(), QStringLiteral("program"));

	bssh_emulator copy(20, 5);
	QVERIFY(copy.import_state(emulator.export_state()));
	QSignalSpy copy_spy(&copy, &bssh_emulator::title_changed);

	emulator.feed(QByteArrayLiteral("\x1b[23;1t"));
	QCOMPARE(spy.last().first().toString(), QStringLiteral("program"));
	emulator.feed(QByteArrayLiteral("\x1b[23;2t"));
	QCOMPARE(spy.last().first().toString(), QStringLiteral("shell"));
	const int count = spy.count();
	emulator.feed(QByteArrayLiteral("\x1b[23t"));
	QCOMPARE(spy.count(), count);

	copy.feed(QByteArrayLiteral("\x1b[23t"));
	QVERIFY(!copy_spy.isEmpty());
	QCOMPARE(copy_spy.last().first().toString(), QStringLiteral("shell"));

	bssh_emulator deep(20, 5);
	QSignalSpy deep_spy(&deep, &bssh_emulator::title_changed);
	for (int i = 0; i < 12; ++i) {
		deep.feed(QByteArrayLiteral("\x1b]2;t") + QByteArray::number(i) + QByteArrayLiteral("\x07\x1b[22t"));
	}
	for (int i = 0; i < 12; ++i) deep.feed(QByteArrayLiteral("\x1b[23t"));
	QCOMPARE(deep_spy.last().first().toString(), QStringLiteral("t2"));
}

/*
 * A glyph in the LAST column survives the canonical erase, and that is
 * correct rather than a defect. Pinned because it looks exactly like a
 * bug on screen and the obvious fix would break conformance.
 *
 * Seen on a phone: eight characters typed at a local shell, backspace
 * held until they were gone, and one of them left sitting at the right
 * edge of the line -- surviving the shell redrawing the line and fresh
 * output scrolling past below it.
 *
 * The mechanism, from the vendored library rather than from reasoning
 * about the spec. libvterm's own t/20state_wrapping.test pins that
 * after a glyph is written into the 80th column the cursor still
 * reports `0,79`: the wrap is PENDING, held in an `at_phantom` flag,
 * and the cursor has not left the last column. `on_control` ends with
 * `updatecursor(state, &oldpos, 1)`, so BS is an explicit cursor move
 * and cancels that flag -- which upstream's last case calls "phantom
 * cancelled by explicit cursor move". So BS from the last column lands
 * on N-2, the space rewrites N-2, and nothing the sequence does can
 * reach N-1 again.
 *
 * `\b \b` is therefore incapable of erasing the last column on any
 * terminal that follows this model, xterm included.
 *
 * WHY IT IS RARELY SEEN, which is the part that decides whether this is
 * worth chasing: a line editor with terminfo emits `\b ESC[K` instead,
 * and clear-to-end-of-line takes the last column with it. sec 12.3's
 * pty test records the same shell emitting `\b ESC[K` with TERM=xterm
 * and falling back to the canonical `\b \b` with TERM unset. Android
 * ships no terminfo database, so the local shell there gets the
 * fallback and the artifact is visible.
 *
 * That is a question about what the app gives a LOCAL shell on Android,
 * not about this emulator, and it is recorded in project.md rather than
 * answered here.
 */
void emulator_test::the_last_column_survives_the_canonical_erase() {
	/*
	 * A 7-character prompt in 20 columns, so fill=13 puts the last
	 * character in column 19 and 11 and 12 do not. The two that do not
	 * are the control: without them a clean erase everywhere and a
	 * broken erase everywhere are the same result.
	 */
	struct { int fill; int survivors; } cases[] = {
		{ 11, 0 }, { 12, 0 }, { 13, 1 },
	};

	for (const auto &one : cases) {
		bssh_emulator emulator(20, 5);
		emulator.feed(QByteArrayLiteral("READY> "));
		emulator.feed(QByteArray(one.fill, 'z'));

		for (int i = 0; i < one.fill; ++i)
			emulator.feed(QByteArrayLiteral("\b \b"));

		const QString left = row(emulator, 0);
		QCOMPARE(left.count(QLatin1Char('z')), one.survivors);
		QVERIFY2(left.startsWith(QStringLiteral("READY>")),
		          qPrintable(QStringLiteral("the erase ate into the prompt: \"%1\"")
		                             .arg(left)));
	}
}

void emulator_test::resize_keeps_existing_text() {
	bssh_emulator emulator(20, 5);
	emulator.feed(QByteArrayLiteral("stays"));

	emulator.resize(10, 3);

	QCOMPARE(emulator.screen().cols(), 10);
	QCOMPARE(emulator.screen().rows(), 3);
	QCOMPARE(row(emulator, 0), QStringLiteral("stays"));
}

/*
 * The Fold's cover screen turned to landscape with the full built-in
 * keyboard up: the grid went from 49x40 to 120x2 and back, and afterwards
 * the shell's prompt was gone, neither on screen nor in the scrollback.
 * This asks the emulator's half of that: a prompt on the top row with the
 * cursor after it must survive the round trip, so that what is left to
 * explain is what the shell did on SIGWINCH.
 */
void emulator_test::a_rotation_and_back_keeps_the_prompt() {
	bssh_emulator emulator(49, 40);
	emulator.feed(QByteArrayLiteral(":/data/data/se.vibes.beerssh/files $ "));

	emulator.resize(120, 2);
	QCOMPARE(row(emulator, 0), QStringLiteral(":/data/data/se.vibes.beerssh/files $"));

	emulator.resize(49, 40);
	QCOMPARE(row(emulator, 0), QStringLiteral(":/data/data/se.vibes.beerssh/files $"));
	QCOMPARE(emulator.screen().cursor_row(), 0);
}

void emulator_test::scrolled_lines_enter_the_scrollback() {
	bssh_emulator emulator(20, 3);
	QSignalSpy spy(&emulator, &bssh_emulator::scrollback_changed);

	QCOMPARE(emulator.scrollback().count(), 0);

	emulator.feed(QByteArrayLiteral("one\r\ntwo\r\nthree\r\nfour\r\nfive"));

	/* Two lines pushed off the top of a three-row screen. */
	QCOMPARE(emulator.scrollback().count(), 2);
	QVERIFY(spy.count() >= 2);

	/* Oldest first, and the text is intact. */
	const QList<bssh_cell_t> &oldest = emulator.scrollback().line(0);
	QCOMPARE(QString::fromUcs4(&oldest.at(0).ch, 1), QStringLiteral("o"));
	QCOMPARE(QString::fromUcs4(&oldest.at(1).ch, 1), QStringLiteral("n"));
	QCOMPARE(QString::fromUcs4(&oldest.at(2).ch, 1), QStringLiteral("e"));
}

void emulator_test::a_row_scrolled_off_before_its_damage_is_flushed_is_still_intact() {
	bssh_emulator emulator(20, 3);

	/*
	 * The scrollback is taken from the MIRROR, and the mirror is only as
	 * current as the last damage flush. Damage is merged per ROW, so a
	 * row stays pending until something touches a different row -- which
	 * means a scroll that happens while the TOP row is the pending one
	 * reads a row the mirror has not been told about yet.
	 *
	 * Ordinary output never hits this: writing has moved down the screen
	 * long before the scroll, so row 0 was flushed ages ago. Writing to
	 * row 0 and scrolling immediately is the case that does.
	 */
	emulator.feed(QByteArrayLiteral("HELLO\x1b[S"));

	/* A second line, so the first has been trimmed (bssh_scrollback::push). */
	emulator.feed(QByteArrayLiteral("\x1b[S"));
	QCOMPARE(emulator.scrollback().count(), 2);

	const QList<bssh_cell_t> &pushed = emulator.scrollback().line(0);
	QString text;
	for (const bssh_cell_t &cell : pushed) text += QString::fromUcs4(&cell.ch, 1);

	QCOMPARE(text, QStringLiteral("HELLO"));
}

void emulator_test::scrollback_is_capped() {
	bssh_emulator emulator(20, 2);
	emulator.set_scrollback_lines(3);

	for (int i = 0; i < 20; ++i) {
		emulator.feed(QByteArray::number(i) + QByteArrayLiteral("\r\n"));
	}

	/*
	 * A terminal left on a chatty log is the normal case. Without the cap
	 * this list grows for as long as the session lives, which on a phone
	 * is the difference between working and being killed.
	 */
	QCOMPARE(emulator.scrollback().count(), 3);

	/* The cap keeps the NEWEST lines, not the first three ever seen. */
	const QList<bssh_cell_t> &newest = emulator.scrollback().line(2);
	QCOMPARE(QString::fromUcs4(&newest.at(0).ch, 1), QStringLiteral("1"));
}

void emulator_test::scrollback_keeps_colour() {
	bssh_emulator emulator(20, 2);

	emulator.feed(QByteArrayLiteral("\x1b[31mred\x1b[0m\r\na\r\nb"));

	QVERIFY(emulator.scrollback().count() >= 1);

	/*
	 * Cells, not text: scrolled-back output that loses its colours is
	 * scrolled-back output nobody can read a log in.
	 */
	const bssh_cell_t &cell = emulator.scrollback().line(0).at(0);
	QCOMPARE(cell.fg.kind, bssh_color_t::INDEXED);
	QCOMPARE(int(cell.fg.index), 1);
}

void emulator_test::alternate_screen_does_not_pollute_the_scrollback() {
	bssh_emulator emulator(20, 3);

	emulator.feed(QByteArrayLiteral("keep\r\nthis\r\nhistory\r\nplease"));
	const int before = emulator.scrollback().count();
	QVERIFY(before > 0);

	/*
	 * The alternate screen is what vim and less run on, and its scrolling
	 * must not end up in history -- otherwise quitting an editor leaves
	 * the scrollback full of its screen redraws.
	 */
	emulator.feed(QByteArrayLiteral("\x1b[?1049h"));
	emulator.feed(QByteArrayLiteral("a\r\nb\r\nc\r\nd\r\ne\r\nf"));
	emulator.feed(QByteArrayLiteral("\x1b[?1049l"));

	QCOMPARE(emulator.scrollback().count(), before);
}

void emulator_test::synchronised_output_holds_the_repaint() {
	/* Wide enough that the test string does not wrap: a wrapped line puts
	 * a newline through the middle of it, and the assertion would fail on
	 * the screen's width rather than on the behaviour under test. */
	bssh_emulator emulator(40, 5);
	QSignalSpy damaged(&emulator, &bssh_emulator::damaged);

	emulator.feed(QByteArrayLiteral("before"));
	QVERIFY(damaged.count() > 0);
	damaged.clear();

	/* DEC 2026 on: the remote is rewriting the screen. */
	emulator.feed(QByteArrayLiteral("\x1b[?2026h"));
	QVERIFY(emulator.synchronised_output());

	emulator.feed(QByteArrayLiteral("\x1b[2J\x1b[Hhalf a frame"));
	emulator.feed(QByteArrayLiteral(" and the rest"));

	/*
	 * Nothing painted yet -- that is the whole point. Painting here is
	 * exactly the torn frame the mode exists to prevent.
	 */
	QCOMPARE(damaged.count(), 0);

	emulator.feed(QByteArrayLiteral("\x1b[?2026l"));
	QVERIFY(!emulator.synchronised_output());

	/* One repaint for the whole frame, not one per write. */
	QCOMPARE(damaged.count(), 1);
	QVERIFY(emulator.screen().to_text().contains(QStringLiteral("half a frame and the rest")));
}

/* Every rows_damaged() since the spy was cleared, as one range. */
static QPair<int, int> damaged_rows(const QSignalSpy &spy) {
	int first = INT_MAX;
	int last = -1;
	for (const QList<QVariant> &call : spy) {
		first = qMin(first, call.at(0).toInt());
		last = qMax(last, call.at(1).toInt());
	}
	return qMakePair(first, last);
}

void emulator_test::damage_names_the_rows_it_touched() {
	/*
	 * A view repaints only the rows this names (project.md sec 9.5a), so
	 * a row it leaves out keeps what it showed before: a character typed
	 * and never drawn, or a cursor drawn in two places.
	 */
	bssh_emulator emulator(20, 10);
	QSignalSpy rows(&emulator, &bssh_emulator::rows_damaged);

	emulator.feed(QByteArrayLiteral("\x1b[3;1H"));
	rows.clear();

	/* Text on row 2, and the cursor moving along it. */
	emulator.feed(QByteArrayLiteral("ab"));
	QCOMPARE(damaged_rows(rows), qMakePair(2, 2));

	/* The cursor moving down names the row it LEFT as well, or the old
	 * cursor stays drawn there. */
	rows.clear();
	emulator.feed(QByteArrayLiteral("\x1b[6;1H"));
	QCOMPARE(damaged_rows(rows), qMakePair(2, 5));

	/* Held across synchronised output, and released as the union. */
	rows.clear();
	emulator.feed(QByteArrayLiteral("\x1b[?2026h\x1b[1;1Hx\x1b[9;1Hy"));
	QCOMPARE(rows.count(), 0);
	emulator.feed(QByteArrayLiteral("\x1b[?2026l"));
	QCOMPARE(rows.count(), 1);
	QCOMPARE(damaged_rows(rows), qMakePair(0, 8));

	/* What is not a run of rows reports all of them. */
	rows.clear();
	emulator.reset_modes();
	QVERIFY(damaged_rows(rows).first <= 0);
	QVERIFY(damaged_rows(rows).second >= 9);
}

void emulator_test::synchronised_output_releases_itself_if_abandoned() {
	bssh_emulator emulator(20, 5);
	QSignalSpy damaged(&emulator, &bssh_emulator::damaged);

	emulator.feed(QByteArrayLiteral("\x1b[?2026h"));
	emulator.feed(QByteArrayLiteral("stuck?"));
	QCOMPARE(damaged.count(), 0);

	/*
	 * The remote never sends the closing sequence -- it crashed, or the
	 * connection dropped mid-frame. Without a timeout the display would
	 * be frozen for the rest of the session, which is a worse failure
	 * than the tearing this mode prevents.
	 *
	 * Waited for rather than slept: a fixed 250 ms gave the 150 ms timer
	 * 100 ms of slack, and a busy macOS runner took more (d35c29a).
	 */
	QTRY_VERIFY_WITH_TIMEOUT(!emulator.synchronised_output(), 5000);
	QCOMPARE(damaged.count(), 1);
	QVERIFY(emulator.screen().to_text().contains(QStringLiteral("stuck?")));
}

void emulator_test::osc8_marks_cells_with_a_link() {
	bssh_emulator emulator(40, 5);

	emulator.feed(QByteArrayLiteral("see \x1b]8;;https://example.com/x\x07"
	                                 "this link\x1b]8;;\x07 and after"));

	QCOMPARE(row(emulator, 0), QStringLiteral("see this link and after"));

	/* The four cells before the link are plain. */
	QCOMPARE(int(emulator.screen().cell(0, 0).link), 0);

	/* "this link" carries a link id, and the id resolves to the URI. */
	const quint16 id = emulator.screen().cell(0, 4).link;
	QVERIFY(id != 0);
	QCOMPARE(emulator.link_uri(id), QStringLiteral("https://example.com/x"));
	QCOMPARE(emulator.screen().cell(0, 12).link, id);

	/*
	 * And the text after the closing sequence is NOT part of it. A link
	 * that swallows the rest of the line is the failure mode here, and it
	 * looks fine until someone clicks the wrong word.
	 */
	QCOMPARE(int(emulator.screen().cell(0, 14).link), 0);
	QCOMPARE(int(emulator.screen().cell(0, 20).link), 0);
}

void emulator_test::the_hyperlink_table_is_bounded_and_a_reset_empties_it() {
	/*
	 * BSSH_MAX_LINK_CHARS bounds ONE uri and the id wrap bounds the count
	 * at 65535. The product is not a bound anybody would choose: about
	 * 536 MB, kept for the life of the session, because `links` was never
	 * cleared -- not by the reset that clears every other piece of state
	 * this file owns.
	 *
	 * The per-uri cap landed earlier tonight and its own message said
	 * "65535 times that is not a limit" about the cap it replaced, then
	 * left the aggregate exactly where it was. This is that half.
	 */
	bssh_emulator emulator(40, 5);

	const QByteArray uri(2048, 'a');

	/* Comfortably past the budget: 8000 x 2048 chars is ~32 MB of
	 * QChar, four times BSSH_MAX_LINK_BYTES. */
	for (int i = 0; i < 8000; ++i) {
		emulator.feed(QByteArrayLiteral("\x1b]8;;https://example.com/") + uri
		               + QByteArrayLiteral("\x07x\x1b]8;;\x07"));
	}

	const qint64 held = qint64(emulator.link_count()) * 2048 * 2;
	QVERIFY2(held <= BSSH_MAX_LINK_BYTES * 2,
	          qPrintable(QStringLiteral("the table holds about %1 bytes of uri")
	                             .arg(held)));

	/*
	 * And it still WORKS: the most recent link resolves, so the bound is
	 * dropping old entries rather than refusing to store anything.
	 */
	emulator.feed(QByteArrayLiteral("\x1b[H"));   /* 8000 lines of output have scrolled */
	emulator.feed(QByteArrayLiteral("\x1b]8;;https://recent.example/\x07"
	                                 "here\x1b]8;;\x07"));
	const quint16 id = emulator.screen().cell(0, 0).link;
	QVERIFY(id != 0);
	QCOMPARE(emulator.link_uri(id), QStringLiteral("https://recent.example/"));

	/*
	 * A reset drops them, like every other piece of state this file owns.
	 * The screen the links were anchored to is gone, so keeping the uris
	 * keeps the one thing nothing can reach.
	 */
	/*
	 * \033c, not \x1bc: a hex escape eats as many digits as it can, so
	 * \x1bc is the single value 0x1bc rather than ESC followed by c.
	 * The RIS test at the top of this file uses octal for the same
	 * reason -- and this one fed garbage and reported the reset as not
	 * clearing anything.
	 */
	emulator.feed(QByteArrayLiteral("\033c"));
	QCOMPARE(emulator.link_count(), 0);
}

void emulator_test::a_bare_kitty_push_and_pop_take_their_defaults() {
	/*
	 * CSI > u with no flags pushes 0 and CSI < u with no count pops one:
	 * the specification's defaults. libvterm hands a missing argument
	 * over as a large number, which read as one pushed every flag -- Ctrl+C
	 * then sent as an escape, never a SIGINT -- and popped the stack bare.
	 */
	bssh_emulator emulator(80, 24);
	emulator.feed(QByteArrayLiteral("\x1b[>u"));
	QCOMPARE(emulator.kitty_stack_depth(), 2);
	QCOMPARE(emulator.kitty_keyboard_flags(), 0);
	emulator.feed(QByteArrayLiteral("\x1b[>1u\x1b[>3u\x1b[<u"));
	QCOMPARE(emulator.kitty_stack_depth(), 3);
	QCOMPARE(emulator.kitty_keyboard_flags(), 1);
	emulator.feed(QByteArrayLiteral("\x1b[=u"));
	QCOMPARE(emulator.kitty_keyboard_flags(), 0);
	emulator.feed(QByteArrayLiteral("\x1b[=5;u"));
	QCOMPARE(emulator.kitty_keyboard_flags(), 5);
}

void emulator_test::the_kitty_flags_stack_is_bounded() {
	/*
	 * CSI > flags u pushes a kitty keyboard mode. The pop beside it is
	 * guarded so the stack never empties, and the set writes in place --
	 * the PUSH had no bound at all, and the stack is cleared only by a
	 * reset. Five bytes on the wire per entry, held for the life of the
	 * session, with the remote deciding how many.
	 *
	 * That is the shape this file bounds everywhere else: the title
	 * buffer, OSC 52, the DCS and APC payloads, the hyperlink URIs. Its
	 * own words for it -- "accumulating them without a bound of our own
	 * would put the cap back where it started: the remote decides how
	 * much memory this costs".
	 */
	bssh_emulator emulator(40, 5);

	/* One entry to begin with, which is the base the pop refuses to
	 * remove. */
	QCOMPARE(emulator.kitty_stack_depth(), 1);

	for (int i = 0; i < 5000; ++i) {
		emulator.feed(QByteArrayLiteral("\x1b[>1u"));
	}

	QVERIFY2(emulator.kitty_stack_depth() <= BSSH_MAX_KITTY_STACK,
	          qPrintable(QStringLiteral("the stack grew to %1 entries")
	                             .arg(emulator.kitty_stack_depth())));

	/*
	 * And popping past the bottom still lands on the base rather than on
	 * whatever eviction left behind -- which is why the cap drops the
	 * entry ABOVE the base rather than the base itself.
	 */
	for (int i = 0; i < 5000; ++i) {
		emulator.feed(QByteArrayLiteral("\x1b[<1u"));
	}

	QCOMPARE(emulator.kitty_stack_depth(), 1);
	QCOMPARE(emulator.kitty_keyboard_flags(), 0);

	/* An ordinary push and pop still round-trips, so this is a check on
	 * the bound and not on the protocol having been switched off. */
	emulator.feed(QByteArrayLiteral("\x1b[>1u"));
	QCOMPARE(emulator.kitty_keyboard_flags(), 1);
	emulator.feed(QByteArrayLiteral("\x1b[<1u"));
	QCOMPARE(emulator.kitty_keyboard_flags(), 0);
}

void emulator_test::erase_saved_lines_actually_empties_the_scrollback() {
	/*
	 * CSI 3 J is what `clear` sends as its E3 capability, after homing
	 * the cursor and erasing the screen. The callback for it was declared
	 * in the table and left null, so the sequence arrived and nothing
	 * happened: measured at 16 scrollback lines before and 16 after, for
	 * the bare sequence and for the whole of what `clear` sends.
	 *
	 * A terminal that keeps the history through `clear` is not a cosmetic
	 * problem: running it before pasting something private is exactly
	 * what people do.
	 */
	bssh_emulator emulator(40, 5);

	for (int i = 0; i < 20; ++i) {
		emulator.feed(QByteArrayLiteral("line") + QByteArray::number(i)
		               + QByteArrayLiteral("\r\n"));
	}
	const int filled = emulator.scrollback().count();
	QVERIFY2(filled > 0, "the fixture built no history, so this proves nothing");

	const qint64 base_before = emulator.scrollback().base();

	/*
	 * Erasing the SCREEN is not erasing the history, and a fix that
	 * cleared on any ED would take the scrollback away from every
	 * full-screen program that repaints with CSI 2 J.
	 */
	emulator.feed(QByteArrayLiteral("\x1b[2J"));
	QCOMPARE(emulator.scrollback().count(), filled);

	emulator.feed(QByteArrayLiteral("\x1b[3J"));
	QCOMPARE(emulator.scrollback().count(), 0);

	/*
	 * And the names go with them. bssh_scrollback::clear advances the
	 * base by what it dropped, so a selection anchored in the erased
	 * history fails to find its line rather than finding a different one
	 * under the same name.
	 */
	QCOMPARE(emulator.scrollback().base(), base_before + filled);
}

void emulator_test::an_enormous_link_is_dropped_whole_and_shown_short() {
	/*
	 * The link ids wrap at 65535 and the comment beside them said the
	 * allocation was therefore bounded. It bounded the COUNT. Each entry
	 * is a URI straight from the remote, `links` is never cleared, and
	 * the only thing limiting one of them was the OSC payload cap -- so
	 * 65535 times that was the real bound, which is not one.
	 */
	bssh_emulator emulator(40, 5);

	const QByteArray huge(200 * 1024, 'a');
	emulator.feed(QByteArrayLiteral("\x1b]8;;https://example.com/") + huge +
	               QByteArrayLiteral("\x07") + QByteArrayLiteral("text") +
	               QByteArrayLiteral("\x1b]8;;\x07"));

	/*
	 * No link at all, rather than a shortened one. Half a URI is a
	 * DIFFERENT address and this one is offered to a browser, so the
	 * refusal has to be total -- the same call the clipboard cap makes,
	 * and the opposite of the title's, which truncates because nothing
	 * executes a label.
	 */
	QCOMPARE(int(emulator.screen().cell(0, 0).link), 0);

	/*
	 * And a link that was already open is CLOSED by the refusal, not left
	 * standing. Returning with it open would attribute the text after it
	 * to the PREVIOUS address -- a refusal turned into a wrong
	 * destination, which is the outcome all of this exists to avoid.
	 */
	bssh_emulator second(40, 5);
	second.feed(QByteArrayLiteral("\x1b]8;;https://first.example/\x07"));
	second.feed(QByteArrayLiteral("\x1b]8;;https://second.example/") + huge +
	             QByteArrayLiteral("\x07"));
	second.feed(QByteArrayLiteral("after"));

	QCOMPARE(int(second.screen().cell(0, 0).link), 0);

	/* An ordinary address is untouched by any of it. */
	bssh_emulator ordinary(40, 5);
	ordinary.feed(QByteArrayLiteral("\x1b]8;;https://example.com/x\x07"
	                                 "ok\x1b]8;;\x07"));
	const quint16 id = ordinary.screen().cell(0, 0).link;
	QVERIFY(id != 0);
	QCOMPARE(ordinary.link_uri(id), QStringLiteral("https://example.com/x"));

	/*
	 * The other half: what is SHOWN when the user is asked whether to
	 * open one. Put in verbatim, a 2083-character address -- which the
	 * convention asks emulators to support -- makes a dialog 14,211
	 * pixels wide on an 800-pixel screen, so the box that exists for
	 * reading an address stops being able to show one.
	 */
	const QString host = QStringLiteral("https://good.example/");
	const QString tail = QStringLiteral("/final-name.tar.gz");
	const QString long_uri = host + QString(2000, QLatin1Char('a')) + tail;

	const QString shown = bssh_uri_for_prompt(long_uri, BSSH_URI_PROMPT_CHARS);

	QCOMPARE(shown.size(), BSSH_URI_PROMPT_CHARS);

	/*
	 * Elided in the MIDDLE: the scheme and host say who is being talked
	 * to and the tail says what is being fetched. Eliding at the end
	 * would hide the tail; eliding at the start would hide the HOST,
	 * which is the most important thing on the screen at that moment.
	 */
	QVERIFY2(shown.startsWith(host), qPrintable(shown));
	QVERIFY2(shown.endsWith(tail), qPrintable(shown));

	/* An address short enough to read is passed through untouched. */
	const QString plain = QStringLiteral("https://example.com/a/b");
	QCOMPARE(bssh_uri_for_prompt(plain, BSSH_URI_PROMPT_CHARS), plain);
}

void emulator_test::osc8_survives_a_wrap_and_ends_where_told() {
	/* Narrow enough that the link text wraps to the next row. */
	bssh_emulator emulator(10, 5);

	emulator.feed(QByteArrayLiteral("\x1b]8;;https://example.com\x07"
	                                 "aaaaaaaaaabbbb\x1b]8;;\x07"));

	const quint16 id = emulator.screen().cell(0, 0).link;
	QVERIFY(id != 0);

	/* The wrapped remainder belongs to the same link, not to nothing. */
	QCOMPARE(emulator.screen().cell(1, 0).link, id);
	QCOMPARE(emulator.screen().cell(1, 3).link, id);

	/* But not the cells past where it ended. */
	QCOMPARE(int(emulator.screen().cell(1, 5).link), 0);
	QCOMPARE(emulator.link_uri(id), QStringLiteral("https://example.com"));

	/* An unknown id resolves to nothing rather than to a stale URL. */
	QCOMPARE(emulator.link_uri(9999), QString());
}

void emulator_test::the_remote_may_ask_for_the_clipboard_and_is_sent_only_an_answer() {
	bssh_emulator emulator(80, 24);
	QSignalSpy asked(&emulator, &bssh_emulator::clipboard_write_requested);

	/* OSC 52 ; c ; base64("hello") ST */
	emulator.feed(QByteArrayLiteral("\x1b]52;c;aGVsbG8=\x1b\\"));

	QCOMPARE(asked.count(), 1);
	QCOMPARE(asked.at(0).at(0).toString(), QStringLiteral("hello"));

	/*
	 * A REQUEST, not an instruction: the emulator reports what was asked
	 * for and the window decides, because whether this host is trusted is
	 * a setting the emulator does not have (sec 7.1).
	 */

	/*
	 * The read query sends NOTHING back by itself. "OSC 52 ; c ; ?" asks
	 * the terminal to transmit the local clipboard to the remote, an
	 * exfiltration channel for whatever the user last copied; the emulator
	 * only says it was asked, and the window puts the question (sec 7.1).
	 */
	QSignalSpy read(&emulator, &bssh_emulator::clipboard_read_requested);
	emulator.take_output();
	emulator.feed(QByteArrayLiteral("\x1b]52;c;?\x1b\\"));

	QCOMPARE(asked.count(), 1);
	QCOMPARE(read.count(), 1);
	QCOMPARE(read.at(0).at(0).value<char>(), 'c');
	QVERIFY2(emulator.take_output().isEmpty(),
	         "a clipboard read query must send nothing back by itself");

	/* The primary selection is asked for by its own letter. */
	emulator.feed(QByteArrayLiteral("\x1b]52;p;?\x07"));
	QCOMPARE(read.count(), 2);
	QCOMPARE(read.at(1).at(0).value<char>(), 'p');

	/* An answer is the text in base64, whole, UTF-8 beyond ASCII included. */
	emulator.answer_clipboard_read('c', QStringLiteral("h\u00e9llo \u2713"));
	QCOMPARE(emulator.take_output(),
	         QByteArray("\x1b]52;c;" + QStringLiteral("h\u00e9llo \u2713").toUtf8().toBase64() + "\x1b\\"));

	/* Without OSC 52 at all, nobody is even told of a query. */
	bssh_term_features_t without;
	without.set(bssh_term_features_t::CLIPBOARD_WRITE, false);
	emulator.set_features(without);
	emulator.feed(QByteArrayLiteral("\x1b]52;c;?\x1b\\"));
	QCOMPARE(read.count(), 2);
	QVERIFY(emulator.take_output().isEmpty());
	emulator.set_features(bssh_term_features_t());

	/*
	 * A payload too large to be a yank is dropped rather than decoded:
	 * the bytes are attacker-controlled, and without a cap a host can
	 * spend the terminal's memory for the price of writing to a socket.
	 */
	QByteArray huge = QByteArrayLiteral("\x1b]52;c;");
	huge += QByteArray(200 * 1024, 'A');       /* ~150 KB once decoded */
	huge += QByteArrayLiteral("\x1b\\");
	emulator.feed(huge);

	/*
	 * Dropped whole, not truncated. libvterm decodes into a fixed buffer
	 * and hands it over in pieces as that buffer fills, so an oversized
	 * payload arrives as several fragments rather than being refused --
	 * and half a clipboard is not a smaller version of what was asked
	 * for, it is a different string that someone might paste somewhere.
	 */
	QCOMPARE(asked.count(), 1);
}

void emulator_test::scrolling_moves_the_grid_without_losing_anything() {
	/*
	 * A scroll used to be handled by re-reading the whole destination out
	 * of libvterm, which was correct and cost a full-screen copy per
	 * scrolled line: plain scrolling output ran at 0.2 MB/s while a
	 * full-screen TUI repaint managed 21. The mirror moves its own rows
	 * now, so this checks the move keeps what the copy kept.
	 */
	bssh_emulator emulator(20, 4);

	for (int i = 1; i <= 6; ++i) {
		emulator.feed(QByteArrayLiteral("line ") + QByteArray::number(i) +
		               QByteArrayLiteral("\r\n"));
	}

	/* Six lines through a four-row screen: the last four survive, in order. */
	const QStringList rows = emulator.screen().to_text().split(QLatin1Char('\n'));
	QCOMPARE(rows.value(0).trimmed(), QStringLiteral("line 4"));
	QCOMPARE(rows.value(1).trimmed(), QStringLiteral("line 5"));
	QCOMPARE(rows.value(2).trimmed(), QStringLiteral("line 6"));

	/* And the ones that fell off are in the scrollback, in order. */
	QVERIFY(emulator.scrollback().count() >= 3);

	/*
	 * A double-width glyph scrolled up the screen. The old path advanced
	 * cell by cell precisely so a continuation cell would not be
	 * overwritten with a blank (sec 9.3); a row move has to preserve the
	 * same markers, or a CJK character survives a scroll as a stray half.
	 */
	bssh_emulator wide(10, 4);
	wide.feed(QByteArrayLiteral("a\r\n"));
	wide.feed(QByteArrayLiteral("\xe4\xb8\xad\xe6\x96\x87\r\n"));   /* U+4E2D U+6587 */
	wide.feed(QByteArrayLiteral("b\r\n"));
	wide.feed(QByteArrayLiteral("c\r\n"));   /* one scroll: the CJK row MOVES up */

	const bssh_cell_t first = wide.screen().cell(0, 0);
	const bssh_cell_t second = wide.screen().cell(0, 1);

	QCOMPARE(first.ch, U'中');
	QCOMPARE(int(first.width), 2);
	QVERIFY2(second.width == 0, "the continuation cell must survive a scroll");
}

void emulator_test::a_write_is_on_the_screen_when_it_returns() {
	/*
	 * Damage is merged per row rather than per cell, which means libvterm
	 * holds a row until something asks for it -- so feed() flushes, and
	 * without that the tail of every write would sit invisible until the
	 * next one arrived. On a shell prompt, which is a write with no
	 * trailing newline and then silence, "the next one" is whenever the
	 * user next types.
	 */
	bssh_emulator emulator(20, 4);
	emulator.feed(QByteArrayLiteral("$ "));

	QCOMPARE(emulator.screen().to_text().split(QLatin1Char('\n')).value(0), QStringLiteral("$"));

	/*
	 * And the same across a scroll, which is where the merging is not
	 * merely deferred but ordered: a row printed just before a scroll is
	 * still owed when the scroll arrives, so it has to be delivered while
	 * it still describes the grid. Reading it back afterwards yields the
	 * row that scrolled INTO those coordinates -- the text is not lost,
	 * it is replaced by its neighbour, which no blank-screen check finds.
	 */
	bssh_emulator scrolled(20, 3);
	scrolled.feed(QByteArrayLiteral("alpha\r\nbravo\r\ncharlie\r\ndelta"));

	const QStringList rows = scrolled.screen().to_text().split(QLatin1Char('\n'));
	QCOMPARE(rows.value(0), QStringLiteral("bravo"));
	QCOMPARE(rows.value(1), QStringLiteral("charlie"));
	QCOMPARE(rows.value(2), QStringLiteral("delta"));
}

void emulator_test::damage_is_reported_per_row_not_per_cell() {
	/*
	 * libvterm's default reports one damage rectangle per printed CELL, so
	 * ordinary output reached the mirror a character at a time: 20,000
	 * lines of build output arrived as 1,188,841 callbacks where 20,001
	 * would do, each one paying for a copy and a repaint request to carry
	 * a single character (sec 9.5).
	 *
	 * This asserts on a COUNT rather than on a clock, which is the whole
	 * reason it can live in the suite: it is the same number on a fast
	 * machine, a loaded CI runner and a phone, so it cannot flake. The
	 * throughput this protects is measured by `make bench` (sec 12.3),
	 * which for the opposite reason cannot be a gate at all.
	 */
	const int lines = 500;
	const int width = 60;

	bssh_emulator emulator(80, 24);
	QSignalSpy damaged(&emulator, &bssh_emulator::damaged);

	QByteArray stream;
	for (int i = 0; i < lines; ++i) {
		stream += QByteArray(width, 'x') + QByteArrayLiteral("\r\n");
	}
	emulator.feed(stream);

	/*
	 * Measured: 2001 merged, 31977 on libvterm's default -- a factor of
	 * 16, so the ceiling sits between them rather than on either. Pinning
	 * the exact number would turn a libvterm update into a failing test
	 * for no reason.
	 *
	 * Four per line rather than one because this counts repaint requests,
	 * not damage rectangles, and a row's worth of text also moves the
	 * cursor two or three times. Worth knowing before reading the number:
	 * once damage is merged, what remains is mostly cursor movement.
	 */
	QVERIFY2(damaged.count() <= lines * 8,
	          qPrintable(QStringLiteral("%1 repaint requests for %2 lines -- damage merging "
	                                     "is off, or something below it regressed")
	                         .arg(damaged.count()).arg(lines)));

	/* And it did not get "efficient" by not reporting the output at all. */
	/*
	 * One announcement for the whole read since sec 9.5a: damage and
	 * scrolls are gathered and said once at the end of feed(), so five
	 * hundred lines in one read are one repaint. The lower bound this
	 * used to set -- a request per four lines -- guarded against damage
	 * being lost; that it arrives at all is what is asserted now.
	 */
	QCOMPARE(damaged.count(), 1);
	QCOMPARE(row(emulator, 22), QString(width, QLatin1Char('x')));
}

void emulator_test::scrolling_output_is_one_scroll_and_the_rows_it_exposed() {
	/*
	 * sec 9.5a: lines scrolling up are announced as one scroll of the rows
	 * that moved, and only the rows the scroll exposed are damage -- in
	 * the coordinates after it -- so a view moves its pixels and paints
	 * those few rows rather than the whole terminal.
	 */
	bssh_emulator emulator(20, 6);
	for (int line = 0; line < 6; ++line)
		emulator.feed(QByteArray("line ") + QByteArray::number(line) + (line < 5 ? "\r\n" : ""));

	QSignalSpy scrolled(&emulator, &bssh_emulator::rows_scrolled);
	QSignalSpy rows(&emulator, &bssh_emulator::rows_damaged);
	emulator.feed(QByteArrayLiteral("\r\nA\r\nB\r\nC"));

	QCOMPARE(scrolled.count(), 1);
	QCOMPARE(scrolled.first().at(0).toInt(), 0);
	QCOMPARE(scrolled.first().at(1).toInt(), 5);
	QCOMPARE(scrolled.first().at(2).toInt(), -3);
	QCOMPARE(rows.count(), 1);
	QVERIFY2(rows.first().at(0).toInt() >= 2,
	         qPrintable(QStringLiteral("damage from row %1: rows that only moved were repainted")
	                            .arg(rows.first().at(0).toInt())));
	QCOMPARE(rows.first().at(1).toInt(), 5);
	QCOMPARE(row(emulator, 0), QStringLiteral("line 3"));
	QCOMPARE(row(emulator, 5), QStringLiteral("C"));

	/* Further than the screen is tall: nothing left to move, all damage. */
	scrolled.clear();
	rows.clear();
	QByteArray many;
	for (int line = 0; line < 10; ++line) many += "\r\nmore";
	emulator.feed(many);
	QCOMPARE(scrolled.count(), 0);
	QCOMPARE(rows.first().at(0).toInt(), 0);

	/* Inside a synchronised frame: damage, released whole with the frame. */
	scrolled.clear();
	emulator.feed(QByteArrayLiteral("\x1b[?2026h\r\nx\r\ny\x1b[?2026l"));
	QCOMPARE(scrolled.count(), 0);
}

void emulator_test::scrollback_drops_trailing_blanks_but_not_blank_colour() {
	/*
	 * libvterm hands over a full grid row per scrolled line, so a short
	 * line on a wide grid was mostly padding -- 2.82 of 3.99 million
	 * converted cells on a 200-column run (sec 9.5). The tail is dropped
	 * now, and every reader already bounds its column against size().
	 */
	{
		bssh_emulator emulator(40, 2);
		/* The newest line keeps its blanks until the next one shows it
		 * ended (bssh_scrollback::push), so there is a line after it. */
		emulator.feed(QByteArrayLiteral("short\r\na\r\nb\r\nc"));

		QVERIFY(emulator.scrollback().count() >= 1);
		QCOMPARE(emulator.scrollback().line(0).size(), 5);
	}

	/*
	 * But "blank" is about what DRAWS, not about which character is in
	 * the cell. A space carrying a background colour is how half the TUIs
	 * in existence draw a bar across the screen, and trimming it would
	 * turn a status line into nothing on the way into history.
	 */
	{
		bssh_emulator emulator(10, 2);
		emulator.feed(QByteArrayLiteral("\x1b[44m  \x1b[0m\r\na\r\nb\r\nc"));

		const QList<bssh_cell_t> line = emulator.scrollback().line(0);
		QCOMPARE(line.size(), 2);
		QCOMPARE(line.at(1).ch, U' ');
		QCOMPARE(line.at(1).bg.kind, bssh_color_t::INDEXED);
		QCOMPARE(int(line.at(1).bg.index), 4);
	}

	/*
	 * And a double-width glyph in the last columns keeps both of its
	 * cells. libvterm reports the continuation half as a character of its
	 * own rather than as a blank, which is what stops the trim there --
	 * if that ever changed, a CJK character at the end of a line would go
	 * into history as a stray half.
	 */
	{
		bssh_emulator emulator(4, 2);
		emulator.feed(QByteArrayLiteral("ab\xe4\xb8\xad\r\nx\r\ny\r\nz"));   /* ab U+4E2D */

		const QList<bssh_cell_t> line = emulator.scrollback().line(0);
		QCOMPARE(line.size(), 4);
		QCOMPARE(line.at(2).ch, U'中');
	}
}

void emulator_test::a_wide_glyph_scrolls_back_the_way_it_was_on_screen() {
	/*
	 * The screen and the scrollback are drawn by the same painter, so
	 * they have to spell a wide glyph the same way. They did not: the
	 * screen synthesised the far half as sec 9.3 asks -- no character,
	 * width 0, which the renderer skips -- while the scrollback converted
	 * whatever libvterm had left in that column, which is its own marker,
	 * chars[0] == (uint32_t)-1.
	 *
	 * That is not a character. It has width 1, so the renderer did not
	 * skip it; it is not blank, so it was not treated as empty; and it is
	 * not valid Unicode, so the font catalog was asked which family
	 * covers it and the answer was drawn -- a box over the right half of
	 * every CJK character in the history.
	 */
	const QByteArray text = QByteArrayLiteral("a\xe4\xb8\xad""b");   /* a U+4E2D b */

	bssh_emulator live(6, 2);
	live.feed(text);

	bssh_emulator scrolled(6, 2);
	scrolled.feed(text + QByteArrayLiteral("\r\nx\r\ny\r\nz"));
	const QList<bssh_cell_t> stored = scrolled.scrollback().line(0);

	QCOMPARE(stored.size(), 4);
	for (int col = 0; col < 4; ++col) {
		const bssh_cell_t &on_screen = live.screen().cell(0, col);
		QCOMPARE(stored.at(col).ch, on_screen.ch);
		QCOMPARE(int(stored.at(col).width), int(on_screen.width));
	}

	/* Named explicitly, so the contract is readable without the loop. */
	QCOMPARE(stored.at(1).ch, U'中');
	QCOMPARE(int(stored.at(1).width), 2);
	QCOMPARE(stored.at(2).ch, U'\0');
	QVERIFY2(stored.at(2).width == 0, "the far half must be skippable, not drawable");
}

void emulator_test::a_line_written_then_immediately_scrolled_lands_intact() {
	bssh_emulator emulator(20, 3);

	/* Something to be the stale previous occupant of row 0. */
	emulator.feed(QByteArrayLiteral("STALE-ONE\r\nSTALE-TWO\r\nSTALE-THREE"));

	/*
	 * Home, overwrite row 0, and force a scroll immediately -- without
	 * ever writing to another row, which is what would flush row 0's
	 * damage on the way past.
	 */
	emulator.feed(QByteArrayLiteral("\x1b[H\x1b[2KFRESH-ROW-ZERO"));
	emulator.feed(QByteArrayLiteral("\x1b[3;1H\r\n"));

	const bssh_scrollback &scrollback = emulator.scrollback();
	QVERIFY2(scrollback.count() > 0, "the scroll must have filed something");

	QString filed;
	for (const bssh_cell_t &cell : scrollback.line(scrollback.count() - 1)) {
		filed.append(cell.ch ? QString::fromUcs4(&cell.ch, 1) : QStringLiteral(" "));
	}

	QVERIFY2(filed.startsWith(QStringLiteral("FRESH-ROW-ZERO")),
	          qPrintable(QStringLiteral("the scrollback filed \"%1\" instead of the line that "
	                                     "was actually on row 0").arg(filed)));
}

void emulator_test::decrqm_answers_for_modes_it_knows() {
	bssh_emulator emulator(20, 4);

	/*
	 * 2026 is the mode this terminal implements and libvterm does not
	 * model, and it is the one clients actually probe. "2" means
	 * understood and currently off, which is how a client learns
	 * synchronised output is available before it uses it.
	 *
	 * This is the whole reason vterm-patch/0004 exists: without it
	 * libvterm answers the query itself with "0 -- not recognised",
	 * telling every client the terminal lacks a feature it has.
	 */
	emulator.feed(QByteArrayLiteral("\x1b[?2026$p"));
	QCOMPARE(emulator.take_output(), QByteArrayLiteral("\x1b[?2026;2$y"));

	/* And "1" once it is on. */
	emulator.feed(QByteArrayLiteral("\x1b[?2026h\x1b[?2026$p"));
	QCOMPARE(emulator.take_output(), QByteArrayLiteral("\x1b[?2026;1$y"));
}

void emulator_test::decrqm_says_nothing_it_cannot_stand_behind() {
	bssh_emulator emulator(20, 4);

	/*
	 * Everything libvterm models is libvterm's to answer, and it does so
	 * from the state it is actually keeping -- a second opinion here
	 * would be two places computing one thing. These assert that the
	 * answers come out right, not which layer produced them.
	 */
	emulator.feed(QByteArrayLiteral("\x1b[?2004$p"));
	QCOMPARE(emulator.take_output(), QByteArrayLiteral("\x1b[?2004;2$y"));

	emulator.feed(QByteArrayLiteral("\x1b[?2004h\x1b[?2004$p"));
	QCOMPARE(emulator.take_output(), QByteArrayLiteral("\x1b[?2004;1$y"));
	QVERIFY(emulator.bracketed_paste());
	emulator.feed(QByteArrayLiteral("\x1b[?2004l"));
	QVERIFY(!emulator.bracketed_paste());
	emulator.feed(QByteArrayLiteral("\x1b[?2004h"));

	emulator.feed(QByteArrayLiteral("\x1b[?25$p"));
	QCOMPARE(emulator.take_output(), QByteArrayLiteral("\x1b[?25;1$y"));

	/*
	 * Mouse reporting answers for the mode that is actually set rather
	 * than for "some mouse mode is on": a terminal that says 1000 while
	 * 1003 is running has told the remote something worse than nothing.
	 */
	emulator.feed(QByteArrayLiteral("\x1b[?1003h"));
	emulator.feed(QByteArrayLiteral("\x1b[?1003$p"));
	QCOMPARE(emulator.take_output(), QByteArrayLiteral("\x1b[?1003;1$y"));
	emulator.feed(QByteArrayLiteral("\x1b[?1000$p"));
	QCOMPARE(emulator.take_output(), QByteArrayLiteral("\x1b[?1000;2$y"));

	/*
	 * And a mode nobody here models is answered "0 -- not recognised",
	 * which is the useful answer: a client told that knows to stop
	 * asking, where one told "reset" would set the mode and then wonder
	 * why nothing happened.
	 */
	emulator.feed(QByteArrayLiteral("\x1b[?7727$p"));
	QCOMPARE(emulator.take_output(), QByteArrayLiteral("\x1b[?7727;0$y"));
}

namespace {

/* What a terminal answers DECRQM for a DEC private mode: 1 set, 2 reset. */
int dec_mode(bssh_emulator &emulator, int mode) {
	emulator.take_output();
	emulator.feed("\x1b[?" + QByteArray::number(mode) + "$p");
	const QByteArray answer = emulator.take_output();
	const QByteArray head = "\x1b[?" + QByteArray::number(mode) + ';';
	const int at = answer.indexOf(head);
	return at < 0 ? -1 : answer.at(at + head.size()) - '0';
}

QString history_text(const bssh_emulator &emulator, int index) {
	QString text;
	for (const bssh_cell_t &cell : emulator.scrollback().line(index))
		if (cell.width) text += QString::fromUcs4(&cell.ch, 1);
	return text.trimmed();
}

}  // namespace

/*
 * A terminal written out as plain sequences and fed to a fresh one comes
 * back: its history, its screen with colours and attributes, the screen
 * in use, the cursor, the modes a program set and the title. What a
 * session moved into a build that cannot read the other's export is drawn
 * from (the holder, 2026-12-15: a restart from 1.02-008 lost every screen).
 */
/*
 * kitty's OSC 66 as foot does it: the text written with the pen, w= the
 * cells it takes -- padded where it would take fewer -- and s=, n/d shown
 * at the ordinary size; what could move the cursor dropped from the text.
 */
/*
 * Bidi (BDSM, CSI 8 h), the first step: a line's right-to-left text in
 * its order for display, the grid as the program wrote it. Digits inside
 * Hebrew keep theirs, a space between two right-to-left words goes with
 * them, a bracket inside is mirrored, a line with nothing right-to-left
 * is left alone; the mode set, asked after and reset.
 */
void emulator_test::right_to_left_text_is_drawn_in_its_order_when_asked() {
	bssh_emulator emulator(20, 3);
	const auto shown = [&emulator](int row) {
		QList<bssh_cell_t> line;
		for (int col = 0; col < 20; ++col) line.append(emulator.screen().cell(row, col));
		QList<bool> mirrored;
		const QList<int> visual = bssh_bidi_visual_order(line, &mirrored);
		if (visual.isEmpty()) return QString();
		QString text;
		for (int at = 0; at < visual.size(); ++at) {
			const char32_t ch = line.at(visual.at(at)).ch;
			text += QString::fromUcs4(&ch, 1);
			if (mirrored.at(at)) text += QLatin1Char('~');
		}
		return text.trimmed();
	};

	emulator.feed("ab \xd7\xa9\xd7\x9c\xd7\x95\xd7\x9d 12 cd\r\n");
	QCOMPARE(shown(0), QString::fromUtf8("ab 12 \xd7\x9d\xd7\x95\xd7\x9c\xd7\xa9 cd"));
	emulator.feed("\xd7\x90(\xd7\x91)\r\n");
	QCOMPARE(shown(1), QString::fromUtf8(")~\xd7\x91(~\xd7\x90"));
	emulator.feed("plain");
	QCOMPARE(shown(2), QString());

	emulator.take_output();
	QVERIFY(!emulator.bidi_implicit());
	emulator.feed("\x1b[8h");
	QVERIFY(emulator.bidi_implicit());
	emulator.feed("\x1b[8$p");
	QCOMPARE(emulator.take_output(), QByteArrayLiteral("\x1b[8;1$y"));
	emulator.feed("\x1b[8l");
	QVERIFY(!emulator.bidi_implicit());
	emulator.feed("\x1b[8h\x1b" "c");
	QVERIFY(!emulator.bidi_implicit());

	/*
	 * Step 3, the paragraph's direction. SCP 2: right to left, so a Latin
	 * word is drawn at the right edge in its own order. DEC 2501: from the
	 * first strong letter, SCP's where there is none; both answered and
	 * both ended by a reset.
	 */
	const auto order = [&emulator](int row) {
		QList<bssh_cell_t> line;
		for (int col = 0; col < 20; ++col) line.append(emulator.screen().cell(row, col));
		return bssh_bidi_visual_order(line, nullptr, emulator.bidi_paragraph());
	};
	emulator.feed("abc\x1b[2 k");
	QCOMPARE(emulator.bidi_paragraph(), BSSH_BIDI_RTL);
	QList<int> visual = order(0);
	QCOMPARE(visual.size(), 20);
	QCOMPARE(visual.mid(17), QList<int>({ 0, 1, 2 }));
	emulator.feed("\x1b[?2501h");
	QCOMPARE(emulator.bidi_paragraph(), BSSH_BIDI_AUTO_RTL);
	QVERIFY2(order(0).isEmpty(), "a Latin first letter makes it left to right");
	emulator.feed("\r\n\xd7\x90 x");
	QCOMPARE(order(1).mid(17), QList<int>({ 2, 1, 0 }));
	emulator.take_output();
	emulator.feed("\x1b[?2501$p");
	QCOMPARE(emulator.take_output(), QByteArrayLiteral("\x1b[?2501;1$y"));
	emulator.feed("\x1b" "c");
	QCOMPARE(emulator.bidi_paragraph(), BSSH_BIDI_LTR);
}

void emulator_test::sized_text_takes_the_cells_it_says() {
	bssh_emulator emulator(20, 3);
	emulator.feed("\x1b[1m\x1b]66;w=3;A\x07" "B");
	QCOMPARE(emulator.screen().cell(0, 0).ch, char32_t('A'));
	QVERIFY(emulator.screen().cell(0, 0).attrs & bssh_cell_t::BOLD);
	QCOMPARE(emulator.screen().cell(0, 3).ch, char32_t('B'));

	emulator.feed("\r\n\x1b]66;w=1;x\ry\x07");
	QCOMPARE(emulator.screen().cell(1, 0).ch, char32_t('x'));
	QCOMPARE(emulator.screen().cell(1, 1).ch, char32_t('y'));
	QCOMPARE(emulator.screen().cursor_col(), 2);
}

namespace {

/* The text of the whole block at a place, or a null string where none is. */
QString block_at(const bssh_emulator &emulator, int row, int col, bssh_text_size_t *size = nullptr) {
	const auto cell = [&](int r, int c) -> const bssh_cell_t & { return emulator.screen().cell(r, c); };
	bssh_text_size_t found;
	QString text;
	bssh_text_blocks<int> blocks;
	if (!bssh_text_size_of(cell(row, col).ch, &found) || !blocks.whole(row, col, found, cell, &text)) return QString();
	if (size) *size = found;
	return text;
}

}  // namespace

/* kitty's OSC 66 with s=: each character a block s rows tall, or with w=
 * the whole text one block of s*w columns (sec 7.0f). */
void emulator_test::scaled_text_stands_in_a_block_of_cells() {
	bssh_emulator emulator(20, 6);
	emulator.feed("\x1b[1m\x1b]66;s=2;Hi\x07\x1b[0m" "x");
	QCOMPARE(block_at(emulator, 0, 0), QStringLiteral("H"));
	QCOMPARE(block_at(emulator, 1, 1), QStringLiteral("H"));
	QCOMPARE(block_at(emulator, 1, 2), QStringLiteral("i"));
	QVERIFY(emulator.screen().cell(1, 1).attrs & bssh_cell_t::BOLD);
	/* The cursor goes on beside the block, in its first row. */
	QCOMPARE(emulator.screen().cell(0, 4).ch, char32_t('x'));
	QCOMPARE(emulator.screen().cursor_row(), 0);
	/* Read as the text it is, the rows it reaches into holding none. */
	QCOMPARE(emulator.screen().to_text().trimmed(), QStringLiteral("Hix"));

	emulator.feed("\x1b[4;1H\x1b]66;s=3:w=2:n=1:d=2:v=2:h=1;caf\xc3\xa9 12345\x1b\\");
	bssh_text_size_t size;
	QCOMPARE(block_at(emulator, 5, 5, &size), QStringLiteral("caf\u00e9 12345"));
	QCOMPARE(size.scale, 3);
	QCOMPARE(size.width, 2);
	QCOMPARE(size.num, 1);
	QCOMPARE(size.den, 2);
	QCOMPARE(size.valign, 2);
	QCOMPARE(size.halign, 1);
	QCOMPARE(emulator.screen().cursor_col(), 6);

	/* A wide character's block is as many times wider; the fraction alone
	 * makes a block of one row. */
	emulator.feed("\x1b[2J\x1b[H\x1b]66;s=2;\xe4\xb8\xad\x07\x1b]66;n=1:d=2;ab\x07");
	QCOMPARE(block_at(emulator, 1, 3, &size), QStringLiteral("\u4e2d"));
	QCOMPARE(size.cols(), 4);
	QCOMPARE(block_at(emulator, 0, 5), QStringLiteral("b"));
	QCOMPARE(emulator.screen().cursor_col(), 6);

	/* A private-use character of the marks' own plane is text here too. */
	emulator.feed("\x1b[5;1H\x1b]66;s=2:w=2;A\xf4\x84\x84\xb1\x07\x1b[1;7H");
	QCOMPARE(block_at(emulator, 5, 3).toUcs4(), QList<uint>({ 'A', 0x104131 }));

	/* Written over in part, it is a block no more. */
	emulator.feed("\x1b[1;2H.");
	QVERIFY(block_at(emulator, 0, 0).isNull());
	QCOMPARE(bssh_text_size_plain(emulator.screen().cell(0, 0).ch), char32_t(0x4e2d));
}

/* Where a block goes at the edges: kitty's protocol, its Autowrap section. */
void emulator_test::scaled_text_is_placed_as_the_protocol_says() {
	/* Wrapped below the block before, not into its second row. */
	bssh_emulator emulator(5, 6);
	emulator.feed("\x1b]66;s=2;abc\x07");
	QCOMPARE(block_at(emulator, 0, 2), QStringLiteral("b"));
	QCOMPARE(block_at(emulator, 2, 0), QStringLiteral("c"));

	/* Without wrapping, pulled back to fit. */
	emulator.feed("\x1b[2J\x1b[?7l\x1b[1;5H\x1b]66;s=2;d\x07\x1b[?7h");
	QCOMPARE(block_at(emulator, 1, 4), QStringLiteral("d"));
	QCOMPARE(block_at(emulator, 0, 3), QStringLiteral("d"));

	/* At the bottom the screen scrolls to make the rows. */
	emulator.feed("\x1b[2J\x1b[5;1Hup\x1b[6;1H\x1b]66;s=3;e\x07");
	QCOMPARE(block_at(emulator, 5, 2), QStringLiteral("e"));
	QCOMPARE(emulator.screen().cursor_row(), 3);
	QCOMPARE(emulator.screen().cell(2, 0).ch, char32_t('u'));

	/* In a scroll region, the region. */
	emulator.feed("\x1b[2J\x1b[6;1Hstay\x1b[2;4r\x1b[4;1H\x1b]66;s=2;f\x07\x1b[r");
	QCOMPARE(block_at(emulator, 3, 0), QStringLiteral("f"));
	QCOMPARE(emulator.screen().cell(5, 0).ch, char32_t('s'));

	/* Larger than the screen: dropped, the cursor where it was. */
	emulator.feed("\x1b[2J\x1b[1;1H\x1b]66;s=7;g\x07\x1b]66;s=2:w=3;g\x07");
	QVERIFY(emulator.screen().to_text().trimmed().isEmpty());
	QCOMPARE(emulator.screen().cursor_col(), 0);

	/* What does not say a size is the ordinary text. */
	emulator.feed("\x1b]66;s=9:x=1:n=3:d=2;h\x07\x1b]66;;i\x07");
	QCOMPARE(emulator.screen().cell(0, 0).ch, char32_t('h'));
	QCOMPARE(emulator.screen().cell(0, 1).ch, char32_t('i'));
}

/* kitty's fourth overwriting rule: text that would land in a row after
 * the first of a block is written past it, on the next row where this one
 * has no room, with or without autowrap. The session host's copy of the
 * screen, which shares the code, makes the same cells. */
void emulator_test::text_steps_past_the_rows_a_block_reaches_down_into() {
	bssh_emulator emulator(6, 6);
	bssh_screen_model_t *server = bssh_screen_model_new(6, 6);
	QVERIFY(server);
	const auto freed = qScopeGuard([server] { bssh_screen_model_free(server); });
	const auto feed = [&](const QByteArray &bytes) {
		emulator.feed(bytes);
		bssh_screen_model_feed(server, reinterpret_cast<const uint8_t *>(bytes.constData()), size_t(bytes.size()));
	};

	/* Along the row, past both blocks, and they stay whole. */
	feed("\x1b]66;s=2;AB\x07\x1b[2;1Hx");
	QCOMPARE(emulator.screen().cell(1, 4).ch, char32_t('x'));
	QCOMPARE(block_at(emulator, 1, 1), QStringLiteral("A"));
	QCOMPARE(block_at(emulator, 1, 3), QStringLiteral("B"));
	QCOMPARE(emulator.screen().cursor_col(), 5);
	/* REP too. */
	feed("\x1b[2;2H\x1b[b");
	QCOMPARE(block_at(emulator, 1, 1), QStringLiteral("A"));
	QCOMPARE(emulator.screen().cursor_col(), 5);
	/* No room left on the row: the next, wrapping or not. */
	feed("\x1b[2;3Hyz");
	QCOMPARE(emulator.screen().cell(1, 4).ch, char32_t('y'));
	QCOMPARE(emulator.screen().cell(1, 5).ch, char32_t('z'));
	QCOMPARE(screen_difference(emulator, server), QString());
	feed("\x1b[2J\x1b[1;5H\x1b]66;s=2;C\x07\x1b[?7l\x1b[2;5Hq\x1b[?7h");
	QCOMPARE(emulator.screen().cell(2, 0).ch, char32_t('q'));
	QCOMPARE(block_at(emulator, 1, 5), QStringLiteral("C"));
	/* And a block, past a block. */
	feed("\x1b[2;3H\x1b]66;s=2;D\x07");
	QCOMPARE(block_at(emulator, 1, 2), QStringLiteral("D"));
	feed("\x1b[3;3H\x1b]66;s=2;E\x07");
	QCOMPARE(block_at(emulator, 2, 3), QStringLiteral("D"));
	QCOMPARE(block_at(emulator, 2, 4), QStringLiteral("E"));
	QCOMPARE(block_at(emulator, 3, 5), QStringLiteral("E"));
	QCOMPARE(screen_difference(emulator, server), QString());

	/* A block wrapping from the last goes where its row has room, below
	 * the letters before the blocks and not below the blocks. */
	feed("\x1b[2J\x1b[Hab\x1b]66;s=2;cde\x07");
	QCOMPARE(block_at(emulator, 1, 3), QStringLiteral("c"));
	QCOMPARE(block_at(emulator, 1, 5), QStringLiteral("d"));
	QCOMPARE(block_at(emulator, 1, 0), QStringLiteral("e"));
	QCOMPARE(block_at(emulator, 2, 1), QStringLiteral("e"));
	QCOMPARE(screen_difference(emulator, server), QString());

	/* Below the scroll region, on the last row, there is no row to go on
	 * to: written over the block at the end of the row. */
	feed("\x1b[2J\x1b[1;3r\x1b[5;5H\x1b]66;s=2;F\x07\x1b[6;5Hw");
	QCOMPARE(emulator.screen().cell(5, 5).ch, char32_t('w'));
	QVERIFY(block_at(emulator, 4, 4).isNull());
	feed("\x1b[r");

	/* A block written over in part is the text it holds, not stepped past. */
	feed("\x1b[2J\x1b[H\x1b]66;s=2;G\x07\x1b[H.\x1b[2;1Hq");
	QCOMPARE(emulator.screen().cell(1, 0).ch, char32_t('q'));
	QCOMPARE(screen_difference(emulator, server), QString());
}

/* Into the history and back, to another BeerSSH, and to a client coming
 * back to a kept session: the same blocks. */
void emulator_test::scaled_text_goes_where_the_terminal_goes() {
	const QByteArray heading = "\x1b[31m\x1b]66;s=2:w=2:n=2:d=3;big\x07\x1b[0m!\r\n\r\nunder\r\n";
	bssh_emulator emulator(12, 4);
	bssh_screen_model_t *server = bssh_screen_model_new(4, 12);
	QVERIFY(server);
	const auto freed = qScopeGuard([server] { bssh_screen_model_free(server); });
	const auto feed = [&](const QByteArray &bytes) {
		emulator.feed(bytes);
		/* In pieces, as a pty read splits them. */
		for (int at = 0; at < bytes.size(); at += 5)
			bssh_screen_model_feed(server, reinterpret_cast<const uint8_t *>(bytes.constData()) + at,
			                       size_t(qMin(5, int(bytes.size()) - at)));
	};
	feed(heading);
	QCOMPARE(block_at(emulator, 1, 3), QStringLiteral("big"));
	QCOMPARE(screen_difference(emulator, server), QString());

	const size_t length = bssh_screen_model_repaint(server, nullptr, 0);
	QByteArray repaint(int(length), Qt::Uninitialized);
	bssh_screen_model_repaint(server, reinterpret_cast<uint8_t *>(repaint.data()), length);
	bssh_emulator back(12, 4);
	back.feed(repaint);
	QCOMPARE(block_at(back, 1, 3), QStringLiteral("big"));
	QCOMPARE(int(back.screen().cell(0, 0).fg.index), 1);
	QCOMPARE(back.screen().to_text(), emulator.screen().to_text());

	bssh_emulator moved(12, 4);
	moved.feed(emulator.export_rendering());
	QCOMPARE(block_at(moved, 1, 3), QStringLiteral("big"));
	QCOMPARE(moved.screen().to_text(), emulator.screen().to_text());
	QCOMPARE(moved.screen().cursor_row(), emulator.screen().cursor_row());

	/* Into the history whole, and drawn from there in another terminal. */
	feed("a\r\nb\r\nc\r\n");
	QCOMPARE(screen_difference(emulator, server), QString());
	const auto in_history = [](const bssh_emulator &from) {
		const bssh_scrollback &lines = from.scrollback();
		const auto cell = [&](int r, int c) -> const bssh_cell_t & {
			static const bssh_cell_t blank;
			return r >= 0 && r < lines.count() && c < lines.line(r).size() ? lines.line(r).at(c) : blank;
		};
		bssh_text_size_t size;
		QString text;
		bssh_text_blocks<int> blocks;
		return bssh_text_size_of(cell(1, 1).ch, &size) && blocks.whole(1, 1, size, cell, &text) ? text : QString();
	};
	QVERIFY(emulator.scrollback().count() >= 2);
	QCOMPARE(in_history(emulator), QStringLiteral("big"));
	bssh_emulator later(12, 4);
	later.feed(emulator.export_rendering());
	QCOMPARE(in_history(later), QStringLiteral("big"));

	/* And pulled back onto a taller screen. */
	emulator.resize(12, 8);
	bool found = false;
	for (int row = 0; row < 8; ++row) found = found || block_at(emulator, row, 0) == QStringLiteral("big");
	QVERIFY2(found, qPrintable(emulator.screen().to_text()));
}

void emulator_test::a_rendering_draws_the_terminal_again_in_a_fresh_one() {
	bssh_emulator from(20, 4);
	for (int i = 1; i <= 6; ++i) from.feed("line " + QByteArray::number(i) + "\r\n");
	from.feed("\x1b[1;31mred\x1b[0m \x1b[4:3;38;2;1;2;3mcurly\x1b[0m e\xcc\x81!");
	from.feed("\x1b]2;the title\x07");
	from.feed("\x1b[?1h\x1b[?1002h\x1b[?1006h\x1b[?2004h\x1b[?7l\x1b[?25l");
	from.feed("\x1b[3;5H");
	from.take_output();
	const QByteArray rendering = from.export_rendering();
	QVERIFY(from.take_output().isEmpty());

	bssh_emulator to(20, 4);
	QSignalSpy titled(&to, &bssh_emulator::title_changed);
	to.feed(rendering);
	QVERIFY(to.take_output().isEmpty());

	QCOMPARE(to.screen().to_text(), from.screen().to_text());
	QCOMPARE(to.scrollback().count(), from.scrollback().count());
	QCOMPARE(history_text(to, 0), QStringLiteral("line 1"));
	QCOMPARE(history_text(to, to.scrollback().count() - 1), history_text(from, from.scrollback().count() - 1));

	/* An accent typed as a mark of its own, one cell with its letter. */
	QCOMPARE(bssh_grapheme_text(to.screen().cell(3, 10).ch), QStringLiteral("e\u0301"));
	QCOMPARE(to.screen().cell(3, 11).ch, char32_t('!'));
	const bssh_cell_t red = to.screen().cell(3, 0);
	QVERIFY(red.attrs & bssh_cell_t::BOLD);
	QCOMPARE(int(red.fg.kind), int(bssh_color_t::INDEXED));
	QCOMPARE(int(red.fg.index), 1);
	const bssh_cell_t curly = to.screen().cell(3, 4);
	QCOMPARE(int(curly.underline()), int(bssh_cell_t::UNDERLINE_CURLY));
	QCOMPARE(int(curly.fg.kind), int(bssh_color_t::RGB));
	QCOMPARE(curly.fg.rgb & 0xffffff, QRgb(0x010203));

	QCOMPARE(to.screen().cursor_row(), 2);
	QCOMPARE(to.screen().cursor_col(), 4);
	for (const int mode : { 1, 1002, 1006, 2004 }) QCOMPARE(dec_mode(to, mode), 1);
	for (const int mode : { 7, 25 }) QCOMPARE(dec_mode(to, mode), 2);
	QVERIFY(!titled.isEmpty());
	QCOMPARE(titled.last().at(0).toString(), QStringLiteral("the title"));

	/* A program's own screen comes back as its own, over the history. */
	bssh_emulator full(20, 4);
	full.feed("shell prompt\r\n\x1b[?1049h\x1b[2;3Hin vim");
	bssh_emulator back(20, 4);
	back.feed(full.export_rendering());
	QCOMPARE(dec_mode(back, 1049), 1);
	QCOMPARE(back.screen().to_text(), full.screen().to_text());
	/* The shell's screen under it is libvterm's alone, and not carried. */
	back.feed("\x1b[?1049l");
	QVERIFY(!back.screen().to_text().contains(QStringLiteral("in vim")));
}

void emulator_test::xtgettcap_reports_what_this_terminal_is() {
	bssh_emulator emulator(20, 4);
	emulator.set_term_name(QStringLiteral("xterm-256color"));

	/*
	 * "TN" is 544E in hex, and the answer carries the name back hex-coded
	 * too. It must be the TERM the app actually told the remote: naming
	 * itself one thing in the environment and another when asked is worse
	 * than not answering.
	 */
	emulator.feed(QByteArrayLiteral("\x1bP+q544E\x1b\\"));
	const QByteArray tn = emulator.take_output();
	QVERIFY2(tn.startsWith(QByteArrayLiteral("\x1bP1+r544E=")), tn.constData());
	QVERIFY2(tn.contains(QByteArray("xterm-256color").toHex().toUpper()), tn.constData());

	/* Truecolor, which is true of this terminal wherever it runs. */
	emulator.feed(QByteArrayLiteral("\x1bP+q524742\x1b\\"));   /* RGB */
	QVERIFY2(emulator.take_output().startsWith(QByteArrayLiteral("\x1bP1+r524742=")),
	          "RGB must be answered");

	/*
	 * And a capability this terminal will not vouch for comes back as
	 * invalid rather than as a guess. "bce" is the trap: most terminals
	 * like this one have it, and a client told so will use it.
	 */
	emulator.feed(QByteArrayLiteral("\x1bP+q626365\x1b\\"));   /* bce */
	QCOMPARE(emulator.take_output(), QByteArrayLiteral("\x1bP0+r626365\x1b\\"));
	/* REP, which it does, in ncurses' words for xterm. */
	emulator.feed(QByteArrayLiteral("\x1bP+q726570\x1b\\"));   /* rep */
	QCOMPARE(emulator.take_output(),
	         QByteArrayLiteral("\x1bP1+r726570=") + QByteArray("%p1%c\x1b[%p2%{1}%-%db").toHex().toUpper()
	         + QByteArrayLiteral("\x1b\\"));
}

/*
 * C2 80 to C2 9F, the C1 controls in UTF-8, as a binary file or a hostile
 * host sends them (vterm-patch/0040): each moved the cursor one column
 * back, off the screen from column 0, and an erase there ended the process.
 * At both ends, since the session host's helper reads the same bytes.
 */
void emulator_test::a_control_character_in_utf8_does_not_move_the_cursor_back() {
	bssh_emulator emulator(10, 3);
	bssh_screen_model_t *server = bssh_screen_model_new(3, 10);
	QVERIFY(server);
	const auto freed = qScopeGuard([server] { bssh_screen_model_free(server); });
	for (int control = 0x80; control < 0xa0; ++control) {
		const QByteArray bytes = "\x1b[H\xc2" + QByteArray(1, char(control)) + "\x1b[X\x1b[1Pab\x1b[2;4Hcd\xc2"
		                         + QByteArray(1, char(control)) + "e\x1b[K";
		emulator.feed(bytes);
		bssh_screen_model_feed(server, reinterpret_cast<const uint8_t *>(bytes.constData()), size_t(bytes.size()));
		QCOMPARE(emulator.screen().to_text(), QStringLiteral("ab\n   cde\n"));
		QCOMPARE(emulator.screen().cursor_col(), 6);
		QCOMPARE(screen_difference(emulator, server), QString());
	}
}

/* ASCII after a UTF-8 character in one read is still the character set's:
 * lines, where DEC's line drawing is on (vterm-patch/0039). */
void emulator_test::line_drawing_goes_on_after_a_character_in_utf8() {
	bssh_emulator emulator(10, 2);
	emulator.feed("\x1b(0lq\xc3\xa5qk\x1b(B\xc3\xa5q");
	QCOMPARE(emulator.screen().to_text().section(QLatin1Char('\n'), 0, 0),
	         QStringLiteral("\u250c\u2500\u00e5\u2500\u2510\u00e5q"));
}

/*
 * Neovim copies through OSC 52 by itself where the terminal says it may,
 * by Ms in XTGETTCAP or by 52 in the primary device attributes. Said only
 * for a host with leave to set the clipboard, and with the feature on.
 */
void emulator_test::a_program_is_told_whether_it_may_copy() {
	bssh_emulator emulator(20, 4);
	const auto ask = [&emulator](const QByteArray &bytes) {
		emulator.feed(bytes);
		return emulator.take_output();
	};
	const QByteArray ms = "\x1bP+q4D73\x1b\\", attributes = "\x1b[c";
	const auto has_52 = [](const QByteArray &reply) {
		return reply.startsWith("\x1b[?") && reply.endsWith('c') && reply.mid(3).chopped(1).split(';').contains("52");
	};
	QCOMPARE(ask(ms), QByteArrayLiteral("\x1bP0+r4D73\x1b\\"));
	QVERIFY(!has_52(ask(attributes)));

	emulator.set_clipboard_writable(true);
	QCOMPARE(ask(ms), "\x1bP1+r4D73=" + QByteArray("\x1b]52;%p1%s;%p2%s\x1b\\").toHex().toUpper() + "\x1b\\");
	QVERIFY(has_52(ask(attributes)));

	bssh_term_features_t features;
	QString error;
	emulator.set_features(bssh_term_features_t::from_spec(QStringLiteral("-clipboard-write,-sixel"), error));
	QCOMPARE(ask(ms), QByteArrayLiteral("\x1bP0+r4D73\x1b\\"));
	QCOMPARE(ask(attributes), QByteArrayLiteral("\x1b[?1;2c"));
	emulator.set_features(bssh_term_features_t());

	/* The styles it says it has, done as it says them. */
	for (const char *name : { "Ss", "Se", "Smulx", "Setulc", "smxx", "rmxx", "Smol", "Rmol" }) {
		const QByteArray hex = QByteArray(name).toHex().toUpper();
		QVERIFY2(ask("\x1bP+q" + hex + "\x1b\\").startsWith("\x1bP1+r" + hex + '='), name);
	}
	emulator.feed("\x1b[4:3m\x1b[58:2:1:2:3m\x1b[9m\x1b[53mx\x1b[29m\x1b[55my");
	const bssh_cell_t x = emulator.screen().cell(0, 0), y = emulator.screen().cell(0, 1);
	QCOMPARE(int(x.underline()), int(bssh_cell_t::UNDERLINE_CURLY));
	QCOMPARE(x.underline_colour().rgb & 0xffffff, 0x010203u);
	QVERIFY((x.attrs & bssh_cell_t::STRIKE) && (x.style & bssh_cell_t::OVERLINE));
	QVERIFY(!(y.attrs & bssh_cell_t::STRIKE) && !(y.style & bssh_cell_t::OVERLINE));
}

void emulator_test::scrolling_past_a_full_screen_keeps_the_rows_in_order() {
	const int rows = 4;
	bssh_emulator emulator(20, rows);

	/*
	 * Fifty lines through a four-row screen: twelve full turns of the
	 * ring rather than the two or three the other scroll tests do. An
	 * offset that is right for the first lap and wrong after it -- the
	 * classic ring mistake -- survives a short test and dies here.
	 */
	for (int i = 0; i < 50; ++i) {
		emulator.feed(QByteArrayLiteral("line") + QByteArray::number(i)
		               + QByteArrayLiteral("\r\n"));
	}

	const QStringList visible = emulator.screen().to_text().split(QLatin1Char('\n'));

	/*
	 * Three lines and a blank, not four lines. Every line here ends in a
	 * newline, including the last, so the final one scrolls the screen
	 * once more and leaves the cursor on a fresh blank row -- which is
	 * what a shell prompt does too.
	 *
	 * Checked against the pre-ring implementation rather than reasoned
	 * about: with the rotation disabled and the old row-by-row memmove
	 * doing the work, the screen reads identically. That is what says
	 * this expectation describes the terminal rather than the ring.
	 */
	QCOMPARE(visible.value(0), QStringLiteral("line47"));
	QCOMPARE(visible.value(1), QStringLiteral("line48"));
	QCOMPARE(visible.value(2), QStringLiteral("line49"));
	QCOMPARE(visible.value(3), QString());
}

void emulator_test::scrolling_backwards_keeps_the_rows_in_order() {
	bssh_emulator emulator(20, 4);

	emulator.feed(QByteArrayLiteral("one\r\ntwo\r\nthree\r\nfour"));

	/*
	 * Reverse index at the top of the screen scrolls the other way, which
	 * is the branch of the rotation that subtracts rather than adds. It
	 * is the half a forward-only test never reaches, and getting its
	 * modulo wrong puts the rows in a plausible but wrong order rather
	 * than crashing.
	 */
	emulator.feed(QByteArrayLiteral("\x1b[H\x1bM"));

	const QStringList visible = emulator.screen().to_text().split(QLatin1Char('\n'));
	QCOMPARE(visible.value(0), QString());
	QCOMPARE(visible.value(1), QStringLiteral("one"));
	QCOMPARE(visible.value(2), QStringLiteral("two"));
	QCOMPARE(visible.value(3), QStringLiteral("three"));
}

void emulator_test::a_margin_scroll_leaves_the_rows_outside_it_alone() {
	bssh_emulator emulator(20, 5);

	emulator.feed(QByteArrayLiteral("top\r\nA\r\nB\r\nC\r\nbottom"));

	/*
	 * A scroll region covering rows 2-4 only (DECSTBM is 1-based), then a
	 * scroll inside it. Rotating the whole ring would be wrong here: the
	 * rows outside the margins must not move, so this has to fall back to
	 * moving rows one at a time.
	 *
	 * "top" and "bottom" staying put is the whole assertion.
	 */
	emulator.feed(QByteArrayLiteral("\x1b[2;4r"));
	emulator.feed(QByteArrayLiteral("\x1b[4;1H\r\n"));

	const QStringList visible = emulator.screen().to_text().split(QLatin1Char('\n'));
	QCOMPARE(visible.value(0), QStringLiteral("top"));
	QCOMPARE(visible.value(1), QStringLiteral("B"));
	QCOMPARE(visible.value(2), QStringLiteral("C"));
	QCOMPARE(visible.value(3), QString());
	QCOMPARE(visible.value(4), QStringLiteral("bottom"));
}

void emulator_test::focus_is_reported_only_when_the_remote_asked() {
	/*
	 * sec 7.1 tier 1's focus reporting, DEC mode 1004. libvterm parsed
	 * the mode from the start and emits the reports; nothing ever told it
	 * the focus had moved, so a remote could enable the mode and never
	 * hear anything -- indistinguishable, from the far end, from a
	 * terminal that does not support it at all.
	 *
	 * What wants it: an editor reloading a file changed underneath it.
	 * vim's autoread does nothing useful without this, because it only
	 * checks when something tells it to look.
	 */
	bssh_emulator emulator(80, 24);

	/*
	 * Silent until asked. A terminal that volunteers CSI I to a shell
	 * that never enabled 1004 is writing stray input into that shell --
	 * the bytes land in the command line.
	 */
	emulator.set_focused(true);
	emulator.set_focused(false);
	QCOMPARE(emulator.take_output(), QByteArray());

	/* The remote turns it on. */
	emulator.feed(QByteArrayLiteral("\x1b[?1004h"));
	emulator.take_output();

	emulator.set_focused(true);
	QCOMPARE(emulator.take_output(), QByteArrayLiteral("\x1b[I"));

	emulator.set_focused(false);
	QCOMPARE(emulator.take_output(), QByteArrayLiteral("\x1b[O"));

	/* And off again means silent again, which is the half people forget. */
	emulator.feed(QByteArrayLiteral("\x1b[?1004l"));
	emulator.take_output();

	emulator.set_focused(true);
	emulator.set_focused(false);
	QCOMPARE(emulator.take_output(), QByteArray());
}

void emulator_test::a_feature_spec_reads_left_to_right() {
	/*
	 * The spec is applied word by word rather than collected into a set,
	 * because that is the only order in which "none,+x" and "all,-x"
	 * both mean what they look like. A set-based reader has to invent a
	 * precedence rule, and whichever one it picks surprises somebody.
	 */
	QString error;

	const bssh_term_features_t all = bssh_term_features_t::from_spec(QString(), error);
	QVERIFY(error.isEmpty());
	for (const QString &name : bssh_term_features_t::every_name()) {
		bssh_term_features_t::feature_t feature = bssh_term_features_t::SIXEL;
		QVERIFY(bssh_term_features_t::from_name(name, feature));
		QVERIFY2(all.enabled(feature),
		          qPrintable(QStringLiteral("%1 must be on by default").arg(name)));
	}

	const bssh_term_features_t none =
	        bssh_term_features_t::from_spec(QStringLiteral("none"), error);
	QVERIFY(error.isEmpty());
	QVERIFY(!none.enabled(bssh_term_features_t::SIXEL));
	QVERIFY(!none.enabled(bssh_term_features_t::KITTY_KEYBOARD));

	const bssh_term_features_t only = bssh_term_features_t::from_spec(
	        QStringLiteral("none,+bracketed-paste"), error);
	QVERIFY(error.isEmpty());
	QVERIFY(only.enabled(bssh_term_features_t::BRACKETED_PASTE));
	QVERIFY(!only.enabled(bssh_term_features_t::SIXEL));

	const bssh_term_features_t most =
	        bssh_term_features_t::from_spec(QStringLiteral("-sixel,-kitty-graphics"), error);
	QVERIFY(error.isEmpty());
	QVERIFY(!most.enabled(bssh_term_features_t::SIXEL));
	QVERIFY(!most.enabled(bssh_term_features_t::KITTY_GRAPHICS));
	QVERIFY2(most.enabled(bssh_term_features_t::ITERM2_IMAGES),
	          "turning two off must not turn a third off");

	/*
	 * Order matters, and this is the case that proves it is read left to
	 * right rather than gathered: the same two words in the other order
	 * mean opposite things.
	 */
	const bssh_term_features_t last_wins =
	        bssh_term_features_t::from_spec(QStringLiteral("-sixel,all"), error);
	QVERIFY(error.isEmpty());
	QVERIFY(last_wins.enabled(bssh_term_features_t::SIXEL));

	/* And the round trip, which is what a stored preset writes back. */
	QCOMPARE(most.to_spec(), QStringLiteral("-sixel,-kitty-graphics"));
	QCOMPARE(all.to_spec(), QString());
	QCOMPARE(bssh_term_features_t::from_spec(most.to_spec(), error), most);
	QVERIFY(error.isEmpty());
}

void emulator_test::an_unknown_feature_name_is_refused() {
	/*
	 * Named rather than ignored, and this is the assertion that earns
	 * the type its error argument at all.
	 *
	 * A harness that misspells a feature -- "sixels", "kitty_keyboard" --
	 * would otherwise run its entire suite against a terminal that still
	 * had that feature switched on, and report a pass for a
	 * configuration nobody ever tested. That is worse than a crash: it
	 * is a green result about the wrong thing, which is the failure this
	 * project keeps paying for elsewhere.
	 */
	QString error;
	const bssh_term_features_t refused =
	        bssh_term_features_t::from_spec(QStringLiteral("-sixels"), error);

	QVERIFY2(!error.isEmpty(), "a name that is not a feature must be refused");
	QVERIFY2(error.contains(QStringLiteral("sixels")), "the message must name what was wrong");
	QVERIFY2(error.contains(QStringLiteral("sixel")),
	          "and list what would have been accepted");

	/*
	 * And it comes back with everything ON rather than half-applied. A
	 * refused spec must not leave the terminal in the state the first
	 * two words of it asked for.
	 */
	QCOMPARE(refused, bssh_term_features_t());
}

void emulator_test::a_switched_off_feature_is_not_advertised_either() {
	/*
	 * The rule the whole switch exists for, and the half a behaviour
	 * test cannot see: turning an extension off has to change what the
	 * terminal ANSWERS about it, not only what it does.
	 *
	 * sec 7.1 has already paid for both polarities of getting this
	 * wrong. DEC 2026 answered "0 -- not recognised" while the
	 * implementation existed, so clients fell back from a feature that
	 * was there; and it records the opposite for XTGETTCAP -- "a
	 * capability database is a promise: a client told bce will use it".
	 * A feature switched off but still advertised is that promise
	 * broken, and it is the more expensive direction, because the client
	 * goes ahead and nothing happens.
	 *
	 * Every case below asserts the PAIR: the extension does nothing, and
	 * the probe for it says so.
	 */
	QString error;
	const bssh_term_features_t none =
	        bssh_term_features_t::from_spec(QStringLiteral("none"), error);
	QVERIFY(error.isEmpty());

	/*
	 * Synchronised output is the sharpest of the four, because it has a
	 * real machine-readable "no": DECRPM 0 means "not recognised", which
	 * is the truth for a terminal that does not have it. With the feature
	 * on this same query answers 2.
	 */
	{
		bssh_emulator emulator(20, 4);
		emulator.set_features(none);

		emulator.feed(QByteArrayLiteral("\x1b[?2026$p"));
		QCOMPARE(emulator.take_output(), QByteArrayLiteral("\x1b[?2026;0$y"));

		emulator.feed(QByteArrayLiteral("\x1b[?2026h"));
		QVERIFY2(!emulator.synchronised_output(),
		          "and the mode itself must not engage");
	}

	/*
	 * Kitty's keyboard protocol answers nothing at all, which is what a
	 * terminal without it does -- kitty's own probe is "ask, and if no
	 * answer arrives before the DA1 you sent after it, there is none".
	 * Answering the query with zero flags would say something different
	 * and wrong: that the protocol is spoken and sitting at its lowest
	 * tier.
	 */
	{
		bssh_emulator emulator(20, 4);
		emulator.set_features(none);

		emulator.feed(QByteArrayLiteral("\x1b[>1u\x1b[?u"));
		QCOMPARE(emulator.take_output(), QByteArray());
	}

	/* Same shape for XTQMODKEYS. */
	{
		bssh_emulator emulator(20, 4);
		emulator.set_features(none);

		emulator.feed(QByteArrayLiteral("\x1b[>4;2m\x1b[?4m"));
		QCOMPARE(emulator.take_output(), QByteArray());
	}

	/*
	 * XTGETTCAP goes silent rather than answering the invalid form for
	 * every name. The two say different things: DCS 0 + r means "I speak
	 * XTGETTCAP and do not have that one", which would still advertise
	 * the protocol.
	 *
	 * And the query must still be CONSUMED. Both XTGETTCAP and sixel are
	 * DCS sequences ending in q, and sec 7.1 records what happens when
	 * one reaches the other's parser -- so the assertion is that nothing
	 * comes back AND nothing lands on the screen.
	 */
	{
		bssh_emulator emulator(20, 4);
		emulator.set_features(none);
		emulator.set_term_name(QStringLiteral("xterm-256color"));

		emulator.feed(QByteArrayLiteral("\x1bP+q544E\x1b\\"));
		QCOMPARE(emulator.take_output(), QByteArray());
		QCOMPARE(emulator.screen().to_text().trimmed(), QString());
	}

	/*
	 * And with everything ON, the same four probes answer -- which is
	 * what stops this test passing against an emulator that had simply
	 * stopped working. Without it, deleting the feature outright would
	 * be indistinguishable from switching it off.
	 */
	{
		bssh_emulator emulator(20, 4);

		emulator.feed(QByteArrayLiteral("\x1b[?2026$p"));
		QCOMPARE(emulator.take_output(), QByteArrayLiteral("\x1b[?2026;2$y"));

		emulator.feed(QByteArrayLiteral("\x1b[>1u\x1b[?u"));
		QVERIFY2(!emulator.take_output().isEmpty(), "kitty must answer when it is on");

		emulator.feed(QByteArrayLiteral("\x1b[>4;2m\x1b[?4m"));
		QCOMPARE(emulator.take_output(), QByteArrayLiteral("\x1b[>4;2m"));

		emulator.set_term_name(QStringLiteral("xterm-256color"));
		emulator.feed(QByteArrayLiteral("\x1bP+q544E\x1b\\"));
		QVERIFY2(!emulator.take_output().isEmpty(), "XTGETTCAP must answer when it is on");
	}
}

void emulator_test::the_kitty_graphics_query_is_answered() {
	/*
	 * kitty's "can you hear me" -- a=q with a one-pixel image, asking
	 * only whether anything is listening. It is the ONLY way a client
	 * can learn this protocol is available: there is no terminfo
	 * capability for kitty graphics and no DA parameter.
	 *
	 * It was unanswered. The query fell through to the transmit path,
	 * which decoded the four bytes into a 1x1 image and placed it, so a
	 * client that probes before using the protocol concluded the
	 * terminal had none while transmission worked perfectly.
	 *
	 * The exact bytes are the sibling qtty TUI's own probe, copied from
	 * its `src/backend/ansi/term_caps.cpp` rather than composed here --
	 * a probe written from this side would be testing what we think a
	 * client sends, which is the assumption that produced the gap.
	 */
	bssh_emulator emulator(20, 4);

	emulator.feed(QByteArrayLiteral("\x1b_Gi=31,s=1,v=1,a=q,t=d,f=24;AAAA\x1b\\"));

	const QByteArray answer = emulator.take_output();
	QVERIFY2(!answer.isEmpty(), "the query must be answered, or the protocol is invisible");

	/*
	 * The id is echoed so a client with more than one question in flight
	 * can match the answer, exactly as DECRPM echoes its mode. Asserted
	 * because an answer that dropped it would still look like a reply
	 * and would still be useless to a client that sent two.
	 */
	QCOMPARE(answer, QByteArrayLiteral("\x1b_Gi=31;OK\x1b\\"));

	/*
	 * And it stored NOTHING. A query that also places an image is worse
	 * than one that is ignored: the probe would leave a stray pixel on
	 * screen at whatever the cursor was.
	 */
	QCOMPARE(emulator.images().placements().size(), 0);
}

/*
 * kitty graphics' o=z: zlib-compressed pixels, inflated and drawn. And a
 * query answered as kitty answers it, by loading the pixel: qtty asks a
 * second time with it compressed (i=32, its own bytes below) and sends
 * every picture compressed where the answer is OK. This terminal said OK
 * to anything, so inside it qtty's pictures were never drawn. A payload
 * that will not load is answered with an error; one that inflates past
 * what any image may need is refused rather than allocated.
 */
void emulator_test::a_compressed_picture_is_drawn_and_said_so() {
	bssh_emulator emulator(20, 4);
	emulator.feed(QByteArrayLiteral("\x1b_Gi=31,s=1,v=1,a=q,t=d,f=24;AAAA\x1b\\"
	                                "\x1b_Gi=32,s=1,v=1,a=q,t=d,f=24,o=z;eJxjYGAAAAADAAE=\x1b\\"));
	QCOMPARE(emulator.take_output(), QByteArrayLiteral("\x1b_Gi=31;OK\x1b\\\x1b_Gi=32;OK\x1b\\"));

	emulator.feed(QByteArrayLiteral("\x1b_Gi=33,s=1,v=1,a=q,t=d,f=24,o=z;AAAA\x1b\\"));
	QVERIFY2(emulator.take_output().startsWith("\x1b_Gi=33;EINVAL"), "a pixel that will not load is OK");
	QCOMPARE(emulator.images().placements().size(), 0);

	/* Two pixels, red then blue, compressed: zlib's stream, without the
	 * length qCompress puts in front. */
	const QByteArray pixels("\xff\x00\x00\x00\x00\xff", 6);
	const QByteArray zlib = qCompress(pixels).mid(4);
	emulator.feed("\x1b_Ga=T,f=24,s=2,v=1,o=z;" + zlib.toBase64() + "\x1b\\");
	QCOMPARE(emulator.images().placements().size(), 1);
	const QImage image = emulator.images().placements().first().image;
	QCOMPARE(image.size(), QSize(2, 1));
	QCOMPARE(image.pixel(0, 0) & 0xffffff, QRgb(0xff0000));
	QCOMPARE(image.pixel(1, 0) & 0xffffff, QRgb(0x0000ff));

	/* 40 MB of zeros, some kilobytes compressed, claiming a modest image:
	 * the inflate stops past what any image may need, rather than holding
	 * 40 MB to cut 4 out of. */
	const QByteArray bomb = qCompress(QByteArray(40 * 1024 * 1024, '\0'), 9).mid(4);
	emulator.feed("\x1b_Ga=T,f=32,s=1000,v=1000,o=z;" + bomb.toBase64() + "\x1b\\");
	QCOMPARE(emulator.images().placements().size(), 1);

	/* Within that, but more pixels than any image may have: refused, as a
	 * PNG of that size is. */
	const QByteArray wide = qCompress(QByteArray(3000 * 3000 * 3, '\0'), 9).mid(4);
	emulator.feed("\x1b_Ga=T,f=24,s=3000,v=3000,o=z;" + wide.toBase64() + "\x1b\\");
	QCOMPARE(emulator.images().placements().size(), 1);
}

void emulator_test::decrqm_answers_for_the_alternate_screen() {
	/*
	 * libvterm implements 1049 and does not answer DECRQM for it: its
	 * table knows 1047 and stops there, so `CSI ? 1049 $p` came back
	 * "0 -- not recognised" while `CSI ? 1049 h` worked perfectly.
	 *
	 * The same defect sec 7.1 records for DEC 2026, and it costs more
	 * here: 1049 is what a full-screen program uses to avoid destroying
	 * the user's scrollback, so a client told the terminal lacks it
	 * either gives up the alternate screen or falls back to clearing the
	 * primary one.
	 */
	bssh_emulator emulator(20, 4);

	emulator.feed(QByteArrayLiteral("\x1b[?1049$p"));
	QCOMPARE(emulator.take_output(), QByteArrayLiteral("\x1b[?1049;2$y"));

	/* And "1" once it is on, which is the half that proves the answer is
	 * read from the state rather than hardcoded. */
	emulator.feed(QByteArrayLiteral("\x1b[?1049h"));
	QVERIFY(emulator.alternate_screen());

	emulator.feed(QByteArrayLiteral("\x1b[?1049$p"));
	QCOMPARE(emulator.take_output(), QByteArrayLiteral("\x1b[?1049;1$y"));

	emulator.feed(QByteArrayLiteral("\x1b[?1049l"));
	emulator.feed(QByteArrayLiteral("\x1b[?1049$p"));
	QCOMPARE(emulator.take_output(), QByteArrayLiteral("\x1b[?1049;2$y"));
}

void emulator_test::the_terminal_answers_for_itself_not_for_libvterm() {
	/*
	 * Two questions about WHICH TERMINAL this is, both of which libvterm
	 * answered for itself -- reasonably, since it has no way to know what
	 * is built on top of it, and wrongly for every embedder. Patch 0006
	 * hands both to the fallback first.
	 *
	 * DA1 is the conventional place to advertise sixel, as parameter 4.
	 * libvterm answers "?1;2c" and cannot say more, so a client probing
	 * for sixel the standard way was told there was none while this
	 * terminal decodes it. qtty reads DA1 for exactly that parameter, so
	 * it was compositing in half-blocks against a terminal that can draw
	 * pixels.
	 */
	bssh_emulator emulator(20, 4);

	emulator.feed(QByteArrayLiteral("\x1b[c"));

#ifdef BSSH_NO_SIXEL
	/*
	 * Built without a decoder, which is the Android build. Claiming 4
	 * there would be this same defect pointed the other way, so the
	 * answer falls back to libvterm's.
	 */
	QCOMPARE(emulator.take_output(), QByteArrayLiteral("\x1b[?1;2c"));
#else
	QCOMPARE(emulator.take_output(), QByteArrayLiteral("\x1b[?1;2;4c"));

	/*
	 * And it stops claiming sixel when sixel is switched off. This is
	 * the pair sec 7.1 insists on -- a switch that silences the
	 * behaviour and leaves the advertisement is the expensive direction,
	 * and DA1 is the one advertisement that is a positive claim rather
	 * than an answer to a direct question.
	 */
	QString error;
	bssh_emulator quiet(20, 4);
	quiet.set_features(bssh_term_features_t::from_spec(QStringLiteral("-sixel"), error));
	QVERIFY(error.isEmpty());

	quiet.feed(QByteArrayLiteral("\x1b[c"));
	QCOMPARE(quiet.take_output(), QByteArrayLiteral("\x1b[?1;2c"));
#endif

	/*
	 * XTVERSION named the library rather than the program the user ran,
	 * which is precisely what XTVERSION exists to prevent. Asserted on
	 * the NAME rather than on the whole string, because the version
	 * moves with every release and a test that pinned it would fail for
	 * the one reason that is not a defect.
	 */
	bssh_emulator named(20, 4);
	named.feed(QByteArrayLiteral("\x1b[>q"));

	const QByteArray version = named.take_output();
	QVERIFY2(version.startsWith(QByteArrayLiteral("\x1bP>|BeerSSH(")), version.constData());
	QVERIFY2(version.endsWith(QByteArrayLiteral(")\x1b\\")), version.constData());
	QVERIFY2(!version.contains(QByteArrayLiteral("libvterm")),
	          "the answer must not name the library this is built on");
}

void emulator_test::the_terminal_answers_the_questions_a_compositing_client_asks() {
	/*
	 * Three questions asked by the sibling qtty TUI, reported from its
	 * end with what each silence costs it. None is required of a
	 * terminal; all three are cheap and all three are true of this one,
	 * which is sec 7.1's whole test for whether to answer.
	 */
	bssh_emulator emulator(20, 4);

	/*
	 * OSC 11, ranked first by the asker. Every graphics tier below kitty
	 * composites an image's alpha against the terminal background, and
	 * with no answer it has to assume one -- dark grey, which haloes
	 * every translucent edge on a light theme. A visible artefact caused
	 * entirely by a question going unanswered.
	 *
	 * Each channel is DOUBLED to sixteen bits rather than shifted, which
	 * is the trap in xterm's format: 0xff must come back 0xffff, not
	 * 0xff00, or white is not quite white. The value below is chosen so
	 * the two would differ.
	 */
	emulator.set_colours(qRgb(0xff, 0x80, 0x00), qRgb(0x11, 0x22, 0x33));

	emulator.feed(QByteArrayLiteral("\x1b]11;?\x1b\\"));
	QCOMPARE(emulator.take_output(),
	          QByteArrayLiteral("\x1b]11;rgb:1111/2222/3333\x1b\\"));

	emulator.feed(QByteArrayLiteral("\x1b]10;?\x1b\\"));
	QCOMPARE(emulator.take_output(),
	          QByteArrayLiteral("\x1b]10;rgb:ffff/8080/0000\x1b\\"));

	/* One set answers nothing, and is what is answered afterwards. */
	emulator.feed(QByteArrayLiteral("\x1b]11;#ff0000\x1b\\"));
	QCOMPARE(emulator.take_output(), QByteArray());

	emulator.feed(QByteArrayLiteral("\x1b]11;?\x1b\\\x1b]111\x1b\\\x1b]11;?\x1b\\"));
	QCOMPARE(emulator.take_output(),
	          QByteArrayLiteral("\x1b]11;rgb:ffff/0000/0000\x1b\\\x1b]11;rgb:1111/2222/3333\x1b\\"));

	/* OSC 12, the cursor's, asked the same way; set, and put back. */
	emulator.set_cursor_colour(qRgb(0x44, 0x55, 0x66));
	emulator.feed(QByteArrayLiteral("\x1b]12;#ff0000\x1b\\\x1b]112\x1b\\"));
	emulator.feed(QByteArrayLiteral("\x1b]12;?\x1b\\"));
	QCOMPARE(emulator.take_output(),
	          QByteArrayLiteral("\x1b]12;rgb:4444/5555/6666\x1b\\"));

	/*
	 * CSI 16 t, the cell in pixels. Without it an image's aspect ratio
	 * cannot be preserved: a half-block pixel is one cell wide and half
	 * a cell tall, so assuming 1:2 squashes every picture on a terminal
	 * whose cells are not that shape.
	 *
	 * HEIGHT BEFORE WIDTH, which is xterm's order and the reverse of how
	 * everything else in this file reads. The cell here is deliberately
	 * not square, so a reply with the two the other way round fails.
	 */
	emulator.set_cell_pixels(9, 20);

	emulator.feed(QByteArrayLiteral("\x1b[16t"));
	QCOMPARE(emulator.take_output(), QByteArrayLiteral("\x1b[6;20;9t"));

	/* CSI 14 t, the text area: the grid multiplied by the cell. */
	emulator.feed(QByteArrayLiteral("\x1b[14t"));
	QCOMPARE(emulator.take_output(), QByteArrayLiteral("\x1b[4;80;180t"));

	/* CSI 18 t, the text area in characters, rows before columns. */
	emulator.feed(QByteArrayLiteral("\x1b[18t"));
	QCOMPARE(emulator.take_output(), QByteArrayLiteral("\x1b[8;4;20t"));

	/*
	 * And every OTHER window op stays silent, permanently. The rest of
	 * that family moves, resizes, raises and iconifies the window, and a
	 * remote host does not get to rearrange the user's desktop --
	 * reporting a size and acting on one are different powers that
	 * happen to share a final byte. Asserted here because the two above
	 * are the first CSI t this terminal has ever answered, and the
	 * cheapest way to grow that into something worse is a later `t`
	 * handler written beside them.
	 */
	emulator.feed(QByteArrayLiteral("\x1b[1t"));      /* de-iconify */
	emulator.feed(QByteArrayLiteral("\x1b[3;10;10t")); /* move */
	emulator.feed(QByteArrayLiteral("\x1b[8;24;80t")); /* resize the grid */
	emulator.feed(QByteArrayLiteral("\x1b[11t"));     /* report state */
	QCOMPARE(emulator.take_output(), QByteArray());
	QCOMPARE(emulator.screen().rows(), 4);
	QCOMPARE(emulator.screen().cols(), 20);

	/*
	 * Tc, which is the same claim as RGB in the other spelling. Both are
	 * true of this terminal (sec 7); answering one and declining the
	 * other told a client that asked the second way there was no
	 * truecolor. A boolean, so the reply carries the name and no value.
	 */
	emulator.feed(QByteArrayLiteral("\x1bP+q5463\x1b\\"));   /* Tc */
	QCOMPARE(emulator.take_output(), QByteArrayLiteral("\x1bP1+r5463\x1b\\"));

	/* And declining still works, or the change above would have made
	 * every capability true. */
	emulator.feed(QByteArrayLiteral("\x1bP+q626365\x1b\\"));  /* bce */
	QCOMPARE(emulator.take_output(), QByteArrayLiteral("\x1bP0+r626365\x1b\\"));

	/*
	 * Both new answers are switchable, and switching them off silences
	 * them -- the pair sec 7.1 insists on.
	 */
	QString error;
	bssh_emulator quiet(20, 4);
	quiet.set_features(bssh_term_features_t::from_spec(
	        QStringLiteral("-colour-query,-window-size"), error));
	QVERIFY(error.isEmpty());

	quiet.feed(QByteArrayLiteral("\x1b]11;?\x1b\\"));
	quiet.feed(QByteArrayLiteral("\x1b[16t"));
	quiet.feed(QByteArrayLiteral("\x1b[18t"));
	quiet.feed(QByteArrayLiteral("\x1b]12;?\x1b\\"));
	QCOMPARE(quiet.take_output(), QByteArray());
}

void emulator_test::a_mode_libvterm_models_can_still_be_declined() {
	/*
	 * The three tier-1 extensions -- bracketed paste, the mouse family
	 * and focus reporting -- are modes libvterm models: it parses them,
	 * holds their state and answers DECRQM from it. Declining one was
	 * therefore impossible from above, and suppressing only the
	 * behaviour would have left this terminal reporting the mode as
	 * present while ignoring it.
	 *
	 * Patches 0002 and 0004 now consult the fallback BEFORE libvterm's
	 * own switch, which is the whole of what makes this reachable.
	 *
	 * The distinction asserted here is the one the consumer asked for by
	 * name: "0" is not-recognised and is the only definite no, while "2"
	 * is recognised-but-reset and leaves a client believing the mode is
	 * there and enabling it again. A veto that produced 2 would be no
	 * better than none.
	 */
	QString error;

	{
		bssh_emulator emulator(20, 4);
		emulator.set_features(bssh_term_features_t::from_spec(
		        QStringLiteral("-sgr-mouse"), error));
		QVERIFY(error.isEmpty());

		/*
		 * Enabled first, exactly as a client does before asking -- the
		 * answer must not depend on the terminal never having been
		 * told to turn the mode on.
		 */
		emulator.feed(QByteArrayLiteral("\x1b[?1006h\x1b[?1006$p"));
		QCOMPARE(emulator.take_output(), QByteArrayLiteral("\x1b[?1006;0$y"));

		/* The whole family, not just the encoding. */
		emulator.feed(QByteArrayLiteral("\x1b[?1000h\x1b[?1000$p"));
		QCOMPARE(emulator.take_output(), QByteArrayLiteral("\x1b[?1000;0$y"));

		/*
		 * And the behaviour is gone with it: the mode never reached
		 * libvterm, so nothing downstream believes the mouse is on.
		 */
		emulator.feed(QByteArrayLiteral("\x1b[?1002h"));
		QVERIFY2(!emulator.mouse_reporting(),
		          "a declined mode must not take effect either");
	}

	{
		bssh_emulator emulator(20, 4);
		emulator.set_features(bssh_term_features_t::from_spec(
		        QStringLiteral("-bracketed-paste"), error));
		QVERIFY(error.isEmpty());

		emulator.feed(QByteArrayLiteral("\x1b[?2004h\x1b[?2004$p"));
		QCOMPARE(emulator.take_output(), QByteArrayLiteral("\x1b[?2004;0$y"));

		/* Declined, so no paste is bracketed and the warning stands. */
		QVERIFY(!emulator.bracketed_paste());
	}

	{
		bssh_emulator emulator(20, 4);
		emulator.set_features(bssh_term_features_t::from_spec(
		        QStringLiteral("-focus-reporting"), error));
		QVERIFY(error.isEmpty());

		emulator.feed(QByteArrayLiteral("\x1b[?1004h\x1b[?1004$p"));
		QCOMPARE(emulator.take_output(), QByteArrayLiteral("\x1b[?1004;0$y"));

		/*
		 * And nothing is volunteered on focus. A terminal that writes
		 * CSI I to a shell which never enabled 1004 is putting stray
		 * bytes on that shell's command line -- and here the shell
		 * DID ask, and was declined, which is the case most likely to
		 * be got wrong.
		 */
		emulator.set_focused(true);
		emulator.set_focused(false);
		QCOMPARE(emulator.take_output(), QByteArray());
	}

	/*
	 * With everything on, the same three answer "1" -- enabled. Without
	 * this the whole test would pass against an emulator that had
	 * stopped answering DECRQM at all, which is the vacuous form of
	 * every assertion above.
	 */
	{
		bssh_emulator emulator(20, 4);

		emulator.feed(QByteArrayLiteral("\x1b[?1006h\x1b[?1006$p"));
		QCOMPARE(emulator.take_output(), QByteArrayLiteral("\x1b[?1006;1$y"));

		emulator.feed(QByteArrayLiteral("\x1b[?2004h\x1b[?2004$p"));
		QCOMPARE(emulator.take_output(), QByteArrayLiteral("\x1b[?2004;1$y"));

		emulator.feed(QByteArrayLiteral("\x1b[?1004h\x1b[?1004$p"));
		QCOMPARE(emulator.take_output(), QByteArrayLiteral("\x1b[?1004;1$y"));
	}
}

void emulator_test::the_palette_query_reports_the_hosts_own_sixteen() {
	/*
	 * OSC 4, ranked first by the sibling qtty TUI with a cost worth
	 * recording because it is the kind nobody reports. Its colour model
	 * quantises into the 256-colour palette and assumed xterm's default
	 * table. Indices 16 to 255 are a formula every terminal computes
	 * identically, so those were right; 0 to 15 are the user's scheme,
	 * so every quantised colour landing there was computed against the
	 * wrong table. The output does not look broken, it looks slightly
	 * off.
	 *
	 * The low sixteen here are deliberately nothing like xterm's, so a
	 * reply that fell back to the standard table fails.
	 */
	QRgb scheme[16];
	for (int i = 0; i < 16; ++i) scheme[i] = qRgb(i * 16, 255 - i * 16, 0x40);

	bssh_emulator emulator(20, 4);
	emulator.set_palette(scheme);

	emulator.feed(QByteArrayLiteral("\x1b]4;1;?\x1b\\"));
	QCOMPARE(emulator.take_output(),
	          QByteArrayLiteral("\x1b]4;1;rgb:1010/efef/4040\x1b\\"));

	/*
	 * Several pairs in one query, answered one reply each -- the same
	 * reason XTGETTCAP answers one name at a time: a single reply
	 * covering several indices has to say one thing about all of them.
	 */
	emulator.feed(QByteArrayLiteral("\x1b]4;0;?;15;?\x1b\\"));
	QCOMPARE(emulator.take_output(),
	          QByteArrayLiteral("\x1b]4;0;rgb:0000/ffff/4040\x1b\\")
	          + QByteArrayLiteral("\x1b]4;15;rgb:f0f0/0f0f/4040\x1b\\"));

	/*
	 * And above 15 the answer is the standard formula, NOT the scheme --
	 * a program asking for colour 137 has asked for a particular RGB
	 * value rather than for the user's taste, and this is the half a
	 * client could already compute for itself. Checked against the
	 * shared helper the renderer paints with, so the two cannot drift:
	 * a client quantising into this palette relies on them agreeing.
	 */
	emulator.feed(QByteArrayLiteral("\x1b]4;137;?\x1b\\"));

	const QRgb expected = bssh_palette_colour(scheme, 137);
	QCOMPARE(emulator.take_output(),
	          QByteArrayLiteral("\x1b]4;137;rgb:")
	          + QByteArray::number(qRed(expected), 16).rightJustified(2, '0').repeated(2)
	          + QByteArrayLiteral("/")
	          + QByteArray::number(qGreen(expected), 16).rightJustified(2, '0').repeated(2)
	          + QByteArrayLiteral("/")
	          + QByteArray::number(qBlue(expected), 16).rightJustified(2, '0').repeated(2)
	          + QByteArrayLiteral("\x1b\\"));

	/* One set is not answered, and is the program's until it puts it back. */
	emulator.feed(QByteArrayLiteral("\x1b]4;1;#ff0000\x1b\\"));
	QCOMPARE(emulator.take_output(), QByteArray());

	emulator.feed(QByteArrayLiteral("\x1b]4;1;?\x1b\\\x1b]104;1\x1b\\\x1b]4;1;?\x1b\\"));
	QCOMPARE(emulator.take_output(),
	          QByteArrayLiteral("\x1b]4;1;rgb:ffff/0000/0000\x1b\\\x1b]4;1;rgb:1010/efef/4040\x1b\\"));

	/* An index outside the palette is declined rather than clamped: a
	 * client told colour 999 is grey would believe it exists. */
	emulator.feed(QByteArrayLiteral("\x1b]4;999;?\x1b\\"));
	QCOMPARE(emulator.take_output(), QByteArray());

	/* And it goes quiet with the feature off, like its two siblings. */
	QString error;
	bssh_emulator quiet(20, 4);
	quiet.set_palette(scheme);
	quiet.set_features(bssh_term_features_t::from_spec(
	        QStringLiteral("-colour-query"), error));
	QVERIFY(error.isEmpty());

	quiet.feed(QByteArrayLiteral("\x1b]4;1;?\x1b\\"));
	QCOMPARE(quiet.take_output(), QByteArray());
}

void emulator_test::a_remote_cannot_grow_the_title_without_limit() {
	/*
	 * The title arrives as fragments and needs no terminator to keep
	 * arriving, so a host that opens an OSC title and never closes it grew
	 * this buffer for as long as it kept typing -- and the string reaches
	 * the tab label, the window title and, on Android, the notification.
	 *
	 * on_selection_set already caps OSC 52 for exactly this reason, six
	 * hundred lines away in the same file: libvterm hands a long string
	 * over in pieces as its own buffer fills, so accumulating them without
	 * a bound of our own lets the REMOTE decide how much memory this
	 * costs. The title was the one remote-controlled buffer with no cap,
	 * next to a scrollback with a line limit and an image store with a
	 * memory budget.
	 */
	bssh_emulator emulator(80, 24);
	QSignalSpy spy(&emulator, &bssh_emulator::title_changed);

	emulator.feed(QByteArrayLiteral("\x1b]0;"));
	for (int i = 0; i < 64; ++i) {
		emulator.feed(QByteArray(4096, 'A'));
	}
	emulator.feed(QByteArrayLiteral("\x1b\\"));

	QCOMPARE(spy.count(), 1);
	const QString title = spy.first().first().toString();

	QVERIFY2(title.size() <= 1024,
	          qPrintable(QStringLiteral("a quarter-megabyte title survived at %1 characters")
	                      .arg(title.size())));

	/*
	 * The control, so this cannot pass against a terminal that dropped
	 * titles altogether: an ordinary one arrives whole.
	 */
	QSignalSpy ordinary(&emulator, &bssh_emulator::title_changed);
	emulator.feed(QByteArrayLiteral("\x1b]0;a sensible name\x1b\\"));
	QCOMPARE(ordinary.count(), 1);
	QCOMPARE(ordinary.first().first().toString(), QStringLiteral("a sensible name"));
}

void emulator_test::a_switched_off_image_protocol_costs_no_memory() {
	/*
	 * The half a feature switch did not cover. sixel, kitty graphics and
	 * iTerm2 images each tested features.enabled AFTER buffering the whole
	 * payload, so a host could spend this terminal's memory on a protocol
	 * the user had turned OFF -- and on Android, which builds without
	 * libsixel entirely, on one it cannot even decode.
	 *
	 * Asserted through what the terminal does rather than by reading a
	 * buffer: with sixel off, a large payload must leave no image and must
	 * not disturb the screen, and the terminal must still be working
	 * afterwards. A buffer this test cannot see is exactly the thing the
	 * cap exists to bound, so the observable claim is that the session
	 * survives an oversized one and keeps its senses.
	 */
	bssh_emulator emulator(80, 24);

	bssh_term_features_t off;
	off.set(bssh_term_features_t::SIXEL, false);
	emulator.set_features(off);

	emulator.feed(QByteArrayLiteral("\x1bPq"));
	for (int i = 0; i < 64; ++i) {
		emulator.feed(QByteArray(4096, '?'));
	}
	emulator.feed(QByteArrayLiteral("\x1b\\"));

	QCOMPARE(emulator.images().count(), 0);

	/*
	 * And the terminal still works, which is the control: a parser left
	 * wedged by the oversized payload would fail here rather than above.
	 */
	emulator.feed(QByteArrayLiteral("after"));
	QVERIFY2(emulator.screen().to_text().contains(QStringLiteral("after")),
	          qPrintable(QStringLiteral("the terminal has to keep working after an "
	                                     "oversized payload; screen holds: ")
	                      + emulator.screen().to_text().left(80)));
}

void emulator_test::the_kitty_query_reports_only_the_flags_in_force() {
	/*
	 * The query answered with whatever had been pushed, so a program that
	 * asked for flags this terminal did not have was told it had them.
	 * What is reported is what is in force: the five the protocol defines
	 * (all implemented since 2026-09-30), and nothing above them.
	 */
	bssh_emulator emulator(40, 5);
	emulator.set_features(bssh_term_features_t());

	emulator.feed(QByteArrayLiteral("\x1b[>127u"));
	emulator.take_output();
	emulator.feed(QByteArrayLiteral("\x1b[?u"));
	QCOMPARE(emulator.take_output(), QByteArrayLiteral("\x1b[?31u"));

	/* Set, and add with mode 2: an undefined bit stays out. */
	emulator.feed(QByteArrayLiteral("\x1b[=1u"));
	emulator.feed(QByteArrayLiteral("\x1b[=64;2u"));
	QCOMPARE(emulator.kitty_keyboard_flags(), 1);

	/*
	 * A push of an undefined flag alone leaves nothing in force, so
	 * Escape stays the legacy byte rather than a CSI u the program was
	 * never promised.
	 */
	emulator.feed(QByteArrayLiteral("\x1b[>64u"));
	QCOMPARE(emulator.kitty_keyboard_flags(), 0);
	emulator.take_output();
	emulator.send_key(bssh_emulator::KEY_ESCAPE, 0);
	QCOMPARE(emulator.take_output(), QByteArrayLiteral("\x1b"));
}

/*
 * Moving a session to another process (project.md sec 8.4) carries the
 * terminal as bytes: export_state() in one emulator, import_state() into a
 * fresh one of the same size. The second must be indistinguishable from
 * the first -- the same cells, hyperlinks, history, picture and modes --
 * and must then react to the same input the same way, including a
 * sequence and a character the stream stopped in the middle of.
 */
namespace {

/* Every observable of two terminals, compared; a description of the first
 * difference, or empty when there is none. */
QString first_difference(const bssh_emulator &a, const bssh_emulator &b) {
	const bssh_screen &one = a.screen();
	const bssh_screen &two = b.screen();
	if (one.cursor_row() != two.cursor_row() || one.cursor_col() != two.cursor_col())
		return QStringLiteral("cursor %1,%2 against %3,%4").arg(one.cursor_row())
		        .arg(one.cursor_col()).arg(two.cursor_row()).arg(two.cursor_col());
	if (one.cursor_visible() != two.cursor_visible()) return QStringLiteral("cursor visibility");
	for (int row = 0; row < one.rows(); ++row) {
		for (int col = 0; col < one.cols(); ++col) {
			const bssh_cell_t &x = one.cell(row, col);
			const bssh_cell_t &y = two.cell(row, col);
			if (x.ch != y.ch || !(x.fg == y.fg) || !(x.bg == y.bg) || x.attrs != y.attrs ||
			    x.width != y.width || x.link != y.link)
				return QStringLiteral("cell %1,%2: '%3' against '%4'").arg(row).arg(col)
				        .arg(QString::fromUcs4(&x.ch, 1)).arg(QString::fromUcs4(&y.ch, 1));
			if (x.link && a.link_uri(x.link) != b.link_uri(y.link)) return QStringLiteral("link uri");
		}
	}
	if (a.scrollback().count() != b.scrollback().count()) return QStringLiteral("history length");
	if (a.scrollback().base() != b.scrollback().base()) return QStringLiteral("history base");
	for (int i = 0; i < a.scrollback().count(); ++i) {
		const QList<bssh_cell_t> &x = a.scrollback().line(i);
		const QList<bssh_cell_t> &y = b.scrollback().line(i);
		if (x.size() != y.size()) return QStringLiteral("history line %1 length").arg(i);
		for (int j = 0; j < x.size(); ++j)
			if (x.at(j).ch != y.at(j).ch || !(x.at(j).fg == y.at(j).fg))
				return QStringLiteral("history line %1 cell %2").arg(i).arg(j);
	}
	if (a.alternate_screen() != b.alternate_screen()) return QStringLiteral("alternate screen");
	if (a.mouse_reporting() != b.mouse_reporting()) return QStringLiteral("mouse reporting");
	if (a.kitty_keyboard_flags() != b.kitty_keyboard_flags()) return QStringLiteral("kitty flags");
	if (a.kitty_stack_depth() != b.kitty_stack_depth()) return QStringLiteral("kitty stack");
	if (a.link_count() != b.link_count())
		return QStringLiteral("%1 links against %2").arg(a.link_count()).arg(b.link_count());
	if (a.images().count() != b.images().count()) return QStringLiteral("picture count");
	for (int i = 0; i < a.images().count(); ++i) {
		const bssh_image_placement_t &x = a.images().placements().at(i);
		const bssh_image_placement_t &y = b.images().placements().at(i);
		if (x.id != y.id || x.row != y.row || x.col != y.col || x.cols != y.cols ||
		    x.rows != y.rows || a.images().image(x) != b.images().image(y))
			return QStringLiteral("picture %1").arg(i);
	}
	if (a.images().memory_used() != b.images().memory_used()) {
		return QStringLiteral("pictures take %1 bytes against %2")
		        .arg(a.images().memory_used()).arg(b.images().memory_used());
	}
	return QString();
}

}  // namespace

void emulator_test::a_terminal_moves_whole_into_another_emulator() {
	bssh_emulator from(40, 10);
	/* A short history, so lines leave its top and its numbering moves:
	 * at the default 5000 the base stays 0 on both sides and a move that
	 * dropped it passed. */
	from.set_scrollback_lines(10);
	QString title;
	connect(&from, &bssh_emulator::title_changed, this, [&title](const QString &t) { title = t; });

	/* History, colours, a hyperlink and a title on the primary screen. */
	for (int i = 0; i < 25; ++i) from.feed(QByteArray("\x1b[3") + char('1' + i % 7) + "mline " + QByteArray::number(i) + "\r\n");
	from.feed(QByteArrayLiteral("\x1b[0m\x1b]8;;https://example.org/moved\x1b\\a link\x1b]8;;\x1b\\ \x1b]2;moved title\x1b\\"));
	/* A picture, by kitty's protocol: 2x2 raw RGB. */
	from.feed(QByteArrayLiteral("\x1b_Ga=T,f=24,s=2,v=2,i=7;/wAAAP8AAAD/////\x1b\\"));
	/* Modes a program leaves set: cursor keys, mouse, a kitty keyboard
	 * push, a cursor shape, then the alternate screen with text on it. */
	from.feed(QByteArrayLiteral("\x1b[?1h\x1b[?1000h\x1b[?1006h\x1b[>1u\x1b[5 q"));
	from.feed(QByteArrayLiteral("\x1b[?1049h\x1b[2;3Hon the alternate screen \x1b[1;4mbold"));
	/* A link where it is SEEN: the primary screen's is behind the
	 * alternate one, and a move that dropped the links passed. */
	from.feed(QByteArrayLiteral("\x1b[0m\x1b[4;1H\x1b]8;;https://example.org/alt\x1b\\alt link\x1b]8;;\x1b\\"));
	/*
	 * And the stream stopped part-way through a CSI. libvterm holds that
	 * one itself -- this layer holds back only a UTF-8 tail and a lone
	 * ESC -- so it is libvterm's parser that has to arrive mid-sequence.
	 * The character split is a move of its own, below: both at once
	 * garble the continuation identically on both sides, and the first
	 * version of this test passed with the parser's place thrown away.
	 */
	from.feed(QByteArrayLiteral("\x1b[3"));
	from.take_output();
	QVERIFY2(from.images().count() == 1, "the picture never landed, so it would not be tested");
	QVERIFY(from.alternate_screen());
	QVERIFY(from.mouse_reporting());
	QVERIFY(from.scrollback().count() > 0);
	QVERIFY2(from.scrollback().base() > 0, "no line left the history, so its numbering is untested");
	QVERIFY2(from.screen().cell(3, 0).link != 0, "the link on the alternate screen is not there to test");

	const QByteArray state = from.export_state();
	QVERIFY(!state.isEmpty());

	bssh_emulator to(40, 10);
	to.set_scrollback_lines(10);
	QString to_title, to_cursor;
	bool to_alternate = false;
	connect(&to, &bssh_emulator::title_changed, this, [&to_title](const QString &t) { to_title = t; });
	connect(&to, &bssh_emulator::cursor_shape_changed, this, [&to_cursor](const QString &s) { to_cursor = s; });
	connect(&to, &bssh_emulator::alternate_screen_changed, this, [&to_alternate](bool on) { to_alternate = on; });
	QVERIFY(to.import_state(state));

	const QString moved = first_difference(from, to);
	QVERIFY2(moved.isEmpty(), qPrintable(QStringLiteral("after the move: ") + moved));
	QCOMPARE(to_title, QStringLiteral("moved title"));
	QCOMPARE(to_title, title);
	QVERIFY(to_alternate);
	QCOMPARE(to_cursor, QStringLiteral("bar"));

	/* The same continuation into both: the rest of the CSI, which makes it
	 * SGR 31 -- red -- rather than text, then more text. */
	const QByteArray rest = QByteArrayLiteral("1mred \x1b[0mafter");
	from.feed(rest);
	to.feed(rest);
	const QString continued = first_difference(from, to);
	QVERIFY2(continued.isEmpty(), qPrintable(QStringLiteral("after the same input: ") + continued));
	QVERIFY2(to.screen().to_text().contains(QStringLiteral("red after")),
	          "the CSI's tail was printed rather than finishing the sequence");

	/* Cursor-key mode moved too: Up is ESC O A in both, not ESC [ A. */
	from.take_output();
	to.take_output();
	from.send_key(bssh_emulator::KEY_UP, 0);
	to.send_key(bssh_emulator::KEY_UP, 0);
	const QByteArray up = from.take_output();
	QCOMPARE(to.take_output(), up);
	QCOMPARE(up, QByteArrayLiteral("\x1bOA"));

	/* And leaving the alternate screen finds the primary one intact. */
	from.feed(QByteArrayLiteral("\x1b[?1049l"));
	to.feed(QByteArrayLiteral("\x1b[?1049l"));
	const QString primary = first_difference(from, to);
	QVERIFY2(primary.isEmpty(), qPrintable(QStringLiteral("back on the primary screen: ") + primary));

	/* A second move, stopped in the middle of a euro sign's three bytes. */
	from.feed(QByteArray("cost \xe2\x82", 7));
	bssh_emulator again(40, 10);
	again.set_scrollback_lines(10);
	QVERIFY(again.import_state(from.export_state()));
	from.feed(QByteArray("\xac", 1));
	again.feed(QByteArray("\xac", 1));
	const QString split = first_difference(from, again);
	QVERIFY2(split.isEmpty(), qPrintable(QStringLiteral("after a split character: ") + split));
	QVERIFY2(again.screen().to_text().contains(QString::fromUtf8("cost \xe2\x82\xac")),
	          "the character split across the move did not arrive whole");
}

void emulator_test::a_moved_terminal_refuses_what_it_cannot_take() {
	bssh_emulator from(40, 10);
	from.feed(QByteArrayLiteral("kept text"));
	const QByteArray state = from.export_state();

	/* Another size: refused, and the terminal untouched. */
	bssh_emulator other(41, 10);
	other.feed(QByteArrayLiteral("mine"));
	QVERIFY(!other.import_state(state));
	QCOMPARE(other.screen().cell(0, 0).ch, U'm');

	/* Damaged at either end, or not a terminal's state at all. */
	bssh_emulator same(40, 10);
	same.feed(QByteArrayLiteral("mine"));
	QVERIFY(!same.import_state(state.left(state.size() / 2)));
	QVERIFY(!same.import_state(state + QByteArray("x")));
	QVERIFY(!same.import_state(QByteArrayLiteral("not a terminal")));
	QCOMPARE(same.screen().cell(0, 0).ch, U'm');
	QCOMPARE(same.screen().cell(0, 3).ch, U'e');

	/* And the whole of it is still taken afterwards. */
	QVERIFY(same.import_state(state));
	QCOMPARE(same.screen().cell(0, 0).ch, U'k');
}

void emulator_test::growing_the_terminal_brings_back_scrollback_as_it_was() {
	/*
	 * Making the window taller brings lines back out of the scrollback to
	 * fill the new rows (libvterm's sb_popline). The holder saw them come
	 * back dark -- black on black, which the contrast boost lifts to grey
	 * -- and wrong. Each restored row must be the line it was, in order,
	 * in the default colours.
	 */
	bssh_emulator emulator(60, 10);
	for (int line = 1; line <= 30; ++line) {
		emulator.feed(QByteArray("line ") + QByteArray::number(line) + (line < 30 ? "\r\n" : ""));
	}
	QCOMPARE(row(emulator, 9), QStringLiteral("line 30"));

	emulator.resize(60, 16);

	for (int index = 0; index < 16; ++index) {
		QCOMPARE(row(emulator, index), QStringLiteral("line %1").arg(15 + index));
		const bssh_cell_t first = emulator.screen().cell(index, 0);
		QVERIFY2(first.fg.kind == bssh_color_t::DEFAULT && first.bg.kind == bssh_color_t::DEFAULT,
		         qPrintable(QStringLiteral("row %1 came back in colours of its own: fg %2, bg %3")
		                            .arg(index).arg(int(first.fg.kind)).arg(int(first.bg.kind))));
	}
}

void emulator_test::a_terminal_resized_several_ways_keeps_its_lines_in_order() {
	/*
	 * The holder's window, as it went: taller, then shorter and narrower,
	 * then taller and wider than either. Lines went into the scrollback
	 * and came back, and the window showed one line repeated where a dozen
	 * different ones belonged. Every row must still be the line it was.
	 */
	bssh_emulator emulator(80, 24);
	for (int line = 1; line <= 60; ++line) {
		emulator.feed(QByteArray("line ") + QByteArray::number(line) +
		              ": the quick brown fox jumps over the lazy dog" + (line < 60 ? "\r\n" : ""));
	}

	const QList<QPair<int, int>> sizes = { { 100, 31 }, { 67, 19 }, { 105, 33 } };
	for (const auto &size : sizes) emulator.resize(size.first, size.second);

	const int rows = 33;
	for (int index = 0; index < rows; ++index) {
		QCOMPARE(row(emulator, index),
		         QStringLiteral("line %1: the quick brown fox jumps over the lazy dog")
		                 .arg(60 - (rows - 1) + index));
	}
}

namespace {

/* A comma would split QFETCH's arguments. */
using sizes_t = QList<QPair<int, int>>;

/*
 * The text a terminal holds, history and screen, as the lines the program
 * wrote: a row that continues the one before it is joined to it, and
 * trailing blanks are dropped, since a cell a resize cleared and a cell
 * nobody wrote are the same thing.
 */
QStringList logical_lines(const bssh_emulator &emulator) {
	QStringList out;
	const auto take = [&out](const QString &text, bool continuation) {
		if (continuation && !out.isEmpty()) out.last() += text;
		else out.append(text);
	};
	const auto text_of = [](const QList<bssh_cell_t> &cells) {
		QString text;
		for (const bssh_cell_t &cell : cells)
			if (cell.width != 0) text += QString::fromUcs4(&cell.ch, 1);
		return text;
	};
	const bssh_scrollback &history = emulator.scrollback();
	for (int index = 0; index < history.count(); ++index)
		take(text_of(history.line(index)), history.is_continuation(index));
	const bssh_screen &screen = emulator.screen();
	for (int index = 0; index < screen.rows(); ++index) {
		QList<bssh_cell_t> cells;
		for (int col = 0; col < screen.cols(); ++col) cells.append(screen.cell(index, col));
		take(text_of(cells), emulator.row_is_continuation(index));
	}
	for (QString &line : out) {
		while (line.endsWith(QLatin1Char(' '))) line.chop(1);
	}
	while (!out.isEmpty() && out.last().isEmpty()) out.removeLast();
	return out;
}

}

namespace {

/*
 * The shape that came out empty against Qt 6.8 with strict aliasing on:
 * rows joined into an empty list of cells. Out of line, as the
 * scrollback's rewrap is, since inlined into the test it did not show.
 */
__attribute__((noinline)) QList<QList<bssh_cell_t> > join_continued(const QList<QList<bssh_cell_t> > &rows,
                                                                    const QList<bool> &continued) {
	QList<QList<bssh_cell_t> > lines;
	int index = 0;
	while (index < rows.size()) {
		int end = index + 1;
		while (end < rows.size() && continued.at(end)) ++end;
		QList<bssh_cell_t> joined;
		for (int row = index; row < end; ++row) joined += rows.at(row);
		lines.append(joined);
		index = end;
	}
	return lines;
}

} /* namespace */

/*
 * Undefined behaviour in Qt's QArrayDataPointer, caught here rather than
 * only by its symptom: beerssh.pro builds with -fno-strict-aliasing
 * because without it this join was empty in the app's build (project.md
 * sec 12.3x).
 */
void emulator_test::joining_lists_of_cells_keeps_every_cell() {
	const QList<QList<bssh_cell_t> > rows{QList<bssh_cell_t>(30), QList<bssh_cell_t>(20)};
	const QList<QList<bssh_cell_t> > lines = join_continued(rows, QList<bool>{false, true});
	QCOMPARE(lines.size(), 1);
	QCOMPARE(lines.at(0).size(), 50);
}

void emulator_test::a_terminal_made_very_small_and_back_keeps_every_line_data() {
	QTest::addColumn<sizes_t>("sizes");

	QTest::newRow("narrow") << sizes_t{ { 12, 10 } };
	QTest::newRow("narrow and short") << sizes_t{ { 12, 4 } };
	QTest::newRow("tiny") << sizes_t{ { 5, 3 } };
	QTest::newRow("down in steps") << sizes_t{ { 30, 8 }, { 20, 6 }, { 10, 4 }, { 4, 2 } };
	QTest::newRow("down and up in steps")
	        << sizes_t{ { 20, 6 }, { 6, 3 }, { 25, 7 }, { 3, 2 }, { 35, 9 } };
}

void emulator_test::a_terminal_made_very_small_and_back_keeps_every_line() {
	/*
	 * The holder, 2026-10-27, after reflow: "most lines are brought back
	 * now, but when made really small the lines get slightly messed up."
	 * Whatever sizes the window goes through, every line the program
	 * wrote must still be there afterwards, whole and in order.
	 */
	QFETCH(sizes_t, sizes);

	bssh_emulator emulator(40, 10);
	QStringList written;
	for (int line = 1; line <= 30; ++line) {
		QString text = QStringLiteral("%1: ").arg(line);
		const int repeat = (line % 4 == 0) ? 12 : (line % 3 == 0) ? 0 : 3;
		text += QStringLiteral("word ").repeated(repeat) + QStringLiteral("end");
		/* Wide glyphs, which a narrow edge must not cut in half. */
		if (line == 10) text = QStringLiteral("10: \u4e2d\u6587 wide \u5b57 and \u6f22\u5b57 again");
		/* Spaces where the narrow widths cut, which are text. */
		if (line == 17) text = QStringLiteral("17:  a  b  c  d  e  f  g  h");
		written << text;
		const QByteArray bytes = text.toUtf8();
		emulator.feed(line == 20 ? "\x1b[31m" + bytes + "\x1b[0m" : bytes);
		if (line < 30) emulator.feed("\r\n");
	}
	/* The last line is longer than a small screen is tall: libvterm
	 * aborted the process resizing that with the cursor in it. The cursor
	 * is on the prompt after it now, as in a shell -- the cursor's own
	 * line is not rewrapped (vterm-patch/0021, and
	 * the_cursors_line_keeps_its_rows_for_the_shell_to_redraw). */
	written.last() += QStringLiteral(" and the prompt line goes on long past the edge").repeated(3);
	emulator.feed(QStringLiteral(" and the prompt line goes on long past the edge").repeated(3).toUtf8() + "\r\n$ ");
	written << QStringLiteral("$");
	QCOMPARE(logical_lines(emulator), written);

	for (const auto &size : sizes) {
		emulator.resize(size.first, size.second);
		QCOMPARE(logical_lines(emulator), written);

		/* And the history reads at this width: a row wider than the
		 * window is drawn cut at its edge when scrolled back to. */
		const bssh_scrollback &history = emulator.scrollback();
		for (int index = 0; index < history.count(); ++index)
			QVERIFY2(history.line(index).size() <= size.first,
			         qPrintable(QStringLiteral("history row %1 is %2 wide in a %3-column window")
			                            .arg(index).arg(history.line(index).size()).arg(size.first)));
	}
	emulator.resize(40, 10);
	QCOMPARE(logical_lines(emulator), written);

	/* The cursor is still where the program left it. */
	emulator.feed("!");
	written.last() = QStringLiteral("$ !");
	QCOMPARE(logical_lines(emulator), written);

	/* And the colour went round with the text. */
	const bssh_scrollback &history = emulator.scrollback();
	for (int index = 0; index < history.count(); ++index) {
		const QList<bssh_cell_t> &cells = history.line(index);
		if (cells.size() > 1 && cells.at(0).ch == U'2' && cells.at(1).ch == U'0' && !history.is_continuation(index)) {
			QCOMPARE(int(cells.at(0).fg.kind), int(bssh_color_t::INDEXED));
			QCOMPARE(int(cells.at(0).fg.index), 1);
		}
	}
}

void emulator_test::a_saved_cursor_comes_back_inside_a_smaller_screen() {
	/*
	 * DECSC, and entering the alternate screen, save the cursor; a resize
	 * clamped the cursor and not the copy, so DECRC on a shorter screen
	 * put it on a row that no longer existed and the next character
	 * wrote past the end of libvterm's row information
	 * (vterm-patch/0016). Found by fuzzing under ASan.
	 *
	 * Like the scroll-region test above, this fails only under the
	 * sanitizer build: the overrun reads and writes a byte past an array
	 * without faulting, and the emulator's own cursor is clamped, so the
	 * ordinary build passed with the patch reverted.
	 */
	bssh_emulator emulator(44, 14);
	emulator.feed("\r\n" + QByteArray("line text ").repeated(10) + "\x1b[?1049h");
	emulator.resize(62, 1);
	emulator.feed("\x1b" "8");
	QVERIFY(emulator.screen().cursor_row() < emulator.screen().rows());
	QVERIFY(emulator.screen().cursor_col() < emulator.screen().cols());
	emulator.feed("K\x1b[?1049l");
	QVERIFY(emulator.screen().cursor_row() < emulator.screen().rows());
}

void emulator_test::the_cursor_follows_the_prompt_when_rows_come_back() {
	/*
	 * The phone's keyboard takes rows and gives them back, so a terminal
	 * shrinks and grows all the time. Grown, libvterm pulls lines back
	 * from the history and moves the cursor down with the prompt -- but
	 * it reports the move while the mirror is still the old size, and the
	 * mirror clamped it: the prompt on row 11, the cursor on row 5, and
	 * the shell's next erase-below wiped most of the screen. The holder,
	 * 2026-10-29: "almost everything disappeared".
	 */
	bssh_emulator emulator(50, 12);
	for (int line = 1; line <= 30; ++line) emulator.feed("line " + QByteArray::number(line) + "\r\n");
	emulator.feed("$ ");
	emulator.resize(50, 6);
	emulator.resize(50, 12);
	QCOMPARE(emulator.screen().cursor_row(), 11);
	QCOMPARE(emulator.screen().cursor_col(), 2);

	/* What a shell then does, and what was lost when it did it. */
	emulator.feed("\r\x1b[J$ ls");
	QCOMPARE(row(emulator, 0), QStringLiteral("line 20"));
	QCOMPARE(row(emulator, 10), QStringLiteral("line 30"));
	QCOMPARE(row(emulator, 11), QStringLiteral("$ ls"));
}

void emulator_test::narrowing_past_the_prompt_keeps_the_cursor_on_it() {
	/*
	 * The holder, 2026-10-29: "as soon as I resize the prompt too small it
	 * duplicates the lower prompt line". A two-line prompt, narrowed one
	 * column at a time: when the first line came to fill a row exactly,
	 * the reflow named the place just past it as column 0 of the row
	 * below -- the "> " row -- and gave the cursor to the line above, one
	 * row too high (vterm-patch/0020). bash's redraw on each SIGWINCH,
	 * "\r> " and erase to the end of the line, then wrote "> " over the
	 * first line's tail and left the real one below it.
	 */
	const QString first = QStringLiteral("[15:54:51-5.59][funk@ml350g6-01]~/src/beerssh");
	bssh_emulator emulator(80, 24);
	emulator.feed("line one\r\n" + first.toUtf8() + "\r\n> ");
	for (int cols = 79; cols >= 20; --cols) {
		emulator.resize(cols, 24);
		emulator.feed("\r> \x1b[K");   /* what readline does on SIGWINCH */
		const QStringList lines = logical_lines(emulator);
		QVERIFY2(lines.size() >= 3 && lines.at(lines.size() - 2) == first && lines.last() == QStringLiteral(">"),
		         qPrintable(QStringLiteral("at %1 columns: %2").arg(cols).arg(lines.join(QLatin1Char('|')))));
	}
}

void emulator_test::a_typed_command_survives_resizing_under_a_real_shell() {
#ifdef _WIN32
	QSKIP("no local shell on Windows yet (forkpty; sec 1)");
#else
	/*
	 * A real bash, a two-line prompt like the holder's, and a command
	 * typed but not entered, longer than a row: then the window narrowed
	 * one column at a time and widened back, the pty and the emulator
	 * resized together as the app resizes them. readline redraws its
	 * line after every resize assuming the terminal did not rewrap it;
	 * with the line rewrapped, narrowing left four partial copies of the
	 * command in front of it and widening wrote over the prompt's first
	 * line. The cursor's line keeps its rows now (vterm-patch/0021).
	 */
	if (!QFileInfo::exists(QStringLiteral("/bin/bash"))) QSKIP("no /bin/bash");
	bssh_pty_session session;
	/*
	 * Named, because the app always names one: with no TERM inherited, as
	 * on a CI runner, readline is on a dumb terminal and scrolls the
	 * line sideways, which is not the case under test.
	 */
	session.set_term(QStringLiteral("xterm-256color"));
	session.set_shell(QStringLiteral("/bin/bash"));
	session.set_command({ QStringLiteral("/bin/bash"), QStringLiteral("--norc"), QStringLiteral("--noprofile"), QStringLiteral("-i") });
	bssh_emulator emulator(80, 24);
	connect(&session, &bssh_ssh_session::bytes_received, &emulator, [&emulator](const QByteArray &bytes) { emulator.feed(bytes); });
	connect(&emulator, &bssh_emulator::output_ready, &session, [&]() { session.send(emulator.take_output()); });
	session.connect_to_host(QString(), 0, QString());
	session.open_shell(80, 24);
	const auto settle = [](int ms) {
		QElapsedTimer timer;
		timer.start();
		while (timer.elapsed() < ms) QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
	};
	settle(500);
	const QString first = QStringLiteral("[15:54:51-5.59][funk@ml350g6-01]~/src/beerssh");
	session.send("PS1='" + first.toUtf8() + "\\n> '\nclear\n");
	settle(500);
	const QString typed = QStringLiteral("echo ") + QStringLiteral("abcdefghij").repeated(12);
	session.send(typed.toUtf8());
	settle(300);

	const auto check = [&](const char *when) {
		const QStringList lines = logical_lines(emulator);
		QVERIFY2(lines.count(first) == 1 && lines.count(QStringLiteral("> ") + typed) == 1 && lines.size() == 2,
		         qPrintable(QStringLiteral("%1: %2").arg(QLatin1String(when), lines.join(QLatin1Char('|')))));
	};
	check("typed");
	for (int cols = 79; cols >= 30; --cols) {
		session.resize(cols, 24);
		emulator.resize(cols, 24);
		settle(40);
	}
	settle(300);
	check("narrowed");
	for (int cols = 31; cols <= 80; ++cols) {
		session.resize(cols, 24);
		emulator.resize(cols, 24);
		settle(40);
	}
	settle(300);
	check("widened");
	session.disconnect_from_host();
#endif
}

void emulator_test::the_cursors_line_keeps_its_rows_for_the_shell_to_redraw() {
	/*
	 * The rule a_typed_command_survives_resizing_under_a_real_shell needs,
	 * stated without a shell: the line with the cursor is not rewrapped --
	 * narrowed, each of its rows is cut at the edge; widened, none is
	 * joined to the next -- while every other line is. The cost, chosen:
	 * output still being written on the cursor's line loses what a
	 * narrowing cuts, as in xterm, where a shell would have redrawn it.
	 */
	bssh_emulator emulator(20, 6);
	emulator.feed(QByteArray("an earlier line that wraps twice over") + "\r\n" + QByteArray("the cursor's own line, wrapped"));
	emulator.resize(10, 6);
	const QStringList narrowed = logical_lines(emulator);
	QCOMPARE(narrowed.first(), QStringLiteral("an earlier line that wraps twice over"));
	/* Its rows were "the cursor's own lin" and "e, wrapped"; each is cut
	 * to ten, and the two still read as one line. */
	QCOMPARE(narrowed.last(), QStringLiteral("the cursore, wrapped"));

	emulator.resize(40, 6);
	QCOMPARE(row(emulator, 0), QStringLiteral("an earlier line that wraps twice over"));
	QCOMPARE(emulator.screen().cursor_row(), 2);
}

void emulator_test::repeating_nothing_does_not_hang() {
	/*
	 * REP repeats the last character written; before any, libvterm's
	 * loop advanced the column by a width of nothing and never ended, so
	 * any host could freeze the terminal -- and the window, since output
	 * is read on the UI thread -- with nine bytes (vterm-patch/0019).
	 * Found by fuzzing. A hang is a timeout rather than a failure here,
	 * so the test is bounded by QtTest's own function timeout.
	 */
	bssh_emulator fresh(36, 13);
	fresh.feed("\x1b[4;57b");
	fresh.feed("after");
	QCOMPARE(row(fresh, 0), QStringLiteral("after"));

	/* And still repeats when there is something to repeat. */
	bssh_emulator emulator(20, 2);
	emulator.feed("x\x1b[3b");
	QCOMPARE(row(emulator, 0), QStringLiteral("xxxx"));
}

void emulator_test::leaving_the_alternate_screen_after_a_resize_resumes_at_the_prompt() {
	/*
	 * vim, less and htop save the cursor and take the alternate screen;
	 * resized while they run, the main screen behind them is reflowed --
	 * and the cursor they saved was not, so on leaving it came back at
	 * the old coordinates and the shell went on writing there, in the
	 * middle of some other line.
	 */
	bssh_emulator emulator(40, 10);
	emulator.feed("first line\r\n" + QByteArray("a long line that wraps past the edge of a narrow window") + "\r\n$ ");
	emulator.feed("\x1b[?1049h\x1b[2J\x1b[Hfull screen program");
	emulator.resize(20, 10);
	emulator.feed("\x1b[?1049l");
	emulator.feed("typed");
	const QStringList lines = logical_lines(emulator);
	QVERIFY2(lines.contains(QStringLiteral("$ typed")), qPrintable(lines.join(QLatin1Char('|'))));
	QVERIFY2(lines.contains(QStringLiteral("a long line that wraps past the edge of a narrow window")),
	         qPrintable(lines.join(QLatin1Char('|'))));

	/* And growing back, the same. */
	bssh_emulator grown(20, 10);
	grown.feed("first line\r\n" + QByteArray("a long line that wraps past the edge") + "\r\n$ ");
	grown.feed("\x1b[?1049h\x1b[2J\x1b[Hfull screen program");
	grown.resize(60, 10);
	grown.feed("\x1b[?1049l");
	grown.feed("typed");
	QVERIFY2(logical_lines(grown).contains(QStringLiteral("$ typed")),
	         qPrintable(logical_lines(grown).join(QLatin1Char('|'))));
}

void emulator_test::a_resize_under_the_alternate_screen_keeps_a_cursor() {
	/*
	 * Wide glyphs on the main screen, the alternate screen up, a resize,
	 * back to the main screen -- whose cursor is restored as saved -- and
	 * a resize: the restored cursor matched no cell of its line, and
	 * libvterm aborted the process for want of a position. It goes to the
	 * line's last row now, and the abort is gone (vterm-patch/0017).
	 * Found by fuzzing, as these bytes.
	 */
	bssh_emulator emulator(39, 25);
	emulator.feed(QByteArray::fromHex("e368ae4500d3"));
	emulator.feed("\x1b[?1049l\x1b[?2026l");
	emulator.feed(QByteArray::fromHex("f38d9a9cf2a3ac8e487d79f3af8b967be58c952d4cf28eb19c2a6ff3a0bfaff3bb8fa873e4bea4e5859b4d4d5c32f1b4b1a0353c"));
	emulator.feed("\x1b[?1049h\x1b[?2026h");
	emulator.resize(19, 32);
	emulator.feed("\x1b[?1049l\x1b[?2026h");
	emulator.resize(45, 29);
	QVERIFY(emulator.screen().cursor_row() < emulator.screen().rows());
}

void emulator_test::random_input_and_resizes_do_not_break_the_emulator() {
	/*
	 * The fuzzer (project.md sec 12.3x): skipped unless asked for, since
	 * what it finds it finds under ASan and UBSan, and its worth is in
	 * running long. Each round is a terminal of random size fed sixty
	 * pieces -- CSI with random and extreme parameters, OSC (titles,
	 * colours, the clipboard, links, iTerm2 pictures), DCS sixel, kitty
	 * graphics, random UTF-8 and raw bytes, scroll regions, the alternate
	 * screen -- each split at a random point, with resizes between.
	 *
	 *   BSSH_FUZZ_ITER=300 BSSH_FUZZ_SEED=1   rounds, and where they start
	 *   BSSH_FUZZ_TRACE=file                  each round's steps, rewritten
	 *                                         per round, so the round that
	 *                                         fails is what is left
	 *   BSSH_FUZZ_REPLAY=file                 run a trace instead
	 *
	 * It found five faults in its first afternoon, vterm-patch/0013 to
	 * 0017, among them three ways to abort the process and one a fault
	 * of this project's own reflow.
	 */
	/* The two ways a screen is written out again, read by a fresh terminal. */
	const auto read_back = [](bssh_emulator &emulator, bssh_screen_model_t *server) {
		const size_t length = bssh_screen_model_repaint(server, nullptr, 0);
		QByteArray repaint(qsizetype(length), Qt::Uninitialized);
		bssh_screen_model_repaint(server, reinterpret_cast<uint8_t *>(repaint.data()), length);
		bssh_emulator back(emulator.screen().cols(), emulator.screen().rows());
		back.feed(repaint);
		back.feed(emulator.export_rendering());
	};
	const QString replay = qEnvironmentVariable("BSSH_FUZZ_REPLAY");
	if (!replay.isEmpty()) {
		QFile in(replay);
		QVERIFY(in.open(QIODevice::ReadOnly));
		std::unique_ptr<bssh_emulator> emulator;
		std::unique_ptr<bssh_screen_model_t, void (*)(bssh_screen_model_t *)> server(nullptr, bssh_screen_model_free);
		for (const QByteArray &line : in.readAll().split('\n')) {
			const QList<QByteArray> words = line.split(' ');
			if (words.size() < 2) continue;
			if (words.at(0) == "new" && words.size() > 2) {
				emulator = std::make_unique<bssh_emulator>(words.at(1).toInt(), words.at(2).toInt());
				emulator->set_cell_pixels(8, 16);
				server.reset(bssh_screen_model_new(words.at(2).toInt(), words.at(1).toInt()));
			} else if (words.at(0) == "resize" && words.size() > 2 && emulator) {
				emulator->resize(words.at(1).toInt(), words.at(2).toInt());
				bssh_screen_model_resize(server.get(), words.at(2).toInt(), words.at(1).toInt());
			} else if (words.at(0) == "feed" && emulator) {
				emulator->feed(QByteArray::fromHex(words.at(1)));
				const QByteArray bytes = QByteArray::fromHex(words.at(1));
				bssh_screen_model_feed(server.get(), reinterpret_cast<const uint8_t *>(bytes.constData()), size_t(bytes.size()));
			}
		}
		if (emulator) read_back(*emulator, server.get());
		/* Whether the two copies agree at the end, for a trace of a round
		 * without pictures. */
		if (emulator && qEnvironmentVariableIsSet("BSSH_FUZZ_COMPARE"))
			QCOMPARE(screen_difference(*emulator, server.get()), QString());
		return;
	}

	const int rounds = qEnvironmentVariableIntValue("BSSH_FUZZ_ITER");
	if (rounds <= 0) QSKIP("the fuzzer runs when BSSH_FUZZ_ITER says how many rounds");
	quint32 seed = quint32(qEnvironmentVariableIntValue("BSSH_FUZZ_SEED"));
	const auto next = [&seed]() { seed = seed * 1664525u + 1013904223u; return seed >> 8; };
	const auto pick = [&next](int most) { return int(next() % quint32(most + 1)); };
	const auto parameters = [&pick]() {
		QByteArray out;
		for (int index = 0, count = pick(5); index < count; ++index) {
			if (index) out += pick(6) == 0 ? ':' : ';';
			const int kind = pick(10);
			out += QByteArray::number(kind < 6 ? pick(9) : kind < 8 ? pick(300)
			                          : kind < 9 ? pick(70000) : 2147483647);
		}
		return out;
	};
	const char finals[] = "@ABCDEFGHIJKLMPSTXZ`abcdefghlmnpqrstuxz{|}~";
	const char *const intermediates[] = { "", "?", ">", "<", "=", " ", "!", "$", "'", "\"" };

	QFile trace(qEnvironmentVariable("BSSH_FUZZ_TRACE"));
	const bool tracing = !trace.fileName().isEmpty();
	const auto note = [&trace, tracing](const QByteArray &step) {
		if (!tracing) return;
		trace.write(step + '\n');
		trace.flush();
	};

	for (int round = 0; round < rounds; ++round) {
		if (tracing) {
			trace.close();
			QVERIFY(trace.open(QIODevice::WriteOnly | QIODevice::Truncate));
		}
		const bool pictures = round % 2;
		const int cols = (pictures ? 1 : 2) + pick(100), rows = 1 + pick(40);
		note("new " + QByteArray::number(cols) + ' ' + QByteArray::number(rows));
		bssh_emulator emulator(cols, rows);
		bssh_screen_model_t *server = bssh_screen_model_new(rows, cols);
		QVERIFY(server);
		const auto freed = qScopeGuard([server] { bssh_screen_model_free(server); });
		emulator.set_cell_pixels(1 + pick(20), 1 + pick(40));
		emulator.set_image_budget(qint64(1) << 22);

		/* Every other round without pictures, to compare the copies at its end. */
		for (int piece = 0; piece < 60; ++piece) {
			QByteArray bytes;
			int what = pick(13);
			if (!pictures && (what == 3 || what == 4 || what == 6)) what = 5;
			switch (what) {
			case 0:
				bytes = "\x1b[" + QByteArray(intermediates[pick(9)]) + parameters() +
				        finals[pick(int(sizeof finals) - 2)];
				break;
			case 1:
				bytes = "\x1b[?" + parameters() + (pick(1) ? "h" : "l");
				break;
			case 2: {
				const int codes[] = { 0, 2, 4, 8, 10, 11, 52, 1337, 133 };
				const int code = codes[pictures ? pick(8) : pick(6)];
				bytes = "\x1b]" + QByteArray::number(code) + ';' + parameters() + ';';
				if (code == 8) bytes += "https://x/" + QByteArray::number(pick(9999));
				if (code == 52) bytes += "c;" + QByteArray("aGVsbG8=").repeated(pick(4));
				if (code == 1337)
					bytes += "File=inline=1;size=" + QByteArray::number(pick(100)) + ':' +
					         QByteArray("AAAAQUFB").repeated(pick(8));
				bytes += pick(1) ? "\x07" : "\x1b\\";
				break;
			}
			case 3:
				bytes = "\x1bP" + parameters() + 'q';
				for (int index = 0, count = pick(60); index < count; ++index) {
					const int kind = pick(6);
					if (kind == 0) bytes += '#' + parameters();
					else if (kind == 1) bytes += '!' + QByteArray::number(pick(5000));
					else if (kind == 2) bytes += pick(1) ? '-' : '$';
					else if (kind == 3) bytes += '"' + parameters();
					else bytes += char('?' + pick(63));
				}
				bytes += "\x1b\\";
				break;
			case 4:
				bytes = "\x1b_Ga=" + QByteArray(1, "tTpdq"[pick(4)]) +
				        ",f=" + QByteArray::number(pick(1) ? 24 : pick(1) ? 32 : 100) +
				        ",s=" + QByteArray::number(pick(70)) + ",v=" + QByteArray::number(pick(70)) +
				        ",i=" + QByteArray::number(pick(5)) + ",m=" + QByteArray::number(pick(1)) +
				        ",c=" + QByteArray::number(pick(90)) + ",r=" + QByteArray::number(pick(50)) +
				        ';' + QByteArray("AAAAAP8A").repeated(pick(40)) + "\x1b\\";
				break;
			case 5:
				for (int index = 0, count = pick(30); index < count; ++index) {
					const char32_t code_point = pick(3) ? 0x20 + pick(0x5f)
					                          : pick(1) ? 0x4e00 + pick(2000) : 0x80 + pick(0x10ff00);
					bytes += QString::fromUcs4(&code_point, 1).toUtf8();
				}
				break;
			case 6:
				for (int index = 0, count = pick(20); index < count; ++index) bytes += char(next());
				break;
			case 7:
				bytes = "\r\n" + QByteArray("line text ").repeated(pick(20));
				break;
			case 8: {
				/* Wide glyphs in one column, which none fits, go apart. */
				const int to_cols = (pictures ? 1 : 2) + pick(100), to_rows = 1 + pick(40);
				note("resize " + QByteArray::number(to_cols) + ' ' + QByteArray::number(to_rows));
				emulator.resize(to_cols, to_rows);
				bssh_screen_model_resize(server, to_rows, to_cols);
				break;
			}
			case 9:
				bytes = "\x1b" + QByteArray(1, "78cDEHMNOZ=>()*+#%"[pick(17)]) +
				        QByteArray(1, char('0' + pick(40)));
				break;
			case 10:
				bytes = "\x1b[" + parameters() + "r\x1b[" + parameters() + 'H' +
				        QByteArray("\x1b[L\x1b[M\x1b[S\x1b[T\x1b[@\x1b[P").left(4 * (1 + pick(pictures ? 5 : 3)));
				break;
			case 11: {
				/* Text at a size of its own, in and out of what it may say. */
				bytes = "\x1b]66;";
				for (const char key : { 's', 'w', 'n', 'd', 'v', 'h' })
					if (pick(1)) bytes += QByteArray(1, key) + '=' + QByteArray::number(pick(5) ? pick(7) : pick(99)) + ':';
				bytes += ';';
				for (int index = 0, count = pick(12); index < count; ++index) {
					const char32_t code_point = pick(2) ? 0x41 + pick(0x39) : pick(1) ? 0x4e00 + pick(2000)
					                          : pick(1) ? 0x300 + pick(0x60) : 0x80 + pick(0x10ff00);
					bytes += QString::fromUcs4(&code_point, 1).toUtf8();
				}
				bytes += pick(1) ? "\x07" : "\x1b\\";
				break;
			}
			default:
				bytes = "\x1b[?1049" + QByteArray(pick(1) ? "h" : "l") +
				        /* Held back between, which the server's copy is not. */
				        "\x1b[?2026" + QByteArray(pictures && pick(1) ? "h" : "l");
				break;
			}
			/*
			 * What the two may draw apart, for reasons that are no fault:
			 * malformed UTF-8 split between reads, a mark with nothing under
			 * it, a line doubled after it was written, a wide character cut
			 * in half by an insert or a delete.
			 */
			if (!pictures && (bytes.startsWith("\x1b#") || (what == 0 && (bytes.endsWith('@') || bytes.endsWith('P')))))
				continue;
			if (!pictures && what == 11) bytes.insert(bytes.indexOf(';', 5) + 1, 'A');
			if (bytes.isEmpty()) continue;
			const int split = pick(int(bytes.size()));
			note("feed " + bytes.left(split).toHex());
			note("feed " + bytes.mid(split).toHex());
			emulator.feed(bytes.left(split));
			emulator.feed(bytes.mid(split));
			bssh_screen_model_feed(server, reinterpret_cast<const uint8_t *>(bytes.constData()), size_t(bytes.size()));
		}
		QVERIFY(emulator.screen().cursor_row() < emulator.screen().rows());

		/*
		 * The two copies of the screen agree: the emulator's is kept beside
		 * libvterm's by what is damaged and moved, the server's is read from
		 * libvterm. Not where a picture went by, which only one end places.
		 */
		if (!pictures) {
			const QString difference = screen_difference(emulator, server);
			/* The same character, halved at one end and whole at the other. */
			static const QRegularExpression halved(QStringLiteral("U\\+([0-9a-f]+) w1 a\\d+ against U\\+\\1 w2"));
			if (!difference.contains(halved))
				QVERIFY2(difference.isEmpty(), qPrintable(QStringLiteral("round %1: %2").arg(round).arg(difference)));
		}

		read_back(emulator, server);
	}
}

void emulator_test::a_cursor_above_a_split_line_survives_a_resize() {
	/*
	 * The cursor at the top -- homed by a program, or restored by one
	 * leaving the alternate screen -- and below it wrapped lines a short
	 * window cannot hold. The upper one is split between the history and
	 * the screen (vterm-patch/0010), and the rows above it, the cursor's
	 * among them, go to the history; that path ended the reflow before
	 * the check that places a cursor gone off the top, so the cursor had
	 * no position and libvterm aborted the process (vterm-patch/0015).
	 * Found by fuzzing; every seed reached it within seconds.
	 */
	bssh_emulator emulator(62, 39);
	emulator.feed("\x1b[4;1H" + QByteArray(72, 'a') + "\r\n" + QByteArray(120, 'b') + "\x1b[H");
	QCOMPARE(emulator.screen().cursor_row(), 0);
	emulator.resize(46, 4);
	QCOMPARE(emulator.screen().cursor_row(), 0);
	emulator.resize(62, 39);
	QVERIFY2(logical_lines(emulator).contains(QString(120, QLatin1Char('b'))),
	         qPrintable(logical_lines(emulator).join(QLatin1Char('|'))));
}

void emulator_test::a_scroll_region_the_window_shrinks_past_is_dropped() {
	/*
	 * A program that scrolls part of the screen -- vim, less, tmux --
	 * sets a region (DECSTBM). Shrunk below the region's top, libvterm
	 * clamped its bottom and kept its top, and the next line feed moved
	 * a negative number of rows: memmove() with an enormous size, and the
	 * process gone (vterm-patch/0014). Found by fuzzing under ASan. The
	 * same for left and right margins (DECSLRM).
	 *
	 * This fails only under the sanitizer build: the fault corrupts the
	 * heap rather than failing where it happens, and the ordinary build
	 * passed with the patch reverted. Proved instead by the same steps
	 * against bare libvterm -- free(): invalid pointer without the patch,
	 * clean with it.
	 */
	bssh_emulator emulator(72, 6);
	emulator.feed("\x1b[4r");
	emulator.resize(14, 1);
	emulator.feed("x\n\n\x1b" "Dafter");
	QVERIFY(row(emulator, 0).contains(QStringLiteral("after")));


	bssh_emulator margins(72, 6);
	margins.feed("\x1b[?69h\x1b[30;40s\x1b[3;5r");
	margins.resize(10, 2);
	margins.feed("x\n\n\x1b" "D\x1b[2 @\x1b[2 Aend");
	QVERIFY(margins.screen().to_text().contains(QStringLiteral("end")));
}

void emulator_test::a_one_column_terminal_survives_a_wide_glyph() {
	/*
	 * A double-width glyph on a screen one column wide: libvterm marked
	 * its second cell through a NULL getcell() and the process crashed
	 * (vterm-patch/0013). Found by fuzzing under ASan. A pane can be
	 * one column -- the view floors its grid there -- and an emoji in a
	 * prompt is a double-width glyph.
	 */
	bssh_emulator emulator(1, 4);
	emulator.feed("\xe4\xb8\xad\xf0\x9f\x8d\xba""a");   /* U+4E2D, U+1F37A, a */
	emulator.feed("\x1b[?1049h\xe4\xb8\xad\x1b[?1049l");
	QCOMPARE(emulator.screen().cols(), 1);

	/* And narrowed to one column with wide text already on the screen. */
	bssh_emulator wide(20, 4);
	wide.feed("\xe4\xb8\xad\xe6\x96\x87 and \xf0\x9f\x8d\xba");
	wide.resize(1, 4);
	wide.feed("\xe5\xad\x97");
	wide.resize(20, 4);
	QVERIFY(row(wide, 0).contains(QStringLiteral("\u4e2d")));
}

void emulator_test::a_wide_glyph_at_the_edge_moves_whole_and_joins_back_without_a_gap() {
	/*
	 * A double-width glyph whose first half a reflow would put in the last
	 * column starts the next row instead (vterm-patch/0012). Cut there, its
	 * halves landed on two rows -- one cell of a glyph at the edge and a
	 * blank starting the next. And the empty cell it leaves at the edge is
	 * not text: joined back by a wider window, it became a space.
	 */
	bssh_emulator emulator(10, 4);
	emulator.feed("abc\xe4\xb8\xad""def\r\n");   /* abc U+4E2D def; the cursor below */
	emulator.resize(4, 4);
	QCOMPARE(emulator.screen().cell(1, 0).ch, U'\u4e2d');
	QCOMPARE(int(emulator.screen().cell(1, 0).width), 2);
	QCOMPARE(int(emulator.screen().cell(1, 1).width), 0);

	emulator.resize(10, 4);
	QCOMPARE(row(emulator, 0), QStringLiteral("abc\u4e2d""def"));

	/* The same through the history: narrow, scrolled out, widened. */
	emulator.resize(4, 4);
	emulator.feed("1\r\n2\r\n3\r\n4");
	QVERIFY(emulator.scrollback().count() >= 3);
	emulator.resize(10, 4);
	QStringList lines = logical_lines(emulator);
	QVERIFY2(lines.contains(QStringLiteral("abc\u4e2d""def")), qPrintable(lines.join(QLatin1Char('|'))));
}

void emulator_test::a_line_pulled_back_by_a_grow_narrows_without_blank_rows() {
	/*
	 * A line a grow pulled back out of the history went back to libvterm
	 * padded with typed spaces, so its reflow counted it the full width:
	 * narrowed from 40 columns to 10, "hello" took four rows, three of
	 * them blank, and the top of the screen was a blank row continuing a
	 * line in the history. Cells nothing wrote go back as empty now
	 * (bssh_cell_t::UNWRITTEN).
	 */
	bssh_emulator emulator(40, 3);
	emulator.feed("hello\r\na\r\nb\r\nc");
	emulator.resize(40, 6);
	QCOMPARE(row(emulator, 0), QStringLiteral("hello"));

	emulator.resize(10, 6);
	QCOMPARE(emulator.screen().to_text().section(QLatin1Char('\n'), 0, 3),
	         QStringLiteral("hello\na\nb\nc"));
	QVERIFY(!emulator.row_is_continuation(0));
	QCOMPARE(emulator.scrollback().count(), 0);
}

void emulator_test::a_narrowed_terminal_rewraps_and_a_widened_one_joins_again() {
	/*
	 * Reflow (project.md sec 9.5c): narrowing used to cut every line at the
	 * new width, and widening could not bring the cut part back. A line
	 * that wrapped at the edge is rewrapped onto more rows instead, and
	 * joined again when there is room -- with its colours. A line ended by
	 * the program stays its own line.
	 */
	bssh_emulator emulator(40, 10);
	const QByteArray long_line = "\x1b[32mgreen\x1b[0m and a line long enough to wrap twice when narrow";
	emulator.feed("short one\r\n" + long_line + "\r\nlast");
	QCOMPARE(row(emulator, 0), QStringLiteral("short one"));
	const bssh_cell_t green = emulator.screen().cell(1, 0);

	emulator.resize(20, 10);
	QCOMPARE(row(emulator, 0), QStringLiteral("short one"));
	QCOMPARE(row(emulator, 1), QStringLiteral("green and a line lon"));
	QVERIFY2(!row(emulator, 2).isEmpty(), "the end of the line was cut off, not rewrapped");
	QCOMPARE(emulator.screen().cell(1, 0).fg, green.fg);

	emulator.resize(70, 10);
	QCOMPARE(row(emulator, 0), QStringLiteral("short one"));
	QCOMPARE(row(emulator, 1), QStringLiteral("green and a line long enough to wrap twice when narrow"));
	QCOMPARE(row(emulator, 2), QStringLiteral("last"));
	QCOMPARE(emulator.screen().cell(1, 0).fg, green.fg);
}

/* DA3 (doc/terminal-standards.md): a unit ID, zeros as xterm gives. */
void emulator_test::the_unit_id_is_answered_with_zeros() {
	bssh_emulator emulator(20, 4);
	emulator.feed(QByteArrayLiteral("\x1b[=c"));
	QCOMPARE(emulator.take_output(), QByteArrayLiteral("\x1bP!|00000000\x1b\\"));
	emulator.feed(QByteArrayLiteral("\x1b[=0c"));
	QCOMPARE(emulator.take_output(), QByteArrayLiteral("\x1bP!|00000000\x1b\\"));

	/* Nothing leaks onto the screen, and other numbers are not this. */
	emulator.feed(QByteArrayLiteral("\x1b[=5c"));
	QCOMPARE(emulator.take_output(), QByteArray());
	QCOMPARE(emulator.screen().cell(0, 0).ch, char32_t(' '));
}

/*
 * OSC 22 (doc/terminal-standards.md): set, kitty's push and pop, a reset,
 * names it does not know refused, and the query.
 */
void emulator_test::a_program_chooses_the_pointer_over_its_screen() {
	bssh_emulator emulator(20, 4);
	QSignalSpy changed(&emulator, &bssh_emulator::pointer_shape_changed);

	emulator.feed(QByteArrayLiteral("\x1b]22;pointer\x1b\\"));
	QCOMPARE(emulator.pointer_shape(), QStringLiteral("pointer"));
	emulator.feed(QByteArrayLiteral("\x1b]22;>text\x1b\\"));
	QCOMPARE(emulator.pointer_shape(), QStringLiteral("text"));
	emulator.feed(QByteArrayLiteral("\x1b]22;<\x1b\\"));
	QCOMPARE(emulator.pointer_shape(), QStringLiteral("pointer"));

	/* Unknown: refused, the pointer as it was. */
	emulator.feed(QByteArrayLiteral("\x1b]22;sparkles\x1b\\"));
	QCOMPARE(emulator.pointer_shape(), QStringLiteral("pointer"));

	emulator.feed(QByteArrayLiteral("\x1b]22;?hand2,sparkles\x1b\\"));
	QCOMPARE(emulator.take_output(), QByteArrayLiteral("\x1b]22;1,0\x1b\\"));

	emulator.feed(QByteArrayLiteral("\x1b]22;\x1b\\"));
	QCOMPARE(emulator.pointer_shape(), QString());
	QCOMPARE(changed.count(), 4);

	emulator.feed(QByteArrayLiteral("\x1b]22;wait\x1b\\\x1b" "c"));
	QCOMPARE(emulator.pointer_shape(), QString());
	QCOMPARE(emulator.screen().cell(0, 0).ch, char32_t(' '));
}

/*
 * SGR 53 and 55, overline (vterm-patch/0031): into the cell, cleared by 55
 * and by SGR 0, through a reflow and another process, and in DECRQSS.
 */
void emulator_test::overline_reaches_the_cell_and_stays() {
	bssh_emulator emulator(30, 3);
	/* Long enough that at two columns its head goes to the history and back. */
	emulator.feed(QByteArrayLiteral("\x1b[53mA\x1b[55mB\x1b[53;4mC\x1b[0mDEFGHIJ\r\n"));

	const auto check = [](const bssh_emulator &e, const char *when) {
		const bool want[] = { true, false, true, false };
		for (int col = 0; col < 4; ++col) {
			const QByteArray where = QByteArray(when) + " col " + QByteArray::number(col);
			QVERIFY2(bool(e.screen().cell(0, col).style & bssh_cell_t::OVERLINE) == want[col], where.constData());
		}
		QVERIFY2(e.screen().cell(0, 2).underline() == bssh_cell_t::UNDERLINE_SINGLE, when);
	};
	check(emulator, "as fed");
	emulator.resize(2, 3);
	emulator.resize(30, 3);
	check(emulator, "after a reflow");
	bssh_emulator copy(30, 3);
	QVERIFY(copy.import_state(emulator.export_state()));
	check(copy, "in another process");

	emulator.take_output();
	emulator.feed(QByteArrayLiteral("\x1b[0;53m\x1bP$qm\x1b\\"));
	const QByteArray reply = emulator.take_output();
	QVERIFY2(reply.contains("53"), reply.constData());
}

/*
 * OSC 9;4 (doc/terminal-standards.md): state and percent, clamped, an
 * absent percent kept, 0 ending it, a reset ending it; not a notification.
 */
void emulator_test::a_programs_progress_is_kept_until_it_ends() {
	bssh_emulator emulator(20, 3);
	QSignalSpy progress(&emulator, &bssh_emulator::progress_changed);
	QSignalSpy notified(&emulator, &bssh_emulator::notification_requested);

	emulator.feed(QByteArrayLiteral("\x1b]9;4;1;45\x07"));
	QCOMPARE(emulator.progress_state(), 1);
	QCOMPARE(emulator.progress_percent(), 45);
	emulator.feed(QByteArrayLiteral("\x1b]9;4;2\x1b\\"));
	QCOMPARE(emulator.progress_state(), 2);
	QCOMPARE(emulator.progress_percent(), 45);
	emulator.feed(QByteArrayLiteral("\x1b]9;4;1;250\x07"));
	QCOMPARE(emulator.progress_percent(), 100);
	emulator.feed(QByteArrayLiteral("\x1b]9;4;7;10\x07"));
	QCOMPARE(emulator.progress_state(), 1);
	emulator.feed(QByteArrayLiteral("\x1b]9;4;0\x07"));
	QCOMPARE(emulator.progress_state(), 0);
	QCOMPARE(progress.count(), 4);

	emulator.feed(QByteArrayLiteral("\x1b]9;4;3\x07\x1b" "c"));
	QCOMPARE(emulator.progress_state(), 0);
	QCOMPARE(notified.count(), 0);
}

/*
 * OSC 99 (doc/terminal-standards.md): title and body in pieces, base64
 * or not, whole when d=1 arrives; a single one at once; kitty's keys kept
 * (a=, c=, u=, w=, o=, buttons apart by U+2028); a close and an alive
 * question handed on; p=? answered with what is supported; and the feature
 * switched off showing nothing.
 */
void emulator_test::a_kitty_notification_is_shown_when_it_is_whole() {
	qRegisterMetaType<bssh_kitty_notification_t>();
	bssh_emulator emulator(20, 3);
	QSignalSpy spy(&emulator, &bssh_emulator::kitty_notification_requested);
	QSignalSpy closes(&emulator, &bssh_emulator::kitty_notification_close_requested);
	QSignalSpy alive(&emulator, &bssh_emulator::kitty_notifications_alive_asked);

	emulator.feed(QByteArrayLiteral("\x1b]99;i=1:d=0:a=report,-focus:c=1:u=2:w=5000:o=invisible;Build\x1b\\"));
	emulator.feed(QByteArrayLiteral("\x1b]99;i=1:d=0:p=body;all \x1b\\"));
	emulator.feed(QByteArrayLiteral("\x1b]99;i=1:d=0:p=buttons;Yes\xe2\x80\xa8No\x1b\\"));
	QCOMPARE(spy.count(), 0);
	emulator.feed(QByteArrayLiteral("\x1b]99;i=1:p=body:e=1;") + QByteArray("done").toBase64() + "\x1b\\");
	QCOMPARE(spy.count(), 1);
	const bssh_kitty_notification_t whole = spy.at(0).at(0).value<bssh_kitty_notification_t>();
	QCOMPARE(whole.id, QByteArrayLiteral("1"));
	QCOMPARE(whole.title, QStringLiteral("Build"));
	QCOMPARE(whole.body, QStringLiteral("all done"));
	QCOMPARE(whole.buttons, QStringList({ QStringLiteral("Yes"), QStringLiteral("No") }));
	QVERIFY(whole.report);
	QVERIFY(!whole.focus);
	QVERIFY(whole.close_report);
	QCOMPARE(whole.urgency, 2);
	QCOMPARE(whole.expire_ms, 5000);
	QCOMPARE(whole.occasion, QByteArrayLiteral("invisible"));

	emulator.feed(QByteArrayLiteral("\x1b]99;;Hello\x1b\\"));
	QCOMPARE(spy.count(), 2);
	QCOMPARE(spy.at(1).at(0).value<bssh_kitty_notification_t>().title, QStringLiteral("Hello"));
	QCOMPARE(spy.at(1).at(0).value<bssh_kitty_notification_t>().occasion, QByteArrayLiteral("always"));

	emulator.feed(QByteArrayLiteral("\x1b]99;i=2:p=close;\x1b\\\x1b]99;i=4:p=alive;\x1b\\"));
	/* A kind not known here (an icon) is passed by, not shown as a title. */
	emulator.feed(QByteArrayLiteral("\x1b]99;i=5:p=icon;picture\x1b\\"));
	QCOMPARE(spy.count(), 2);
	QCOMPARE(closes.count(), 1);
	QCOMPARE(closes.at(0).at(0).toByteArray(), QByteArrayLiteral("2"));
	QCOMPARE(alive.count(), 1);

	emulator.take_output();
	emulator.set_kitty_notification_support("a=report:p=title,body,?");
	emulator.feed(QByteArrayLiteral("\x1b]99;i=3:p=?;\x1b\\"));
	QCOMPARE(emulator.take_output(), QByteArrayLiteral("\x1b]99;i=3:p=?;a=report:p=title,body,?\x1b\\"));
	emulator.answer_kitty_notification(QByteArray(), 0);
	QCOMPARE(emulator.take_output(), QByteArrayLiteral("\x1b]99;i=0;\x1b\\"));

	bssh_term_features_t features = emulator.features();
	features.set(bssh_term_features_t::NOTIFICATIONS, false);
	emulator.set_features(features);
	emulator.feed(QByteArrayLiteral("\x1b]99;;Hello\x1b\\"));
	QCOMPARE(spy.count(), 2);
	QCOMPARE(emulator.screen().cell(0, 0).ch, char32_t(' '));
}

/*
 * Widths from Unicode 15.1 (vterm-patch/0032): a mark newer than the old
 * table joins its base instead of taking a cell, and a newer wide emoji
 * takes the two cells glibc counts for it.
 */
void emulator_test::newer_marks_combine_and_newer_emoji_are_wide() {
	bssh_emulator emulator(20, 3);
	/* a + U+0816 (Samaritan, Unicode 5.2), then b. */
	emulator.feed(QByteArray("a\xe0\xa0\x96" "b"));
	QCOMPARE(emulator.screen().cell(0, 1).ch, char32_t('b'));
	QVERIFY(bssh_grapheme_has_mark(emulator.screen().cell(0, 0).ch, 0x0816));

	/* U+1FAE0, melting face (Unicode 14), then c. */
	emulator.feed(QByteArray("\r\n\xf0\x9f\xab\xa0" "c"));
	QCOMPARE(emulator.screen().cell(1, 0).width, quint8(2));
	QCOMPARE(emulator.screen().cell(1, 2).ch, char32_t('c'));
}

/*
 * DECSET 9 and 1016 (vterm-patch/0033): X10's press-only reports, and
 * SGR reports in pixels; DECRQM knows both.
 */
void emulator_test::x10_and_pixel_mouse_modes_report_as_asked() {
	bssh_emulator emulator(40, 10);
	emulator.feed(QByteArrayLiteral("\x1b[?9h\x1b[?9$p"));
	QCOMPARE(emulator.take_output(), QByteArrayLiteral("\x1b[?9;1$y"));
	emulator.send_mouse_move(2, 4, 0);
	emulator.send_mouse_button(1, true, bssh_emulator::MOD_CTRL);
	/* A press at column 5, row 3, with the Ctrl taken out. */
	QCOMPARE(emulator.take_output(), QByteArray("\x1b[M\x20\x25\x23"));
	emulator.send_mouse_button(1, false, 0);
	QCOMPARE(emulator.take_output(), QByteArray());

	/* Click tracking proper reports the release again. */
	emulator.feed(QByteArrayLiteral("\x1b[?1000h"));
	emulator.take_output();
	emulator.send_mouse_button(1, true, 0);
	emulator.send_mouse_button(1, false, 0);
	QCOMPARE(emulator.take_output(), QByteArray("\x1b[M\x20\x25\x23\x1b[M\x23\x25\x23"));

	/* Pixels: a move inside one cell is a move, and presses say where. */
	emulator.feed(QByteArrayLiteral("\x1b[?1003h\x1b[?1016h\x1b[?1016$p"));
	QCOMPARE(emulator.take_output(), QByteArrayLiteral("\x1b[?1016;1$y"));
	emulator.send_mouse_move(0, 3, 0, QPoint(25, 7));
	emulator.send_mouse_move(0, 3, 0, QPoint(26, 7));
	QCOMPARE(emulator.take_output(), QByteArrayLiteral("\x1b[<35;26;8M\x1b[<35;27;8M"));
	emulator.send_mouse_button(1, true, 0);
	emulator.send_mouse_button(1, false, 0);
	QCOMPARE(emulator.take_output(), QByteArrayLiteral("\x1b[<0;27;8M\x1b[<0;27;8m"));

	emulator.feed(QByteArrayLiteral("\x1b[?1016l\x1b[?1006h"));
	emulator.send_mouse_move(1, 5, 0, QPoint(50, 20));
	QCOMPARE(emulator.take_output(), QByteArrayLiteral("\x1b[<35;6;2M"));
}

/* DECFRA, DECERA, DECSERA and DECCRA (vterm-patch/0034). */
void emulator_test::rectangles_are_filled_erased_and_copied() {
	bssh_emulator emulator(10, 6);
	const auto text = [&emulator](int row) {
		QString line;
		for (int col = 0; col < 10; ++col) {
			const char32_t ch = emulator.screen().cell(row, col).ch;
			line += QChar(ch ? char16_t(ch) : u' ');
		}
		return line;
	};

	/* Fill rows 2-3, columns 3-5 with 'x', in red. */
	emulator.feed(QByteArrayLiteral("\x1b[31m\x1b[120;2;3;3;5$x\x1b[0m"));
	QCOMPARE(text(1), QStringLiteral("  xxx     "));
	QCOMPARE(text(2), QStringLiteral("  xxx     "));
	QCOMPARE(emulator.screen().cell(1, 2).fg.kind, bssh_color_t::INDEXED);

	/* Copy them to row 5, column 9: the third column is off the edge. */
	emulator.feed(QByteArrayLiteral("\x1b[2;3;3;5;1;5;9;1$v"));
	QCOMPARE(text(4), QStringLiteral("        xx"));
	QCOMPARE(text(5), QStringLiteral("        xx"));
	QCOMPARE(text(1), QStringLiteral("  xxx     "));

	/* Erase the middle column of the first block. */
	emulator.feed(QByteArrayLiteral("\x1b[2;4;3;4$z"));
	QCOMPARE(text(1), QStringLiteral("  x x     "));

	/* A protected cell survives DECSERA and not DECERA. */
	emulator.feed(QByteArrayLiteral("\x1b[1;1H\x1b[1\"qP\x1b[0\"qQ\x1b[1;1;1;2${"));
	QCOMPARE(text(0).left(2), QStringLiteral("P "));

	/* A control character does not fill; a rectangle inside out does nothing. */
	emulator.feed(QByteArrayLiteral("\x1b[7;1;1;1;1$x\x1b[5;5;1;1$z"));
	QCOMPARE(text(0).left(2), QStringLiteral("P "));
	QCOMPARE(text(4), QStringLiteral("        xx"));
}

/*
 * A control sequence of any length is survived (vterm-patch/0042). The
 * seventeenth parameter was written over the parser's callback pointer, so a
 * host, or `cat` of a file, ended the program with every terminal in it.
 */
void emulator_test::more_parameters_than_there_is_room_for_are_dropped() {
	for (const int count : { 16, 17, 18, 40, 255, 256, 257, 5000 }) {
		for (const char *between : { ";", ":" }) {
			bssh_emulator emulator(20, 2);
			QByteArray bytes("\x1b[1");
			for (int i = 1; i < count; ++i) bytes += between + QByteArray::number(i % 2 ? 4 : 99999999999LL);
			emulator.feed(bytes + "m\x1b[0mheld");
			QVERIFY2(emulator.screen().to_text().startsWith(QStringLiteral("held")), qPrintable(QString::number(count)));
		}
	}

	/* Those there is room for are all read: bold is the fortieth here. */
	bssh_emulator emulator(20, 2);
	emulator.feed("\x1b[" + QByteArray("3;").repeated(39) + "1mB");
	QVERIFY(emulator.screen().cell(0, 0).attrs & bssh_cell_t::BOLD);

	/* And a number too large for its place makes no subparameter of itself. */
	emulator.feed("\x1b[0m\x1b[2147483652mP\x1b[4294967295;1mQ");
	QVERIFY(!(emulator.screen().cell(0, 1).attrs & bssh_cell_t::BOLD));
	QVERIFY(emulator.screen().cell(0, 2).attrs & bssh_cell_t::BOLD);
}

namespace {

/* What a terminal answers to these bytes. */
QByteArray asked(bssh_emulator &emulator, const QByteArray &bytes) {
	emulator.take_output();
	emulator.feed(bytes);
	return emulator.take_output();
}

/* The repaint a kept shell's host sends a client coming back after these. */
QByteArray repaint_after(const QByteArray &stream) {
	bssh_screen_model_t *server = bssh_screen_model_new(5, 20);
	for (qsizetype at = 0; at < stream.size(); at += 5) {
		const QByteArray piece = stream.mid(at, 5);
		bssh_screen_model_feed(server, reinterpret_cast<const uint8_t *>(piece.constData()), size_t(piece.size()));
	}
	QByteArray repaint(qsizetype(bssh_screen_model_repaint(server, nullptr, 0)), Qt::Uninitialized);
	bssh_screen_model_repaint(server, reinterpret_cast<uint8_t *>(repaint.data()), size_t(repaint.size()));
	bssh_screen_model_free(server);
	return repaint;
}

}  // namespace

void emulator_test::a_colour_is_read_as_x_writes_it() {
	struct {
		const char *text;
		int rgb;       /* -1 for not one */
	} const cases[] = {
		{ "#3a7", 0x30a070 },        { "#33aa77", 0x33aa77 },     { "#333aaa777", 0x33aa77 },
		{ "#3333aaaa7777", 0x33aa77 }, { "rgb:f/8/0", 0xff8800 }, { "rgb:ff/80/0", 0xff8000 },
		{ "rgb:ffff/8000/0000", 0xff8000 }, { "rgbi:1.0/0.5/0", 0xff8000 }, { "rgbi:7/-1/0", 0xff0000 },
		{ "Green", 0x00ff00 },       { "dark orange", 0xff8c00 }, { "red@0.5", 0xff0000 },
		{ "", -1 }, { "#", -1 }, { "#12", -1 }, { "#1234567", -1 }, { "#xyz", -1 }, { "rgb:1/2", -1 },
		{ "rgb:12345/0/0", -1 }, { "rgbi:a/b/c", -1 }, { "rgbi:nan/0/0", -1 }, { "nonsense", -1 },
	};
	for (const auto &each : cases) {
		uint32_t rgb = 0;
		const int read = bssh_parse_colour(each.text, strlen(each.text), &rgb);
		QVERIFY2(read ? int(rgb) == each.rgb : each.rgb == -1, each.text);
	}
}

void emulator_test::a_program_sets_the_colours_and_takes_them_back() {
	bssh_emulator emulator(20, 5);
	emulator.set_colours(qRgb(0xd0, 0xd0, 0xd0), qRgb(0, 0, 0));
	QSignalSpy changed(&emulator, &bssh_emulator::program_colours_changed);

	/* Several at once, as xterm counts on from the first; and kitty's, one
	 * answer for all it asks, with what it does not know named. */
	QCOMPARE(asked(emulator, "\x1b]10;#112233;#445566\x1b\\\x1b]10;?;?\x1b\\"),
	         QByteArray("\x1b]10;rgb:1111/2222/3333\x1b\\\x1b]11;rgb:4444/5555/6666\x1b\\"));
	QCOMPARE(changed.count(), 1);
	QCOMPARE(asked(emulator, "\x1b]21;foreground=?;nonsense=?;200=red;200=?;cursor=;cursor=?\x1b\\"),
	         QByteArray("\x1b]21;foreground=rgb:11/22/33;unknown=bm9uc2Vuc2U;200=rgb:ff/00/00;cursor=\x1b\\"));
	/* A bare name puts it back; neither the text nor the palette is ever "dynamic". */
	QCOMPARE(asked(emulator, "\x1b]21;foreground;background=;200=;foreground=?;background=?;200=?\x1b\\"),
	         QByteArray("\x1b]21;foreground=rgb:d0/d0/d0;background=rgb:44/55/66;200=rgb:ff/00/00\x1b\\"));
	/* The same again changes nothing, and nothing is painted for it. */
	changed.clear();
	emulator.feed("\x1b]11;#445566\x1b\\");
	QCOMPARE(changed.count(), 0);

	/* Kept on a stack, kitty's and xterm's the same one. */
	QCOMPARE(asked(emulator, "\x1b]30001\x1b\\\x1b]11;#010203\x1b\\\x1b[#P\x1b]111\x1b\\\x1b[#R\x1b[#Q\x1b]11;?\x1b\\"
	                         "\x1b]30101\x1b\\\x1b]11;?\x1b\\\x1b[#Q\x1b]11;?\x1b\\"),
	         QByteArray("\x1b[?2;2#Q\x1b]11;rgb:0101/0202/0303\x1b\\\x1b]11;rgb:4444/5555/6666\x1b\\"
	                    "\x1b]11;rgb:4444/5555/6666\x1b\\"));

	/* DECSTR leaves them, which a program sends as it starts; RIS does not. */
	QCOMPARE(asked(emulator, "\x1b[!p\x1b]11;?\x1b\\"), QByteArray("\x1b]11;rgb:4444/5555/6666\x1b\\"));
	QCOMPARE(asked(emulator, "\x1b" "c\x1b]11;?\x1b\\"), QByteArray("\x1b]11;rgb:0000/0000/0000\x1b\\"));

	/* A new connection's shell is not the one that set them. */
	emulator.feed("\x1b]11;#445566\x1b\\");
	emulator.reset_modes();
	QCOMPARE(asked(emulator, "\x1b]11;?\x1b\\"), QByteArray("\x1b]11;rgb:0000/0000/0000\x1b\\"));

	/* Switched off, they are asked for still and not set. */
	QString error;
	emulator.set_features(bssh_term_features_t::from_spec(QStringLiteral("-colour-set"), error));
	QCOMPARE(asked(emulator, "\x1b]11;#445566\x1b\\\x1b]11;?\x1b\\"), QByteArray("\x1b]11;rgb:0000/0000/0000\x1b\\"));
}

void emulator_test::dark_and_light_are_asked_and_told() {
	bssh_emulator emulator(20, 5);
	emulator.set_colours(qRgb(0xff, 0xff, 0xff), qRgb(0, 0, 0));
	QCOMPARE(asked(emulator, "\x1b[?996n\x1b[?2031$p"), QByteArray("\x1b[?997;1n\x1b[?2031;2$y"));

	/* Not told until it asks to be. */
	emulator.set_colours(qRgb(0, 0, 0), qRgb(0xff, 0xff, 0xff));
	QCOMPARE(emulator.take_output(), QByteArray());
	QCOMPARE(asked(emulator, "\x1b[?2031h\x1b[?2031$p"), QByteArray("\x1b[?2031;1$y"));
	emulator.set_colours(qRgb(0xff, 0xff, 0xff), qRgb(0x1c, 0x1c, 0x1c));
	QCOMPARE(emulator.take_output(), QByteArray("\x1b[?997;1n"));
	/* The same colours again, as each pane rebuilt says them: nothing new. */
	emulator.set_colours(qRgb(0xff, 0xff, 0xff), qRgb(0x1c, 0x1c, 0x1c));
	QCOMPARE(emulator.take_output(), QByteArray());

	/* Its own doing is no news to it, nor a change of the desktop's. */
	QCOMPARE(asked(emulator, "\x1b]11;#ffffff\x1b\\\x1b[?996n"), QByteArray("\x1b[?997;1n"));
	emulator.feed("\x1b[?2031l");
	emulator.set_colours(qRgb(0, 0, 0), qRgb(0xff, 0xff, 0xff));
	QCOMPARE(emulator.take_output(), QByteArray());
}

void emulator_test::a_program_adds_cursors_of_its_own() {
	bssh_emulator emulator(20, 5);
	QCOMPARE(asked(emulator, "\x1b[> q"), QByteArray("\x1b[>1;2;3;29;30;40;100;101 q"));

	/* Points, a rectangle partly off the screen, and the main cursor's place. */
	emulator.feed("\x1b[2;3H\x1b[>29;2:4:5 q\x1b[>1;2:1:7:9 q\x1b[>3;4:5:19:9:40;0 q");
	const bssh_extra_cursors_t &extra = emulator.extra_cursors();
	QCOMPARE(bssh_extra_cursor_at(&extra, 3, 4), int(BSSH_EXTRA_CURSOR_AS_MAIN));
	QCOMPARE(bssh_extra_cursor_at(&extra, 0, 6), int(BSSH_EXTRA_CURSOR_BLOCK));
	QCOMPARE(bssh_extra_cursor_at(&extra, 4, 18), int(BSSH_EXTRA_CURSOR_UNDERLINE));
	QCOMPARE(bssh_extra_cursor_at(&extra, 4, 19), int(BSSH_EXTRA_CURSOR_UNDERLINE));
	QCOMPARE(bssh_extra_cursor_at(&extra, 1, 2), int(BSSH_EXTRA_CURSOR_UNDERLINE));
	QCOMPARE(extra.count, 5);
	QCOMPARE(asked(emulator, "\x1b[>100 q"),
	         QByteArray("\x1b[>100;1:2:1:7;3:2:2:3;29:2:4:5;3:4:5:19:5:20 q"));

	/* Their colours, one pair for all. */
	QCOMPARE(asked(emulator, "\x1b[>40;2:255:0:7 q\x1b[>30;5:12 q\x1b[>101 q\x1b[>40;0 q\x1b[>30;1 q\x1b[>101 q"),
	         QByteArray("\x1b[>101;30:5:12;40:2:255:0:7 q\x1b[>101;30:1;40:0 q"));

	/* The text scrolling does not take them along. */
	emulator.feed("\x1b[5;1H\n\n");
	QCOMPARE(bssh_extra_cursor_at(&extra, 3, 4), int(BSSH_EXTRA_CURSOR_AS_MAIN));
	/* One cleared by its place, and all of them. */
	emulator.feed("\x1b[>0;2:4:5 q");
	QCOMPARE(extra.count, 4);
	emulator.feed("\x1b[>0;4 q");
	QCOMPARE(asked(emulator, "\x1b[>100 q"), QByteArray("\x1b[>100 q"));

	/* They go with the screen cleared, the other screen, and a reset, and
	 * stay with part of it cleared. */
	const QByteArray one("\x1b[>1;2:2:2 q");
	for (const char *gone : { "\x1b[2J", "\x1b[3J", "\x1b[?1049h", "\x1b[?1049l", "\x1b" "c" }) {
		emulator.feed(one + "\x1b[J\x1b[1J");
		QCOMPARE(extra.count, 1);
		emulator.feed(gone);
		QVERIFY2(extra.count == 0, QByteArray(gone).toPercentEncoding().constData());
	}

	/* A smaller screen keeps those on it. */
	emulator.feed("\x1b[>1;2:2:2:5:19 q");
	emulator.resize(10, 5);
	QCOMPARE(extra.count, 1);
	QCOMPARE(bssh_extra_cursor_at(&extra, 1, 1), int(BSSH_EXTRA_CURSOR_BLOCK));
}

/*
 * The colours and the cursors a program set are there after the terminal
 * moves to another process, and for a client coming back to a kept shell.
 */
void emulator_test::set_colours_and_added_cursors_come_back() {
	const QByteArray stream("\x1b]11;#102030\x1b\\\x1b[#P\x1b]4;3;#abcdef;250;blue\x1b\\\x1b]21;cursor=;selection_background=red\x1b\\"
	                        "\x1b[?2031h\x1b[>2;2:3:4;4:1:1:1:3 q\x1b[>40;2:1:2:3 q");
	const QByteArray questions("\x1b[>100 q\x1b[>101 q\x1b]21;cursor=?;selection_background=?;3=?;250=?;background=?\x1b\\"
	                           "\x1b[?2031$p\x1b[#R\x1b[#Q\x1b]4;3;?\x1b\\\x1b]11;?\x1b\\");
	const auto make = [] {
		auto made = std::make_unique<bssh_emulator>(20, 5);
		made->set_colours(qRgb(0xd0, 0xd0, 0xd0), qRgb(0, 0, 0));
		return made;
	};
	const auto first = make();
	first->feed(stream);
	const auto moved = make();
	QVERIFY(moved->import_state(first->export_state()));
	const auto rendered = make();
	rendered->feed(first->export_rendering());
	const auto back = make();
	/* It had colours and cursors of its own, from before. */
	back->feed("\x1b]10;#ff00ff\x1b\\\x1b[#P\x1b[>1;4 q");
	back->feed(repaint_after(stream));

	const QByteArray answers = asked(*first, questions);
	QVERIFY(answers.contains("abab/cdcd/efef") == false && answers.contains("3=rgb:ab/cd/ef"));
	QCOMPARE(asked(*moved, questions), answers);
	QCOMPARE(asked(*rendered, questions), answers);
	QCOMPARE(asked(*back, questions), answers);
	QCOMPARE(asked(*back, "\x1b]10;?\x1b\\"), QByteArray("\x1b]10;rgb:d0d0/d0d0/d0d0\x1b\\"));
}
