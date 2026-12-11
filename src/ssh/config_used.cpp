#include "ssh/config_used.h"

namespace {

/* As much of a command or a path as is worth a line. */
const int BSSH_CONFIG_VALUE_CHARS = 100;

const struct {
	ssh_options_e option;
	const char *name;
	bool list;
} BSSH_CONFIG_OPTIONS[] = {
	{ SSH_OPTIONS_HOST, "HostName", false },
	{ SSH_OPTIONS_USER, "User", false },
	{ SSH_OPTIONS_PROXYCOMMAND, "ProxyCommand", false },
	{ SSH_OPTIONS_PROXYJUMP, "ProxyJump", false },
	{ SSH_OPTIONS_IDENTITY, "IdentityFile", false },
	{ SSH_OPTIONS_KEY_EXCHANGE, "KexAlgorithms", true },
	{ SSH_OPTIONS_HOSTKEYS, "HostKeyAlgorithms", true },
	{ SSH_OPTIONS_CIPHERS_C_S, "Ciphers", true },
	{ SSH_OPTIONS_HMAC_C_S, "MACs", true },
	{ SSH_OPTIONS_PUBLICKEY_ACCEPTED_TYPES, "PubkeyAcceptedAlgorithms", true },
};

} /* namespace */

bssh_config_options_t bssh_read_config_options(ssh_session session) {
	bssh_config_options_t out;
	for (const auto &each : BSSH_CONFIG_OPTIONS) {
		char *value = nullptr;
		const bool set = ssh_options_get(session, each.option, &value) == SSH_OK && value;
		out.append({ QString::fromLatin1(each.name), set ? QString::fromUtf8(value) : QString() });
		ssh_string_free_char(value);
	}
	unsigned int port = 0;
	if (ssh_options_get_port(session, &port) != SSH_OK) port = 0;
	out.append({ QStringLiteral("Port"), port ? QString::number(port) : QString() });
	return out;
}

QStringList bssh_config_used(const bssh_config_options_t &before, const bssh_config_options_t &after) {
	QStringList used;
	for (int i = 0; i < after.size() && i < before.size(); ++i) {
		const QString value = after.at(i).second.simplified();
		if (value.isEmpty() || after.at(i).second == before.at(i).second) continue;
		bool list = false;
		for (const auto &each : BSSH_CONFIG_OPTIONS)
			if (each.list && after.at(i).first == QLatin1String(each.name)) list = true;
		used << (list ? after.at(i).first
		              : after.at(i).first + QLatin1Char(' ')
		                        + (value.size() > BSSH_CONFIG_VALUE_CHARS
		                                   ? value.left(BSSH_CONFIG_VALUE_CHARS) + QStringLiteral("...")
		                                   : value));
	}
	return used;
}
