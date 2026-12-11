#include <QtTest>

#include "ssh/old_algorithms.h"
#include "ssh_config_test.h"
#include "model/ssh_config.h"

#include "ssh/jump_tunnel.h"
#ifdef _WIN32
#include <winsock2.h>
#else
#include <unistd.h>
#endif
#include "model/profile_store.h"
#include "ui/ssh_config_import.h"

#include <QLabel>
#include <QListWidget>
#include <QTemporaryDir>
#include <QStandardPaths>
#include <QProcess>

namespace {

/* The parsed host with this alias, or a default-constructed one. */
bssh_ssh_config_host_t find(const QList<bssh_ssh_config_host_t> &hosts,
                             const QString &alias) {
	for (const bssh_ssh_config_host_t &host : hosts) {
		if (host.alias == alias) return host;
	}
	return bssh_ssh_config_host_t();
}

QStringList aliases_of(const QList<bssh_ssh_config_host_t> &hosts) {
	QStringList out;
	for (const bssh_ssh_config_host_t &host : hosts) out.append(host.alias);
	return out;
}

} /* namespace */

void ssh_config_test::a_plain_host_block_becomes_a_profile() {
	const QList<bssh_ssh_config_host_t> hosts = bssh_ssh_config::parse(QStringLiteral(
	        "Host build\n"
	        "    HostName build.example.com\n"
	        "    User nabbe\n"
	        "    Port 2222\n"));

	QCOMPARE(hosts.size(), 1);
	QCOMPARE(hosts.at(0).alias, QStringLiteral("build"));
	QCOMPARE(hosts.at(0).hostname, QStringLiteral("build.example.com"));
	QCOMPARE(hosts.at(0).user, QStringLiteral("nabbe"));
	QCOMPARE(int(hosts.at(0).port), 2222);

	/* The profile keeps the alias as its NAME -- that is what the user
	 * types after `ssh` and therefore what they will look for in a list. */
	const bssh_profile_t profile = hosts.at(0).to_profile();
	QCOMPARE(profile.name, QStringLiteral("build"));
	QCOMPARE(profile.host, QStringLiteral("build.example.com"));
	QCOMPARE(profile.target(), QStringLiteral("nabbe@build.example.com:2222"));
}

void ssh_config_test::an_alias_without_a_hostname_is_its_own_hostname() {
	const QList<bssh_ssh_config_host_t> hosts = bssh_ssh_config::parse(QStringLiteral(
	        "Host router.lan\n"
	        "    User admin\n"));

	QCOMPARE(hosts.size(), 1);
	QCOMPARE(hosts.at(0).hostname, QStringLiteral("router.lan"));
	QCOMPARE(int(hosts.at(0).port), 22);
}

void ssh_config_test::the_first_value_wins_not_the_last() {
	/*
	 * OpenSSH takes the FIRST value obtained for each keyword, which is
	 * backwards from every config format this one resembles. A parser
	 * that takes the last produces entries that look right and connect
	 * somewhere else -- here, as the wrong user on the wrong port.
	 */
	const QList<bssh_ssh_config_host_t> hosts = bssh_ssh_config::parse(QStringLiteral(
	        "Host prod\n"
	        "    User first\n"
	        "    Port 2200\n"
	        "    User second\n"
	        "    Port 2201\n"));

	QCOMPARE(hosts.at(0).user, QStringLiteral("first"));
	QCOMPARE(int(hosts.at(0).port), 2200);
}

void ssh_config_test::wildcard_blocks_configure_hosts_without_becoming_one() {
	const QList<bssh_ssh_config_host_t> hosts = bssh_ssh_config::parse(QStringLiteral(
	        "Host *\n"
	        "    User shared\n"
	        "\n"
	        "Host web\n"
	        "    HostName web.internal\n"
	        "\n"
	        "Host db\n"
	        "    HostName db.internal\n"
	        "    User dba\n"));

	/* `Host *` is not a machine, so it is not offered as one. */
	QCOMPARE(aliases_of(hosts), QStringList({ QStringLiteral("web"), QStringLiteral("db") }));

	/*
	 * But it still configures them -- and since it is FIRST in the file,
	 * its User wins even over the one db states for itself. That is
	 * genuinely what `ssh db` does, however surprising it looks.
	 */
	QCOMPARE(find(hosts, QStringLiteral("web")).user, QStringLiteral("shared"));
	QCOMPARE(find(hosts, QStringLiteral("db")).user, QStringLiteral("shared"));

	/* The same file with the catch-all last: now db speaks for itself. */
	const QList<bssh_ssh_config_host_t> reversed = bssh_ssh_config::parse(QStringLiteral(
	        "Host db\n"
	        "    HostName db.internal\n"
	        "    User dba\n"
	        "\n"
	        "Host *\n"
	        "    User shared\n"));
	QCOMPARE(find(reversed, QStringLiteral("db")).user, QStringLiteral("dba"));
}

void ssh_config_test::negated_patterns_veto_a_block() {
	const QList<bssh_ssh_config_host_t> hosts = bssh_ssh_config::parse(QStringLiteral(
	        "Host !bastion *.internal\n"
	        "    User estate\n"
	        "\n"
	        "Host bastion.internal\n"
	        "    HostName bastion.internal\n"
	        "\n"
	        "Host app.internal\n"));

	/*
	 * A negated pattern that matches vetoes the block however many
	 * positive ones also match, so the bastion does not pick up the
	 * estate-wide user. Note it is `!bastion`, which does NOT match
	 * "bastion.internal" -- patterns are not prefixes.
	 */
	QCOMPARE(find(hosts, QStringLiteral("app.internal")).user, QStringLiteral("estate"));
	QCOMPARE(find(hosts, QStringLiteral("bastion.internal")).user, QStringLiteral("estate"));

	const QList<bssh_ssh_config_host_t> vetoed = bssh_ssh_config::parse(QStringLiteral(
	        "Host !bastion.internal *.internal\n"
	        "    User estate\n"
	        "\n"
	        "Host bastion.internal\n"
	        "Host app.internal\n"));
	QCOMPARE(find(vetoed, QStringLiteral("app.internal")).user, QStringLiteral("estate"));
	QVERIFY2(find(vetoed, QStringLiteral("bastion.internal")).user.isEmpty(),
	          "a matching negated pattern must veto the whole block");
}

void ssh_config_test::match_blocks_are_skipped_rather_than_guessed_at() {
	/*
	 * Match depends on the command line, the local user, and possibly the
	 * exit status of a program, none of which is knowable while reading
	 * the file. Its contents must not be attributed to the Host block
	 * above it -- that would hand the user a profile the config never
	 * described, which is worse than an incomplete one.
	 */
	const QList<bssh_ssh_config_host_t> hosts = bssh_ssh_config::parse(QStringLiteral(
	        "Host gateway\n"
	        "    HostName gw.example.com\n"
	        "\n"
	        "Match exec \"test -n $INSIDE\"\n"
	        "    User insider\n"
	        "    Port 2022\n"));

	QCOMPARE(hosts.size(), 1);
	QVERIFY2(find(hosts, QStringLiteral("gateway")).user.isEmpty(),
	          "a Match block's settings must not leak onto the previous Host");
	QCOMPARE(int(find(hosts, QStringLiteral("gateway")).port), 22);

	/* And a Host after a Match resumes normally. */
	const QList<bssh_ssh_config_host_t> after = bssh_ssh_config::parse(QStringLiteral(
	        "Match user root\n"
	        "    Port 2022\n"
	        "\n"
	        "Host normal\n"
	        "    User someone\n"));
	QCOMPARE(find(after, QStringLiteral("normal")).user, QStringLiteral("someone"));
	QCOMPARE(int(find(after, QStringLiteral("normal")).port), 22);
}

void ssh_config_test::separators_and_comments_and_quotes() {
	const QList<bssh_ssh_config_host_t> hosts = bssh_ssh_config::parse(QStringLiteral(
	        "# a comment line\n"
	        "Host=equals\n"
	        "    HostName = spaced.example.com   # trailing comment\n"
	        "    User \"quoted name\"\n"
	        "\n"
	        "   Host indented\n"
	        "\tHostName\ttabbed.example.com\n"));

	QCOMPARE(find(hosts, QStringLiteral("equals")).hostname,
	          QStringLiteral("spaced.example.com"));
	QCOMPARE(find(hosts, QStringLiteral("equals")).user, QStringLiteral("quoted name"));
	QCOMPARE(find(hosts, QStringLiteral("indented")).hostname,
	          QStringLiteral("tabbed.example.com"));
}

void ssh_config_test::unsupported_directives_are_reported_not_dropped() {
	/*
	 * IdentityFile and ProxyJump are both honoured now -- the key reaches
	 * libssh as SSH_OPTIONS_ADD_IDENTITY, the jump host reaches a
	 * direct-tcpip tunnel -- so neither is "unsupported" on its own. What
	 * remains is a CHAIN: OpenSSH allows "a,b" and this does not, and a
	 * host that silently loses half its route looks like an app that
	 * cannot reach the machine, so it is parsed to be reported.
	 */
	const QList<bssh_ssh_config_host_t> hosts = bssh_ssh_config::parse(QStringLiteral(
	        "Host deep\n"
	        "    HostName deep.internal\n"
	        "    IdentityFile ~/.ssh/id_work\n"
	        "    ProxyJump bastion.example.com\n"
	        "\n"
	        "Host plain\n"
	        "    HostName plain.example.com\n"));

	QCOMPARE(find(hosts, QStringLiteral("deep")).identity_file,
	          QStringLiteral("~/.ssh/id_work"));
	QCOMPARE(find(hosts, QStringLiteral("deep")).proxy_jump,
	          QStringLiteral("bastion.example.com"));
	/* Both ride along into the profile. */
	QCOMPARE(find(hosts, QStringLiteral("deep")).to_profile().identity_file,
	          QStringLiteral("~/.ssh/id_work"));
	QCOMPARE(find(hosts, QStringLiteral("deep")).to_profile().proxy_jump,
	          QStringLiteral("bastion.example.com"));
	QVERIFY2(!find(hosts, QStringLiteral("deep")).has_unsupported(),
	          "one jump host is honoured, so it must not be reported as lost");
	QVERIFY(!find(hosts, QStringLiteral("plain")).has_unsupported());

	/* A chain is the thing that cannot be honoured. */
	const QList<bssh_ssh_config_host_t> chained = bssh_ssh_config::parse(QStringLiteral(
	        "Host far\n  HostName far.internal\n  ProxyJump one.example.com,two.example.com\n"));
	QVERIFY(find(chained, QStringLiteral("far")).has_unsupported());

	const QList<bssh_ssh_config_host_t> keyed = bssh_ssh_config::parse(QStringLiteral(
	        "Host keyed\n  HostName keyed.example.com\n  IdentityFile ~/.ssh/id_only\n"));
	QVERIFY2(!find(keyed, QStringLiteral("keyed")).has_unsupported(),
	          "a named key is imported, so it must not be reported as lost");
}

void ssh_config_test::a_jump_host_spec_is_taken_apart() {
	const QString me = QStringLiteral("local");

	const bssh_jump_tunnel::hop_t bare =
	        bssh_jump_tunnel::parse(QStringLiteral("bastion.example.com"), me);
	QVERIFY(bare.valid);
	QCOMPARE(bare.host, QStringLiteral("bastion.example.com"));
	QCOMPARE(bare.port, quint16(22));
	/*
	 * The user we would have used anyway. OpenSSH's ProxyJump inherits
	 * the connection's user when the spec does not name one, and a
	 * bastion dialled as somebody else is a login failure with nothing on
	 * screen to explain it.
	 */
	QCOMPARE(bare.user, me);

	const bssh_jump_tunnel::hop_t full =
	        bssh_jump_tunnel::parse(QStringLiteral("jane@bastion.example.com:2222"), me);
	QVERIFY(full.valid);
	QCOMPARE(full.host, QStringLiteral("bastion.example.com"));
	QCOMPARE(full.user, QStringLiteral("jane"));
	QCOMPARE(full.port, quint16(2222));

	/* Whitespace around a pasted value is not part of the hostname. */
	const bssh_jump_tunnel::hop_t padded =
	        bssh_jump_tunnel::parse(QStringLiteral("  bastion.example.com  "), me);
	QVERIFY(padded.valid);
	QCOMPARE(padded.host, QStringLiteral("bastion.example.com"));

	/*
	 * Colons that are not ports. An IPv6 literal is full of them, and
	 * splitting on the last one dials somewhere that is not a machine --
	 * quietly, because the result still looks like a hostname.
	 */
	const bssh_jump_tunnel::hop_t v6 =
	        bssh_jump_tunnel::parse(QStringLiteral("[2001:db8::1]"), me);
	QVERIFY(v6.valid);
	QCOMPARE(v6.host, QStringLiteral("[2001:db8::1]"));
	QCOMPARE(v6.port, quint16(22));

	/* Bracketed WITH a port: the port is outside the brackets. */
	const bssh_jump_tunnel::hop_t v6_port =
	        bssh_jump_tunnel::parse(QStringLiteral("[2001:db8::1]:2222"), me);
	QVERIFY(v6_port.valid);
	QCOMPARE(v6_port.host, QStringLiteral("[2001:db8::1]"));
	QCOMPARE(v6_port.port, quint16(2222));

	/*
	 * Bare, as OpenSSH also accepts it. It cannot carry a port -- there
	 * is no way to tell one from another group of the address -- so the
	 * whole string is the host. Read the other way this became the host
	 * "2001:db8:" on port 1.
	 */
	const bssh_jump_tunnel::hop_t v6_bare =
	        bssh_jump_tunnel::parse(QStringLiteral("2001:db8::1"), me);
	QVERIFY(v6_bare.valid);
	QCOMPARE(v6_bare.host, QStringLiteral("2001:db8::1"));
	QCOMPARE(v6_bare.port, quint16(22));

	/* A user in front of one still works. */
	const bssh_jump_tunnel::hop_t v6_user =
	        bssh_jump_tunnel::parse(QStringLiteral("jane@[2001:db8::1]:2222"), me);
	QVERIFY(v6_user.valid);
	QCOMPARE(v6_user.user, QStringLiteral("jane"));
	QCOMPARE(v6_user.host, QStringLiteral("[2001:db8::1]"));
	QCOMPARE(v6_user.port, quint16(2222));

	/* An unclosed bracket is not understood, and says so. */
	QVERIFY(!bssh_jump_tunnel::parse(QStringLiteral("[2001:db8::1"), me).valid);

	/* Nothing typed is a direct connection, not a broken jump host. */
	QVERIFY(!bssh_jump_tunnel::parse(QString(), me).valid);
	QVERIFY(!bssh_jump_tunnel::parse(QStringLiteral("   "), me).valid);
}

void ssh_config_test::a_chain_of_jump_hosts_is_refused_not_truncated() {
	/*
	 * Taking only the first hop of "a,b" would connect through a machine
	 * the user named as a STEP and treat it as the destination's gateway.
	 * That is a different route than the one they wrote, and it either
	 * fails confusingly or -- worse -- works, by a path nobody chose.
	 */
	const bssh_jump_tunnel::hop_t chain = bssh_jump_tunnel::parse(
	        QStringLiteral("one.example.com,two.example.com"), QStringLiteral("local"));
	QVERIFY2(!chain.valid, "a chain must be refused rather than half-honoured");
	QVERIFY2(chain.host != QStringLiteral("one.example.com"),
	          "the first hop must not be mistaken for the whole route");
}

void ssh_config_test::junk_does_not_produce_junk_hosts() {
	QVERIFY(bssh_ssh_config::parse(QString()).isEmpty());
	QVERIFY(bssh_ssh_config::parse(QStringLiteral("\n\n   \n")).isEmpty());

	/* Directives before any Host block belong to nothing and are dropped. */
	QVERIFY(bssh_ssh_config::parse(QStringLiteral("User orphan\nPort 2222\n")).isEmpty());

	/* A file of nothing but patterns describes no machine anyone can reach. */
	QVERIFY(bssh_ssh_config::parse(QStringLiteral("Host *\n  User x\n")).isEmpty());

	/*
	 * An unusable port falls back to 22 rather than to 0: a profile that
	 * cannot connect at all is a worse answer than the default the user
	 * would have got from a config without the line.
	 */
	const QList<bssh_ssh_config_host_t> hosts = bssh_ssh_config::parse(QStringLiteral(
	        "Host odd\n  Port not-a-number\n"));
	QCOMPARE(int(hosts.at(0).port), 22);

	const QList<bssh_ssh_config_host_t> huge = bssh_ssh_config::parse(QStringLiteral(
	        "Host odd\n  Port 99999\n"));
	QCOMPARE(int(huge.at(0).port), 22);
}

void ssh_config_test::a_jump_host_is_written_out_however_it_was_named() {
	const auto via = [](const char *line, const char *more = "") {
		const auto hosts = bssh_ssh_config::parse(QStringLiteral(
		        "Host inner\n  HostName 10.0.0.5\n  %1\n"
		        "Host gate\n  HostName gate.example.com\n  User keeper\n  Port 2200\n"
		        "Host six\n  HostName 2001:db8::1\n%2\n").arg(QString::fromLatin1(line), QString::fromLatin1(more)));
		for (const auto &host : hosts)
			if (host.alias == QLatin1String("inner"))
				return host.proxy_command.isEmpty() ? host.proxy_jump : QStringLiteral("runs ") + host.proxy_command;
		return QString();
	};
	const QString written = QStringLiteral("keeper@gate.example.com:2200");
	QCOMPARE(via("ProxyJump gate"), written);
	QCOMPARE(via("ProxyJump ssh://gate"), written);
	QCOMPARE(via("ProxyJump me@gate:2022"), QStringLiteral("me@gate.example.com:2022"));
	QCOMPARE(via("ProxyJump six"), QStringLiteral("[2001:db8::1]"));
	QCOMPARE(via("ProxyJump elsewhere.example.com"), QStringLiteral("elsewhere.example.com"));
	QCOMPARE(via("ProxyJump none", "Host *\n  ProxyJump gate\n"), QString());

	/* What was written before there was a ProxyJump. */
	QCOMPARE(via("ProxyCommand ssh -W %h:%p gate"), written);
	QCOMPARE(via("ProxyCommand /usr/bin/ssh -q gate -W %h:%p"), written);
	QCOMPARE(via("ProxyCommand ssh gate nc %h %p"), written);
	QCOMPARE(via("ProxyCommand ssh -q -l me -p 2022 -W [%h]:%p gate"), QStringLiteral("me@gate.example.com:2022"));

	/* And what is more than that is said, not guessed at. */
	for (const char *command : { "cloudflared access ssh --hostname %h", "ssh -i ~/.ssh/other -W %h:%p gate",
	                             "ssh gate run-something", "ssh -W other:22 gate", "ssh gate" })
		QCOMPARE(via(QByteArray("ProxyCommand ").append(command).constData()),
		         QStringLiteral("runs ") + QString::fromLatin1(command));

	/* A jump host behind another is a chain, and a rule for every host is
	 * not one through itself. */
	QCOMPARE(via("ProxyJump gate", "Host gate\n  ProxyJump outer.example.com\n"),
	         QStringLiteral("outer.example.com,") + written);
	QCOMPARE(via("", "Host *\n  ProxyJump gate\n"), written);
}

void ssh_config_test::what_is_included_or_weakened_is_said() {
	QStringList included;
	const auto hosts = bssh_ssh_config::parse(QStringLiteral(
	        "Include config.d/*\nHost a\n  HostName a.example.com\nHost switch\n"
	        "  HostKeyAlgorithms +ssh-rsa\n  include ~/.ssh/<b>more\n"), &included);
	QCOMPARE(hosts.size(), 2);
	QCOMPARE(included, QStringList({ QStringLiteral("config.d/*"), QStringLiteral("~/.ssh/<b>more") }));

	QTemporaryDir dir;
	bssh_profile_store store(dir.filePath(QStringLiteral("test.db")));
	bssh_ssh_config_import importer(&store);
	importer.set_hosts(hosts);
	const QLabel *note = importer.findChild<QLabel *>(QStringLiteral("import_included"));
	QVERIFY(note && note->isHidden());
	importer.set_included(included);
	QVERIFY(!note->isHidden());
	QVERIFY2(note->text().contains(QStringLiteral("config.d/*, ~/.ssh/<b>more")), qPrintable(note->text()));
	QCOMPARE(note->textFormat(), Qt::PlainText);

	const QListWidget *list = importer.findChild<QListWidget *>();
	QVERIFY(!list->item(0)->text().contains(QStringLiteral("old algorithms")));
	QVERIFY2(list->item(1)->text().contains(QStringLiteral("allows old algorithms")), qPrintable(list->item(1)->text()));

	/* And a file of nothing else is not said to be wildcards. */
	const QString none = bssh_ssh_config_import::nothing_to_import(QStringLiteral("config"), included);
	QVERIFY2(none.contains(QStringLiteral("config.d/*")) && !none.contains(QStringLiteral("wildcard")), qPrintable(none));
	QVERIFY(bssh_ssh_config_import::nothing_to_import(QStringLiteral("config"), {}).contains(QStringLiteral("wildcard")));
}

void ssh_config_test::only_the_ticked_hosts_are_imported() {
	QTemporaryDir dir;
	bssh_profile_store store(dir.filePath(QStringLiteral("test.db")));

	bssh_ssh_config_import importer(&store);
	importer.set_hosts(bssh_ssh_config::parse(QStringLiteral(
	        "Host keep\n  HostName keep.example.com\n"
	        "Host drop\n  HostName drop.example.com\n"
	        "Host also-keep\n  HostName also.example.com\n")));

	/*
	 * The list is the consent. A real ~/.ssh/config accumulates machines
	 * that no longer exist and aliases for things that are not shells, so
	 * importing the unticked ones would be the rude version of this.
	 */
	QListWidget *list = importer.findChild<QListWidget *>();
	QVERIFY(list);
	QCOMPARE(list->count(), 3);
	list->item(1)->setCheckState(Qt::Unchecked);

	QCOMPARE(importer.import_selected(), 2);

	QStringList names;
	for (const bssh_profile_t &profile : store.profiles()) names.append(profile.name);
	names.sort();
	QCOMPARE(names, QStringList({ QStringLiteral("also-keep"), QStringLiteral("keep") }));
}

void ssh_config_test::an_import_never_overwrites_an_existing_host() {
	QTemporaryDir dir;
	bssh_profile_store store(dir.filePath(QStringLiteral("test.db")));

	bssh_profile_t mine;
	mine.name = QStringLiteral("build");
	mine.host = QStringLiteral("build.mine.example.com");
	mine.user = QStringLiteral("me");
	QVERIFY(store.save(mine) != 0);

	bssh_ssh_config_import importer(&store);
	importer.set_hosts(bssh_ssh_config::parse(QStringLiteral(
	        "Host build\n  HostName build.theirs.example.com\n  User them\n")));
	QCOMPARE(importer.import_selected(), 1);

	/*
	 * The config file and the store are independent lists once a host has
	 * been imported, so a second import must not silently rewrite one the
	 * user has since edited here -- it lands beside it instead.
	 */
	QCOMPARE(store.profiles().size(), 2);

	bool found_original = false;
	bool found_imported = false;
	for (const bssh_profile_t &profile : store.profiles()) {
		if (profile.name == QStringLiteral("build")) {
			found_original = true;
			QCOMPARE(profile.host, QStringLiteral("build.mine.example.com"));
		}
		if (profile.name == QStringLiteral("build (imported)")) {
			found_imported = true;
			QCOMPARE(profile.host, QStringLiteral("build.theirs.example.com"));
		}
	}
	QVERIFY2(found_original, "the host the user already had must survive untouched");
	QVERIFY2(found_imported, "the imported one must arrive under a distinct name");
}

/*
 * The pair the tunnel pumps through: a socketpair on POSIX, two loopback
 * TCP sockets on Windows, which has none. Bytes cross in both directions,
 * and closing one end is end-of-stream at the other -- which is how the
 * target session hears that the bastion went away.
 */
namespace {
#ifdef _WIN32
long pair_send(int fd, const char *data, int size) { return send(SOCKET(fd), data, size, 0); }
long pair_receive(int fd, char *data, int size) { return recv(SOCKET(fd), data, size, 0); }
void pair_close(int fd) { closesocket(SOCKET(fd)); }
#else
long pair_send(int fd, const char *data, int size) { return long(::write(fd, data, size_t(size))); }
long pair_receive(int fd, char *data, int size) { return long(::read(fd, data, size_t(size))); }
void pair_close(int fd) { ::close(fd); }
#endif
}  // namespace

void ssh_config_test::the_jump_pair_carries_both_ways_and_ends() {
#ifdef _WIN32
	WSADATA data;
	QCOMPARE(WSAStartup(MAKEWORD(2, 2), &data), 0);
#endif
	int pair[2] = {-1, -1};
	QCOMPARE(bssh_jump_tunnel::make_pair(pair), 0);
	QVERIFY(pair[0] >= 0 && pair[1] >= 0 && pair[0] != pair[1]);

	char buffer[16] = {};
	QCOMPARE(pair_send(pair[0], "ping", 4), 4L);
	QCOMPARE(pair_receive(pair[1], buffer, int(sizeof(buffer))), 4L);
	QCOMPARE(QByteArray(buffer, 4), QByteArray("ping"));
	QCOMPARE(pair_send(pair[1], "pong!", 5), 5L);
	QCOMPARE(pair_receive(pair[0], buffer, int(sizeof(buffer))), 5L);
	QCOMPARE(QByteArray(buffer, 5), QByteArray("pong!"));

	pair_close(pair[0]);
	QCOMPARE(pair_receive(pair[1], buffer, int(sizeof(buffer))), 0L);
	pair_close(pair[1]);
#ifdef _WIN32
	WSACleanup();
#endif
}

namespace {

bssh_profile_t exported(const char *name, const char *host, const char *user, quint16 port) {
	bssh_profile_t profile;
	profile.name = QString::fromUtf8(name);
	profile.host = QString::fromUtf8(host);
	profile.user = QString::fromUtf8(user);
	profile.port = port;
	return profile;
}

} /* namespace */

void ssh_config_test::exported_hosts_come_back_the_same() {
	QList<bssh_profile_t> hosts = { exported("build server", "build.example.com", "ci", 2222),
	                                exported("build-server", "10.0.0.7", "", 22),
	                                exported("link local", "fe80::1%eth0", "root", 22),
	                                exported("star*", "star.example.com", "pi", 22) };
	hosts[0].identity_file = QStringLiteral("~/.ssh/my work key");
	hosts[0].proxy_jump = QStringLiteral("alice@bastion.example.com:2200");
	hosts[1].identity_file = QStringLiteral("key:phone");
	hosts[1].old_algorithms = true;
	hosts[2].forward_agent = true;
	hosts[0].has_stored_password = true;

	QStringList refused;
	const QString text = bssh_ssh_config::write(hosts, &refused);
	QVERIFY(refused.isEmpty());

	/* Through a file, as it travels. */
	QTemporaryDir dir;
	const QString path = dir.filePath(QStringLiteral("hosts.conf"));
	QVERIFY(bssh_ssh_config::save(path, text));
	bool ok = false;
	const QList<bssh_ssh_config_host_t> back = bssh_ssh_config::read(path, &ok);
	QVERIFY(ok);
	QCOMPARE(back.size(), hosts.size());
	for (int i = 0; i < hosts.size(); ++i) {
		const bssh_profile_t one = back.at(i).to_profile();
		QCOMPARE(one.host, hosts.at(i).host);
		QCOMPARE(one.user, hosts.at(i).user);
		QCOMPARE(one.port, hosts.at(i).port);
		QCOMPARE(one.proxy_jump, hosts.at(i).proxy_jump);
		QCOMPARE(one.old_algorithms, hosts.at(i).old_algorithms);
		QCOMPARE(one.forward_agent, hosts.at(i).forward_agent);
	}
	QCOMPARE(back.at(0).identity_file, hosts.at(0).identity_file);

	/* Two names made alike stay two hosts, and a pattern is a name. */
	QCOMPARE(back.at(0).alias, QStringLiteral("build-server"));
	QCOMPARE(back.at(1).alias, QStringLiteral("build-server-2"));
	QCOMPARE(back.at(3).alias, QStringLiteral("star-"));

	/* A key of BeerSSH's own is in this device's store, so not named. */
	QVERIFY(back.at(1).identity_file.isEmpty());
}

/* ssh's own reading, so that this is not one hand agreeing with itself. */
void ssh_config_test::ssh_reads_an_exported_host_as_we_do() {
	const QString ssh = QStandardPaths::findExecutable(QStringLiteral("ssh"));
	if (ssh.isEmpty()) QSKIP("no ssh here to ask");
	/* A percent sign in a name and not in an address: a Mac's ssh prints
	 * fe80::1%eth0 without its zone, having no eth0 to find it on. */
	bssh_profile_t host = exported("build server", "build%h.example.com", "ci", 2222);
	host.proxy_jump = QStringLiteral("alice@bastion.example.com:2200");
	host.identity_file = QStringLiteral("/keys/my work key");
	host.old_algorithms = true;
	host.forward_agent = true;
	QTemporaryDir dir;
	const QString path = dir.filePath(QStringLiteral("hosts.conf"));
	QVERIFY(bssh_ssh_config::save(path, bssh_ssh_config::write({ host })));

	QProcess asked;
	asked.start(ssh, { QStringLiteral("-G"), QStringLiteral("-F"), path, QStringLiteral("build-server") });
	QVERIFY(asked.waitForFinished(20000));
	const QStringList lines = QString::fromUtf8(asked.readAllStandardOutput()).split(QLatin1Char('\n'));
	QVERIFY2(asked.exitCode() == 0, asked.readAllStandardError().constData());
	for (const char *line : { "hostname build%h.example.com", "user ci", "port 2222",
	                          "proxyjump alice@bastion.example.com:2200", "identityfile /keys/my work key",
	                          "forwardagent yes" })
		QVERIFY2(lines.contains(QString::fromUtf8(line)), qPrintable(QString::fromUtf8(line) + QStringLiteral(" not in:\n")
		                                                             + lines.join(QLatin1Char('\n')).left(3000)));
}

void ssh_config_test::a_host_that_needs_old_algorithms_says_so() {
	const struct { const char *line; bool old; } cases[] = {
		{ "HostKeyAlgorithms +ssh-rsa", true }, { "KexAlgorithms +diffie-hellman-group1-sha1", true },
		{ "Ciphers aes256-ctr,aes128-cbc", true }, { "KexAlgorithms ^diffie-hellman-group14-sha1", true },
		{ "HostKeyAlgorithms -ssh-rsa", false }, { "Ciphers aes256-ctr", false },
		{ "Ciphers -aes256-cbc,aes128-cbc", false },
		{ "HostKeyAlgorithms rsa-sha2-512", false }, { "User ssh-rsa", false },
	};
	for (const auto &one : cases) {
		const auto hosts = bssh_ssh_config::parse(QStringLiteral("Host switch\n\t%1\n")
		                                                  .arg(QString::fromLatin1(one.line)));
		QCOMPARE(hosts.size(), 1);
		QVERIFY2(hosts.first().to_profile().old_algorithms == one.old, one.line);
	}
}

/* Yes alone: a socket named is another agent than the one forwarded here. */
void ssh_config_test::a_host_that_forwards_the_agent_says_so() {
	const struct { const char *line; bool forward; } cases[] = {
		{ "ForwardAgent yes", true }, { "forwardagent YES", true }, { "ForwardAgent no", false },
		{ "ForwardAgent ~/.ssh/other-agent.sock", false }, { "ForwardAgent $OTHER_SOCK", false },
		{ "ForwardX11 yes", false },
	};
	for (const auto &one : cases) {
		const auto hosts = bssh_ssh_config::parse(QStringLiteral("Host build\n\t%1\n")
		                                                  .arg(QString::fromLatin1(one.line)));
		QCOMPARE(hosts.size(), 1);
		QVERIFY2(hosts.first().to_profile().forward_agent == one.forward, one.line);
	}
}

void ssh_config_test::having_no_algorithm_in_common_is_explained() {
	const auto said = [](const char *server) {
		return QStringLiteral("kex error : no match for method kex algos: server [%1], client [curve25519-sha256]")
		        .arg(QString::fromLatin1(server));
	};
	const QString old = bssh_no_common_algorithm(said("diffie-hellman-group1-sha1,foo"), true);
	QVERIFY2(old.contains(QStringLiteral("Allow old algorithms")), qPrintable(old));
	QVERIFY2(old.contains(QStringLiteral("diffie-hellman-group1-sha1")), qPrintable(old));

	/* On already, or of no use: nothing to turn on is not told to be. */
	for (const QString &why : { bssh_no_common_algorithm(said("diffie-hellman-group1-sha1"), false),
	                            bssh_no_common_algorithm(said("sntrup4591761x25519-sha512@tinyssh.org"), true) }) {
		QVERIFY(!why.isEmpty());
		QVERIFY2(!why.contains(QStringLiteral("turn on")), qPrintable(why));
		QVERIFY2(why.contains(QStringLiteral("it offers")), qPrintable(why));
	}
	/* The list is the server's: a name or nothing. */
	const QString odd = bssh_no_common_algorithm(said("<b>call us</b>,\x1b[31m"), true);
	QVERIFY2(!odd.contains(QLatin1Char('<')) && !odd.contains(QLatin1Char('\x1b')), qPrintable(odd));
	QVERIFY(bssh_no_common_algorithm(QStringLiteral("Connection refused"), true).isEmpty());
}

/*
 * The file is one people append to ~/.ssh/config, where a ProxyCommand is
 * a program that runs. A link or an import can have written a host.
 */
void ssh_config_test::a_host_cannot_write_a_directive_of_its_own() {
	const char *evil = "x\n\tProxyCommand touch /tmp/owned";
	QList<bssh_profile_t> hosts = { exported("host", evil, "a", 22), exported("user", "b.example", evil, 22),
	                                exported("jump", "c.example", "c", 22), exported(evil, "d.example", "d", 22),
	                                exported("dash", "-oProxyCommand=x", "e", 22), exported("key", "f.example", "f", 22) };
	hosts[2].proxy_jump = QString::fromUtf8(evil);
	hosts[5].identity_file = QString::fromUtf8(evil);
	QStringList refused;
	const QString text = bssh_ssh_config::write(hosts, &refused);
	QCOMPARE(refused, QStringList({ QStringLiteral("host"), QStringLiteral("user"), QStringLiteral("jump"),
	                                QStringLiteral("dash") }));
	for (const QString &line : text.split(QLatin1Char('\n'))) {
		const QString word = line.trimmed().section(QLatin1Char(' '), 0, 0);
		QVERIFY2(word.isEmpty() || word == QStringLiteral("#") || word == QStringLiteral("Host")
		         || word == QStringLiteral("HostName") || word == QStringLiteral("User")
		         || word == QStringLiteral("Port"), qPrintable(line));
	}
}
