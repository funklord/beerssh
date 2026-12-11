#ifndef BSSH_SHELL_ENVIRONMENT_H
#define BSSH_SHELL_ENVIRONMENT_H

#include <QByteArray>
#include <QList>
#include <QPair>
#include <QProcessEnvironment>
#include <QString>

/*
 * What a shell is told about the terminal and the person at it, beside TERM
 * (project.md sec 7.0b): that the terminal draws 24-bit colour, and the
 * language and encoding.
 */

/*
 * COLORTERM for this TERM: `truecolor`, or empty for a terminal that is
 * said to have no such colours. Many programs draw in 256 until they see it.
 */
QByteArray bssh_colorterm(const QString &term);

/*
 * What to pass to a server: COLORTERM, and the locale this process was
 * started with, as the ssh of Debian, Fedora and macOS does. A server takes
 * what its AcceptEnv allows.
 *
 * Never a locale that is not UTF-8, which the terminal always is: LANG=C
 * from a bare desktop would take a server's own UTF-8 away.
 */
QList<QPair<QByteArray, QByteArray>> bssh_environment_for_server(
        const QString &term, const QProcessEnvironment &own = QProcessEnvironment::systemEnvironment());

/*
 * What other terminals say about themselves. BeerSSH started from one would
 * hand them on to its shell, which would then be taken for that terminal.
 */
extern const char *const BSSH_OTHER_TERMINALS[];

#endif /* BSSH_SHELL_ENVIRONMENT_H */
