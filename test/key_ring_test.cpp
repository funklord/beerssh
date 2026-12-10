#include "key_ring_test.h"

#include <QApplication>
#include <QClipboard>
#include <QDirIterator>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMap>
#include <QProcess>
#include <QPushButton>
#include <QStandardPaths>
#include <QTest>
#include <QTimer>

#include "model/key_ring.h"
#include "platform/secret_store.h"
#include "ssh/key_material.h"
#include "ui/key_page.h"
#include "ui/password_prompt.h"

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
	QCOMPARE(bssh_ring_offer(QStringLiteral("~/.ssh/id_work"), &problem), QList<QByteArray>());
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
