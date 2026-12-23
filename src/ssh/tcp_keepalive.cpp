#include "ssh/tcp_keepalive.h"

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#endif

namespace {

/*
 * TCP-level dead-peer detection (sec 4, sec 5.3).
 *
 * The application-level keepalive, which the session's owner sends,
 * keeps the NAT mapping alive; it cannot notice a peer that has gone
 * away, because SSH_MSG_IGNORE is never answered and a write into a dead
 * socket succeeds into the kernel buffer. What DOES notice is TCP keepalive, so the socket is configured
 * to probe rather than left at the system default of two hours -- which
 * is a session that stays "connected" for the rest of the afternoon.
 *
 * Chosen to fail in about a minute: idle 30s, then probes 10s apart, three
 * of them. Fast enough that a user reaching for a dead terminal sees it
 * reconnecting rather than typing into nothing, slow enough not to be a
 * radio wakeup every few seconds on a phone (sec 5.1).
 */
const int BSSH_TCP_KEEPALIVE_IDLE_S = 30;
const int BSSH_TCP_KEEPALIVE_INTERVAL_S = 10;
const int BSSH_TCP_KEEPALIVE_COUNT = 3;

} /* namespace */

/*
 * Set the socket options that make a dead connection announce itself.
 *
 * The #ifdefs here are about which POSIX socket options this KERNEL has,
 * not about which platform the app is running on, so they do not belong
 * behind bssh_platform (sec 3): Android and desktop Linux take exactly
 * the same branch, and it is macOS and Windows that differ. Every one of
 * them is best-effort -- a failure means slower detection, never a
 * connection that does not work, so none of them is checked. The value
 * goes as const char *, which Winsock's setsockopt takes and POSIX's
 * const void * accepts.
 */
void bssh_configure_tcp_keepalive(int fd) {
	if (fd < 0) return;

	const int on = 1;
	setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, reinterpret_cast<const char *>(&on), sizeof(on));

#ifdef TCP_KEEPIDLE
	const int idle = BSSH_TCP_KEEPALIVE_IDLE_S;
	setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, reinterpret_cast<const char *>(&idle), sizeof(idle));
#endif
#ifdef TCP_KEEPINTVL
	const int interval = BSSH_TCP_KEEPALIVE_INTERVAL_S;
	setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, reinterpret_cast<const char *>(&interval), sizeof(interval));
#endif
#ifdef TCP_KEEPCNT
	const int count = BSSH_TCP_KEEPALIVE_COUNT;
	setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, reinterpret_cast<const char *>(&count), sizeof(count));
#endif
#ifdef TCP_USER_TIMEOUT
	/*
	 * The one that matters when the user is actually typing: it bounds
	 * how long UNACKNOWLEDGED data may sit before the socket errors.
	 * Without it, keystrokes sent into a dead link are retransmitted for
	 * many minutes while the terminal looks merely slow.
	 */
	const int user_timeout_ms =
	        (BSSH_TCP_KEEPALIVE_IDLE_S +
	         BSSH_TCP_KEEPALIVE_INTERVAL_S * BSSH_TCP_KEEPALIVE_COUNT) * 1000;
	setsockopt(fd, IPPROTO_TCP, TCP_USER_TIMEOUT, reinterpret_cast<const char *>(&user_timeout_ms), sizeof(user_timeout_ms));
#endif
}
