#ifndef BSSH_KEY_RING_H
#define BSSH_KEY_RING_H

#include <QByteArray>
#include <QList>
#include <QString>
#include <QStringList>

/*
 * The private keys BeerSSH keeps itself (project.md sec 11, *Keys of
 * BeerSSH's own*): made here or imported, for a phone above all, where no
 * ~/.ssh exists to put one in.
 *
 * The private half is in the secret store and nowhere else. keys.ini holds
 * what may be read by anybody: a name, the public line, and which secret
 * is its. A host that wants one in particular says `key:<name>` where a
 * key file's path goes; a host that names nothing is offered all of them
 * before the default identities, as ssh(1) offers every key it has.
 */
struct bssh_ring_key_t {
	QString name;
	QString secret;        /* its id in the secret store */
	QString public_line;   /* what a server's authorized_keys takes */
	QString certificate;   /* an authority's signature on it, or empty */
};

/* By name, whether or not the store is locked. */
QList<bssh_ring_key_t> bssh_ring_keys();

/*
 * Whether this name can be a key's: not empty, not taken (case aside), one
 * line of at most 60 characters. `error` says which.
 */
bool bssh_ring_name_ok(const QString &name, QString *error);

/*
 * Adds `key`, a private key as bssh_read_private_key() gives it. The
 * secret store must be unlocked. Nothing is half added: where the list
 * cannot be written the secret is taken back.
 */
bool bssh_ring_add(const QString &name, const QByteArray &key, QString *error);

/*
 * Keeps a certificate (ssh/key_material.h) with the key it is for, in place
 * of the one that key had, and says which in `name`. It is public, so the
 * store stays as it is, locked or not.
 */
bool bssh_ring_certify(const QString &certificate, QString *name, QString *error);

/* Forgets a key and erases its private half; the store must be unlocked. */
bool bssh_ring_remove(const QString &name, QString *error);

/* What a host names one of these by, and the name in such a reference --
 * empty for a path, or for nothing. */
QString bssh_ring_reference(const QString &name);
QString bssh_ring_name_in(const QString &identity);

/*
 * The private keys to offer a host whose key field says `identity`: that
 * one, or all of them where it says nothing, or none where it is a file's
 * path. A path to no file here counts as saying nothing: an OpenSSH config
 * brought to a phone names keys that stayed on the desktop.
 * A key that cannot be had -- deleted here, or the store is locked -- is
 * explained in `problem`.
 */
QList<QByteArray> bssh_ring_offer(const QString &identity, QString *problem);

/* Somewhere else for the list, or back with an empty string: the tests'. */
void bssh_set_ring_directory(const QString &directory);

#endif /* BSSH_KEY_RING_H */
