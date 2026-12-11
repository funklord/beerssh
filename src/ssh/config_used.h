#ifndef BSSH_CONFIG_USED_H
#define BSSH_CONFIG_USED_H

#include <QPair>
#include <QString>
#include <QStringList>
#include <QVector>

#include <libssh/libssh.h>

/*
 * What ~/.ssh/config and /etc/ssh/ssh_config set on a connection (project.md
 * sec 10.5). libssh reads them and says nothing of what they held, so its
 * options are looked at before and after. They can send a host somewhere else
 * or through a program, and Connection Details says that they did.
 *
 * Not everything in them can be seen so: what turns a way of logging in off,
 * or names another agent, has no option to read.
 */
using bssh_config_options_t = QVector<QPair<QString, QString>>;   /* as OpenSSH names them */

bssh_config_options_t bssh_read_config_options(ssh_session session);

/* Each as "HostName 10.0.0.5"; a list of algorithms by its name alone. */
QStringList bssh_config_used(const bssh_config_options_t &before, const bssh_config_options_t &after);

#endif /* BSSH_CONFIG_USED_H */
