#ifndef BSSH_REVOKED_KEYS_H
#define BSSH_REVOKED_KEYS_H

#include <QByteArray>
#include <QString>
#include <QStringList>

#include <libssh/libssh.h>

/*
 * Keys a known-hosts file marks @revoked (project.md sec 11).
 *
 * libssh does not read the marker: it reports such a key as unknown, so the
 * app would offer a friendly "trust this new host?" for a key somebody went
 * out of their way to revoke, and accepting would write it back as trusted.
 * ssh(1) refuses outright. Asked by every path that checks a host's key, the
 * server's and a jump host's alike, before libssh's own verdict.
 */

/*
 * Whether `line` revokes `key`, a public key in base64, for `host` at `port`.
 * The host field as sshd(8) has it: names and patterns with `*`, `?` and `!`,
 * separated by commas, or one hashed name. A name counts with the port and
 * without, so a revocation is not missed for how the connection was written.
 */
bool bssh_line_revokes_key(const QByteArray &line, const QByteArray &key, const QString &host, quint16 port);

/* Whether any of `files` revokes the key the server of `session` showed. */
bool bssh_server_key_is_revoked(ssh_session session, const QString &host, quint16 port, const QStringList &files);

#endif /* BSSH_REVOKED_KEYS_H */
