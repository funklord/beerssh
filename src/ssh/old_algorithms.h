#ifndef BSSH_OLD_ALGORITHMS_H
#define BSSH_OLD_ALGORITHMS_H

#include <QString>

struct ssh_session_struct;

/*
 * What old equipment speaks and nothing newer does (project.md sec 4): a
 * switch, a router or a disk box of ten years ago has SHA-1 key exchange
 * and checksums, ssh-rsa and CBC ciphers and no more. They are weak, so they are off, and
 * turned on for one host by the person who knows what it is.
 */

/*
 * Offers them after everything else, so a server with anything better is
 * still spoken to with that. Before ssh_connect(), or on a live session for
 * the next time its keys are renewed. Whether the library took them.
 */
bool bssh_allow_old_algorithms(ssh_session_struct *session);

/*
 * Whether an OpenSSH list of algorithms asks for one of these: `+ssh-rsa`,
 * or a whole list naming one. `-ssh-rsa` takes it away and does not.
 */
bool bssh_names_old_algorithm(const QString &list);

/* The lines that make OpenSSH offer the same, for an exported host. */
QString bssh_old_algorithm_lines();

/*
 * What to tell a person where libssh says that the two ends have no
 * algorithm in common: which old one the server wants and what to turn on,
 * or what it offers. Empty for any other error. `can_allow` is whether
 * there is a setting to turn on and it is off.
 */
QString bssh_no_common_algorithm(const QString &error, bool can_allow);

#endif /* BSSH_OLD_ALGORITHMS_H */
