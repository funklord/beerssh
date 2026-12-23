#ifndef BSSH_TCP_KEEPALIVE_H
#define BSSH_TCP_KEEPALIVE_H

/*
 * sec 5.3's socket options, applied to a connected TCP socket.
 *
 * Shared with bssh_jump_tunnel, and with beersshd's reverse link (sec
 * 19.9), rather than private to the session: a session reached through a
 * bastion has TWO sockets, and the one the app never sees is the one
 * carrying everything. Left with the defaults, a
 * link that goes silent -- a phone losing signal rather than a server
 * refusing -- would be noticed on the target's socket and not on the
 * bastion's, and the tunnel would hold the session up on a link that no
 * longer exists.
 */
void bssh_configure_tcp_keepalive(int fd);

#endif /* BSSH_TCP_KEEPALIVE_H */
