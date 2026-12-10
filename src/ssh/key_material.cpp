#include "ssh/key_material.h"

#include <cstring>

#include <QFile>

#include <libssh/libssh.h>

namespace {

/* Asked only of an encrypted key; the answer is the one already given. */
struct passphrase_t {
	QByteArray text;
	bool asked = false;
};

int answer_passphrase(const char *, char *buf, size_t len, int, int, void *userdata) {
	auto *given = static_cast<passphrase_t *>(userdata);
	given->asked = true;
	if (given->text.isEmpty() || size_t(given->text.size()) >= len) return -1;
	std::memcpy(buf, given->text.constData(), size_t(given->text.size()) + 1);
	return 0;
}

QByteArray exported(ssh_key key) {
	char *text = nullptr;
	if (ssh_pki_export_privkey_base64_format(key, nullptr, nullptr, nullptr, &text,
	                                         SSH_FILE_FORMAT_OPENSSH) != SSH_OK || !text)
		return QByteArray();
	const QByteArray out(text);
	ssh_string_free_char(text);
	return out;
}

} /* namespace */

QByteArray bssh_make_private_key() {
	ssh_key key = nullptr;
	if (ssh_pki_generate(SSH_KEYTYPE_ED25519, 0, &key) != SSH_OK) return QByteArray();
	const QByteArray out = exported(key);
	ssh_key_free(key);
	return out;
}

bssh_key_read_t bssh_read_private_key(const QByteArray &text, const QString &passphrase,
                                      QByteArray *key, QString *error) {
	auto refuse = [error](const QString &why) {
		if (error) *error = why;
		return BSSH_KEY_UNREADABLE;
	};

	/* The two files people pick instead, named rather than "unreadable". */
	const QByteArray start = text.trimmed();
	if (start.startsWith("PuTTY-User-Key-File"))
		return refuse(QStringLiteral("This is a PuTTY key. Convert it first: in PuTTYgen, "
		                             "Conversions, Export OpenSSH key."));
	if (start.startsWith("ssh-") || start.startsWith("ecdsa-") || start.startsWith("sk-"))
		return refuse(QStringLiteral("This is the public half. The private key is the file "
		                             "beside it, without .pub."));
	if (!start.startsWith("-----BEGIN"))
		return refuse(QStringLiteral("This is not a private key."));

	/* With a line's end after the last line, which a paste often lacks and
	 * the PEM reader wants. */
	const QByteArray whole = start + '\n';
	passphrase_t given{ passphrase.toUtf8() };
	ssh_key read = nullptr;
	if (ssh_pki_import_privkey_base64(whole.constData(), nullptr, answer_passphrase, &given,
	                                  &read) != SSH_OK || !read) {
		if (given.asked) return BSSH_KEY_NEEDS_PASSPHRASE;
		return refuse(QStringLiteral("This private key is damaged, or of a kind BeerSSH "
		                             "does not read."));
	}

	const QByteArray out = exported(read);
	ssh_key_free(read);
	if (out.isEmpty()) return refuse(QStringLiteral("This key could not be converted."));
	if (key) *key = out;
	return BSSH_KEY_READ;
}

bssh_key_read_t bssh_key_file_opens(const QString &path, const QString &passphrase) {
	QFile file(path);
	if (!file.open(QIODevice::ReadOnly)) return BSSH_KEY_UNREADABLE;
	return bssh_read_private_key(file.read(BSSH_KEY_FILE_LIMIT), passphrase, nullptr, nullptr);
}

QString bssh_public_key_line(const QByteArray &key, const QString &comment) {
	ssh_key read = nullptr;
	if (ssh_pki_import_privkey_base64(key.constData(), nullptr, nullptr, nullptr, &read) != SSH_OK)
		return QString();

	char *text = nullptr;
	QString line;
	if (ssh_pki_export_pubkey_base64(read, &text) == SSH_OK && text) {
		line = QStringLiteral("%1 %2").arg(QString::fromLatin1(ssh_key_type_to_char(ssh_key_type(read))),
		                                   QString::fromLatin1(text));
		ssh_string_free_char(text);
		if (!comment.isEmpty()) line += QLatin1Char(' ') + comment;
	}
	ssh_key_free(read);
	return line;
}
