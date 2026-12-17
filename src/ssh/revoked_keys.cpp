#include "ssh/revoked_keys.h"

#include <openssl/evp.h>
#include <openssl/hmac.h>

#include <QFile>
#include <QList>
#include <QLoggingCategory>

Q_LOGGING_CATEGORY(bssh_revoked_log, "bssh.ssh.revoked")

namespace {

/* ssh(1)'s patterns: `*` for any run, `?` for one character. Going back only to
 * the last `*`, so a pattern of many costs no more than their product. */
bool pattern_matches(const QByteArray &pattern, const QByteArray &name) {
	int at = 0, in = 0, star = -1, resume = 0;
	while (in < name.size()) {
		if (at < pattern.size() && pattern.at(at) == '*') {
			star = at++;
			resume = in;
		} else if (at < pattern.size() && (pattern.at(at) == '?' || pattern.at(at) == name.at(in))) {
			++at;
			++in;
		} else if (star >= 0) {
			at = star + 1;
			in = ++resume;
		} else {
			return false;
		}
	}
	while (at < pattern.size() && pattern.at(at) == '*') ++at;
	return at == pattern.size();
}

bool hashed_name_is(const QByteArray &field, const QByteArray &name) {
	const QList<QByteArray> parts = field.split('|');
	if (parts.size() < 4) return false;
	const QByteArray salt = QByteArray::fromBase64(parts.at(2));
	const QByteArray want = QByteArray::fromBase64(parts.at(3));
	if (salt.isEmpty() || want.isEmpty()) return false;

	unsigned char mac[EVP_MAX_MD_SIZE];
	unsigned int length = 0;
	if (!HMAC(EVP_sha1(), salt.constData(), int(salt.size()),
	          reinterpret_cast<const unsigned char *>(name.constData()), size_t(name.size()), mac, &length))
		return false;
	return QByteArray(reinterpret_cast<const char *>(mac), int(length)) == want;
}

/* One excluded by `!` is excluded, whatever else in the list matches it. */
bool field_names(const QByteArray &field, const QByteArray &name) {
	if (field.startsWith("|1|")) return hashed_name_is(field, name);
	bool named = false;
	for (const QByteArray &each : field.toLower().split(',')) {
		if (each.startsWith('!')) {
			if (pattern_matches(each.mid(1), name)) return false;
		} else if (!each.isEmpty() && pattern_matches(each, name)) {
			named = true;
		}
	}
	return named;
}

} /* namespace */

bool bssh_line_revokes_key(const QByteArray &line, const QByteArray &key, const QString &host, quint16 port) {
	/* simplified(): a tab separates the fields as well as a space. */
	const QList<QByteArray> fields = line.simplified().split(' ');
	if (fields.size() < 4 || fields.at(0) != "@revoked" || key.isEmpty() || fields.at(3) != key) return false;

	const QByteArray bare = host.toLower().toUtf8();
	return field_names(fields.at(1), bare)
	       || field_names(fields.at(1), '[' + bare + "]:" + QByteArray::number(port));
}

bool bssh_server_key_is_revoked(ssh_session session, const QString &host, quint16 port, const QStringList &files) {
	if (!session) return false;

	ssh_key shown = nullptr;
	if (ssh_get_server_publickey(session, &shown) != SSH_OK || !shown) return false;
	char *text = nullptr;
	const int exported = ssh_pki_export_pubkey_base64(shown, &text);
	ssh_key_free(shown);
	if (exported != SSH_OK || !text) return false;
	const QByteArray key = QByteArray(text).trimmed();
	ssh_string_free_char(text);

	/* Every file: a trusted entry in one does not outweigh a revocation in another. */
	for (const QString &path : files) {
		QFile file(path);
		if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) continue;
		while (!file.atEnd()) {
			if (!bssh_line_revokes_key(file.readLine(), key, host, port)) continue;
			qCWarning(bssh_revoked_log).noquote()
			        << QStringLiteral("host key of %1 port %2 refused: %3 marks it revoked").arg(host).arg(port).arg(path);
			return true;
		}
	}
	return false;
}
