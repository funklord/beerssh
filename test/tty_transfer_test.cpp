#include "tty_transfer_test.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QProcess>
#include <QSignalSpy>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QtTest>

#include "model/tty_transfer.h"
#include "ssh/pty_session.h"
#include "term/emulator.h"

#include <zlib.h>

namespace {

/* A transfer with a home of its own, what it answered, and what it asked. */
struct transfer_fixture_t {
	QTemporaryDir home;
	bssh_tty_transfer transfer;
	QList<QHash<QByteArray, QByteArray>> said;
	QList<bssh_tty_transfer::request_t> asked;

	transfer_fixture_t() {
		transfer.set_home(home.path());
		QObject::connect(&transfer, &bssh_tty_transfer::reply, [this](const QByteArray &bytes) {
			QVERIFY(bytes.startsWith("\x1b]5113;") && bytes.endsWith("\x1b\\"));
			QHash<QByteArray, QByteArray> fields;
			for (const QByteArray &part : bytes.mid(7, bytes.size() - 9).split(';'))
				fields.insert(part.left(part.indexOf('=')), part.mid(part.indexOf('=') + 1));
			for (const char *each : { "st", "n", "d" })
				if (fields.contains(each)) fields[each] = QByteArray::fromBase64(fields[each]);
			said.append(fields);
		});
		QObject::connect(&transfer, &bssh_tty_transfer::wanted,
		                 [this](const bssh_tty_transfer::request_t &request) { asked.append(request); });
	}
	/* "ac=file;id=s;fid=f;n=~/x" with the names in base64. */
	void send(QByteArray command, const QByteArray &name = QByteArray(), const QByteArray &data = QByteArray()) {
		if (!name.isEmpty()) command += ";n=" + name.toBase64();
		if (!data.isNull()) command += ";d=" + data.toBase64();
		transfer.take(command);
	}
	/* The statuses told, "file:status", and forgotten. */
	QByteArrayList told() {
		QByteArrayList out;
		for (const auto &each : std::as_const(said))
			if (each.value("ac") == "status") out.append(each.value("fid") + ':' + each.value("st").split(':').first());
		said.clear();
		return out;
	}
	QByteArray there(const char *name) const {
		QFile file(home.filePath(QString::fromLatin1(name)));
		return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray("(none)");
	}
	bool put(const char *name, const QByteArray &bytes) const {
		QFile file(home.filePath(QString::fromLatin1(name)));
		return file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size();
	}
};

QByteArray deflated(const QByteArray &data) {
	uLongf size = compressBound(uLong(data.size()));
	QByteArray out(qsizetype(size), Qt::Uninitialized);
	compress(reinterpret_cast<Bytef *>(out.data()), &size, reinterpret_cast<const Bytef *>(data.constData()),
	         uLong(data.size()));
	return out.left(qsizetype(size));
}

}  // namespace

void tty_transfer_test::files_are_put_where_they_were_shown_to_go() {
	transfer_fixture_t t;
	QVERIFY(t.put("old.txt", "before"));
	t.send("ac=send;id=s");
	QCOMPARE(t.told(), QByteArrayList({ ":OK" }));
	t.send("ac=file;id=s;fid=1", "~/old.txt");
	t.send("ac=file;id=s;fid=2;zip=zlib;mod=1600000000000000000;prm=416", "~/sub/new.txt");
	t.send("ac=file;id=s;fid=3;ft=directory", "~/made/here/../there");

	/* Asked once, when the last has been named, with each place it names. */
	QTRY_COMPARE(t.asked.size(), 1);
	const bssh_tty_transfer::request_t request = t.asked.first();
	QVERIFY(!request.fetching);
	QCOMPARE(request.paths, QStringList({ t.home.filePath("old.txt"), t.home.filePath("sub/new.txt"),
	                                      t.home.filePath("made/there") }));
	QCOMPARE(request.replaced, QStringList({ t.home.filePath("old.txt") }));
	QCOMPARE(t.told(), QByteArrayList());
	t.transfer.answer(request.id, true);
	QCOMPARE(t.told(), QByteArrayList({ "1:STARTED", "2:STARTED", "3:OK" }));

	/* What was there stays until the whole of the new one has come. */
	const QByteArray text = QByteArray("all work and no play ").repeated(2000);
	const QByteArray small = deflated(text);
	t.send("ac=data;id=s;fid=1", {}, "aft");
	QCOMPARE(t.there("old.txt"), QByteArray("before"));
	t.send("ac=data;id=s;fid=2", {}, small.left(100));
	t.send("ac=end_data;id=s;fid=1", {}, "er");
	t.send("ac=end_data;id=s;fid=2", {}, small.mid(100));
	QCOMPARE(t.told(), QByteArrayList({ "1:PROGRESS", "2:PROGRESS", "1:OK", "2:OK" }));
	QCOMPARE(t.there("old.txt"), QByteArray("after"));
	QCOMPARE(t.there("sub/new.txt"), text);

	QSignalSpy finished(&t.transfer, &bssh_tty_transfer::finished);
	t.send("ac=finish;id=s");
	QCOMPARE(finished.count(), 1);
	QCOMPARE(finished.first().at(1).toInt(), 2);
	QVERIFY(!t.transfer.is_busy());
	QVERIFY(QFileInfo(t.home.filePath("made/there")).isDir());
	const QFileInfo made(t.home.filePath("sub/new.txt"));
	QCOMPARE(made.lastModified().toSecsSinceEpoch(), qint64(1600000000));
#ifndef _WIN32
	/* The mode it was sent with; Windows has no such bits to keep. */
	QVERIFY(!(made.permissions() & (QFile::WriteGroup | QFile::ReadOther)) && (made.permissions() & QFile::ReadGroup));
#endif
}

void tty_transfer_test::nothing_is_written_before_it_is_allowed_nor_after_a_refusal() {
	transfer_fixture_t t;
	/* A program that waits for nothing, quiet about what goes well, with a
	 * password in place of asking: asked about all the same. */
	t.send("ac=send;id=s;q=1;pw=c2hhMjU2OmFiYw==");
	t.send("ac=file;id=s;fid=1", "~/a");
	t.send("ac=end_data;id=s;fid=1", {}, "early");
	t.send("ac=finish;id=s");
	QCOMPARE(t.asked.size(), 1);
	QCOMPARE(t.there("a"), QByteArray("(none)"));
	t.transfer.answer(t.asked.first().id, true);
	QCOMPARE(t.there("a"), QByteArray("early"));
	QCOMPARE(t.told(), QByteArrayList());
	QVERIFY(!t.transfer.is_busy());

	t.send("ac=send;id=r");
	t.send("ac=file;id=r;fid=1", "~/b");
	QTRY_COMPARE(t.asked.size(), 2);
	/* Named while the list was being looked at: not in what is agreed to. */
	t.send("ac=file;id=r;fid=2", "~/.bashrc");
	t.transfer.answer(t.asked.last().id, true);
	t.send("ac=end_data;id=r;fid=1", {}, "b");
	t.send("ac=end_data;id=r;fid=2", {}, "evil");
	QCOMPARE(t.there(".bashrc"), QByteArray("(none)"));
	QCOMPARE(t.asked.size(), 3);
	QCOMPARE(t.asked.last().paths, QStringList({ t.home.filePath(".bashrc") }));
	t.told();
	t.transfer.answer(t.asked.last().id, false);
	QVERIFY(t.told().contains(":EPERM"));
	QCOMPARE(t.there(".bashrc"), QByteArray("(none)"));
	QVERIFY(!t.transfer.is_busy());
	t.send("ac=end_data;id=r;fid=2", {}, "evil");
	QCOMPARE(t.there(".bashrc"), QByteArray("(none)"));

	/* Given up half-way, or the shell gone: no half file, the question taken back. */
	QSignalSpy taken_back(&t.transfer, &bssh_tty_transfer::no_longer_wanted);
	t.send("ac=send;id=c");
	t.send("ac=file;id=c;fid=1", "~/c");
	QTRY_COMPARE(t.asked.size(), 4);
	t.send("ac=cancel;id=c");
	QCOMPARE(taken_back.count(), 1);
	QVERIFY(t.told().contains(":CANCELED"));
	t.send("ac=send;id=d");
	t.send("ac=file;id=d;fid=1", "~/d");
	QTRY_COMPARE(t.asked.size(), 5);
	t.transfer.answer(t.asked.last().id, true);
	t.send("ac=data;id=d;fid=1", {}, "half");
	t.transfer.stop();
	QCOMPARE(QDir(t.home.path()).entryList(QDir::Files | QDir::Hidden, QDir::Name), QStringList({ "a", "b" }));
}

void tty_transfer_test::links_come_last_and_folders_keep_their_permissions() {
#ifdef _WIN32
	QSKIP("no symbolic links without leave on Windows");
#endif
	transfer_fixture_t t;
	QTemporaryDir outside;
	t.send("ac=send;id=s");
	/* A link to a place not in the list, and a file that would go through it. */
	t.send("ac=file;id=s;fid=l;ft=symlink", "~/d");
	t.send("ac=file;id=s;fid=f", "~/d/x");
	t.send("ac=file;id=s;fid=t", "~/target");
	t.send("ac=file;id=s;fid=r;ft=symlink", "~/rel");
	t.send("ac=file;id=s;fid=o;ft=directory;prm=320", "~/ro");
	t.send("ac=file;id=s;fid=i;prm=2541", "~/ro/in");
	QTRY_COMPARE(t.asked.size(), 1);
	t.transfer.answer(t.asked.last().id, true);
	t.send("ac=end_data;id=s;fid=l", {}, "path:" + outside.path().toUtf8());
	t.send("ac=end_data;id=s;fid=r", {}, "fid:t");
	for (const char *file : { "f", "t", "i" }) t.send(QByteArray("ac=end_data;id=s;fid=") + file, {}, "x");
	t.send("ac=finish;id=s");
	QVERIFY2(QDir(outside.path()).isEmpty(), "a file was written through a link that came with it");
	QVERIFY(!QFileInfo(t.home.filePath("d")).isSymLink());
	QCOMPARE(QFileInfo(t.home.filePath("rel")).symLinkTarget(), t.home.filePath("target"));
	QCOMPARE(t.there("ro/in"), QByteArray("x"));
	QVERIFY(!(QFileInfo(t.home.filePath("ro")).permissions() & QFile::WriteOwner));
	/* 0o4755: the setuid bit is no business of a stranger's. */
	QVERIFY(QFileInfo(t.home.filePath("ro/in")).permissions() & QFile::ExeOther);
	QFile::setPermissions(t.home.filePath("ro"), QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
}

void tty_transfer_test::files_are_fetched_and_only_those_allowed() {
	transfer_fixture_t t;
	QVERIFY(QDir(t.home.path()).mkpath("tree/sub"));
	const QByteArray large = QByteArray("0123456789abcdef").repeated(1000);
	QVERIFY(t.put("tree/a", "alpha") && t.put("tree/sub/b", large) && t.put("secret", "no") && t.put("tree/empty", ""));

	t.send("ac=receive;id=s;sz=2");
	t.send("ac=file;id=s;fid=q1", "~/tree");
	QVERIFY(t.asked.isEmpty());
	t.send("ac=file;id=s;fid=q2", "~/missing");
	QCOMPARE(t.asked.size(), 1);
	QVERIFY(t.asked.first().fetching);
	QCOMPARE(t.asked.first().paths, QStringList({ t.home.filePath("tree"), t.home.filePath("missing") }));
	QVERIFY(t.said.isEmpty());
	t.transfer.answer("s", true);

	/* The tree, each with the folder it is in, and the home at the end. */
	QByteArrayList listed;
	QHash<QByteArray, QByteArray> ids;
	for (const auto &each : std::as_const(t.said)) {
		if (each.value("ac") != "file") continue;
		const QByteArray name = QFileInfo(QString::fromUtf8(each.value("n"))).fileName().toUtf8();
		ids.insert(each.value("st"), name);
		listed.append(ids.value(each.value("pr")) + '/' + name + ':' + each.value("ft").left(3) + each.value("sz"));
	}
	QCOMPARE(listed, QByteArrayList({ "/tree:dir", "tree/a:reg5", "tree/empty:reg0", "tree/sub:dir", "sub/b:reg16000" }));
	QCOMPARE(t.said.last().value("n"), t.home.path().toUtf8());
	QCOMPARE(t.told(), QByteArrayList({ ":OK", "q2:ENOENT", ":OK" }));

	t.send("ac=file;id=s;fid=1", t.home.filePath("tree/sub/b").toUtf8());
	t.send("ac=file;id=s;fid=2;zip=zlib", t.home.filePath("tree/sub/b").toUtf8());
	t.send("ac=file;id=s;fid=3", t.home.filePath("secret").toUtf8());
	t.send("ac=file;id=s;fid=4", (t.home.path() + "/tree/../secret").toUtf8());
	t.send("ac=file;id=s;fid=5", t.home.filePath("tree/empty").toUtf8());
	QHash<QByteArray, QByteArray> got;
	const auto ended = [&t](const char *file) {
		for (const auto &each : std::as_const(t.said))
			if (each.value("ac") == "end_data" && each.value("fid") == file) return true;
		return false;
	};
	QTRY_VERIFY(ended("5"));
	for (const auto &each : std::as_const(t.said)) {
		if (!each.value("ac").endsWith("data")) continue;
		QVERIFY(each.value("d").size() <= 4096);
		got[each.value("fid")] += each.value("d");
	}
	QCOMPARE(got.value("1"), large);
	QCOMPARE(got.value("2"), deflated(large));
	QCOMPARE(got.value("5"), QByteArray());
	QVERIFY(!got.contains("3") && !got.contains("4"));
	const QByteArrayList answers = t.told();
	QCOMPARE(answers, QByteArrayList({ "3:EPERM", "4:EPERM" }));

	/* Held back while the connection has much to send yet. */
	qint64 unsent = 1 << 30;
	t.transfer.set_unsent([&unsent] { return unsent; });
	t.send("ac=file;id=s;fid=6", t.home.filePath("tree/a").toUtf8());
	QTest::qWait(60);
	QVERIFY(!ended("6"));
	unsent = 0;
	QTRY_VERIFY(ended("6"));
	t.send("ac=finish;id=s");
	QVERIFY(!t.transfer.is_busy());
}

void tty_transfer_test::what_is_malformed_is_refused() {
	transfer_fixture_t t;
	for (const char *command : { "", "ac=send", "ac=send;id=a b", "id=x", "ac=receive;id=z;sz=0", "ac=receive;id=y;sz=-4",
	                             "ac=data;id=nobody;fid=1;d=AAAA", ";;;=;" })
		t.transfer.take(command);
	QVERIFY(!t.transfer.is_busy());

	t.told();
	t.send("ac=send;id=s");
	t.send("ac=file;id=s;fid=1", "\xff\xfe");
	t.send("ac=file;id=s;fid=2", QByteArray("~/") + QByteArray(300, 'n'));
	t.send("ac=file;id=s;fid=3", "~/with\x1b[31m");
	t.send("ac=file;id=s;fid=1", "~/twice");
	QCOMPARE(t.told(), QByteArrayList({ ":OK", "1:EINVAL", "2:EINVAL", "3:EINVAL", "1:EINVAL" }));
	/* None of them left to ask about, and nobody is. */
	QTest::qWait(400);
	QVERIFY(t.asked.isEmpty());
	t.send("ac=file;id=s;fid=z;zip=zlib", "~/z");
	QTRY_COMPARE(t.asked.size(), 1);
	t.transfer.answer("s", true);
	t.told();
	t.send("ac=end_data;id=s;fid=z", {}, "not zlib");
	QCOMPARE(t.told(), QByteArrayList({ "z:EIO" }));
	QCOMPARE(t.there("z"), QByteArray("(none)"));

	for (int i = 0; i < 6; ++i) t.send("ac=send;id=m" + QByteArray::number(i));
	QCOMPARE(t.told().count(":EMFILE"), 3);
}

/*
 * kitty's own program at the other end of a terminal of ours, where it is
 * installed or BSSH_KITTEN names it: a tree put and fetched again.
 */
void tty_transfer_test::kitten_puts_and_fetches_a_tree() {
#ifdef _WIN32
	QSKIP("no local shell on Windows");
#else
	QString kitten = qEnvironmentVariable("BSSH_KITTEN");
	if (kitten.isEmpty()) kitten = QStandardPaths::findExecutable(QStringLiteral("kitten"));
	if (kitten.isEmpty()) QSKIP("kitten is not installed");
	transfer_fixture_t t;
	QTemporaryDir far;
	QVERIFY(QDir(far.path()).mkpath("tree/sub"));
	const QByteArray large = QByteArray("lorem ipsum \x01\x02\xff").repeated(20000);
	const auto write = [](const QString &path, const QByteArray &bytes) {
		QFile file(path);
		return file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size();
	};
	QVERIFY(write(far.filePath("tree/small"), "small") && write(far.filePath("tree/sub/large"), large));
	QVERIFY(QFile::link("sub/large", far.filePath("tree/link")));

	const auto run = [&](const QStringList &arguments) {
		bssh_emulator emulator(80, 24);
		bssh_pty_session shell;
		QObject::disconnect(&t.transfer, &bssh_tty_transfer::reply, nullptr, nullptr);
		connect(&t.transfer, &bssh_tty_transfer::reply, &shell, &bssh_ssh_session::send);
		QByteArray heard;
		connect(&shell, &bssh_ssh_session::bytes_received, &emulator, &bssh_emulator::feed);
		connect(&shell, &bssh_ssh_session::bytes_received, &emulator, [&heard](const QByteArray &b) { heard += b; });
		connect(&emulator, &bssh_emulator::output_ready, &shell, [&] { shell.send(emulator.take_output()); });
		connect(&emulator, &bssh_emulator::file_transfer_received, &t.transfer, &bssh_tty_transfer::take);
		const auto allow = connect(&t.transfer, &bssh_tty_transfer::wanted, &t.transfer,
		        [&](const bssh_tty_transfer::request_t &request) { t.transfer.answer(request.id, true); }, Qt::QueuedConnection);
		QSignalSpy ended(&shell, &bssh_ssh_session::shell_exited);
		shell.set_term(QStringLiteral("xterm-256color"));
		shell.set_command(QStringList{ kitten, QStringLiteral("transfer") } + arguments);
		shell.connect_to_host(QString(), 0, QString());
		shell.open_shell(80, 24);
		const bool over = QTest::qWaitFor([&] { return ended.count() > 0; }, 60000);
		disconnect(allow);
		if (!over || ended.first().first().toInt() != 0) {
			qWarning("%s\nheard: %s", qPrintable(emulator.screen().to_text()), heard.left(3000).toPercentEncoding(" ;=:/").constData());
			return false;
		}
		return true;
	};
	QVERIFY(run({ far.filePath("tree"), "~/put" }));
	const QString put = QFileInfo::exists(t.home.filePath("put/tree")) ? "put/tree" : "put";
	QCOMPARE(t.there(qPrintable(put + "/small")), QByteArray("small"));
	QCOMPARE(t.there(qPrintable(put + "/sub/large")), large);
	QVERIFY(QFileInfo(t.home.filePath(put + "/link")).isSymLink());
	QCOMPARE(t.there(qPrintable(put + "/link")), large);

	QVERIFY(run({ "--direction=upload", t.home.filePath(put), far.filePath("back") }));
	QProcess diff;
	diff.start("diff", { "-r", "--no-dereference", far.filePath("tree"),
	                     QFileInfo::exists(far.filePath("back/" + QFileInfo(put).fileName()))
	                             ? far.filePath("back/" + QFileInfo(put).fileName()) : far.filePath("back") });
	QVERIFY(diff.waitForFinished(20000));
	QVERIFY2(diff.exitCode() == 0, diff.readAllStandardOutput().constData());

	/* Again, onto what is there now, changed: where kitten would send deltas. */
	QVERIFY(write(far.filePath("tree/small"), "changed"));
	QVERIFY(run({ "--transmit-deltas", far.filePath("tree/small"), "~/" + put + "/small" }));
	QCOMPARE(t.there(qPrintable(put + "/small")), QByteArray("changed"));
	QVERIFY(run({ "--transmit-deltas", "--direction=upload", t.home.filePath(put + "/small"), far.filePath("back/small") }));
#endif
}
