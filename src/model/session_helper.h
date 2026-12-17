#ifndef BSSH_SESSION_HELPER_H
#define BSSH_SESSION_HELPER_H

#include <QByteArray>
#include <QString>

/*
 * beerssh-session put on a server that has none (project.md sec 5.6, *The
 * helper on a plain sshd host*), over a connection already up: what keeps a
 * shell across a drop, on a host whose administrator has installed nothing.
 *
 * Three steps, each beside the shell and never typed into it. The host is
 * asked what it is and makes a directory of its own for the copy; the copy
 * goes by SFTP; and the host runs it once, to show that it runs there,
 * before it takes the name it will be started by.
 */

/* The helper for a machine, as uname -s and -m name one, to be copied from
 * here; empty when this build carries none for it. */
QString bssh_session_helper_for(const QString &system, const QString &machine);

/* Looked in first, a file per machine: for a test. */
void bssh_session_helper_set_directory(const QString &directory);

struct bssh_helper_host_t {
	QString system;
	QString machine;
	QString incoming;  /* the directory made for the copy */
	bool ready() const { return !incoming.isEmpty(); }
};
QString bssh_session_helper_ask_command();
bssh_helper_host_t bssh_session_helper_ask_answer(const QByteArray &output);

/* And its end: where it is now, or why not, in the host's own words. */
struct bssh_helper_placed_t {
	QString path;
	QString why;
};
QString bssh_session_helper_place_command(const QString &incoming);
bssh_helper_placed_t bssh_session_helper_place_answer(const QByteArray &output);

/* Takes the incoming directory away again, when the copy did not come. */
QString bssh_session_helper_drop_command(const QString &incoming);

/* A path as it may be written into a command, single-quoted; empty when it
 * holds what no path made here does. Stored paths come from a host. */
QString bssh_session_helper_quoted(const QString &path);

/* Whether the build a helper says it is of is older than `ours`. */
bool bssh_session_helper_outdated(const QByteArray &version_output, const QString &ours);

#endif /* BSSH_SESSION_HELPER_H */
