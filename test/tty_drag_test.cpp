#include "tty_drag_test.h"

#include <QDir>
#include <QDropEvent>
#include <QFile>
#include <QFileInfo>
#include <QMimeData>
#include <QPainter>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QUrl>
#include <QtTest>

#include "model/tty_drag.h"
#include "term/emulator.h"
#include "ui/terminal_view.h"

namespace {

/* The program's side: what it was told, each as its keys and its payload. */
struct drag_fixture_t {
	bssh_tty_drag drag;
	QList<QPair<QByteArray, QByteArray>> said;

	drag_fixture_t() {
		drag.set_own_machine("1:here");
		drag.set_patience(300);
		QObject::connect(&drag, &bssh_tty_drag::reply, [this](const QByteArray &bytes) {
			QVERIFY(bytes.startsWith("\x1b]72;") && bytes.endsWith("\x1b\\"));
			const QByteArray inside = bytes.mid(5, bytes.size() - 7);
			const qsizetype at = inside.indexOf(';');
			said.append({ at < 0 ? inside : inside.left(at), at < 0 ? QByteArray() : inside.mid(at + 1) });
		});
	}
	QByteArray told() {
		QByteArray out;
		for (const auto &each : std::as_const(said))
			out += each.first + (each.second.isEmpty() ? "" : ';' + each.second) + '\n';
		said.clear();
		return out;
	}
	/* The data sent under these keys, put together, once its end has come. */
	QByteArray data(const QByteArray &keys) {
		QByteArray out;
		const bool ended = QTest::qWaitFor([&] {
			for (const auto &each : std::as_const(said))
				if (each.first == keys + ":m=0") return true;
			return false;
		}, 3000);
		if (!ended) return "(no end) " + told();
		for (const auto &each : std::as_const(said)) {
			if (each.first == keys + ":m=1" && each.second.size() > 4096) return "(a piece is too long)";
			if (each.first == keys + ":m=1") out += QByteArray::fromBase64(each.second);
		}
		said.clear();
		return out;
	}
	void drop(const QStringList &kinds, const QHash<QString, QByteArray> &bytes, bool from_here = false) {
		drag.take("t=a");
		drag.drag_moved({ { 3, 4 }, { 30, 80 } }, 3, kinds);
		drag.dropped({ { 3, 4 }, { 30, 80 } }, 3, kinds, bytes, from_here);
	}
};

bool write(const QString &path, const QByteArray &bytes) {
	QFile file(path);
	return file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size();
}

QByteArray read(const QString &path) {
	QFile file(path);
	return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray("(none)");
}

}  // namespace

void tty_drag_test::support_is_asked_and_answered() {
	drag_fixture_t t;
	t.drag.take("t=q");
	t.drag.take("t=q:i=7");
	/* And a multiplexer's number goes back on everything said to it. */
	t.drag.take("t=a:i=9");
	t.drag.drag_moved({ { 0, 0 }, { 1, 2 } }, 1, { "text/plain" });
	QCOMPARE(t.told(), QByteArray("t=q;T=1\nt=q:i=7;T=1\nt=m:x=0:y=0:X=1:Y=2:o=1:i=9;text/plain\n"));
	const QByteArray id = bssh_tty_drag::machine_id();
	QVERIFY(id.isEmpty() || (id.startsWith("1:") && id.size() == 66));
}

void tty_drag_test::a_program_takes_what_is_dropped_on_it() {
	drag_fixture_t t;
	/* Nobody asked for drops: nothing is said of them. */
	t.drag.drag_moved({ { 1, 1 }, { 0, 0 } }, 1, { "text/plain" });
	QCOMPARE(t.told(), QByteArray());

	t.drag.take("t=a");
	const QStringList kinds{ "text/plain", "bad kind", "text/html" };
	t.drag.drag_moved({ { 1, 2 }, { 10, 40 } }, 3, kinds);
	QCOMPARE(t.drag.wanted_action(), bssh_tty_drag::NONE);
	t.drag.take("t=m:o=2;text/html");
	QCOMPARE(t.drag.wanted_action(), bssh_tty_drag::MOVE);
	/* The kinds are said once, and again only when they change. */
	t.drag.drag_moved({ { 2, 2 }, { 20, 40 } }, 3, kinds);
	t.drag.drag_left();
	QCOMPARE(t.drag.wanted_action(), bssh_tty_drag::NONE);
	QCOMPARE(t.told(), QByteArray("t=m:x=1:y=2:X=10:Y=40:o=3;text/plain text/html\nt=m:x=2:y=2:X=20:Y=40:o=3\n"
	                              "t=m:x=-1:y=-1\n"));

	const QByteArray large = QByteArray("<b>\x00\xff", 5).repeated(4000);
	t.drop(kinds, { { "text/plain", "hello" }, { "text/html", large } });
	QVERIFY(t.told().endsWith("t=M:x=3:y=4:X=30:Y=80:o=3;text/plain text/html\n"));
	t.drag.take("t=r:x=2");
	QCOMPARE(t.data("t=r:x=2"), large);
	t.drag.take("t=r:x=1");
	QCOMPARE(t.data("t=r:x=1"), QByteArray("hello"));
	/* Done with: there is nothing more to ask for. */
	t.drag.take("t=r:o=1");
	t.drag.take("t=r:x=1");
	QCOMPARE(t.told(), QByteArray("t=R:x=1;EPERM\n"));

	/* And no drops any more. */
	t.drag.take("t=A");
	QVERIFY(!t.drag.takes_drops());
}

void tty_drag_test::nothing_is_read_that_was_not_dropped() {
	QTemporaryDir dir;
	QVERIFY(write(dir.filePath("a"), "a"));
	const QByteArray address = QUrl::fromLocalFile(dir.filePath("a")).toEncoded();
	const QString list = QStringLiteral("text/uri-list");
	drag_fixture_t t;

	/* Over it and not let go. */
	t.drag.take("t=a");
	t.drag.drag_moved({ { 0, 0 }, { 0, 0 } }, 1, { list });
	t.told();
	t.drag.take("t=r:x=1");
	QCOMPARE(t.told(), QByteArray("t=R:x=1;EPERM\n"));

	/* Each ends the drop it was asked of. */
	const struct {
		const char *first;
		const char *asked;
		const char *answer;
	} cases[] = {
		{ nullptr, "t=r:x=5", "t=R:x=5;ENOENT\n" },
		{ nullptr, "t=r:x=1:y=1", "t=R:x=1:y=1;EINVAL\n" },       /* the list was not read first */
		{ "t=r:x=1", "t=r:x=1:y=9", "t=R:x=1:y=9;ENOENT\n" },
		{ "t=r:x=1", "t=r:x=1:y=2", "t=R:x=1:y=2;EUNKNOWN\n" },   /* not a file */
		{ "t=r:x=1", "t=r:x=1:y=3", "t=R:x=1:y=3;ENOENT\n" },
		{ nullptr, "t=r:Y=77:x=1", "t=R:Y=77:x=1;EINVAL\n" },
	};
	for (const auto &each : cases) {
		t.drop({ list }, { { list, address + "\r\nhttps://example.org/x\r\nfile:///nowhere/at/all\r\n" } });
		t.told();
		if (each.first) {
			t.drag.take(each.first);
			QVERIFY(t.data("t=r:x=1").contains("example.org"));
		}
		t.drag.take(each.asked);
		QTRY_COMPARE(t.said.size(), 1);
		QCOMPARE(t.told(), QByteArray(each.answer));
	}

	/* Dragged out of this same terminal: a program dropping on itself. */
	t.drop({ list }, { { list, address } }, true);
	t.drag.take("t=r:x=1");
	t.data("t=r:x=1");
	t.drag.take("t=r:x=1:y=1");
	QCOMPARE(t.told(), QByteArray("t=R:x=1:y=1;EPERM\n"));

	/* More than anybody asks for. */
	t.drop({ list }, { { list, address } });
	t.told();
	for (int i = 0; i <= bssh_tty_drag::max_requests; ++i) t.drag.take("t=r:x=1");
	QCOMPARE(t.told(), QByteArray("t=R;EMFILE\n"));
}

void tty_drag_test::a_program_elsewhere_is_sent_the_files() {
	QTemporaryDir dir;
	const QByteArray large = QByteArray("0123456789").repeated(2000);
	QVERIFY(QDir(dir.path()).mkpath("tree/sub") && write(dir.filePath("tree/b"), large) && write(dir.filePath("one"), "1"));
#ifndef _WIN32
	QVERIFY(QFile::link("b", dir.filePath("tree/link")));
#endif
	const QString list = QStringLiteral("text/uri-list");
	const QByteArray addresses = QUrl::fromLocalFile(dir.filePath("one")).toEncoded() + "\r\n"
	                             + QUrl::fromLocalFile(dir.filePath("tree")).toEncoded() + "\r\n";
	drag_fixture_t t;
	t.drag.take("t=a:x=1;1:there");
	t.drop({ "text/plain", list }, { { list, addresses } });
	t.told();
	/* Told it is on another machine, so it asks for the files. */
	t.drag.take("t=r:x=2");
	QCOMPARE(t.data("t=r:x=2:X=1"), addresses);
	t.drag.take("t=r:x=2:y=1");
	QCOMPARE(t.data("t=r:x=2:y=1"), QByteArray("1"));
	t.drag.take("t=r:x=2:y=2");
	QByteArrayList names;
#ifndef _WIN32
	names = { "b", "link", "sub" };
#else
	names = { "b", "sub" };
#endif
	QCOMPARE(t.data("t=r:x=2:y=2:X=2"), names.join('\0'));
	t.drag.take("t=r:Y=2:x=1");
	QCOMPARE(t.data("t=r:Y=2:x=1"), large);
#ifndef _WIN32
	t.drag.take("t=r:Y=2:x=2");
	QCOMPARE(t.data("t=r:Y=2:x=2:X=1:T=1"), QByteArray("b"));
	t.drag.take("t=r:Y=2:x=3");
	QCOMPARE(t.data("t=r:Y=2:x=3:X=3"), QByteArray());
#endif
	/* A folder given back is not to be asked of again. */
	t.drag.take("t=r:Y=2");
	t.drag.take("t=r:Y=2:x=1");
	QCOMPARE(t.told(), QByteArray("t=R:Y=2:x=1;EINVAL\n"));

	/* On this machine it reads them itself, and is not told otherwise. */
	t.drag.take("t=a:x=1;1:here");
	t.drop({ list }, { { list, addresses } });
	t.told();
	t.drag.take("t=r:x=1");
	QCOMPARE(t.data("t=r:x=1"), addresses);
}

void tty_drag_test::a_program_offers_what_is_dragged_out() {
	drag_fixture_t t;
	QSignalSpy ready(&t.drag, &bssh_tty_drag::drag_ready);
	QSignalSpy withdrawn(&t.drag, &bssh_tty_drag::drag_withdrawn);
	t.drag.drag_begun({ { 5, 6 }, { 50, 60 } });
	QCOMPARE(t.told(), QByteArray());
	/* Not while nobody has pressed and moved. */
	t.drag.take("t=o:x=1;1:here");
	t.drag.take("t=o:o=1;text/plain");
	QCOMPARE(t.told(), QByteArray("t=E;EPERM\n"));

	t.drag.drag_begun({ { 5, 6 }, { 50, 60 } });
	QCOMPARE(t.told(), QByteArray("t=o:x=5:y=6:X=50:Y=60\n"));
	/* The list in two pieces, a kind's data ahead, and a picture. */
	t.drag.take("t=o:o=3:m=1;text/plain text/");
	t.drag.take("m=0;html application/x-late");
	QCOMPARE(t.drag.offered_kinds(), QStringList({ "text/plain", "text/html", "application/x-late" }));
	QCOMPARE(t.drag.offered_actions(), 3);
	const QByteArray text = QByteArray("plain text ").repeated(600).toBase64();
	t.drag.take("t=p:x=0:m=1;" + text.left(4096));
	t.drag.take("m=1;" + text.mid(4096));
	t.drag.take("m=0");
	QCOMPARE(t.drag.offered_data("text/plain"), QByteArray("plain text ").repeated(600));
	t.drag.take("t=p:x=-1:y=32:X=2:Y=1:m=1;" + QByteArray("\xff\x00\x00\xff\x00\xff\x00\xff", 8).toBase64());
	t.drag.take("t=p:x=-1:m=0");
	QCOMPARE(t.drag.offered_image().pixelColor(1, 0), QColor(0, 255, 0));
	t.drag.take("t=P:x=-1");
	QCOMPARE(ready.count(), 1);

	t.drag.drag_started();
	QCOMPARE(t.told(), QByteArray("t=E;OK\n"));
	/* What was not sent ahead is asked for when it is wanted. */
	connect(&t.drag, &bssh_tty_drag::reply, &t.drag, [&](const QByteArray &bytes) {
		if (bytes.contains("t=e:x=5:y=2")) QTimer::singleShot(20, &t.drag, [&] {
			t.drag.take("t=e:y=2:m=1;" + QByteArray("late").toBase64());
			t.drag.take("t=e:y=2:m=0");
		});
		/* This one it cannot give, and says so. */
		if (bytes.contains("t=e:x=5:y=1")) QTimer::singleShot(0, &t.drag, [&] { t.drag.take("t=E:y=1;ENOENT"); });
	});
	QCOMPARE(t.drag.offered_data("application/x-late"), QByteArray("late"));
	QCOMPARE(t.drag.offered_data("text/html"), QByteArray());
	t.told();
	t.drag.drag_action_changed(bssh_tty_drag::MOVE);
	t.drag.drag_dropped();
	t.drag.drag_finished(bssh_tty_drag::MOVE);
	QCOMPARE(t.told(), QByteArray("t=e:x=2:o=2\nt=e:x=3\nt=e:x=4:y=0\n"));

	/* One that never answers is waited for a while, and not for good. */
	const auto begin = [&] {
		t.drag.drag_begun({ { 0, 0 }, { 0, 0 } });
		t.drag.take("t=o:o=1;x/y");
		t.drag.take("t=P:x=-1");
		t.drag.drag_started();
	};
	begin();
	QElapsedTimer timer;
	timer.start();
	QCOMPARE(t.drag.offered_data("x/y"), QByteArray());
	QVERIFY(timer.elapsed() < 5000);
	/* Taken back by the program, and a picture of the wrong size. */
	withdrawn.clear();
	t.drag.take("t=E:y=-1");
	QCOMPARE(withdrawn.count(), 1);
	t.drag.drag_finished(bssh_tty_drag::NONE);
	t.drag.drag_begun({ { 0, 0 }, { 0, 0 } });
	t.drag.take("t=o:o=1;x/y");
	t.told();
	t.drag.take("t=p:x=-1:y=24:X=9:Y=9:m=1;AAAA");
	t.drag.take("t=p:x=-1:m=0");
	QCOMPARE(t.told(), QByteArray("t=E;EINVAL\n"));
	/* Let go before it was ready. */
	t.drag.drag_begun({ { 0, 0 }, { 0, 0 } });
	t.drag.drag_abandoned();
	t.told();
	t.drag.take("t=o:o=1;x/y");
	QCOMPARE(t.told(), QByteArray("t=E;EPERM\n"));
}

namespace {

/* A program elsewhere offering files: what it sends when asked for each. */
QByteArray drag_from_elsewhere(drag_fixture_t &t, const QByteArray &addresses, const QHash<QByteArray, QByteArrayList> &sends) {
	QObject::connect(&t.drag, &bssh_tty_drag::reply, &t.drag, [&t, sends](const QByteArray &bytes) {
		for (auto it = sends.constBegin(); it != sends.constEnd(); ++it) {
			if (!bytes.startsWith("\x1b]72;" + it.key() + "\x1b")) continue;
			for (const QByteArray &each : it.value()) QTimer::singleShot(0, &t.drag, [&t, each] { t.drag.take(each); });
		}
	});
	t.drag.take("t=o:x=1;1:there");
	t.drag.drag_begun({ { 0, 0 }, { 0, 0 } });
	t.drag.take("t=o:o=1;text/uri-list");
	t.drag.take("t=p:x=0:m=1;" + addresses.toBase64());
	t.drag.take("t=p:x=0:m=0");
	t.drag.take("t=P:x=-1");
	t.drag.drag_started();
	return t.drag.offered_data("text/uri-list");
}

}  // namespace

void tty_drag_test::files_dragged_from_elsewhere_are_fetched() {
	drag_fixture_t t;
	const QByteArray large = QByteArray("abcdefg").repeated(3000);
	QByteArrayList file{ "t=k:x=1:m=1;" + large.left(3000).toBase64(), "t=k:x=1:m=1;" + large.mid(3000).toBase64(), "t=k:x=1:m=0" };
	const QByteArrayList folder{
		"t=k:x=3:X=10:m=1;" + QByteArray("in\0sub\0link", 11).toBase64(), "t=k:x=3:X=10:m=0",
		"t=k:x=3:Y=10:y=1:m=1;" + QByteArray("inside").toBase64(), "t=k:x=3:Y=10:y=1:m=0",
		"t=k:x=3:Y=10:y=2:X=11:m=0",
		"t=k:x=3:Y=10:y=3:X=1:T=1:m=1;" + QByteArray("in").toBase64(), "t=k:x=3:Y=10:y=3:X=1:m=0",
	};
	const QByteArray list = drag_from_elsewhere(t, "file:///far/one%20two\r\nhttps://example.org/\r\nfile:///far/tree/\r\n",
	                                            { { "t=k:x=1", file }, { "t=k:x=3", folder } });
	const QList<QByteArray> got = list.trimmed().split('\n');
	QCOMPARE(got.size(), 3);
	const QString one = QUrl::fromEncoded(got.at(0).trimmed()).toLocalFile();
	const QString tree = QUrl::fromEncoded(got.at(2).trimmed()).toLocalFile();
	QCOMPARE(QFileInfo(one).fileName(), QStringLiteral("one two"));
	QCOMPARE(read(one), large);
	QCOMPARE(got.at(1).trimmed(), QByteArray("https://example.org/"));
	QCOMPARE(read(tree + "/in"), QByteArray("inside"));
	QVERIFY(QFileInfo(tree + "/sub").isDir());
#ifndef _WIN32
	QCOMPARE(read(tree + "/link"), QByteArray("inside"));
#endif
	/* Asked again, as a desktop does, they are not fetched again. */
	t.told();
	QCOMPARE(t.drag.offered_data("text/uri-list"), list);
	QCOMPARE(t.told(), QByteArray());
	t.drag.drag_finished(bssh_tty_drag::COPY);
	QVERIFY2(QFileInfo::exists(one), "gone before whoever it was dropped on could read it");
}

void tty_drag_test::a_folder_from_elsewhere_stays_in_its_place() {
	/* Names and links that would leave the folder made for them. */
	for (const QByteArray &name : { QByteArray("../up"), QByteArray(".."), QByteArray("/etc/x"), QByteArray("a\\b") }) {
		drag_fixture_t t;
		QCOMPARE(drag_from_elsewhere(t, "file:///far/tree/\r\n", {
			{ "t=k:x=1", { "t=k:x=1:X=10:m=1;" + name.toBase64(), "t=k:x=1:X=10:m=0" } } }), QByteArray());
	}
	drag_fixture_t t;
	const QByteArrayList folder{
		"t=k:x=1:X=10:m=1;" + QByteArray("out\0abs", 7).toBase64(), "t=k:x=1:X=10:m=0",
		"t=k:x=1:Y=10:y=1:X=1:m=1;" + QByteArray("../../../../etc/passwd").toBase64(), "t=k:x=1:Y=10:y=1:X=1:m=0",
		"t=k:x=1:Y=10:y=2:X=1:m=1;" + QByteArray("/etc/passwd").toBase64(), "t=k:x=1:Y=10:y=2:X=1:m=0",
	};
	const QByteArray list = drag_from_elsewhere(t, "file:///far/tree/\r\nfile:///far/..\r\n", { { "t=k:x=1", folder } });
	QCOMPARE(list.trimmed().split('\n').size(), 1);
	const QString tree = QUrl::fromEncoded(list.trimmed()).toLocalFile();
	QVERIFY(QFileInfo(tree).isDir());
	QVERIFY(QDir(tree).entryList(QDir::AllEntries | QDir::System | QDir::NoDotAndDotDot).isEmpty());
}

void tty_drag_test::the_view_gives_the_program_its_drops_and_shift_keeps_them() {
	bssh_terminal_view view;
	view.resize(500, 200);
	view.show();
	QVERIFY(QTest::qWaitForWindowExposed(&view));
	bssh_emulator emulator(view.cols(), view.rows());
	view.attach_screen(&emulator.screen());
	view.attach_emulator(&emulator);
	drag_fixture_t t;
	connect(&emulator, &bssh_emulator::drag_command_received, &t.drag, &bssh_tty_drag::take);
	view.attach_program_drag(&t.drag);

	QMimeData mime;
	mime.setText(QStringLiteral("dropped"));
	const QPoint at(view.cell_width() * 4 + 3, view.cell_height() * 2 + 3);
	QSignalSpy pasted(&view, &bssh_terminal_view::paste_requested);
	const auto drop = [&](Qt::KeyboardModifiers held) {
		QDragEnterEvent enter(at, Qt::CopyAction, &mime, Qt::LeftButton, held);
		QCoreApplication::sendEvent(&view, &enter);
		emulator.feed("\x1b]72;t=m:o=1\x1b\\");
		QDragMoveEvent move(at, Qt::CopyAction, &mime, Qt::LeftButton, held);
		QCoreApplication::sendEvent(&view, &move);
		QDropEvent let_go(at, Qt::CopyAction, &mime, Qt::LeftButton, held);
		QCoreApplication::sendEvent(&view, &let_go);
		return move.isAccepted();
	};
	/* The terminal's own way with it, while no program asks. */
	drop(Qt::NoModifier);
	QCOMPARE(pasted.count(), 1);
	QCOMPARE(t.told(), QByteArray());

	emulator.feed("\x1b]72;t=a\x1b\\");
	QVERIFY(drop(Qt::NoModifier));
	QCOMPARE(pasted.count(), 1);
	const QByteArray told = t.told();
	QVERIFY2(told.contains("t=M:x=4:y=2:") && told.contains("text/plain"), told.constData());
	emulator.feed("\x1b]72;t=r:x=1\x1b\\");
	QCOMPARE(t.data("t=r:x=1"), QByteArray("dropped"));

	/* Shift has it back, as it has the mouse. */
	drop(Qt::ShiftModifier);
	QCOMPARE(pasted.count(), 2);
	QVERIFY(!t.told().contains("t=M"));

	/* A press and a move begin one out of it, where it offers any. */
	const auto drag_over = [&] {
		QTest::mousePress(&view, Qt::LeftButton, Qt::NoModifier, at);
		QMouseEvent move(QEvent::MouseMove, at + QPoint(40, 0), view.mapToGlobal(at + QPoint(40, 0)), Qt::NoButton,
		                 Qt::LeftButton, Qt::NoModifier);
		QCoreApplication::sendEvent(&view, &move);
		QTest::mouseRelease(&view, Qt::LeftButton, Qt::NoModifier, at + QPoint(40, 0));
	};
	t.told();
	drag_over();
	QCOMPARE(t.told(), QByteArray());
	emulator.feed("\x1b]72;t=o:x=1\x1b\\");
	drag_over();
	QVERIFY(t.told().startsWith("t=o:x=4:y=2:"));
}
