#ifndef BSSH_MULTIPLEXER_H
#define BSSH_MULTIPLEXER_H

#include <QByteArray>
#include <QList>
#include <QMetaType>
#include <QString>
#include <QStringList>

/*
 * tmux and screen sessions offered on connect (project.md sec 10.2a).
 *
 * When a shell connects, the sessions already running there are listed on
 * the side -- a second SSH channel, or a local process -- and if there are
 * any, a drawer offers them. Nothing is shown when there are none.
 *
 * Choosing one replaces the tab's shell with a command that attaches to it
 * and leaves a login shell behind when detached (restart_shell() on the
 * transport). Nothing is typed into the terminal: once attached, whatever
 * runs there -- vim inside tmux -- would get the keystrokes instead. The
 * same command is the shell of every reconnect, and choosing another
 * replaces it again: the old client's terminal hangs up and it detaches.
 */

struct bssh_mux_session_t {
	enum kind_t { TMUX, SCREEN };

	kind_t kind = TMUX;

	/* tmux's session name, or screen's "pid.name" -- what attaching names. */
	QString name;

	/* "3 windows", or screen's own word for its state. For the menu. */
	QString detail;

	/* Somebody is attached to it already, here or elsewhere. */
	bool attached = false;

	/* The one this tab is showing; set by the session, not the listing. */
	bool current = false;

	/*
	 * One host further on (the holder, 2026-12-12): the arguments of the
	 * ssh the shell is running, that reach the host this one is on, and
	 * that host as ssh was given it. Empty for one on the shell's own host.
	 */
	QStringList via;
	QString host;

	bool operator==(const bssh_mux_session_t &other) const {
		return kind == other.kind && name == other.name && via == other.via;
	}
};

/* Carried by bssh_session::multiplexers_found(). */
Q_DECLARE_METATYPE(bssh_mux_session_t)

/*
 * The shell line that lists both, for an SSH exec request or a local
 * /bin/sh -c. Wrapped in sh -c for SSH, where the far end hands the line
 * to the account's own shell and that may be fish or csh: the listing
 * itself is POSIX, and only the wrapper has to read in every shell.
 */
QString bssh_mux_listing_script();
QString bssh_mux_listing_command();

/* The same without looking for an ssh the shell is in: the host's own. */
QString bssh_mux_here_command();

/* What that line printed, as sessions: tmux's first, in the order listed. */
QList<bssh_mux_session_t> bssh_mux_parse(const QByteArray &output);

/* Whether it ran at all: nothing listed is then none running, and otherwise
 * nothing known. */
bool bssh_mux_answered(const QByteArray &output);

/* A session's name as a person gave it: screen's without its pid. */
QString bssh_mux_plain_name(const bssh_mux_session_t &session);

/*
 * One host further on -- sec 10.2a, the holder, 2026-12-12: "when ssh
 * through multiple host we cannot use the mux feature". Over SSH the
 * listing command also reports what the shell's foreground ssh was run
 * with; these read it, and list that host's sessions through it.
 *
 * An onward ssh the listing can go through: the arguments to give it
 * again, and the host they name. Empty when the shell is running no ssh,
 * or one that a listing cannot repeat -- with a command of its own, a
 * forward alone (-N, -W) or a question (-G, -Q, -O, -V).
 */
struct bssh_mux_onward_t {
	QStringList args;
	QString host;
	/*
	 * That ssh's own SSH_AUTH_SOCK, when it has one: a listing beside the
	 * shell has no agent of its own, so a hop that logs in with a
	 * forwarded key listed nothing (the holder, 2026-12-25).
	 */
	QString agent;
	bool usable() const { return !host.isEmpty(); }
};
bssh_mux_onward_t bssh_mux_parse_onward(const QByteArray &output);
bssh_mux_onward_t bssh_mux_onward_from(const QStringList &argv);

/*
 * The listing run on the shell's host, through that ssh: no password
 * asked (BatchMode), a short connect, nothing read from the terminal.
 */
QString bssh_mux_onward_listing_command(const QStringList &via, const QString &agent = QString());

/*
 * The agent socket the listing found beside the shell's foreground ssh,
 * whether or not its arguments could be repeated; empty for none.
 */
QString bssh_mux_parse_agent(const QByteArray &output);

/*
 * The session a tab is attached to, as a line kept with the layout, so a
 * tab the app reopens attaches to it again (sec 10.2a); and read back,
 * false for a line that is not one.
 */
/*
 * Where a shell's title says it is: "user@host" of "user@host: ~/dir",
 * the shape bash, zsh and fish set by default on Debian, Fedora and
 * Arch. Empty for a title with no "@" before its colon, which says
 * nothing about a host.
 */
QString bssh_mux_title_place(const QString &title);

QString bssh_mux_saved(const bssh_mux_session_t &session);
bool bssh_mux_from_saved(const QString &line, bssh_mux_session_t *session);

/*
 * The line typed into the shell to attach to it. tmux's name is matched
 * exactly ("=name"), so "work" does not attach to "workshop".
 */
QString bssh_mux_attach_command(const bssh_mux_session_t &session);

/* How the drawer names it: "tmux  work  (3 windows, attached)". */
QString bssh_mux_label(const bssh_mux_session_t &session);

/*
 * The tab's command for showing it: attach, and once detached a login
 * shell, so detaching leaves a prompt rather than closing the tab. Local
 * runs it through /bin/sh; over SSH it is one string for the account's
 * shell, wrapped in sh -c like the listing.
 */
QString bssh_mux_switch_script(const bssh_mux_session_t &session);
QStringList bssh_mux_switch_command(const bssh_mux_session_t &session, bool local);

/*
 * A terminal of an ordered window (sec 8.1a): the session of that name
 * joined, or started where there is none, and nothing left behind when it
 * ends or is detached -- the terminal ends with it. The name is matched
 * whole: screen's own matching takes the start of one, so "work" would join
 * "workshop". Of the kinds allowed, screen comes first. Ends with
 * BSSH_MUX_NONE_HERE, having said so, where neither is installed.
 */
const int BSSH_MUX_NONE_HERE = 127;
QStringList bssh_mux_named_command(const QString &name, bool screen, bool tmux, bool local);

#endif /* BSSH_MULTIPLEXER_H */
