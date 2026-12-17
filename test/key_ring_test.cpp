#include "key_ring_test.h"

#include <QApplication>
#include <QClipboard>
#include <QDir>
#include <QDirIterator>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMap>
#include <QMenu>
#include <QScopeGuard>
#include <QProcess>
#include <QPushButton>
#include <QStandardPaths>
#include <QTest>
#include <QTimer>
#include <QUuid>

#include "fake_ssh_session.h"
#include "model/key_install.h"
#include "model/key_ring.h"
#include "model/session.h"
#include "model/session_registry.h"
#include "platform/secret_store.h"
#include "ssh/key_material.h"
#include "ui/key_page.h"
#include "ui/main_window.h"
#include "platform/platform.h"
#include "ui/password_prompt.h"
#include "ui/touch_metrics.h"

namespace {

/* A store in memory that can be locked, so that a test says when. */
class memory_store : public bssh_secret_store {
public:
	QMap<QString, QString> secrets;
	bool open = true;

	QString backend_name() const override { return QStringLiteral("memory"); }
	bool is_hardware_backed() const override { return false; }
	bool is_unlocked() const override { return open; }
	bool needs_passphrase() const override { return true; }
	bool unlock(const QString &) override { return open = true; }
	void lock() override { open = false; }
	bool store(const QString &id, const QString &secret) override {
		if (!open) return false;
		secrets.insert(id, secret);
		return true;
	}
	QString load(const QString &id) const override { return open ? secrets.value(id) : QString(); }
	bool erase(const QString &id) override { return open && secrets.remove(id) >= 0; }
};

memory_store *g_store = nullptr;

QString tool(const QString &name) {
	return QStandardPaths::findExecutable(name);
}

/* ssh-keygen's word on a key, or an empty string. */
QString keygen(const QStringList &args) {
	QProcess process;
	process.start(tool(QStringLiteral("ssh-keygen")), args);
	if (!process.waitForFinished(20000) || process.exitCode() != 0) return QString();
	return QString::fromUtf8(process.readAllStandardOutput()).trimmed();
}

QByteArray contents(const QString &path) {
	QFile file(path);
	return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
}

QString write_private(const QString &path, const QByteArray &text) {
	QFile file(path);
	if (!file.open(QIODevice::WriteOnly)) return QString();
	file.write(text);
	file.close();
	file.setPermissions(QFile::ReadOwner | QFile::WriteOwner);
	return path;
}

/* The type and the key, without the comment. */
QString bare(const QString &line) {
	return line.section(QLatin1Char(' '), 0, 1);
}

/* Answers the prompts that come up, in order, and cancels any more. */
class typist {
public:
	explicit typist(const QStringList &answers) : m_answers(answers) {
		m_timer.setInterval(0);
		QObject::connect(&m_timer, &QTimer::timeout, [this] {
			auto *prompt = qobject_cast<bssh_password_prompt *>(QApplication::activeModalWidget());
			if (!prompt) return;
			notes << prompt->findChild<QLabel *>(QStringLiteral("password-note"))->text();
			if (m_answers.isEmpty()) {
				prompt->reject();
				return;
			}
			prompt->findChild<QLineEdit *>()->setText(m_answers.takeFirst());
			prompt->accept();
		});
		m_timer.start();
	}
	QStringList notes;
	bool done() const { return m_answers.isEmpty(); }

private:
	QTimer m_timer;
	QStringList m_answers;
};

} /* namespace */

void key_ring_test::init() {
	m_dir = std::make_unique<QTemporaryDir>();
	QVERIFY(m_dir->isValid());
	bssh_set_ring_directory(m_dir->path());
	g_store = new memory_store;
	bssh_secret_store::set_instance(g_store);
}

void key_ring_test::cleanup() {
	bssh_secret_store::set_instance(nullptr);
	delete g_store;
	g_store = nullptr;
	bssh_set_ring_directory(QString());
	m_dir.reset();
}

void key_ring_test::a_new_key_is_one_ssh_reads() {
	if (tool(QStringLiteral("ssh-keygen")).isEmpty()) QSKIP("no ssh-keygen here to ask");
	const QByteArray key = bssh_make_private_key();
	QVERIFY(key.startsWith("-----BEGIN OPENSSH PRIVATE KEY-----"));
	QVERIFY(key != bssh_make_private_key());

	const QString line = bssh_public_key_line(key, QStringLiteral("my phone"));
	QVERIFY(line.startsWith(QStringLiteral("ssh-ed25519 AAAA")));
	QVERIFY(line.endsWith(QStringLiteral(" my phone")));
	const QString path = write_private(m_dir->filePath(QStringLiteral("made")), key);
	QCOMPARE(bare(keygen({ QStringLiteral("-y"), QStringLiteral("-f"), path })), bare(line));
}

void key_ring_test::an_imported_key_is_the_same_key() {
	if (tool(QStringLiteral("ssh-keygen")).isEmpty()) QSKIP("no ssh-keygen here to make one");
	const struct { const char *type; const char *bits; const char *format; } kinds[] = {
		{ "ed25519", "256", "RFC4716" }, { "ecdsa", "256", "RFC4716" },
		{ "rsa", "2048", "RFC4716" }, { "rsa", "2048", "PEM" },
	};
	int made = 0;
	for (const auto &kind : kinds) {
		const QString path = m_dir->filePath(QStringLiteral("k%1").arg(made++));
		keygen({ QStringLiteral("-q"), QStringLiteral("-t"), QString::fromLatin1(kind.type),
		         QStringLiteral("-b"), QString::fromLatin1(kind.bits), QStringLiteral("-m"),
		         QString::fromLatin1(kind.format), QStringLiteral("-N"), QString(),
		         QStringLiteral("-f"), path });

		/* Without its last line end, as a paste often arrives. */
		QByteArray key;
		QString why;
		QCOMPARE(bssh_read_private_key(contents(path).trimmed(), QString(), &key, &why), BSSH_KEY_READ);
		QCOMPARE(bare(bssh_public_key_line(key, QString())),
		         bare(QString::fromUtf8(contents(path + QStringLiteral(".pub")))));
	}
}

void key_ring_test::an_encrypted_key_asks_for_its_passphrase() {
	if (tool(QStringLiteral("ssh-keygen")).isEmpty()) QSKIP("no ssh-keygen here to make one");
	for (const char *format : { "RFC4716", "PEM" }) {
		const QString path = m_dir->filePath(QStringLiteral("locked-") + QString::fromLatin1(format));
		keygen({ QStringLiteral("-q"), QStringLiteral("-t"), QStringLiteral("rsa"), QStringLiteral("-b"),
		         QStringLiteral("2048"), QStringLiteral("-m"), QString::fromLatin1(format),
		         QStringLiteral("-N"), QStringLiteral("open sesame"), QStringLiteral("-f"), path });
		const QByteArray text = contents(path);
		QVERIFY(!text.isEmpty());

		QByteArray key;
		QString why;
		QCOMPARE(bssh_read_private_key(text, QString(), &key, &why), BSSH_KEY_NEEDS_PASSPHRASE);
		QCOMPARE(bssh_read_private_key(text, QStringLiteral("wrong"), &key, &why), BSSH_KEY_NEEDS_PASSPHRASE);
		QVERIFY(key.isEmpty());
		QCOMPARE(bssh_read_private_key(text, QStringLiteral("open sesame"), &key, &why), BSSH_KEY_READ);

		/* Out of it unencrypted: the secret store is what encrypts it. */
		QCOMPARE(bssh_read_private_key(key, QString(), &key, &why), BSSH_KEY_READ);
	}
}

void key_ring_test::a_security_keys_file_is_named_and_not_asked_a_passphrase() {
	/*
	 * What ssh-keygen -t ed25519-sk writes under a passphrase: the kind is in
	 * the public half, in the clear, and the rest is for the device. Made up
	 * here as far as the kind, with nothing that could open behind it.
	 */
	for (const QByteArray &kind : { QByteArray("sk-ssh-ed25519@openssh.com"), QByteArray("sk-ecdsa-sha2-nistp256@openssh.com") }) {
		const auto field = [](const QByteArray &value) {
			const quint32 size = quint32(value.size());
			return QByteArray(1, char(size >> 24)) + char(size >> 16) + char(size >> 8) + char(size) + value;
		};
		const QByteArray half = field(kind) + field(QByteArray(32, 'p')) + field("ssh:");
		const QByteArray body = QByteArray("openssh-key-v1", 15) + field("aes256-ctr") + field("bcrypt")
		                        + field(field(QByteArray(16, 's')) + QByteArray("\0\0\0\x10", 4))
		                        + QByteArray("\0\0\0\1", 4) + field(half) + field(QByteArray(160, 'x'));
		QByteArray text = "-----BEGIN OPENSSH PRIVATE KEY-----\n";
		const QByteArray coded = body.toBase64();
		for (int at = 0; at < coded.size(); at += 70) text += coded.mid(at, 70) + '\n';
		text += "-----END OPENSSH PRIVATE KEY-----\n";

		for (const QString &passphrase : { QString(), QStringLiteral("the right one") }) {
			QByteArray key;
			QString why;
			QCOMPARE(bssh_read_private_key(text, passphrase, &key, &why), BSSH_KEY_UNREADABLE);
			QVERIFY2(why.contains(QStringLiteral("hardware security key")), qPrintable(why));
		}
	}
}

void key_ring_test::what_is_not_a_private_key_is_named() {
	const struct { QByteArray text; const char *says; } wrong[] = {
		{ "PuTTY-User-Key-File-3: ssh-ed25519\nEncryption: none\n", "PuTTY" },
		{ bssh_public_key_line(bssh_make_private_key(), QString()).toUtf8(), "public half" },
		{ "hello", "not a private key" },
		{ "", "not a private key" },
		{ "-----BEGIN OPENSSH PRIVATE KEY-----\nAAAA\n-----END OPENSSH PRIVATE KEY-----\n", "damaged" },
	};
	for (const auto &each : wrong) {
		QByteArray key;
		QString why;
		QCOMPARE(bssh_read_private_key(each.text, QString(), &key, &why), BSSH_KEY_UNREADABLE);
		QVERIFY2(why.contains(QString::fromUtf8(each.says)), qPrintable(why));
	}
}

namespace {

/* A key made and signed by an authority of this test's; its certificate's
 * text. `how` is ssh-keygen's, for how long and for what. */
QByteArray signed_key(const QString &dir, const char *type, const QStringList &how, QByteArray *key) {
	const QString authority = dir + QStringLiteral("/authority");
	const QString path = dir + QStringLiteral("/signed-") + QUuid::createUuid().toString(QUuid::Id128);
	if (!QFile::exists(authority))
		keygen({ QStringLiteral("-q"), QStringLiteral("-t"), QStringLiteral("ed25519"),
		         QStringLiteral("-N"), QString(), QStringLiteral("-f"), authority });
	keygen({ QStringLiteral("-q"), QStringLiteral("-t"), QString::fromLatin1(type), QStringLiteral("-N"),
	         QString(), QStringLiteral("-f"), path });
	keygen(QStringList({ QStringLiteral("-q"), QStringLiteral("-s"), authority, QStringLiteral("-I"),
	                     QStringLiteral("test"), QStringLiteral("-n"), QStringLiteral("alice") })
	       + how + QStringList(path + QStringLiteral(".pub")));
	if (key) *key = contents(path);
	return contents(path + QStringLiteral("-cert.pub"));
}

} /* namespace */

void key_ring_test::a_certificate_goes_to_its_own_key() {
	if (tool(QStringLiteral("ssh-keygen")).isEmpty()) QSKIP("no ssh-keygen here to sign one");
	QVERIFY(bssh_ring_add(QStringLiteral("another"), bssh_make_private_key(), nullptr));

	for (const char *type : { "ed25519", "ecdsa", "rsa" }) {
		QByteArray key;
		const QByteArray text = signed_key(m_dir->path(), type, {}, &key);
		QVERIFY2(bssh_is_certificate(text), type);
		bssh_certificate_t certificate;
		QString why, name;
		QVERIFY2(bssh_read_certificate(text, &certificate, &why), qPrintable(why));
		QCOMPARE(certificate.valid_until, 0);

		/* Not here yet: said, and given to nobody. */
		QVERIFY(!bssh_ring_certify(certificate.line, &name, &why));
		QVERIFY2(why.contains(QStringLiteral("not here")), qPrintable(why));

		const QString mine = QString::fromLatin1(type);
		QVERIFY(bssh_ring_add(mine, key, nullptr));
		g_store->open = false;   /* nothing secret in it, so no need */
		QVERIFY2(bssh_ring_certify(certificate.line, &name, &why), qPrintable(why));
		g_store->open = true;
		QCOMPARE(name, mine);

		/* Offered as one, and apart again as the two it was. */
		const QList<QByteArray> offered = bssh_ring_offer(bssh_ring_reference(mine), nullptr);
		QCOMPARE(offered.size(), 1);
		QByteArray alone, with;
		bssh_split_certificate(offered.first(), &alone, &with);
		QCOMPARE(QString::fromLatin1(with), certificate.line);
		QCOMPARE(bssh_public_key_line(alone, QString()), bssh_public_key_line(key, QString()));
	}
	QVERIFY(bssh_ring_offer(bssh_ring_reference(QStringLiteral("another")), nullptr).first().trimmed()
	                .endsWith("-----"));
}

void key_ring_test::a_certificate_of_no_use_is_explained() {
	if (tool(QStringLiteral("ssh-keygen")).isEmpty()) QSKIP("no ssh-keygen here to sign one");
	QString why;
	const QByteArray server = signed_key(m_dir->path(), "ed25519", { QStringLiteral("-h") }, nullptr);
	QVERIFY(!bssh_read_certificate(server, nullptr, &why));
	QVERIFY2(why.contains(QStringLiteral("server's")), qPrintable(why));

	/* Cut anywhere, which the file picker and the clipboard both allow: an
	 * answer, and never a certificate. */
	const QByteArray whole = signed_key(m_dir->path(), "ed25519", {}, nullptr);
	const QList<QByteArray> words = whole.trimmed().split(' ');
	const QByteArray blob = QByteArray::fromBase64(words.at(1));
	for (qsizetype size = 0; size < blob.size(); size += 3) {
		const QByteArray cut = words.first() + ' ' + blob.left(size).toBase64();
		QVERIFY2(!bssh_read_certificate(cut, nullptr, nullptr), qPrintable(QString::number(size)));
	}
	QVERIFY(!bssh_read_certificate(words.first(), nullptr, nullptr));
	QVERIFY(!bssh_is_certificate(QByteArray()));
	QVERIFY(!bssh_is_certificate(bssh_public_key_line(bssh_make_private_key(), QString()).toLatin1()));
}

void key_ring_test::the_page_says_until_when_a_certificate_lasts() {
	if (tool(QStringLiteral("ssh-keygen")).isEmpty()) QSKIP("no ssh-keygen here to sign one");
	bssh_key_page page([] { return true; });
	page.show();
	const struct { const char *name; QStringList how; const char *says; } cases[] = {
		{ "for ever", {}, "certificate)" },
		{ "for now", { QStringLiteral("-V"), QStringLiteral("-1d:+400d") }, "certificate until " },
		{ "over", { QStringLiteral("-V"), QStringLiteral("20200101:20200102") }, "certificate ran out " },
	};
	const QListWidget *list = page.findChild<QListWidget *>(QStringLiteral("key_list"));
	const QLabel *said = page.findChild<QLabel *>(QStringLiteral("key_said"));
	for (const auto &one : cases) {
		QByteArray key;
		const QByteArray text = signed_key(m_dir->path(), "ed25519", one.how, &key);
		const QString name = QString::fromLatin1(one.name);
		QVERIFY(bssh_ring_add(name, key, nullptr));
		QVERIFY2(page.import_text(text, QString()), qPrintable(said->text()));
		QVERIFY2(said->text().startsWith(name + QStringLiteral(" has its certificate")), qPrintable(said->text()));
		QCOMPARE(said->text().contains(QStringLiteral("refuse")), name == QStringLiteral("over"));
		const QList<QListWidgetItem *> rows = list->findItems(name + QStringLiteral("  ("), Qt::MatchStartsWith);
		QCOMPARE(rows.size(), 1);
		QVERIFY2(rows.first()->text().contains(QString::fromLatin1(one.says)), qPrintable(rows.first()->text()));
	}
}

void key_ring_test::only_the_public_half_is_in_the_list() {
	const QByteArray key = bssh_make_private_key();
	QString why;
	QVERIFY2(bssh_ring_add(QStringLiteral("my phone"), key, &why), qPrintable(why));

	const QList<bssh_ring_key_t> keys = bssh_ring_keys();
	QCOMPARE(keys.size(), 1);
	QCOMPARE(keys.first().name, QStringLiteral("my phone"));
	QCOMPARE(keys.first().public_line, bssh_public_key_line(key, QStringLiteral("my phone")));
	QCOMPARE(g_store->secrets.value(keys.first().secret).toLatin1(), key);

	/* sec 11: never plaintext in the app's files. */
	int files = 0;
	QDirIterator each(m_dir->path(), QDir::Files | QDir::Hidden, QDirIterator::Subdirectories);
	while (each.hasNext()) {
		const QByteArray text = contents(each.next());
		++files;
		QVERIFY2(!text.contains("PRIVATE KEY"), qPrintable(each.filePath()));
		QVERIFY2(!text.contains(key.split('\n').at(1)), qPrintable(each.filePath()));
	}
	QVERIFY(files >= 1);
}

void key_ring_test::a_name_is_one_keys_only() {
	QString why;
	QVERIFY(bssh_ring_add(QStringLiteral("Work"), bssh_make_private_key(), &why));
	QVERIFY(!bssh_ring_add(QStringLiteral("work"), bssh_make_private_key(), &why));
	QVERIFY2(why.contains(QStringLiteral("already")), qPrintable(why));
	for (const QString &name : { QString(), QStringLiteral("  "), QStringLiteral("two\nlines"),
	                             QString(61, QLatin1Char('x')) })
		QVERIFY(!bssh_ring_add(name, bssh_make_private_key(), &why));
	QCOMPARE(bssh_ring_keys().size(), 1);
	QCOMPARE(g_store->secrets.size(), 1);

	/* Nor is anything that is not a key added. */
	QVERIFY(!bssh_ring_add(QStringLiteral("other"), "not a key", &why));
	QCOMPARE(g_store->secrets.size(), 1);
}

void key_ring_test::a_deleted_key_takes_its_secret_with_it() {
	QString why;
	QVERIFY(bssh_ring_add(QStringLiteral("a"), bssh_make_private_key(), &why));
	QVERIFY(bssh_ring_add(QStringLiteral("b"), bssh_make_private_key(), &why));

	/* Locked, it cannot be erased, so it stays listed and can be tried again. */
	g_store->lock();
	QVERIFY(!bssh_ring_remove(QStringLiteral("a"), &why));
	QCOMPARE(bssh_ring_keys().size(), 2);
	g_store->unlock(QString());

	QVERIFY(bssh_ring_remove(QStringLiteral("a"), &why));
	QCOMPARE(bssh_ring_keys().size(), 1);
	QCOMPARE(g_store->secrets.keys(), QStringList({ bssh_ring_keys().first().secret }));
	QVERIFY(!bssh_ring_remove(QStringLiteral("a"), &why));
}

void key_ring_test::a_host_is_offered_the_key_it_names_or_all_of_them() {
	const QByteArray a = bssh_make_private_key(), b = bssh_make_private_key();
	QString why;
	QVERIFY(bssh_ring_add(QStringLiteral("a"), a, &why));
	QVERIFY(bssh_ring_add(QStringLiteral("b: the other"), b, &why));

	QString problem;
	QCOMPARE(bssh_ring_offer(QString(), &problem), QList<QByteArray>({ a, b }));
	QCOMPARE(bssh_ring_offer(bssh_ring_reference(QStringLiteral("b: the other")), &problem),
	         QList<QByteArray>({ b }));

	/* A host with a key file of its own is offered that, as before. */
	const QString file = write_private(m_dir->filePath(QStringLiteral("id_work")), bssh_make_private_key());
	QCOMPARE(bssh_ring_offer(file, &problem), QList<QByteArray>());

	/* One that stayed on the machine its config came from: what there is
	 * here is offered, or an imported host could never use a phone's key. */
	QCOMPARE(bssh_ring_offer(QStringLiteral("~/.ssh/not-on-this-device"), &problem), QList<QByteArray>({ a, b }));
	QVERIFY2(problem.isEmpty(), qPrintable(problem));
	QCOMPARE(bssh_ring_name_in(QStringLiteral("~/.ssh/id_work")), QString());
}

void key_ring_test::a_key_that_cannot_be_had_is_explained() {
	QString problem;

	/* No keys: the store is not asked, which on a desktop can take seconds. */
	const int before = bssh_secret_store::lookups();
	QVERIFY(bssh_ring_offer(QString(), &problem).isEmpty());
	QCOMPARE(bssh_secret_store::lookups(), before);
	QVERIFY(problem.isEmpty());

	QVERIFY(bssh_ring_offer(bssh_ring_reference(QStringLiteral("gone")), &problem).isEmpty());
	QVERIFY2(problem.contains(QStringLiteral("gone is not on this device")), qPrintable(problem));

	problem.clear();
	QVERIFY(bssh_ring_add(QStringLiteral("a"), bssh_make_private_key(), &problem));
	g_store->lock();
	QVERIFY(bssh_ring_offer(bssh_ring_reference(QStringLiteral("a")), &problem).isEmpty());
	QVERIFY2(problem.contains(QStringLiteral("locked")), qPrintable(problem));
}

void key_ring_test::the_page_makes_copies_and_deletes_a_key() {
	bool opens = false;
	bssh_key_page page([&opens] { return opens; });
	auto *copy = page.findChild<QPushButton *>(QStringLiteral("key_copy"));
	auto *said = page.findChild<QLabel *>(QStringLiteral("key_said"));
	QVERIFY(copy && said);
	QVERIFY(!copy->isEnabled());

	QVERIFY(!page.add_new_key(QStringLiteral("phone")));
	QVERIFY2(said->text().contains(QStringLiteral("locked")), qPrintable(said->text()));
	opens = true;
	QVERIFY(page.add_new_key(QStringLiteral("phone")));
	QCOMPARE(page.selected_key(), QStringLiteral("phone"));
	QVERIFY(copy->isEnabled());

	QVERIFY(page.copy_public_key());
	QCOMPARE(QApplication::clipboard()->text(), bssh_ring_keys().first().public_line);
	QVERIFY(!QApplication::clipboard()->text().contains(QStringLiteral("PRIVATE")));

	QVERIFY(page.remove_key(QStringLiteral("phone")));
	QCOMPARE(page.findChild<QListWidget *>(QStringLiteral("key_list"))->count(), 0);
	QVERIFY(g_store->secrets.isEmpty());
	QVERIFY(!copy->isEnabled());
}

void key_ring_test::the_page_asks_for_an_imported_keys_passphrase() {
	if (tool(QStringLiteral("ssh-keygen")).isEmpty()) QSKIP("no ssh-keygen here to make one");
	const QString path = m_dir->filePath(QStringLiteral("id_work"));
	keygen({ QStringLiteral("-q"), QStringLiteral("-t"), QStringLiteral("ed25519"), QStringLiteral("-N"),
	         QStringLiteral("open sesame"), QStringLiteral("-f"), path });

	bssh_key_page page([] { return true; });
	page.show();
	{
		typist types({ QStringLiteral("wrong"), QStringLiteral("open sesame"), QStringLiteral("work") });
		QVERIFY(page.import_text(contents(path), QStringLiteral("id_work")));
		QVERIFY(types.done());
		QCOMPARE(types.notes.size(), 3);
		QVERIFY(types.notes.at(0).isEmpty());
		QVERIFY2(types.notes.at(1).contains(QStringLiteral("did not open")), qPrintable(types.notes.at(1)));
	}
	QCOMPARE(page.selected_key(), QStringLiteral("work"));
	QCOMPARE(bare(bssh_ring_keys().first().public_line),
	         bare(QString::fromUtf8(contents(path + QStringLiteral(".pub")))));

	/* Cancelled at the passphrase: nothing kept, nothing said to be. */
	typist leaves((QStringList()));
	QVERIFY(!page.import_text(contents(path), QString()));
	QCOMPARE(bssh_ring_keys().size(), 1);
}

/*
 * The command as a server runs it: handed to the account's own shell,
 * whichever that is, with a home of this test's. Every shell there is here.
 */
void key_ring_test::a_key_is_added_to_a_server_once() {
#ifdef Q_OS_WIN
	QSKIP("the command is for a POSIX server");
#else
	const QString line = bssh_public_key_line(bssh_make_private_key(), QStringLiteral("it's a \"phone\" $HOME"));
	const QString command = bssh_key_install_command(line);
	QVERIFY2(!command.contains(QLatin1Char('\n')), "tcsh cannot take a line break inside quotes");
	QVERIFY2(!command.contains(QStringLiteral("\\'")), "fish reads an escaped quote inside single quotes");

	int shells = 0;
	for (const char *name : { "sh", "bash", "dash", "zsh", "tcsh", "fish", "busybox" }) {
		const QString shell = tool(QString::fromLatin1(name));
		if (shell.isEmpty()) continue;
		++shells;

		const QString home = m_dir->filePath(QStringLiteral("home-") + QString::fromLatin1(name));
		QVERIFY(QDir().mkpath(home));
		const QString file = home + QStringLiteral("/.ssh/authorized_keys");
		const auto run = [&] {
			QProcess process;
			QProcessEnvironment environment = QProcessEnvironment::systemEnvironment();
			environment.insert(QStringLiteral("HOME"), home);
			process.setProcessEnvironment(environment);
			QStringList args;
			if (qstrcmp(name, "busybox") == 0) args << QStringLiteral("sh");
			process.start(shell, args << QStringLiteral("-c") << command);
			process.waitForFinished(20000);
			return bssh_key_install_answer(process.readAllStandardOutput());
		};

		/* Nothing there yet, not even the directory. */
		QVERIFY2(run() == BSSH_KEY_ADDED, name);
		QCOMPARE(QString::fromUtf8(contents(file)), line + QLatin1Char('\n'));
		QCOMPARE(QFile::permissions(file) & (QFile::ReadGroup | QFile::WriteGroup | QFile::ReadOther
		                                     | QFile::WriteOther), QFile::Permissions());
		QCOMPARE(QFile::permissions(home + QStringLiteral("/.ssh")) & (QFile::ReadGroup | QFile::WriteGroup
		                                     | QFile::ReadOther | QFile::WriteOther), QFile::Permissions());

		/* Twice is once. */
		QVERIFY2(run() == BSSH_KEY_THERE, name);
		QCOMPARE(QString::fromUtf8(contents(file)), line + QLatin1Char('\n'));

		/* A file whose last line was never ended keeps that key whole. */
		QVERIFY(!write_private(file, "ssh-rsa AAAAB3 other").isEmpty());
		QVERIFY2(run() == BSSH_KEY_ADDED, name);
		QCOMPARE(QString::fromUtf8(contents(file)), QStringLiteral("ssh-rsa AAAAB3 other\n") + line + QLatin1Char('\n'));
	}
	QVERIFY(shells >= 1);
#endif
}

void key_ring_test::a_server_that_cannot_take_a_key_says_so() {
	QCOMPARE(bssh_key_install_answer(""), BSSH_KEY_NOT_ADDED);
	QCOMPARE(bssh_key_install_answer("sh: not found\n"), BSSH_KEY_NOT_ADDED);
	QCOMPARE(bssh_key_install_answer("Welcome!\r\nBSSH-KEY-ADDED\r\n"), BSSH_KEY_ADDED);

#ifndef Q_OS_WIN
	/* A home that is a file: nothing is put anywhere else instead. */
	const QString home = write_private(m_dir->filePath(QStringLiteral("not-a-home")), "x");
	QProcess process;
	QProcessEnvironment environment = QProcessEnvironment::systemEnvironment();
	environment.insert(QStringLiteral("HOME"), home);
	process.setProcessEnvironment(environment);
	const QString elsewhere = m_dir->filePath(QStringLiteral("elsewhere"));
	QVERIFY(QDir().mkpath(elsewhere));
	process.setWorkingDirectory(elsewhere);
	process.start(QStringLiteral("/bin/sh"), { QStringLiteral("-c"),
	              bssh_key_install_command(QStringLiteral("ssh-ed25519 AAAA x")) });
	QVERIFY(process.waitForFinished(20000));
	QCOMPARE(bssh_key_install_answer(process.readAllStandardOutput()), BSSH_KEY_NOT_ADDED);
	QVERIFY2(QDir(elsewhere).isEmpty(QDir::AllEntries | QDir::Hidden | QDir::NoDotAndDotDot),
	         "the key went into the directory the command was started in");
#endif
}

void key_ring_test::the_page_adds_a_key_over_a_connection_there_is() {
	bssh_fake_ssh_session *fake = nullptr;
	bssh_ssh_session::set_factory([&fake](QObject *parent) -> bssh_ssh_session * {
		fake = new bssh_fake_ssh_session(parent);
		return fake;
	});
	const auto factory_back = qScopeGuard([] { bssh_ssh_session::set_factory(nullptr); });

	bssh_session_registry registry;
	bssh_profile_t profile;
	profile.host = QStringLiteral("box.example");
	profile.user = QStringLiteral("alice");
	bssh_session *session = registry.create(profile);

	bssh_key_page page([] { return true; });
	page.set_registry(&registry);
	QVERIFY(page.add_new_key(QStringLiteral("phone")));
	auto *button = page.findChild<QPushButton *>(QStringLiteral("key_server"));
	auto *said = page.findChild<QLabel *>(QStringLiteral("key_said"));
	QVERIFY(button->isEnabled());

	/* Not connected: nowhere to put it, and the menu says what to do. */
	emit button->menu()->aboutToShow();
	QCOMPARE(button->menu()->actions().size(), 1);
	QVERIFY(!button->menu()->actions().first()->isEnabled());

	session->connect_to_host();
	fake->simulate_key_auth_success();
	fake->simulate_side_output(QByteArray());   /* the tmux listing asked on connect */
	emit button->menu()->aboutToShow();
	QCOMPARE(button->menu()->actions().size(), 1);
	QVERIFY2(button->menu()->actions().first()->text().contains(QStringLiteral("alice@box.example")),
	         qPrintable(button->menu()->actions().first()->text()));
	{
		/* A finger's height a row, with the host's name whole. */
		bssh_platform::force_touch_primary(1);
		const auto back = qScopeGuard([] { bssh_platform::force_touch_primary(-1); });
		emit button->menu()->aboutToShow();
		QMenu *menu = button->menu();
		menu->ensurePolished();
		const QRect row = menu->actionGeometry(menu->actions().first());
		QVERIFY2(row.height() >= BSSH_TOUCH_TARGET_DP, qPrintable(QString::number(row.height())));
		QVERIFY(row.width() >= menu->fontMetrics().horizontalAdvance(menu->actions().first()->text()));
	}
	button->menu()->actions().first()->trigger();
	QCOMPARE(fake->side_commands().last(), bssh_key_install_command(bssh_ring_keys().first().public_line));
	fake->simulate_side_output("BSSH-KEY-ADDED\n");
	QVERIFY2(said->text().contains(QStringLiteral("is added to alice@box.example")), qPrintable(said->text()));

	/* And one the connection did not live to answer is not left waiting. */
	page.add_to_server(session);
	QVERIFY(said->text().startsWith(QStringLiteral("Adding")));
	fake->simulate_connection_lost();
	QVERIFY2(said->text().contains(QStringLiteral("went before")), qPrintable(said->text()));
}

/*
 * A host set to ask for a fingerprint before its saved password was let
 * in by a key without one, which is the same door.
 */
void key_ring_test::a_key_waits_for_the_fingerprint_its_host_asks_for() {
	bssh_fake_ssh_session *fake = nullptr;
	bssh_ssh_session::set_factory([&fake](QObject *parent) -> bssh_ssh_session * {
		fake = new bssh_fake_ssh_session(parent);
		return fake;
	});
	const auto tidy = qScopeGuard([] {
		bssh_ssh_session::set_factory(nullptr);
		bssh_platform::force_biometric(-1);
		bssh_platform::force_biometric_answer(false);
		bssh_session_registry *shared = bssh_session_registry::shared();
		while (shared->count() > 0) shared->close(shared->at(0));
	});

	QString why;
	const QByteArray key = bssh_make_private_key();
	QVERIFY(bssh_ring_add(QStringLiteral("phone"), key, &why));
	bssh_profile_t profile;
	profile.host = QStringLiteral("db.example");
	profile.user = QStringLiteral("alice");
	profile.require_biometric = true;

	/* A device with no reader cannot ask, so the key is used: the setting
	 * must not shut somebody out of their own host. */
	bssh_platform::force_biometric(0);
	{
		bssh_main_window window(profile);
		window.show();
		QCoreApplication::processEvents();
		QVERIFY(fake);
		QCOMPARE(fake->offered_keys(), QList<QByteArray>({ key }));
	}

	/* Refused: connected, without the key. */
	bssh_platform::force_biometric(1);
	fake = nullptr;
	{
		bssh_main_window window(profile);
		window.show();
		QCoreApplication::processEvents();
		QVERIFY2(fake, "a refused fingerprint left the host unopened");
		QCOMPARE(fake->offered_keys(), QList<QByteArray>());
	}

	/* Given: the key, and again for a reconnect with nobody there. */
	bssh_platform::force_biometric_answer(true);
	fake = nullptr;
	bssh_main_window window(profile);
	window.show();
	QCoreApplication::processEvents();
	QVERIFY(fake);
	QCOMPARE(fake->offered_keys(), QList<QByteArray>({ key }));
	bssh_platform::force_biometric_answer(false);
	fake->simulate_key_auth_success();
	fake->simulate_connection_lost();
	bssh_fake_ssh_session *first = fake;
	bssh_session_registry *shared = bssh_session_registry::shared();
	shared->at(shared->count() - 1)->reconnect();
	QVERIFY(fake != first);
	QCOMPARE(fake->offered_keys(), QList<QByteArray>({ key }));

	/* And a connection made by some road that did not ask offers none. */
	bssh_session unasked(profile);
	unasked.connect_to_host();
	QCOMPARE(fake->offered_keys(), QList<QByteArray>());
}
