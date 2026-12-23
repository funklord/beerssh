/*
 * beersshd on the desktop: the same server the Android app runs, from a
 * command line (project.md sec 19). It exists so the server can be built,
 * tested and debugged in the loop every other feature is, before any of
 * it reaches a phone.
 */

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QSocketNotifier>
#include <QStandardPaths>
#include <QTextStream>

#include <csignal>
#include <fcntl.h>
#include "posix_compat.h"
#include <termios.h>
#include <unistd.h>

#include "sshd/fuzznet_node.h"
#include "sshd/fuzznet_pair.h"
#include "sshd/reverse.h"
#include "sshd/sshd.h"

namespace {

int g_signal_pipe[2] = {-1, -1};

void on_signal(int) {
	const char byte = 0;
	(void)!::write(g_signal_pipe[1], &byte, 1);
}

/*
 * The options, once: --help and the manual page are both written from this
 * table, the way beerssh's are from its own (command_line.cpp), so the page
 * cannot document a flag the program does not take. The parsing below
 * matches on the same names.
 */
struct sshd_option_t {
	const char *name;
	const char *value;
	const char *help;
};

const sshd_option_t SSHD_OPTIONS[] = {
	{ "root", "DIR", "The folder served as /. Required: there is no default, because "
	                 "serving the current directory when the flag is forgotten is how "
	                 "a home directory ends up on the network." },
	{ "port", "N", "The port to listen on; 8022 by default, and 0 picks a free one." },
	{ "bind", "ADDRESS", "The address to listen on; 0.0.0.0 by default." },
	{ "host-key", "FILE", "The server's ed25519 host key, created if missing; by default "
	                      "host_ed25519_key in ~/.config/beersshd." },
	{ "authorized-keys", "FILE", "The keys allowed in, in OpenSSH's format, re-read at "
	                             "every login; by default authorized_keys in "
	                             "~/.config/beersshd." },
	{ "password-file", "FILE", "Where the password's hash is kept, re-read at every "
	                           "login; by default password in ~/.config/beersshd." },
	{ "sessions", nullptr, "Also run beerssh-session, installed beside this program, for "
	                       "a login that asks: a terminal session that survives a dropped "
	                       "connection, as the BeerSSH app offers. That is a shell as this "
	                       "user, outside the served folder, so it is off unless asked for." },
	{ "reverse", "USER@HOST[:PORT]", "Also keep a way in from home: log in to the ssh server "
	                                 "HOST, port 22 unless PORT says another, and have it "
	                                 "listen on its loopback at --reverse-port for this "
	                                 "server, as ssh -R does, dialling again whenever the "
	                                 "link drops. A login there to localhost at that port is "
	                                 "a login here, with this server's keys. HOST's first key "
	                                 "is kept and a changed one refused." },
	{ "reverse-port", "N", "The port HOST listens on for --reverse; 2201 by default." },
	{ "reverse-key", "FILE", "This end's ed25519 key for --reverse, created if missing; by "
	                         "default reverse_ed25519_key in ~/.config/beersshd. The line to "
	                         "put in USER's authorized_keys at HOST is printed at start, "
	                         "limited to listening on that one port." },
	{ "reverse-known-hosts", "FILE", "Where HOST's key is kept for --reverse; by default "
	                                 "reverse_known_hosts in ~/.config/beersshd." },
	{ "set-password", nullptr, "Read a password from standard input, without echoing "
	                           "it at a terminal, and store its salted hash; an empty "
	                           "line removes the password. Serves nothing." },
#ifdef BSSH_FUZZNET
	{ "fuzznet", "OPTIONS...", "Run as a fuzznet host instead, and nothing else: every "
	                           "option after it is fuzznetd's, --fuzznet-dir=DIR, "
	                           "--new-root, --pair=CARD and the rest, as fuzznetd "
	                           "--help lists them -- and --sessions, which carries "
	                           "BeerSSH's sessions to paired hosts as --sessions does "
	                           "over SSH. Serves UDP port 8022 unless --udp-port=N says "
	                           "another. Only as the first option." },
#endif
#ifdef BSSH_FUZZNET
	{ "fuzznet-pair", "OPTIONS...", "Pair a device for BeerSSH to the fuzznet host whose "
	                                "store --fuzznet-dir=DIR names -- fuzznet's default "
	                                "store where none is -- and print its device "
	                                "image, for the host editor's Device field; OPTIONS as "
	                                "for --fuzznet. It is the device's keys: hand it over as "
	                                "you would a private key. Only as the first option." },
#endif
	{ "version", nullptr, "Print the version and exit." },
	{ "help", nullptr, "Print a summary of the options and exit." },
	{ "man", nullptr, "Write this manual page to standard output and exit." },
};

void usage(QTextStream &out) {
	out << "usage: beersshd --root DIR [--port N] [--bind ADDRESS]\n"
	       "                [--host-key FILE] [--authorized-keys FILE]\n"
	       "                [--password-file FILE] [--sessions]\n"
	       "                [--reverse USER@HOST[:PORT] [--reverse-port N]]\n"
	       "       beersshd --set-password [--password-file FILE]\n"
	       "\n"
	       "Serves DIR over SFTP, and nothing else, to the keys in the\n"
	       "authorized keys file and to the password, if one is set.\n"
	       "Modern scp works; scp -O does not. With --sessions, also\n"
	       "BeerSSH's sessions that survive a dropped connection.\n"
	       "\n";
	for (const sshd_option_t &option : SSHD_OPTIONS) {
		QString head = QStringLiteral("--") + QLatin1String(option.name);
		if (option.value) head += QLatin1Char(' ') + QLatin1String(option.value);
		/* The first sentence of the help, which is the summary. */
		QString summary = QString::fromLatin1(option.help);
		const int stop = summary.indexOf(QStringLiteral(". "));
		if (stop > 0) summary.truncate(stop);
		else if (summary.endsWith(QLatin1Char('.'))) summary.chop(1);
		out << "  " << head.leftJustified(23) << ' ' << summary << "\n";
	}
}

/* Text for roff: a backslash escaped, and a leading dot or quote kept from
 * being read as a request. */
QString roff(const QString &text) {
	QString escaped = text;
	escaped.replace(QLatin1Char('\\'), QStringLiteral("\\e"));
	if (escaped.startsWith(QLatin1Char('.')) || escaped.startsWith(QLatin1Char('\'')))
		escaped.prepend(QStringLiteral("\\&"));
	return escaped;
}

void man_page(QTextStream &out) {
	out << ".TH BEERSSHD 1 \"\" \"beersshd " << BSSH_VERSION_STRING << "\" \"User Commands\"\n"
	       ".SH NAME\n"
	       "beersshd \\- serve one folder over SFTP, and nothing else\n"
	       ".SH SYNOPSIS\n"
	       ".B beersshd\n"
	       ".B \\-\\-root\n"
	       ".I DIR\n"
	       ".RI [ options ]\n"
	       ".br\n"
	       ".B beersshd \\-\\-set\\-password\n"
	       ".RB [ \\-\\-password\\-file\n"
	       ".IR FILE ]\n"
	       ".SH DESCRIPTION\n"
	    << roff(QStringLiteral(
	               "beersshd serves one folder over SFTP to the keys in its authorized "
	               "keys file and, once one is set, to a password. It runs no shell and "
	               "no commands, forwards nothing, and keeps every path inside the "
	               "folder -- unless started with --sessions, below. Modern scp "
	               "works, being SFTP underneath; scp -O, the old "
	               "protocol, does not.")) << "\n.PP\n"
	    << roff(QStringLiteral(
	               "The same server runs on Android as an app of its own. It writes a "
	               "line to standard output for each login and each refusal, and "
	               "SIGINT and SIGTERM stop it cleanly.")) << "\n"
	       ".SH OPTIONS\n";
	for (const sshd_option_t &option : SSHD_OPTIONS) {
		const QString name = QString::fromLatin1(option.name).replace(
		        QLatin1Char('-'), QStringLiteral("\\-"));
		if (option.value)
			out << ".TP\n.BI \"\\-\\-" << name << " \" " << option.value << "\n";
		else
			out << ".TP\n.B \\-\\-" << name << "\n";
		out << roff(QString::fromLatin1(option.help)) << "\n";
	}
	out << ".SH FILES\n"
	       ".TP\n.I ~/.config/beersshd/\n"
	    << roff(QStringLiteral("The host key, the authorized keys and the password's hash, "
	                           "unless the options above name others.")) << "\n"
	       ".SH SEE ALSO\n"
	       ".BR beerssh (1),\n"
	       ".BR sftp (1)\n";
}

} /* namespace */

int main(int argc, char *argv[]) {
#ifdef BSSH_FUZZNET
	/* Before Qt: fuzznet's node owns the process, its loop and its signals. */
	if (argc > 1 && qstrcmp(argv[1], "--fuzznet") == 0) return bssh_fuzznet_main(argc, argv);
#endif
	QCoreApplication app(argc, argv);
	QCoreApplication::setApplicationName(QStringLiteral("beersshd"));

	QTextStream out(stdout);
	QTextStream err(stderr);

#ifdef BSSH_FUZZNET
	/* A device for BeerSSH, paired in one step: the image is all that is printed. */
	if (argc > 1 && qstrcmp(argv[1], "--fuzznet-pair") == 0) {
		QString why;
		const QString image = bssh_fuzznet_pair(QCoreApplication::applicationFilePath(),
		                                        app.arguments().mid(2), &why);
		if (image.isEmpty()) {
			err << "beersshd: " << why << "\n";
			return 1;
		}
		out << image << "\n";
		return 0;
	}
#endif

	const QString config_dir =
	        QStandardPaths::writableLocation(QStandardPaths::GenericConfigLocation)
	        + QStringLiteral("/beersshd");

	bssh_sshd_config_t config;
	config.host_key_path = config_dir + QStringLiteral("/host_ed25519_key");
	config.authorized_keys_path = config_dir + QStringLiteral("/authorized_keys");
	config.password_path = config_dir + QStringLiteral("/password");
	bool set_password = false;

	bssh_sshd_reverse_config_t reverse;
	reverse.key_path = config_dir + QStringLiteral("/reverse_ed25519_key");
	reverse.known_hosts_path = config_dir + QStringLiteral("/reverse_known_hosts");
	reverse.listen_port = 2201;

	const QStringList args = app.arguments().mid(1);
	for (int i = 0; i < args.size(); ++i) {
		const QString &arg = args.at(i);
		const bool has_value = i + 1 < args.size();

		if (arg == QStringLiteral("--version")) {
			out << "beersshd " << BSSH_VERSION_STRING << "\n"
			    << "Copyright (C) 2026 Nabeel Sowan <nabeel@vibes.se>\n";
			return 0;
		} else if (arg == QStringLiteral("--help") || arg == QStringLiteral("-h")) {
			usage(out);
			return 0;
		} else if (arg == QStringLiteral("--man")) {
			man_page(out);
			return 0;
		} else if (arg == QStringLiteral("--root") && has_value) {
			config.root = QFile::encodeName(args.at(++i));
		} else if (arg == QStringLiteral("--port") && has_value) {
			bool ok = false;
			config.port = args.at(++i).toInt(&ok);
			if (!ok || config.port < 0 || config.port > 65535) {
				err << "beersshd: not a port: " << args.at(i) << "\n";
				return 2;
			}
		} else if (arg == QStringLiteral("--bind") && has_value) {
			config.bind_address = args.at(++i).toLatin1();
		} else if (arg == QStringLiteral("--host-key") && has_value) {
			config.host_key_path = args.at(++i);
		} else if (arg == QStringLiteral("--authorized-keys") && has_value) {
			config.authorized_keys_path = args.at(++i);
		} else if (arg == QStringLiteral("--password-file") && has_value) {
			config.password_path = args.at(++i);
		} else if (arg == QStringLiteral("--sessions")) {
			config.session_helper = QFile::encodeName(QCoreApplication::applicationDirPath()
			                                          + QStringLiteral("/beerssh-session"));
		} else if (arg == QStringLiteral("--reverse") && has_value) {
			const QString where = args.at(++i);
			const int at = where.indexOf(QLatin1Char('@'));
			const int colon = where.lastIndexOf(QLatin1Char(':'));
			bool ok = at > 0 && at + 1 < where.size();
			reverse.user = where.left(at).toUtf8();
			reverse.host = where.mid(at + 1, colon > at ? colon - at - 1 : -1).toUtf8();
			if (colon > at) reverse.port = where.mid(colon + 1).toInt(&ok);
			if (!ok || reverse.host.isEmpty() || reverse.port <= 0 || reverse.port > 65535) {
				err << "beersshd: not USER@HOST[:PORT]: " << where << "\n";
				return 2;
			}
		} else if (arg == QStringLiteral("--reverse-port") && has_value) {
			bool ok = false;
			reverse.listen_port = args.at(++i).toInt(&ok);
			if (!ok || reverse.listen_port <= 0 || reverse.listen_port > 65535) {
				err << "beersshd: not a port: " << args.at(i) << "\n";
				return 2;
			}
		} else if (arg == QStringLiteral("--reverse-key") && has_value) {
			reverse.key_path = args.at(++i);
		} else if (arg == QStringLiteral("--reverse-known-hosts") && has_value) {
			reverse.known_hosts_path = args.at(++i);
		} else if (arg == QStringLiteral("--set-password")) {
			set_password = true;
		} else {
			usage(err);
			return 2;
		}
	}

	/*
	 * One line from standard input, hashed and stored; nothing echoed, and
	 * nothing served. A terminal is the person typing, so they are asked.
	 */
	if (set_password) {
		termios was {};
		const bool typed = ::isatty(STDIN_FILENO) && ::tcgetattr(STDIN_FILENO, &was) == 0;
		if (typed) {
			err << "password (empty to remove): " << Qt::flush;
			termios quiet = was;
			quiet.c_lflag &= ~tcflag_t(ECHO);
			::tcsetattr(STDIN_FILENO, TCSAFLUSH, &quiet);
		}
		QTextStream in(stdin);
		const QString password = in.readLine();
		if (typed) {
			::tcsetattr(STDIN_FILENO, TCSAFLUSH, &was);
			err << "\n" << Qt::flush;
		}
		QDir().mkpath(QFileInfo(config.password_path).absolutePath());
		QString error;
		if (!bssh_sshd::set_password(config.password_path, password, &error)) {
			err << "beersshd: " << error << "\n";
			return 1;
		}
		out << (password.isEmpty() ? "password removed\n" : "password set\n");
		return 0;
	}

	/*
	 * No default root. Serving the current directory when the flag is
	 * forgotten is how a home directory ends up on the network.
	 */
	if (config.root.isEmpty()) {
		usage(err);
		return 2;
	}

	if (!config.session_helper.isEmpty()
	    && !QFileInfo(QFile::decodeName(config.session_helper)).isExecutable()) {
		err << "beersshd: --sessions needs " << QFile::decodeName(config.session_helper)
		    << ", which is not there.\n";
		return 1;
	}

	if (!QFile::exists(config.authorized_keys_path)
	    && !bssh_sshd::has_password(config.password_path)) {
		err << "beersshd: " << config.authorized_keys_path
		    << " does not exist and no password is set, so nobody can log in.\n";
	}

	bssh_sshd server;
	QObject::connect(&server, &bssh_sshd::logged, &app, [&out](const QString &line) {
		out << line << "\n";
		out.flush();
	});

	QString error;
	if (!server.start(config, &error)) {
		err << "beersshd: " << error << "\n";
		return 1;
	}

	out << "serving " << QFile::decodeName(config.root) << " on port " << server.port() << "\n"
	    << "host key " << server.host_key_fingerprint() << "\n";
	out.flush();

	bssh_sshd_reverse link;
	QObject::connect(&link, &bssh_sshd_reverse::logged, &app, [&out](const QString &line) {
		out << line << "\n";
		out.flush();
	});
	if (!reverse.host.isEmpty()) {
		if (!link.start(reverse, &server, &error)) {
			err << "beersshd: " << error << "\n";
			server.stop();
			return 1;
		}
		out << "reverse link to " << QString::fromUtf8(reverse.user) << "@"
		    << QString::fromUtf8(reverse.host) << ", its authorized_keys line:\n"
		    << link.authorized_line() << "\n";
		out.flush();
	}

	/* SIGINT and SIGTERM stop the server cleanly, through the event loop. */
	if (bssh_pipe_cloexec(g_signal_pipe) == 0) {
		auto *notifier = new QSocketNotifier(g_signal_pipe[0], QSocketNotifier::Read, &app);
		QObject::connect(notifier, &QSocketNotifier::activated, &app, &QCoreApplication::quit);
		std::signal(SIGINT, on_signal);
		std::signal(SIGTERM, on_signal);
	}

	const int rc = app.exec();
	link.stop();
	server.stop();
	return rc;
}
