#ifndef BSSH_KEY_INSTALL_H
#define BSSH_KEY_INSTALL_H

#include <QByteArray>
#include <QString>

/*
 * A public key put into a server's authorized_keys over a connection that
 * is already up (project.md sec 11, *Keys of BeerSSH's own*): what
 * ssh-copy-id does, for a phone whose only other way is typing the line.
 *
 * The command is run beside the shell, never typed into it. One line,
 * through `sh -c`, since the account's own shell may be tcsh or fish.
 */
QString bssh_key_install_command(const QString &public_line);

/* What became of it, from what the command printed. */
enum bssh_key_install_t {
	BSSH_KEY_ADDED,
	BSSH_KEY_THERE,    /* the key was in the file already */
	BSSH_KEY_NOT_ADDED /* the server could not, or ran no such command */
};
bssh_key_install_t bssh_key_install_answer(const QByteArray &output);

#endif /* BSSH_KEY_INSTALL_H */
