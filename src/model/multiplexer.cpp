#include "model/multiplexer.h"
#include "ssh/working_directory.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QStringList>

namespace {

/* Between tmux's lines and screen's, so neither can be read as the other. */
const char BSSH_MUX_SCREEN_MARK[] = "@@bssh-screen@@";

/* After screen's lines: what follows is the shell's onward ssh, if any. */
const char BSSH_MUX_ONWARD_MARK[] = "@@bssh-onward@@";

/* Single-quoted for the shell the line is typed into. */
QString quoted(const QString &word) {
	QString inner = word;
	inner.replace(QLatin1Char('\''), QStringLiteral("'\\''"));
	return QLatin1Char('\'') + inner + QLatin1Char('\'');
}

} /* namespace */

QString bssh_mux_listing_script() {
	/*
	 * tmux in a format of our own -- name, windows, attached clients, a
	 * literal tab between -- so nothing depends on the wording of its
	 * default listing, which has changed between releases. screen has no
	 * such option, so its own -ls is read below. Either one missing is
	 * silence on stderr and nothing on stdout, which reads as "none".
	 *
	 * -u, because an exec request's shell often has no UTF-8 locale --
	 * sshd sets none, and the phone sends no LANG -- and tmux then prints
	 * each tab of the format as "_": every line read as one field, and
	 * no tmux session was ever offered while screen's were (seen on the
	 * API 36 emulator, 2026-12-12). It also keeps a name outside ASCII
	 * whole, for the attach to name.
	 */
	return QStringLiteral("tmux -u list-sessions -F \"#{session_name}\t#{session_windows}\t"
	                      "#{session_attached}\" 2>/dev/null; echo %1; screen -ls 2>/dev/null")
	        .arg(QLatin1String(BSSH_MUX_SCREEN_MARK));
}

QString bssh_mux_listing_command() {
	/*
	 * And then the shell's foreground, found as the working-directory
	 * probe finds it (bssh_working_directory_probe, which says how): the
	 * session leader of a terminal whose environment holds our
	 * SSH_CONNECTION, and its terminal's foreground process group. When
	 * that is an ssh, its arguments, with unit separators between, for
	 * bssh_mux_parse_onward. Nothing without /proc or SSH_CONNECTION --
	 * a local shell has neither of ours.
	 */
	static const char *const onward[] = {
		"echo %1",
		"[ -d /proc/self ] || exit 0",
		"c=$SSH_CONNECTION",
		"[ -n \"$c\" ] || exit 0",
	};
	QStringList script{ bssh_mux_listing_script() };
	for (const char *step : onward) script << QString::fromLatin1(step);
	script << bssh_shell_leader_search(QStringLiteral(
	        "f=/proc/$6; "
	        "[ \"$(cat \"$f/comm\" 2>/dev/null)\" = ssh ] || exit 0; "
	        "printf \"onward\\t\"; tr \"\\000\" \"\\037\" < \"$f/cmdline\"; echo; "
	        "a=$(tr \"\\000\" \"\\n\" < \"$f/environ\" 2>/dev/null | sed -n \"s/^SSH_AUTH_SOCK=//p\"); "
	        "[ -z \"$a\" ] || printf \"agent\\t%s\\n\" \"$a\""));
	script[1] = script.at(1).arg(QLatin1String(BSSH_MUX_ONWARD_MARK));
	return QStringLiteral("sh -c ") + quoted(script.join(QStringLiteral("; ")));
}

bssh_mux_onward_t bssh_mux_onward_from(const QStringList &argv) {
	bssh_mux_onward_t none;
	if (argv.isEmpty() || argv.first().section(QLatin1Char('/'), -1) != QLatin1String("ssh")) return none;

	/* ssh's options that take a value, as OpenSSH 9 documents them. */
	const QString valued = QStringLiteral("BbcDEeFIiJLlmOoPpQRSWw");
	/* Ones that make it anything but a login a listing could repeat. */
	const QString refused = QStringLiteral("GNOQVWfs");
	/* Ones the listing sets its own way: no terminal, no input. */
	const QString dropped = QStringLiteral("tTn");

	bssh_mux_onward_t found;
	for (int i = 1; i < argv.size(); ++i) {
		const QString word = argv.at(i);
		if (!found.host.isEmpty()) return none;  /* a command after the host */
		if (word == QLatin1String("--")) {
			if (i + 1 >= argv.size() || i + 2 < argv.size()) return none;
			found.host = argv.at(i + 1);
			found.args << argv.at(i + 1);
			break;
		}
		if (!word.startsWith(QLatin1Char('-')) || word.size() < 2) {
			found.host = word;
			found.args << word;
			continue;
		}
		QString kept = QStringLiteral("-");
		for (int j = 1; j < word.size(); ++j) {
			const QChar letter = word.at(j);
			if (refused.contains(letter)) return none;
			if (valued.contains(letter)) {
				QString value = word.mid(j + 1);
				if (value.isEmpty()) {
					if (++i >= argv.size()) return none;
					value = argv.at(i);
				}
				if (kept.size() > 1) found.args << kept;
				kept = QStringLiteral("-");
				found.args << QStringLiteral("-") + letter << value;
				break;
			}
			if (!dropped.contains(letter)) kept += letter;
		}
		if (kept.size() > 1) found.args << kept;
	}
	return found.host.isEmpty() ? none : found;
}

bssh_mux_onward_t bssh_mux_parse_onward(const QByteArray &output) {
	bool after = false;
	for (QByteArray line : output.split('\n')) {
		if (line.endsWith('\r')) line.chop(1);
		if (line.trimmed() == BSSH_MUX_ONWARD_MARK) {
			after = true;
			continue;
		}
		if (!after || !line.startsWith("onward\t")) continue;
		QStringList argv = QString::fromUtf8(line.mid(7)).split(QChar(0x1f));
		while (!argv.isEmpty() && argv.last().isEmpty()) argv.removeLast();
		return bssh_mux_onward_from(argv);
	}
	return {};
}

QString bssh_mux_parse_agent(const QByteArray &output) {
	bool after = false;
	for (QByteArray line : output.split('\n')) {
		if (line.endsWith('\r')) line.chop(1);
		if (line.trimmed() == BSSH_MUX_ONWARD_MARK) after = true;
		else if (after && line.startsWith("agent\t")) return QString::fromUtf8(line.mid(6));
	}
	return {};
}

QString bssh_mux_onward_listing_command(const QStringList &via, const QString &agent) {
	QStringList words;
	if (!agent.isEmpty()) words << QStringLiteral("SSH_AUTH_SOCK=") + quoted(agent);
	words << QStringLiteral("ssh") << QStringLiteral("-o") << QStringLiteral("BatchMode=yes")
	      << QStringLiteral("-o") << QStringLiteral("ConnectTimeout=4")
	      << QStringLiteral("-T") << QStringLiteral("-n");
	for (const QString &arg : via) words << quoted(arg);
	words << quoted(QStringLiteral("sh -c ") + quoted(bssh_mux_listing_script()));
	return QStringLiteral("sh -c ") + quoted(words.join(QLatin1Char(' ')));
}

QString bssh_mux_here_command() {
	return QStringLiteral("sh -c ") + quoted(bssh_mux_listing_script());
}

bool bssh_mux_answered(const QByteArray &output) {
	for (const QByteArray &line : output.split('\n'))
		if (line.trimmed() == BSSH_MUX_SCREEN_MARK) return true;
	return false;
}

QString bssh_mux_plain_name(const bssh_mux_session_t &session) {
	return session.kind == bssh_mux_session_t::SCREEN ? session.name.section(QLatin1Char('.'), 1) : session.name;
}

QList<bssh_mux_session_t> bssh_mux_parse(const QByteArray &output) {
	QList<bssh_mux_session_t> sessions;
	bool in_screen = false;

	const QStringList lines = QString::fromUtf8(output).split(QLatin1Char('\n'));
	for (QString line : lines) {
		if (line.endsWith(QLatin1Char('\r'))) line.chop(1);
		if (line.trimmed() == QLatin1String(BSSH_MUX_ONWARD_MARK)) break;
		if (line.trimmed() == QLatin1String(BSSH_MUX_SCREEN_MARK)) {
			in_screen = true;
			continue;
		}

		if (!in_screen) {
			/* name, windows, attached clients -- exactly three fields. */
			const QStringList fields = line.split(QLatin1Char('\t'));
			if (fields.size() != 3 || fields.at(0).isEmpty()) continue;
			bool windows_ok = false;
			bool attached_ok = false;
			const int windows = fields.at(1).toInt(&windows_ok);
			const int attached = fields.at(2).toInt(&attached_ok);
			if (!windows_ok || !attached_ok) continue;

			bssh_mux_session_t session;
			session.kind = bssh_mux_session_t::TMUX;
			session.name = fields.at(0);
			session.detail = windows == 1 ? QStringLiteral("1 window")
			                              : QStringLiteral("%1 windows").arg(windows);
			session.attached = attached > 0;
			sessions.append(session);
			continue;
		}

		/*
		 * screen -ls: one tab-indented line per session, "pid.name", then
		 * an optional date, then the state in parentheses --
		 *   "\t12345.work\t(10/23/2026 09:17:00 AM)\t(Detached)"
		 * The heading and the "N Sockets in ..." footer are not indented.
		 */
		if (!line.startsWith(QLatin1Char('\t'))) continue;
		QStringList fields = line.split(QLatin1Char('\t'), Qt::SkipEmptyParts);
		if (fields.isEmpty()) continue;

		const QString id = fields.first().trimmed();
		const int dot = id.indexOf(QLatin1Char('.'));
		bool pid_ok = false;
		if (dot <= 0) continue;
		id.left(dot).toLongLong(&pid_ok);
		if (!pid_ok) continue;

		QString state = fields.last().trimmed();
		if (state.startsWith(QLatin1Char('(')) && state.endsWith(QLatin1Char(')')))
			state = state.mid(1, state.size() - 2);

		bssh_mux_session_t session;
		session.kind = bssh_mux_session_t::SCREEN;
		session.name = id;
		session.detail = state;
		session.attached = state.contains(QLatin1String("Attached"), Qt::CaseInsensitive);
		sessions.append(session);
	}
	return sessions;
}

QString bssh_mux_attach_command(const bssh_mux_session_t &session) {
	/*
	 * -u for the same reason as the listing's: the terminal is UTF-8
	 * whatever locale the server's shell has, and without it tmux draws
	 * every character outside ASCII as "_".
	 */
	if (session.kind == bssh_mux_session_t::TMUX)
		return QStringLiteral("tmux -u attach -t ") + quoted(QLatin1Char('=') + session.name);

	/*
	 * -x joins a session even while it is attached elsewhere, which is
	 * what coming back after a dropped connection needs: the old one may
	 * not have noticed it is gone yet.
	 */
	return QStringLiteral("screen -x ") + quoted(session.name);
}

QString bssh_mux_label(const bssh_mux_session_t &session) {
	const QString kind = session.kind == bssh_mux_session_t::TMUX ? QStringLiteral("tmux")
	                                                               : QStringLiteral("screen");
	QString detail = session.detail;
	if (session.kind == bssh_mux_session_t::TMUX && session.attached)
		detail += QStringLiteral(", attached");
	QString label = detail.isEmpty() ? QStringLiteral("%1  %2").arg(kind, session.name)
	                                 : QStringLiteral("%1  %2  (%3)").arg(kind, session.name, detail);
	if (!session.via.isEmpty()) label += QStringLiteral("  on %1").arg(session.host);
	return label;
}

QString bssh_mux_switch_script(const bssh_mux_session_t &session) {
	const QString shell = QStringLiteral("; exec \"${SHELL:-/bin/sh}\" -l");
	if (session.via.isEmpty()) return bssh_mux_attach_command(session) + shell;

	/*
	 * One host on: the same ssh again, with a terminal, attaching there and
	 * leaving a login shell there once detached -- and when that ends, one
	 * here, as the tab had before. The ssh the shell was running ends with
	 * the shell it ran in: the ugly half the holder accepted ("even if
	 * ugly"), since typing into it would reach whatever runs there instead.
	 */
	QStringList words{ QStringLiteral("ssh"), QStringLiteral("-t") };
	for (const QString &arg : session.via) words << quoted(arg);
	words << quoted(QStringLiteral("sh -c ") + quoted(bssh_mux_attach_command(session) + shell));
	return words.join(QLatin1Char(' ')) + shell;
}

QStringList bssh_mux_switch_command(const bssh_mux_session_t &session, bool local) {
	const QString script = bssh_mux_switch_script(session);
	if (local) return { QStringLiteral("/bin/sh"), QStringLiteral("-c"), script };
	return { QStringLiteral("sh -c ") + quoted(script) };
}

QStringList bssh_mux_named_command(const QString &name, bool screen, bool tmux, bool local) {
	/* Not from inside the one BeerSSH itself was started in: screen refuses. */
	QStringList script{ QStringLiteral("unset STY TMUX TMUX_PANE"), QStringLiteral("n=") + quoted(name) };
	if (screen) {
		script << QStringLiteral(
		        "i=$(screen -ls 2>/dev/null | n=\"$n\" awk '/^\\t/ && !/Dead/ "
		        "{ d = index($1, \".\"); if (substr($1, d + 1) == ENVIRON[\"n\"]) { print $1; exit } }')")
		       << QStringLiteral("[ -z \"$i\" ] || exec screen -U -x \"$i\"");
	}
	if (tmux) {
		script << QStringLiteral("! tmux has-session -t \"=$n\" 2>/dev/null || exec tmux -u attach -t \"=$n\"");
	}
	if (screen) script << QStringLiteral("! command -v screen >/dev/null || exec screen -U -S \"$n\"");
	if (tmux) script << QStringLiteral("! command -v tmux >/dev/null || exec tmux -u new-session -s \"$n\"");
	script << QStringLiteral("echo \"%1\"; exit %2")
	                  .arg(screen && tmux ? QStringLiteral("Neither screen nor tmux is installed here.")
	                       : screen       ? QStringLiteral("screen is not installed here.")
	                                      : QStringLiteral("tmux is not installed here."))
	                  .arg(BSSH_MUX_NONE_HERE);

	const QString text = script.join(QStringLiteral("; "));
	if (local) return { QStringLiteral("/bin/sh"), QStringLiteral("-c"), text };
	return { QStringLiteral("sh -c ") + quoted(text) };
}

QString bssh_mux_title_place(const QString &title) {
	const QString place = title.section(QLatin1Char(':'), 0, 0).trimmed();
	return place.contains(QLatin1Char('@')) && !place.contains(QLatin1Char(' ')) ? place : QString();
}

QString bssh_mux_saved(const bssh_mux_session_t &session) {
	if (session.name.isEmpty()) return {};
	const QString kind = session.kind == bssh_mux_session_t::SCREEN ? QStringLiteral("screen")
	                                                                 : QStringLiteral("tmux");
	QJsonObject saved{ { QStringLiteral("kind"), kind }, { QStringLiteral("name"), session.name } };
	if (!session.via.isEmpty()) {
		saved.insert(QStringLiteral("via"), QJsonArray::fromStringList(session.via));
		saved.insert(QStringLiteral("host"), session.host);
	}
	return QString::fromUtf8(QJsonDocument(saved).toJson(QJsonDocument::Compact));
}

bool bssh_mux_from_saved(const QString &line, bssh_mux_session_t *session) {
	const QJsonObject saved = QJsonDocument::fromJson(line.toUtf8()).object();
	const QString kind = saved.value(QStringLiteral("kind")).toString();
	const QString name = saved.value(QStringLiteral("name")).toString();
	if (name.isEmpty() || (kind != QLatin1String("tmux") && kind != QLatin1String("screen"))) return false;

	bssh_mux_session_t found;
	found.kind = kind == QLatin1String("screen") ? bssh_mux_session_t::SCREEN : bssh_mux_session_t::TMUX;
	found.name = name;
	for (const QJsonValue &arg : saved.value(QStringLiteral("via")).toArray()) found.via << arg.toString();
	found.host = saved.value(QStringLiteral("host")).toString();
	if (!found.via.isEmpty() && found.host.isEmpty()) return false;
	*session = found;
	return true;
}
