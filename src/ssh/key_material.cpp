#include "ssh/key_material.h"

#include <cstring>

#include <QFile>
#include <QtEndian>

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

	/*
	 * A hardware security key's file holds no key, only what to ask the
	 * device with. Told from its public half, which is readable without the
	 * passphrase, and before one is asked for: any failure of a locked file
	 * reads as a wrong passphrase below, so the right one was asked for over
	 * and over, at every connect to a host whose config names such a file.
	 */
	const QByteArray body = QByteArray::fromBase64(start.mid(start.indexOf('\n') + 1)).left(256);
	if (body.startsWith("openssh-key-v1")
	    && (body.contains("sk-ssh-ed25519@openssh.com") || body.contains("sk-ecdsa-sha2-nistp256@openssh.com")))
		return refuse(QStringLiteral("This key is in a hardware security key, and the file only says "
		                             "which. BeerSSH cannot ask the device for it."));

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

namespace {

const char BSSH_CERTIFICATE_SUFFIX[] = "-cert-v01@openssh.com";

/* Reads SSH's wire form, and nothing past its end. */
class blob_reader {
public:
	explicit blob_reader(const QByteArray &blob) : m_blob(blob) {}

	quint64 number(int bytes) {
		if (!take(bytes)) return 0;
		const char *at = m_blob.constData() + m_at - bytes;
		return bytes == 8 ? qFromBigEndian<quint64>(at) : qFromBigEndian<quint32>(at);
	}

	QByteArray string() {
		const quint64 size = number(4);
		return take(qint64(size)) ? m_blob.mid(m_at - qint64(size), qint64(size)) : QByteArray();
	}

	bool ok() const { return m_ok; }

private:
	bool take(qint64 bytes) {
		if (!m_ok || bytes > m_blob.size() - m_at) return m_ok = false;
		m_at += bytes;
		return true;
	}

	const QByteArray m_blob;
	qint64 m_at = 0;
	bool m_ok = true;
};

/* A public key from its line, or a certificate from its own. */
ssh_key public_key(const QString &line) {
	const QByteArray type = line.section(QLatin1Char(' '), 0, 0).toLatin1();
	const QByteArray blob = line.section(QLatin1Char(' '), 1, 1).toLatin1();
	const ssh_keytypes_e kind = ssh_key_type_from_name(type.constData());
	ssh_key key = nullptr;
	const int rc = type.endsWith(BSSH_CERTIFICATE_SUFFIX)
	        ? ssh_pki_import_cert_base64(blob.constData(), kind, &key)
	        : ssh_pki_import_pubkey_base64(blob.constData(), kind, &key);
	return rc == SSH_OK ? key : nullptr;
}

} /* namespace */

bool bssh_is_certificate(const QByteArray &text) {
	return text.trimmed().split(' ').first().endsWith(BSSH_CERTIFICATE_SUFFIX);
}

bool bssh_read_certificate(const QByteArray &text, bssh_certificate_t *certificate, QString *error) {
	auto refuse = [error](const QString &why) {
		if (error) *error = why;
		return false;
	};

	const QString words = QString::fromLatin1(text).simplified();
	const QString line = words.section(QLatin1Char(' '), 0, 1);
	const QByteArray type = line.section(QLatin1Char(' '), 0, 0).toLatin1();
	ssh_key read = public_key(line);
	if (!read) return refuse(QStringLiteral("This certificate is damaged, or of a kind BeerSSH does not read."));
	ssh_key_free(read);

	/* The library says whose key it is and no more. The fields are those of
	 * OpenSSH's PROTOCOL.certkeys: the key's own come after the nonce, one
	 * for Ed25519 and two for the others. */
	blob_reader blob(QByteArray::fromBase64(line.section(QLatin1Char(' '), 1, 1).toLatin1()));
	blob.string();   /* the type again */
	blob.string();   /* the nonce */
	const int key_fields = type.startsWith("ssh-ed25519") ? 1 : 2;
	for (int i = 0; i < key_fields; ++i) blob.string();
	blob.number(8);   /* the serial */
	const quint64 purpose = blob.number(4);
	blob.string();   /* the authority's name for it */
	blob.string();   /* who it lets in */
	blob.number(8);   /* valid from */
	const quint64 until = blob.number(8);
	/* Its limits, what it permits, a spare, the authority and the signature. */
	for (int i = 0; i < 5; ++i) blob.string();
	if (!blob.ok()) return refuse(QStringLiteral("This certificate is damaged."));
	if (purpose != 1) return refuse(QStringLiteral("This certificate is a server's, not one to log in with."));

	if (certificate) {
		certificate->line = line;
		/* "Always" is the largest number there is. Anything past the year
		 * 9999 says as much. */
		certificate->valid_until = until > 253402300799ULL ? 0 : qint64(until);
	}
	return true;
}

bool bssh_certificate_fits(const QString &certificate, const QString &public_line) {
	ssh_key signed_key = public_key(certificate);
	ssh_key plain = public_key(public_line);
	const bool same = signed_key && plain && ssh_key_cmp(signed_key, plain, SSH_KEY_CMP_PUBLIC) == 0;
	ssh_key_free(signed_key);
	ssh_key_free(plain);
	return same;
}

QByteArray bssh_with_certificate(const QByteArray &key, const QString &certificate) {
	if (certificate.isEmpty()) return key;
	return key.trimmed() + '\n' + certificate.toLatin1();
}

void bssh_split_certificate(const QByteArray &text, QByteArray *key, QByteArray *certificate) {
	const qsizetype end = text.indexOf('\n', qMax<qsizetype>(0, text.lastIndexOf("-----END")));
	*key = end < 0 ? text : text.left(end + 1);
	*certificate = end < 0 ? QByteArray() : text.mid(end + 1).trimmed();
}
