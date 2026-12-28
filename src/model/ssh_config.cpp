#include "ssh/old_algorithms.h"
#include "model/ssh_config.h"
#include "model/key_ring.h"
#include "qtkit/qtkit_picked.h"

#include <QDir>
#include <QFile>
#include <QRegularExpression>
#include <QSet>
#include <QStringList>

#include "model/document_path.h"

namespace {

struct directive_t {
	QString key;     /* lowercased -- OpenSSH keywords are case-insensitive */
	QString value;
};

struct block_t {
	QStringList patterns;
	QList<directive_t> directives;
};

/*
 * Strips a comment. OpenSSH treats everything after an unquoted '#' as
 * one, and a '#' inside a quoted value as text -- a path with a fragment
 * in it is rare but a config that loses half a line is not something to
 * debug by eye.
 */
QString without_comment(const QString &line) {
	bool quoted = false;
	for (int i = 0; i < line.size(); ++i) {
		const QChar ch = line.at(i);
		if (ch == QLatin1Char('"')) quoted = !quoted;
		else if (ch == QLatin1Char('#') && !quoted) return line.left(i);
	}
	return line;
}

QString unquote(const QString &value) {
	if (value.size() >= 2 && value.startsWith(QLatin1Char('"')) &&
	     value.endsWith(QLatin1Char('"'))) {
		return value.mid(1, value.size() - 2);
	}
	return value;
}

/*
 * "keyword value", "keyword=value" and "keyword = value" are all the same
 * line to OpenSSH. Accepting only the first is how an import silently
 * skips the entries of anyone who writes the second.
 */
bool split_line(const QString &raw, QString &key, QString &value) {
	const QString line = without_comment(raw).trimmed();
	if (line.isEmpty()) return false;

	int split = -1;
	for (int i = 0; i < line.size(); ++i) {
		const QChar ch = line.at(i);
		if (ch.isSpace() || ch == QLatin1Char('=')) {
			split = i;
			break;
		}
	}
	if (split < 0) return false;

	key = line.left(split).toLower();

	QString rest = line.mid(split);
	/* Eat the separator run, which may be spaces around an '='. */
	int start = 0;
	bool seen_equals = false;
	while (start < rest.size()) {
		const QChar ch = rest.at(start);
		if (ch.isSpace()) { ++start; continue; }
		if (ch == QLatin1Char('=') && !seen_equals) { seen_equals = true; ++start; continue; }
		break;
	}

	value = unquote(rest.mid(start).trimmed());
	return !key.isEmpty() && !value.isEmpty();
}

/* ssh's %% for a percent sign; its other tokens stay as written. */
QString unescaped(QString value) {
	return value.replace(QLatin1String("%%"), QLatin1String("%"));
}

bool is_pattern(const QString &text) {
	return text.contains(QLatin1Char('*')) || text.contains(QLatin1Char('?')) ||
	        text.startsWith(QLatin1Char('!'));
}

/* OpenSSH globbing: '*' any run, '?' one character. Anchored both ends. */
bool glob_matches(const QString &pattern, const QString &name) {
	QString expression = QRegularExpression::escape(pattern);
	expression.replace(QStringLiteral("\\*"), QStringLiteral(".*"));
	expression.replace(QStringLiteral("\\?"), QStringLiteral("."));

	const QRegularExpression regex(QStringLiteral("\\A(?:%1)\\z").arg(expression),
	                                QRegularExpression::CaseInsensitiveOption);
	return regex.match(name).hasMatch();
}

/*
 * Whether a block's patterns select this alias. A negated pattern that
 * matches vetoes the block outright, however many positive ones also
 * match -- that is what `Host !bastion *.internal` is for.
 */
bool block_applies(const block_t &block, const QString &alias) {
	bool positive = false;

	for (const QString &pattern : block.patterns) {
		if (pattern.startsWith(QLatin1Char('!'))) {
			if (glob_matches(pattern.mid(1), alias)) return false;
		} else if (glob_matches(pattern, alias)) {
			positive = true;
		}
	}

	return positive;
}

quint16 to_port(const QString &value, quint16 fallback) {
	/* One definition, shared with the command line; see profile.h. */
	return bssh_port_from_string(value, fallback);
}

/*
 * The jump host in `ssh -W %h:%p bastion`, or in the older `ssh bastion nc %h
 * %p`: what people wrote before ProxyJump, and the same thing. Empty for a
 * command that is anything else, however little.
 */
QString jump_in_command(const QString &command) {
	const QStringList words = command.split(QRegularExpression(QStringLiteral("\\s+")), Qt::SkipEmptyParts);
	if (words.value(0).section(QLatin1Char('/'), -1) != QLatin1String("ssh")) return QString();

	QString destination, user, port;
	bool forwards = false;
	int at = 1;
	for (; at < words.size() && destination.isEmpty(); ++at) {
		const QString &word = words.at(at);
		if (word == QLatin1String("-W")) {
			const QString to = words.value(++at);
			if (to != QLatin1String("%h:%p") && to != QLatin1String("[%h]:%p")) return QString();
			forwards = true;
		} else if (word == QLatin1String("-p")) {
			port = words.value(++at);
		} else if (word == QLatin1String("-l")) {
			user = words.value(++at);
		} else if (word.startsWith(QLatin1Char('-'))) {
			static const QRegularExpression plain(QStringLiteral("^-[qxaTCv46]+$"));
			if (!plain.match(word).hasMatch()) return QString();
		} else {
			destination = word;
		}
	}
	/* Options may come after the destination as well. */
	const QStringList rest = words.mid(at);
	if (!forwards && rest == QStringList({ QStringLiteral("-W"), QStringLiteral("%h:%p") })) forwards = true;
	else if (!rest.isEmpty()) {
		static const QStringList relays = { QStringLiteral("nc"), QStringLiteral("netcat"), QStringLiteral("ncat") };
		if (forwards || rest.size() != 3 || !relays.contains(rest.at(0).section(QLatin1Char('/'), -1))
		    || rest.at(1) != QLatin1String("%h") || rest.at(2) != QLatin1String("%p"))
			return QString();
		forwards = true;
	}
	if (!forwards || destination.isEmpty() || destination.contains(QLatin1Char('%'))) return QString();
	if (!user.isEmpty() && !destination.contains(QLatin1Char('@'))) destination.prepend(user + QLatin1Char('@'));
	if (!port.isEmpty()) destination += QLatin1Char(':') + port;
	return destination;
}

} /* namespace */

QList<bssh_ssh_config_host_t> bssh_ssh_config::parse(const QString &text, QStringList *included) {
	QList<block_t> blocks;
	bool inside_match = false;

	const QStringList lines = text.split(QLatin1Char('\n'));
	for (const QString &raw : lines) {
		QString key;
		QString value;
		if (!split_line(raw, key, value)) continue;

		if (key == QStringLiteral("include")) {
			if (included) included->append(value);
			continue;
		}

		if (key == QStringLiteral("host")) {
			inside_match = false;

			block_t block;
			block.patterns = value.split(QRegularExpression(QStringLiteral("\\s+")),
			                              Qt::SkipEmptyParts);
			blocks.append(block);
			continue;
		}

		/*
		 * Match depends on the command line, the local user, and possibly
		 * the exit status of a program. None of that is knowable while
		 * reading the file, so its contents are skipped rather than
		 * guessed at and attributed to whichever Host came before it --
		 * which would hand the user a profile the config never described.
		 */
		if (key == QStringLiteral("match")) {
			inside_match = true;
			continue;
		}

		if (inside_match || blocks.isEmpty()) continue;

		directive_t directive;
		directive.key = key;
		directive.value = value;
		blocks.last().directives.append(directive);
	}

	/* Concrete aliases, in the order the file introduces them. */
	QStringList aliases;
	for (const block_t &block : blocks) {
		for (const QString &pattern : block.patterns) {
			if (is_pattern(pattern)) continue;
			if (!aliases.contains(pattern, Qt::CaseInsensitive)) aliases.append(pattern);
		}
	}

	const auto resolve = [&blocks](const QString &alias) {
		bssh_ssh_config_host_t host;
		host.alias = alias;

		/*
		 * FIRST value wins, which is OpenSSH's rule and the reverse of
		 * what this file format looks like it should do. Every applying
		 * block is still visited, because a `Host *` block contributes
		 * whatever the more specific ones did not claim.
		 */
		QSet<QString> taken;
		for (const block_t &block : blocks) {
			if (!block_applies(block, alias)) continue;

			for (const directive_t &directive : block.directives) {
				if (taken.contains(directive.key)) continue;
				taken.insert(directive.key);

				/* One road to a host, and the first to be named is it. */
				if (directive.key == QStringLiteral("proxyjump")) taken.insert(QStringLiteral("proxycommand"));
				if (directive.key == QStringLiteral("proxycommand")) taken.insert(QStringLiteral("proxyjump"));
				if (directive.value.compare(QStringLiteral("none"), Qt::CaseInsensitive) == 0
				    && directive.key.startsWith(QStringLiteral("proxy"))) continue;

				if (directive.key == QStringLiteral("hostname")) host.hostname = unescaped(directive.value);
				else if (directive.key == QStringLiteral("user")) host.user = directive.value;
				else if (directive.key == QStringLiteral("port")) host.port = to_port(directive.value, 22);
				else if (directive.key == QStringLiteral("identityfile")) host.identity_file = unescaped(directive.value);
				else if (directive.key == QStringLiteral("proxyjump")) host.proxy_jump = directive.value;
				else if (directive.key == QStringLiteral("proxycommand")) {
					host.proxy_jump = jump_in_command(directive.value);
					if (host.proxy_jump.isEmpty()) host.proxy_command = directive.value;
				}
				else if (directive.key == QStringLiteral("forwardagent"))
					host.forward_agent = directive.value.compare(QStringLiteral("yes"), Qt::CaseInsensitive) == 0;
				else if (directive.key == QStringLiteral("kexalgorithms")
				         || directive.key == QStringLiteral("hostkeyalgorithms")
				         || directive.key == QStringLiteral("ciphers")
				         || directive.key == QStringLiteral("macs")) {
					if (bssh_names_old_algorithm(directive.value)) host.old_algorithms = true;
				}
			}
		}

		/*
		 * No HostName means the alias IS the hostname, and %h inside one
		 * means the alias too -- `HostName %h.internal` is how a whole
		 * estate gets addressed from a single wildcard block.
		 */
		if (host.hostname.isEmpty()) host.hostname = alias;
		host.hostname.replace(QStringLiteral("%h"), alias);
		return host;
	};

	/*
	 * A jump host named as this file names it is written out: the user, the
	 * address and the port, since the nickname means nothing once the host
	 * is copied out, and least of all on a phone. One that is reached through
	 * another makes a chain, which is written as one.
	 */
	const auto written_out = [&resolve](const QString &spec) {
		QString word = spec;
		if (word.startsWith(QStringLiteral("ssh://"))) word.remove(0, 6);
		const bssh_profile_t named = bssh_profile_t::from_target(word);
		const bssh_ssh_config_host_t via = resolve(named.host);
		const QString user = named.user_assumed ? via.user : named.user;
		const quint16 port = named.port_assumed ? via.port : named.port;
		QString out = via.hostname.contains(QLatin1Char(':')) ? QStringLiteral("[%1]").arg(via.hostname) : via.hostname;
		if (!user.isEmpty()) out.prepend(user + QLatin1Char('@'));
		if (port != 22) out += QStringLiteral(":%1").arg(port);
		/* A rule for every host names the jump host for itself as well. */
		if (!via.proxy_jump.isEmpty() && via.proxy_jump != spec) out.prepend(via.proxy_jump + QLatin1Char(','));
		return out;
	};

	QList<bssh_ssh_config_host_t> hosts;
	for (const QString &alias : aliases) {
		bssh_ssh_config_host_t host = resolve(alias);
		if (!host.proxy_jump.isEmpty() && !host.proxy_jump.contains(QLatin1Char(',')))
			host.proxy_jump = written_out(host.proxy_jump);
		if (host.is_valid()) hosts.append(host);
	}
	return hosts;
}

QList<bssh_ssh_config_host_t> bssh_ssh_config::read(const QString &raw_path, bool *ok,
                                                   QStringList *included) {
	if (ok) *ok = false;

	QFile file(bssh_normalise_document_path(raw_path));
	if (!qtkit_open_picked(file, QIODevice::ReadOnly | QIODevice::Text)) return QList<bssh_ssh_config_host_t>();

	const QString text = QString::fromUtf8(file.readAll());
	file.close();

	if (ok) *ok = true;
	return parse(text, included);
}

namespace {

/* Fit to stand alone as a word of a line: nothing that ends it, splits it
 * or quotes it. */
bool is_one_word(const QString &value) {
	for (const QChar c : value)
		if (c.isSpace() || !c.isPrint() || c == QLatin1Char('"') || c == QLatin1Char('#')) return false;
	return !value.isEmpty() && !value.startsWith(QLatin1Char('-'));
}

/* A name ssh can be given: spaces and the pattern characters made dashes,
 * and no two alike, since the first block of a name is the only one read. */
QString alias_for(const bssh_profile_t &profile, QSet<QString> &taken) {
	QString base = profile.name.trimmed().isEmpty() ? profile.host : profile.name.trimmed();
	for (QChar &c : base)
		if (c.isSpace() || !c.isPrint() || QStringLiteral("*?!,\"#\\").contains(c)) c = QLatin1Char('-');
	while (base.startsWith(QLatin1Char('-'))) base.remove(0, 1);
	if (base.isEmpty()) base = QStringLiteral("host");
	QString alias = base;
	for (int n = 2; taken.contains(alias.toLower()); ++n) alias = QStringLiteral("%1-%2").arg(base).arg(n);
	taken.insert(alias.toLower());
	return alias;
}

} /* namespace */

QString bssh_ssh_config::write(const QList<bssh_profile_t> &profiles, QStringList *refused) {
	QString text = QStringLiteral("# Hosts from BeerSSH. No passwords or keys are in this file.\n");
	QSet<QString> taken;
	for (const bssh_profile_t &profile : profiles) {
		if (profile.local) continue;
		const QString name = profile.name.isEmpty() ? profile.target() : profile.name;
		if (!is_one_word(profile.host) || (!profile.user.isEmpty() && !is_one_word(profile.user))
		    || (!profile.proxy_jump.isEmpty() && !is_one_word(profile.proxy_jump))) {
			if (refused) refused->append(name);
			continue;
		}

		text += QStringLiteral("\nHost %1\n").arg(alias_for(profile, taken));
		/* ssh expands %-tokens here, and an IPv6 zone has a percent sign. */
		text += QStringLiteral("\tHostName %1\n")
		                .arg(QString(profile.host).replace(QLatin1Char('%'), QLatin1String("%%")));
		if (!profile.user.isEmpty()) text += QStringLiteral("\tUser %1\n").arg(profile.user);
		text += QStringLiteral("\tPort %1\n").arg(profile.port);
		if (!profile.proxy_jump.isEmpty()) text += QStringLiteral("\tProxyJump %1\n").arg(profile.proxy_jump);

		if (profile.old_algorithms) text += bssh_old_algorithm_lines();
		if (profile.forward_agent) text += QStringLiteral("\tForwardAgent yes\n");

		const QString &key = profile.identity_file;
		bool plain = !key.isEmpty() && bssh_ring_name_in(key).isEmpty() && !key.contains(QLatin1Char('"'));
		for (const QChar c : key) plain = plain && c.isPrint();
		if (plain) text += QStringLiteral("\tIdentityFile \"%1\"\n")
		                           .arg(QString(key).replace(QLatin1Char('%'), QLatin1String("%%")));
	}
	return text;
}

bool bssh_ssh_config::save(const QString &raw_path, const QString &text) {
	QFile file(bssh_normalise_document_path(raw_path));
	const QByteArray bytes = text.toUtf8();
	/* Through qtkit: an export to a name Android's picker gave kept the end of
	 * a longer file that was there, as Qt opens it. */
	return qtkit_open_picked(file, QIODevice::WriteOnly | QIODevice::Truncate) && file.write(bytes) == bytes.size()
	       && file.flush();
}

QString bssh_ssh_config::default_path() {
	return QDir::homePath() + QStringLiteral("/.ssh/config");
}

bssh_profile_t bssh_ssh_config_host_t::to_profile() const {
	bssh_profile_t profile;
	profile.name = alias;
	profile.host = hostname;
	profile.user = user;
	profile.port = port;

	/*
	 * Carried across now that the transport can offer a named key
	 * (SSH_OPTIONS_ADD_IDENTITY), and so is ProxyJump: it becomes the
	 * profile's jump host and reaches a tunnel at connect time. A CHAIN
	 * of hosts still cannot be honoured and is still only reported.
	 */
	profile.identity_file = identity_file;
	profile.proxy_jump = proxy_jump;
	profile.old_algorithms = old_algorithms;
	profile.forward_agent = forward_agent;
	return profile;
}
