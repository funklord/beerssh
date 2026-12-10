#ifndef BSSH_KEY_MATERIAL_H
#define BSSH_KEY_MATERIAL_H

#include <QByteArray>
#include <QString>

/*
 * A private key as text, and what can be read from it (project.md sec 11,
 * *Keys of BeerSSH's own*). Here and not in the key ring because this is
 * the SSH library's work, and only src/ssh knows which library that is.
 */

/* The largest key file read: a 16384-bit RSA one is 13 KB. */
const qint64 BSSH_KEY_FILE_LIMIT = 64 * 1024;

/* What became of a file offered as a private key. */
enum bssh_key_read_t {
	BSSH_KEY_READ,
	BSSH_KEY_NEEDS_PASSPHRASE,   /* encrypted, and none or a wrong one given */
	BSSH_KEY_UNREADABLE          /* see `error` for what it is instead */
};

/*
 * A new Ed25519 key in OpenSSH's format, unencrypted: it goes into the
 * secret store, which is what encrypts it. Empty on failure. Ed25519 alone
 * because every sshd since 2014 takes it and its public half is one short
 * line, which on a phone somebody may have to send by hand.
 */
QByteArray bssh_make_private_key();

/*
 * Reads `text` -- OpenSSH's format or PEM -- and gives it back unencrypted
 * in OpenSSH's, whatever it was. `passphrase` is for an encrypted one.
 */
bssh_key_read_t bssh_read_private_key(const QByteArray &text, const QString &passphrase,
                                      QByteArray *key, QString *error);

/* The same question of a file on disk; one that is not there is unreadable. */
bssh_key_read_t bssh_key_file_opens(const QString &path, const QString &passphrase);

/*
 * The line a server's authorized_keys takes: type, key and `comment`.
 * Empty when `key` is not one.
 */
QString bssh_public_key_line(const QByteArray &key, const QString &comment);

/*
 * A certificate for a key: an authority's signature saying who may log in
 * with it, for servers that trust the authority and know no keys. It is the
 * `-cert.pub` file beside a key, and nothing in it is secret.
 */
struct bssh_certificate_t {
	QString line;             /* type and blob, without the comment */
	qint64 valid_until = 0;   /* seconds since 1970; 0 for always */
};

/* Whether `text` is one, or means to be: by its first word. */
bool bssh_is_certificate(const QByteArray &text);

/* Reads one that is for logging in; `error` says why it is not. */
bool bssh_read_certificate(const QByteArray &text, bssh_certificate_t *certificate, QString *error);

/* Whether a certificate's line and a public key's are of one key. */
bool bssh_certificate_fits(const QString &certificate, const QString &public_line);

/*
 * A private key and its certificate as one text, which is how a login is
 * handed them, and the two apart again; `certificate` is empty where there
 * is none.
 */
QByteArray bssh_with_certificate(const QByteArray &key, const QString &certificate);
void bssh_split_certificate(const QByteArray &text, QByteArray *key, QByteArray *certificate);

#endif /* BSSH_KEY_MATERIAL_H */
