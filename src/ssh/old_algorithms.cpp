#include "ssh/old_algorithms.h"

#include <QRegularExpression>
#include <QStringList>

#include <libssh/libssh.h>

namespace {

/* Best first, which is the order they are chosen in. */
const char BSSH_OLD_KEX[] = "diffie-hellman-group14-sha1,diffie-hellman-group-exchange-sha1,"
                            "diffie-hellman-group1-sha1";
const char BSSH_OLD_HOST_KEYS[] = "ssh-rsa";
const char BSSH_OLD_CIPHERS[] = "aes256-cbc,aes192-cbc,aes128-cbc,3des-cbc";
const char BSSH_OLD_MACS[] = "hmac-sha1-etm@openssh.com,hmac-sha1";

/* What such a device made its key with. OpenSSH refuses less too. */
const int BSSH_OLD_RSA_BITS = 1024;

QStringList old_names() {
	return (QLatin1String(BSSH_OLD_KEX) + QLatin1Char(',') + QLatin1String(BSSH_OLD_HOST_KEYS)
	        + QLatin1Char(',') + QLatin1String(BSSH_OLD_CIPHERS)
	        + QLatin1Char(',') + QLatin1String(BSSH_OLD_MACS)).split(QLatin1Char(','));
}

} /* namespace */

bool bssh_allow_old_algorithms(ssh_session session) {
	if (!session) return false;
	const auto more = [session](ssh_options_e option, const char *names) {
		return ssh_options_set(session, option, QByteArray(names).prepend('+').constData()) == SSH_OK;
	};
	const int bits = BSSH_OLD_RSA_BITS;
	return more(SSH_OPTIONS_KEY_EXCHANGE, BSSH_OLD_KEX)
	        && more(SSH_OPTIONS_HOSTKEYS, BSSH_OLD_HOST_KEYS)
	        && more(SSH_OPTIONS_PUBLICKEY_ACCEPTED_TYPES, BSSH_OLD_HOST_KEYS)
	        && more(SSH_OPTIONS_CIPHERS_C_S, BSSH_OLD_CIPHERS)
	        && more(SSH_OPTIONS_CIPHERS_S_C, BSSH_OLD_CIPHERS)
	        && more(SSH_OPTIONS_HMAC_C_S, BSSH_OLD_MACS)
	        && more(SSH_OPTIONS_HMAC_S_C, BSSH_OLD_MACS)
	        && ssh_options_set(session, SSH_OPTIONS_RSA_MIN_SIZE, &bits) == SSH_OK;
}

bool bssh_names_old_algorithm(const QString &list) {
	const QString names = list.trimmed();
	if (names.startsWith(QLatin1Char('-'))) return false;
	static const QRegularExpression between(QStringLiteral("[+^,\\s]+"));
	const QStringList old = old_names();
	for (const QString &name : names.split(between, Qt::SkipEmptyParts))
		if (old.contains(name, Qt::CaseInsensitive)) return true;
	return false;
}

QString bssh_old_algorithm_lines() {
	/* PubkeyAcceptedKeyTypes and not its newer name, which an older ssh
	 * stops at: both take this one. */
	return QStringLiteral("\tKexAlgorithms +%1\n\tHostKeyAlgorithms +%2\n\tPubkeyAcceptedKeyTypes +%2\n"
	                      "\tCiphers +%3\n\tMACs +%4\n")
	        .arg(QLatin1String(BSSH_OLD_KEX), QLatin1String(BSSH_OLD_HOST_KEYS), QLatin1String(BSSH_OLD_CIPHERS),
	             QLatin1String(BSSH_OLD_MACS));
}

QString bssh_no_common_algorithm(const QString &error, bool can_allow) {
	static const QRegularExpression said(
	        QStringLiteral("no match for method .*: server \\[([^\\]]*)\\], client \\["));
	const QRegularExpressionMatch match = said.match(error);
	if (!match.hasMatch()) return QString();

	/* The server's own words, so only what can be a name is repeated. */
	static const QRegularExpression name(QStringLiteral("^[A-Za-z0-9@._+-]{1,64}$"));
	QStringList offered;
	for (const QString &each : match.captured(1).split(QLatin1Char(',')))
		if (name.match(each).hasMatch() && offered.size() < 8) offered << each;

	const QStringList old = old_names();
	for (const QString &each : offered)
		if (can_allow && old.contains(each))
			return QStringLiteral("this server only speaks old encryption (%1), which BeerSSH leaves out "
			                      "because it is weak. For equipment you know, turn on \"Allow old "
			                      "algorithms\" in the host's settings").arg(each);
	return offered.isEmpty()
	        ? QStringLiteral("this server and BeerSSH have no encryption in common")
	        : QStringLiteral("this server and BeerSSH have no encryption in common; it offers %1")
	                  .arg(offered.join(QStringLiteral(", ")));
}
