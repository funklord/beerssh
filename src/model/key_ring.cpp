#include "model/key_ring.h"

#include <algorithm>

#include <QDir>
#include <QFile>
#include <QSettings>
#include <QStandardPaths>
#include <QUuid>

#include "model/store_lock.h"
#include "platform/secret_store.h"
#include "ssh/key_material.h"

namespace {

const QLatin1String BSSH_RING_PREFIX("key:");

/* A name sits in a list row, a menu and a host's key field. */
const int BSSH_RING_NAME_LIMIT = 60;

QString g_forced_directory;

QString ring_directory() {
	const QString dir = g_forced_directory.isEmpty()
	                            ? QStandardPaths::writableLocation(QStandardPaths::AppConfigLocation)
	                            : g_forced_directory;
	QDir().mkpath(dir);
	return dir;
}

QString ring_path() {
	return ring_directory() + QStringLiteral("/keys.ini");
}

QString lock_path() {
	return ring_directory() + QStringLiteral("/keys.change.lock");
}

bool refuse(QString *error, const QString &why) {
	if (error) *error = why;
	return false;
}

bssh_secret_store *unlocked_store() {
	bssh_secret_store *store = bssh_secret_store::instance();
	return store && store->is_unlocked() ? store : nullptr;
}

} /* namespace */

void bssh_set_ring_directory(const QString &directory) {
	g_forced_directory = directory;
}

QList<bssh_ring_key_t> bssh_ring_keys() {
	QSettings file(ring_path(), QSettings::IniFormat);
	file.sync();
	QList<bssh_ring_key_t> keys;
	for (const QString &group : file.childGroups()) {
		file.beginGroup(group);
		bssh_ring_key_t key;
		key.secret = QStringLiteral("ssh-key/") + group;
		key.name = file.value(QStringLiteral("name")).toString();
		key.public_line = file.value(QStringLiteral("public")).toString();
		key.certificate = file.value(QStringLiteral("certificate")).toString();
		file.endGroup();
		if (!key.name.isEmpty()) keys.append(key);
	}
	std::sort(keys.begin(), keys.end(), [](const bssh_ring_key_t &a, const bssh_ring_key_t &b) {
		return a.name.compare(b.name, Qt::CaseInsensitive) < 0;
	});
	return keys;
}

bool bssh_ring_name_ok(const QString &name, QString *error) {
	if (name.trimmed().isEmpty()) return refuse(error, QStringLiteral("The key needs a name."));
	if (name != name.trimmed() || name.size() > BSSH_RING_NAME_LIMIT)
		return refuse(error, QStringLiteral("A key's name is at most %1 characters.").arg(BSSH_RING_NAME_LIMIT));
	for (const QChar c : name)
		if (!c.isPrint()) return refuse(error, QStringLiteral("A key's name is one line of plain text."));
	for (const bssh_ring_key_t &key : bssh_ring_keys())
		if (key.name.compare(name, Qt::CaseInsensitive) == 0)
			return refuse(error, QStringLiteral("There is a key called %1 already.").arg(key.name));
	return true;
}

bool bssh_ring_add(const QString &name, const QByteArray &key, QString *error) {
	const QString public_line = bssh_public_key_line(key, name);
	if (public_line.isEmpty()) return refuse(error, QStringLiteral("That is not a private key."));

	bssh_secret_store *store = unlocked_store();
	if (!store) return refuse(error, QStringLiteral("The credential store is locked."));

	/* Every window is a process, and two adding at once must not both find
	 * the name free. */
	const bssh_store_lock lock(lock_path(), "keys");
	if (!bssh_ring_name_ok(name, error)) return false;

	const QString group = QUuid::createUuid().toString(QUuid::Id128);
	const QString secret = QStringLiteral("ssh-key/") + group;
	if (!store->store(secret, QString::fromLatin1(key)))
		return refuse(error, QStringLiteral("The credential store did not take the key."));

	QSettings file(ring_path(), QSettings::IniFormat);
	file.beginGroup(group);
	file.setValue(QStringLiteral("name"), name);
	file.setValue(QStringLiteral("public"), public_line);
	file.endGroup();
	file.sync();
	if (file.status() != QSettings::NoError) {
		store->erase(secret);
		return refuse(error, QStringLiteral("The list of keys could not be written."));
	}
	return true;
}

bool bssh_ring_certify(const QString &certificate, QString *name, QString *error) {
	const bssh_store_lock lock(lock_path(), "keys");
	for (const bssh_ring_key_t &key : bssh_ring_keys()) {
		if (!bssh_certificate_fits(certificate, key.public_line)) continue;

		QSettings file(ring_path(), QSettings::IniFormat);
		file.beginGroup(key.secret.section(QLatin1Char('/'), 1));
		file.setValue(QStringLiteral("certificate"), certificate);
		file.endGroup();
		file.sync();
		if (file.status() != QSettings::NoError)
			return refuse(error, QStringLiteral("The list of keys could not be written."));
		if (name) *name = key.name;
		return true;
	}
	return refuse(error, QStringLiteral("This certificate is for a key that is not here. Import its "
	                                    "private key first."));
}

bool bssh_ring_remove(const QString &name, QString *error) {
	bssh_secret_store *store = unlocked_store();
	if (!store) return refuse(error, QStringLiteral("The credential store is locked."));

	const bssh_store_lock lock(lock_path(), "keys");
	for (const bssh_ring_key_t &key : bssh_ring_keys()) {
		if (key.name != name) continue;

		/* The private half first: a key still listed can be deleted again,
		 * one no longer listed is never erased by anybody. */
		if (!store->erase(key.secret))
			return refuse(error, QStringLiteral("The credential store did not let go of the key."));
		QSettings file(ring_path(), QSettings::IniFormat);
		file.remove(key.secret.section(QLatin1Char('/'), 1));
		file.sync();
		if (file.status() != QSettings::NoError)
			return refuse(error, QStringLiteral("The list of keys could not be written."));
		return true;
	}
	return refuse(error, QStringLiteral("There is no key called %1.").arg(name));
}

QString bssh_ring_reference(const QString &name) {
	return BSSH_RING_PREFIX + name;
}

QString bssh_ring_name_in(const QString &identity) {
	return identity.startsWith(BSSH_RING_PREFIX) ? identity.mid(BSSH_RING_PREFIX.size()) : QString();
}

QList<QByteArray> bssh_ring_offer(const QString &identity, QString *problem) {
	const QString wanted = bssh_ring_name_in(identity);
	if (wanted.isEmpty() && !identity.isEmpty()) {
		QString path = identity;
		if (path.startsWith(QLatin1String("~/")))
			path.replace(0, 1, QStandardPaths::writableLocation(QStandardPaths::HomeLocation));
		if (QFile::exists(path)) return {};
	}

	QList<bssh_ring_key_t> keys = bssh_ring_keys();
	if (!wanted.isEmpty()) {
		keys.erase(std::remove_if(keys.begin(), keys.end(), [&wanted](const bssh_ring_key_t &key) {
			return key.name != wanted;
		}), keys.end());
		if (keys.isEmpty()) {
			refuse(problem, QStringLiteral("the key %1 is not on this device").arg(wanted));
			return {};
		}
	}

	/* No keys, no question to the store: asking which one there is can take
	 * seconds on a desktop with no keyring (secret_store.h). */
	if (keys.isEmpty()) return {};
	const bssh_secret_store *store = unlocked_store();
	if (!store) {
		refuse(problem, QStringLiteral("BeerSSH's keys are locked in the credential store"));
		return {};
	}

	QList<QByteArray> offered;
	for (const bssh_ring_key_t &key : keys) {
		const QByteArray text = store->load(key.secret).toLatin1();
		if (!text.isEmpty()) offered.append(bssh_with_certificate(text, key.certificate));
		else refuse(problem, QStringLiteral("the key %1 could not be read from the credential store").arg(key.name));
	}
	return offered;
}
