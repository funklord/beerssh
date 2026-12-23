#include "sshd/reverse.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>

#include <libssh/libssh.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <fcntl.h>
#include <list>
#include <netdb.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

#include "posix_compat.h"
#include "ssh/tcp_keepalive.h"
#include "sshd/sshd.h"

namespace {

/* The first wait after a failure, and the longest; seconds. */
const int RETRY_FIRST_S = 2;
const int RETRY_MOST_S = 60;

/* A link that stood this long starts the waits from the first again. */
const int STOOD_S = 60;

/* An SSH_MSG_IGNORE this often, for a NAT's mapping (sec 5.3). */
const int IGNORE_EVERY_S = 30;

/* For the TCP connect and for the exchange and login after it. */
const int CONNECT_S = 15;
const long LOGIN_S = 20;

/* What waits in this end for either side of one forwarded connection. */
const int BACKLOG = 256 * 1024;

/* The address home listens on: its own loopback, so only logins there reach it. */
const char LISTEN_ADDRESS[] = "localhost";

using clock_type = std::chrono::steady_clock;

/* This end's key, created on first use as the host key is; null on failure. */
ssh_key prepare_key(const QString &path, QString *error) {
	ssh_key key = nullptr;
	if (QFileInfo::exists(path)) {
		if (ssh_pki_import_privkey_file(QFile::encodeName(path).constData(), nullptr, nullptr,
		                                nullptr, &key) != SSH_OK) {
			*error = QStringLiteral("The reverse link's key %1 could not be read.").arg(path);
			return nullptr;
		}
		return key;
	}
	QDir().mkpath(QFileInfo(path).absolutePath());
	if (ssh_pki_generate(SSH_KEYTYPE_ED25519, 0, &key) != SSH_OK) {
		*error = QStringLiteral("A key for the reverse link could not be generated.");
		return nullptr;
	}
	/* Written under a umask that leaves nobody else a bit, as the host key is. */
	const mode_t previous = ::umask(077);
	const int rc = ssh_pki_export_privkey_file(key, nullptr, nullptr, nullptr,
	                                           QFile::encodeName(path).constData());
	::umask(previous);
	if (rc != SSH_OK) {
		ssh_key_free(key);
		*error = QStringLiteral("The reverse link's key could not be saved to %1.").arg(path);
		return nullptr;
	}
	return key;
}

/*
 * The line for home's authorized_keys. port-forwarding after restrict turns
 * BOTH directions back on, and permitlisten bounds only -R: without a
 * permitopen the key could open a connection from home to anything home
 * reaches, its LAN and its own loopback services, measured against OpenSSH
 * 10.0 (ssh -W to home's sshd answered). "none" is refused in a key line,
 * which then lets nothing in at all, so it names a port nothing serves:
 * tcpmux's, on home's loopback.
 */
QString line_for(ssh_key key, int listen_port) {
	char name[256] = "";
	if (::gethostname(name, sizeof name - 1) != 0) std::strcpy(name, "localhost");
	char *base64 = nullptr;
	if (ssh_pki_export_pubkey_base64(key, &base64) != SSH_OK) return QString();
	const QString type = QString::fromLatin1(ssh_key_type_to_char(ssh_key_type(key)));
	const QString line = QStringLiteral(
	        "restrict,port-forwarding,permitlisten=\"%1:%2\",permitopen=\"127.0.0.1:1\","
	        "command=\"/bin/false\" %3 %4 beersshd@%5")
	        .arg(QLatin1String(LISTEN_ADDRESS)).arg(listen_port)
	        .arg(type, QString::fromLatin1(base64), QString::fromLocal8Bit(name));
	ssh_string_free_char(base64);
	return line;
}

QString fingerprint_of(ssh_key key) {
	unsigned char *hash = nullptr;
	size_t length = 0;
	if (ssh_get_publickey_hash(key, SSH_PUBLICKEY_HASH_SHA256, &hash, &length) != 0) return QString();
	char *text = ssh_get_fingerprint_hash(SSH_PUBLICKEY_HASH_SHA256, hash, length);
	ssh_clean_pubkey_hash(&hash);
	const QString result = text ? QString::fromLatin1(text) : QString();
	ssh_string_free_char(text);
	return result;
}

/*
 * One connection home forwarded: its channel on the link, and this end of
 * the socket pair whose other end the server is serving.
 */
struct tunnel_t {
	ssh_channel channel = nullptr;
	int fd = -1;
	QByteArray to_fd;        /* from home, for the server */
	QByteArray to_channel;   /* from the server, for home */
	bool channel_eof = false;
	bool fd_eof = false;
	bool fd_shut = false;
	bool done = false;
};

void end_tunnel(tunnel_t &tunnel) {
	if (tunnel.fd >= 0) ::close(tunnel.fd);
	tunnel.fd = -1;
	if (tunnel.channel) {
		ssh_channel_close(tunnel.channel);
		ssh_channel_free(tunnel.channel);
		tunnel.channel = nullptr;
	}
	tunnel.done = true;
}

/* Moves what can be moved either way, without blocking. */
void pump(tunnel_t &tunnel) {
	char buffer[32 * 1024];

	while (!tunnel.channel_eof && tunnel.to_fd.size() < BACKLOG) {
		const int n = ssh_channel_read_nonblocking(tunnel.channel, buffer, sizeof buffer, 0);
		if (n > 0) {
			tunnel.to_fd.append(buffer, n);
			continue;
		}
		if (n == SSH_EOF || (n == 0 && ssh_channel_is_eof(tunnel.channel))) tunnel.channel_eof = true;
		else if (n < 0) {
			end_tunnel(tunnel);
			return;
		}
		break;
	}
	while (!tunnel.to_fd.isEmpty()) {
		const ssize_t n = ::send(tunnel.fd, tunnel.to_fd.constData(), size_t(tunnel.to_fd.size()),
		                         BSSH_MSG_NOSIGNAL);
		if (n > 0) {
			tunnel.to_fd.remove(0, int(n));
			continue;
		}
		if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) break;
		end_tunnel(tunnel);
		return;
	}
	if (tunnel.channel_eof && tunnel.to_fd.isEmpty() && !tunnel.fd_shut) {
		::shutdown(tunnel.fd, SHUT_WR);
		tunnel.fd_shut = true;
	}

	while (!tunnel.fd_eof && tunnel.to_channel.size() < BACKLOG) {
		const ssize_t n = ::read(tunnel.fd, buffer, sizeof buffer);
		if (n > 0) {
			tunnel.to_channel.append(buffer, int(n));
			continue;
		}
		if (n == 0) tunnel.fd_eof = true;
		else if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
			end_tunnel(tunnel);
			return;
		}
		break;
	}
	while (!tunnel.to_channel.isEmpty()) {
		/* No more than the window takes, so that the write cannot wait for one. */
		const uint32_t window = ssh_channel_window_size(tunnel.channel);
		const uint32_t length = std::min<uint32_t>(window, uint32_t(tunnel.to_channel.size()));
		if (length == 0) break;
		const int n = ssh_channel_write(tunnel.channel, tunnel.to_channel.constData(), length);
		if (n < 0) {
			end_tunnel(tunnel);
			return;
		}
		if (n == 0) break;
		tunnel.to_channel.remove(0, n);
	}

	/*
	 * The server has closed its end -- the login is over -- and everything
	 * it said has gone home: the channel goes too. Home's EOF alone does not
	 * end it, since the server may still be answering.
	 */
	if (tunnel.fd_eof && tunnel.to_channel.isEmpty()) {
		ssh_channel_send_eof(tunnel.channel);
		end_tunnel(tunnel);
		return;
	}
	if (ssh_channel_is_closed(tunnel.channel) && tunnel.to_fd.isEmpty() && tunnel.fd_shut
	    && tunnel.fd_eof) {
		end_tunnel(tunnel);
	}
}

/*
 * A TCP connection to home, given up at `seconds` or when `wake` is
 * readable: the stop must not wait for a connect that is hanging. -1, and
 * `why`, on failure.
 */
int dial(const QByteArray &host, int port, int seconds, int wake, QString *why) {
	struct addrinfo hints;
	std::memset(&hints, 0, sizeof hints);
	hints.ai_family = AF_UNSPEC;
	hints.ai_socktype = SOCK_STREAM;
	struct addrinfo *found = nullptr;
	const QByteArray service = QByteArray::number(port);
	const int rc = ::getaddrinfo(host.constData(), service.constData(), &hints, &found);
	if (rc != 0) {
		*why = QStringLiteral("%1 could not be looked up: %2")
		       .arg(QString::fromLatin1(host), QString::fromLocal8Bit(::gai_strerror(rc)));
		return -1;
	}

	int fd = -1;
	*why = QStringLiteral("%1 has no address").arg(QString::fromLatin1(host));
	for (struct addrinfo *one = found; one && fd < 0; one = one->ai_next) {
		fd = bssh_socket(one->ai_family, one->ai_socktype, BSSH_CLOEXEC | BSSH_NONBLOCK);
		if (fd < 0) continue;
		if (::connect(fd, one->ai_addr, one->ai_addrlen) != 0 && errno != EINPROGRESS) {
			*why = QStringLiteral("%1 port %2: %3").arg(QString::fromLatin1(host)).arg(port)
			       .arg(QString::fromLocal8Bit(std::strerror(errno)));
			::close(fd);
			fd = -1;
			continue;
		}
		struct pollfd fds[2] = {{fd, POLLOUT, 0}, {wake, POLLIN, 0}};
		const int ready = ::poll(fds, 2, seconds * 1000);
		int error = 0;
		socklen_t length = sizeof error;
		if (ready > 0 && fds[1].revents) {
			*why = QStringLiteral("stopped");
			::close(fd);
			fd = -1;
			break;
		}
		if (ready <= 0) error = ETIMEDOUT;
		else if (::getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &length) != 0) error = errno;
		if (error != 0) {
			*why = QStringLiteral("%1 port %2: %3").arg(QString::fromLatin1(host)).arg(port)
			       .arg(QString::fromLocal8Bit(std::strerror(error)));
			::close(fd);
			fd = -1;
		}
	}
	::freeaddrinfo(found);
	if (fd < 0) return -1;

	/* libssh wants a blocking socket for the exchange; the pump goes non-blocking later. */
	::fcntl(fd, F_SETFL, ::fcntl(fd, F_GETFL) & ~O_NONBLOCK);
	bssh_configure_tcp_keepalive(fd);
	return fd;
}

} /* namespace */

bssh_sshd_reverse::bssh_sshd_reverse(QObject *parent) : QObject(parent) {}

bssh_sshd_reverse::~bssh_sshd_reverse() { stop(); }

QString bssh_sshd_reverse::authorized_line_for(const QString &key_path, int listen_port,
                                               QString *error) {
	QString ignored;
	if (!error) error = &ignored;
	ssh_key key = prepare_key(key_path, error);
	if (!key) return QString();
	const QString line = line_for(key, listen_port);
	ssh_key_free(key);
	if (line.isEmpty()) *error = QStringLiteral("The reverse link's public key could not be written out.");
	return line;
}

bool bssh_sshd_reverse::start(const bssh_sshd_reverse_config_t &config, bssh_sshd *server,
                              QString *error) {
	std::lock_guard<std::mutex> lifecycle(m_lifecycle);
	QString ignored;
	if (!error) error = &ignored;
	if (running()) {
		*error = QStringLiteral("The reverse link is already running.");
		return false;
	}
	if (config.host.isEmpty() || config.user.isEmpty() || config.listen_port <= 0
	    || config.listen_port > 65535 || config.port <= 0 || config.port > 65535) {
		*error = QStringLiteral("The reverse link needs a host, a user and a port to listen on.");
		return false;
	}
	m_authorized = authorized_line_for(config.key_path, config.listen_port, error);
	if (m_authorized.isEmpty()) return false;
	if (bssh_pipe_cloexec(m_wake) != 0) {
		*error = QStringLiteral("Could not create the reverse link's wake pipe.");
		return false;
	}
	::fcntl(m_wake[0], F_SETFL, ::fcntl(m_wake[0], F_GETFL) | O_NONBLOCK);
	m_config = config;
	m_server = server;
	m_stopping = false;
	m_running = true;
	m_thread = std::thread([this] { run(); });
	return true;
}

void bssh_sshd_reverse::stop() {
	std::lock_guard<std::mutex> lifecycle(m_lifecycle);
	if (!running()) return;
	m_stopping = true;
	const char byte = 0;
	(void)!::write(m_wake[1], &byte, 1);
	/*
	 * The exchange, the login and the listen block in libssh, up to their
	 * timeout each, and the wake pipe is not among what they wait on; a
	 * half-open connection after a network change held a stop (and the
	 * main thread joining it) that long. Shutting the socket down returns
	 * them at once. Under the lock close_socket() takes, so what is shut
	 * down is never a descriptor already closed and given to something
	 * else. The name lookup before the connect still blocks, for as long
	 * as the resolver takes.
	 */
	{
		std::lock_guard<std::mutex> lock(m_socket_mutex);
		if (m_socket >= 0) ::shutdown(m_socket, SHUT_RDWR);
	}
	m_thread.join();
	::close(m_wake[0]);
	::close(m_wake[1]);
	m_wake[0] = m_wake[1] = -1;
	m_running = false;
}

void bssh_sshd_reverse::nudge() {
	std::lock_guard<std::mutex> lifecycle(m_lifecycle);
	if (!running()) return;
	const char byte = 1;
	(void)!::write(m_wake[1], &byte, 1);
}

void bssh_sshd_reverse::redial() {
	std::lock_guard<std::mutex> lifecycle(m_lifecycle);
	if (!running()) return;
	if (m_up) {
		m_redial_now = true;
		std::lock_guard<std::mutex> lock(m_socket_mutex);
		if (m_socket >= 0) ::shutdown(m_socket, SHUT_RDWR);
		return;
	}
	const char byte = 1;
	(void)!::write(m_wake[1], &byte, 1);
}

void bssh_sshd_reverse::wait(int seconds) {
	struct pollfd fd = {m_wake[0], POLLIN, 0};
	if (::poll(&fd, 1, seconds * 1000) > 0) {
		char bytes[16];
		while (::read(m_wake[0], bytes, sizeof bytes) > 0) {}
	}
}

void bssh_sshd_reverse::run() {
	const QString home = QStringLiteral("%1@%2:%3")
	                     .arg(QString::fromLatin1(m_config.user), QString::fromLatin1(m_config.host))
	                     .arg(m_config.port);
	int delay = RETRY_FIRST_S;
	while (!m_stopping) {
		int stood = 0;
		link_once(&stood);
		if (m_stopping) break;
		if (stood >= STOOD_S) delay = RETRY_FIRST_S;
		if (m_redial_now.exchange(false)) {
			emit logged(QStringLiteral("Reverse link: dialling %1 again now, over the new network").arg(home));
			continue;
		}
		emit logged(QStringLiteral("Reverse link: dialling %1 again in %2 s").arg(home).arg(delay));
		wait(delay);
		delay = std::min(delay * 2, RETRY_MOST_S);
	}
}

bool bssh_sshd_reverse::link_once(int *stood_seconds) {
	const QString host = QString::fromLatin1(m_config.host);
	QString why;
	const int fd = dial(m_config.host, m_config.port, CONNECT_S, m_wake[0], &why);
	if (fd < 0) {
		if (!m_stopping) emit logged(QStringLiteral("Reverse link: could not reach %1").arg(why));
		return false;
	}

	ssh_session session = ssh_new();
	const QByteArray known = QFile::encodeName(m_config.known_hosts_path);
	const long timeout = LOGIN_S;
	const int no = 0;
	ssh_options_set(session, SSH_OPTIONS_HOST, m_config.host.constData());
	ssh_options_set(session, SSH_OPTIONS_USER, m_config.user.constData());
	ssh_options_set(session, SSH_OPTIONS_PORT, &m_config.port);
	ssh_options_set(session, SSH_OPTIONS_KNOWNHOSTS, known.constData());
	/* Only this file decides home's key: not /etc/ssh, not ~/.ssh/config. */
	ssh_options_set(session, SSH_OPTIONS_GLOBAL_KNOWNHOSTS, known.constData());
	ssh_options_set(session, SSH_OPTIONS_PROCESS_CONFIG, &no);
	ssh_options_set(session, SSH_OPTIONS_TIMEOUT, &timeout);
	socket_t socket = fd;
	ssh_options_set(session, SSH_OPTIONS_FD, &socket);

	/*
	 * libssh does not close a socket it was handed (SSH_OPTIONS_FD): its
	 * disconnect only forgets it. So it is closed here, after the session
	 * is gone; left to libssh, each redial lost a descriptor, and a link
	 * refused once a minute ran a phone out of them in a day.
	 */
	{
		std::lock_guard<std::mutex> lock(m_socket_mutex);
		m_socket = fd;
	}
	auto close_socket = [&] {
		std::lock_guard<std::mutex> lock(m_socket_mutex);
		m_socket = -1;
		::close(fd);
	};
	auto give_up = [&](const QString &line) {
		if (!m_stopping) emit logged(line);
		ssh_disconnect(session);
		ssh_free(session);
		close_socket();
		return false;
	};

	if (ssh_connect(session) != SSH_OK) {
		return give_up(QStringLiteral("Reverse link: %1 broke off the exchange: %2")
		               .arg(host, QString::fromLocal8Bit(ssh_get_error(session))));
	}

	ssh_key server_key = nullptr;
	QString fingerprint;
	if (ssh_get_server_publickey(session, &server_key) == SSH_OK) {
		fingerprint = fingerprint_of(server_key);
		ssh_key_free(server_key);
	}
	switch (ssh_session_is_known_server(session)) {
	case SSH_KNOWN_HOSTS_OK:
		break;
	case SSH_KNOWN_HOSTS_NOT_FOUND:
	case SSH_KNOWN_HOSTS_UNKNOWN:
		/*
		 * Trust on first use, as ssh asks and this cannot: nobody is
		 * there to ask, on a phone that dials by itself. The key is kept
		 * from then on, and the log says which it was, to compare with
		 * `ssh-keygen -lf` at home.
		 */
		if (ssh_session_update_known_hosts(session) != SSH_OK) {
			return give_up(QStringLiteral("Reverse link: %1's key %2 could not be written to %3")
			               .arg(host, fingerprint, m_config.known_hosts_path));
		}
		emit logged(QStringLiteral("Reverse link: first login to %1, whose key %2 is kept in %3")
		            .arg(host, fingerprint, m_config.known_hosts_path));
		break;
	case SSH_KNOWN_HOSTS_CHANGED:
	case SSH_KNOWN_HOSTS_OTHER:
		return give_up(QStringLiteral("Reverse link: %1's key is now %2, not the one kept in %3. "
		                              "Refused: if home's key really changed, remove its line there.")
		               .arg(host, fingerprint, m_config.known_hosts_path));
	default:
		return give_up(QStringLiteral("Reverse link: %1's key could not be checked: %2")
		               .arg(host, QString::fromLocal8Bit(ssh_get_error(session))));
	}

	QString error;
	ssh_key key = prepare_key(m_config.key_path, &error);
	if (!key) return give_up(QStringLiteral("Reverse link: %1").arg(error));
	const int auth = ssh_userauth_publickey(session, nullptr, key);
	ssh_key_free(key);
	if (auth != SSH_AUTH_SUCCESS) {
		return give_up(QStringLiteral("Reverse link: %1 refused this key for %2. Its line for "
		                              "~%2/.ssh/authorized_keys there: %3")
		               .arg(host, QString::fromLatin1(m_config.user), m_authorized));
	}

	if (ssh_channel_listen_forward(session, LISTEN_ADDRESS, m_config.listen_port, nullptr) != SSH_OK) {
		return give_up(QStringLiteral("Reverse link: %1 would not listen on %2:%3: %4. A link that "
		                              "dropped holds the port there until %1 notices it is gone.")
		               .arg(host, QLatin1String(LISTEN_ADDRESS)).arg(m_config.listen_port)
		               .arg(QString::fromLocal8Bit(ssh_get_error(session))));
	}

	const clock_type::time_point began = clock_type::now();
	m_up = true;
	emit up_changed(true);
	emit logged(QStringLiteral("Reverse link up: %1 listens on %2:%3 for this server")
	            .arg(host, QLatin1String(LISTEN_ADDRESS)).arg(m_config.listen_port));

	ssh_set_blocking(session, 0);
	std::list<tunnel_t> tunnels;
	clock_type::time_point ignored_at = began;
	QString down = QStringLiteral("home closed the connection");
	QString empty_accept;   /* the error an accept with nothing to take leaves behind */

	while (!m_stopping) {
		std::vector<struct pollfd> fds;
		fds.push_back({ssh_get_fd(session), POLLIN, 0});
		fds.push_back({m_wake[0], POLLIN, 0});
		for (const tunnel_t &tunnel : tunnels) {
			short events = 0;
			if (!tunnel.fd_eof && tunnel.to_channel.size() < BACKLOG) events |= POLLIN;
			if (!tunnel.to_fd.isEmpty()) events |= POLLOUT;
			/*
			 * Waiting on nothing from it -- its end closed, what it said
			 * held by home's window -- it is left out: a socket whose peer
			 * has closed reports POLLHUP whatever was asked, and in the
			 * set it woke this loop at once, over and over, a core spun
			 * until home's window opened.
			 */
			fds.push_back({events ? tunnel.fd : -1, events, 0});
		}
		const auto next_ignore = ignored_at + std::chrono::seconds(IGNORE_EVERY_S);
		const long long until = std::chrono::duration_cast<std::chrono::milliseconds>(
		        next_ignore - clock_type::now()).count();
		/*
		 * At most a second while a channel's window may be all that holds
		 * data back: a window that opens arrives as a packet, which the
		 * session's descriptor announces, but data libssh read with it
		 * waits in its buffer until asked for.
		 */
		const int wait_ms = int(std::max(0LL, std::min(until, tunnels.empty() ? until : 1000LL)));
		if (::poll(fds.data(), nfds_t(fds.size()), wait_ms) < 0 && errno != EINTR) {
			down = QStringLiteral("poll failed: %1").arg(QString::fromLocal8Bit(std::strerror(errno)));
			break;
		}
		if (fds[1].revents) {
			char bytes[16];
			while (::read(m_wake[0], bytes, sizeof bytes) > 0) {}
			if (m_stopping) break;
		}

		int destination = 0;
		char *originator = nullptr;
		int originator_port = 0;
		while (ssh_channel channel = ssh_channel_open_forward_port(
		               session, 0, &destination, &originator, &originator_port)) {
			const QString peer = QStringLiteral("via %1").arg(host);
			ssh_string_free_char(originator);
			originator = nullptr;
			int pair[2];
			if (::socketpair(AF_UNIX, SOCK_STREAM, 0, pair) != 0) {
				emit logged(QStringLiteral("Reverse link: a connection from %1 refused: %2")
				            .arg(host, QString::fromLocal8Bit(std::strerror(errno))));
				ssh_channel_close(channel);
				ssh_channel_free(channel);
				continue;
			}
			bssh_set_fd_flags(pair[0], BSSH_CLOEXEC | BSSH_NONBLOCK);
			bssh_set_fd_flags(pair[1], BSSH_CLOEXEC);
			bssh_no_sigpipe(pair[0]);
			if (!m_server || !m_server->adopt(pair[1], peer)) {
				emit logged(QStringLiteral("Reverse link: a connection from %1 refused: the "
				                           "server is not running").arg(host));
				::close(pair[0]);
				::close(pair[1]);
				ssh_channel_close(channel);
				ssh_channel_free(channel);
				continue;
			}
			tunnel_t tunnel;
			tunnel.channel = channel;
			tunnel.fd = pair[0];
			tunnels.push_back(std::move(tunnel));
		}

		empty_accept = QString::fromLocal8Bit(ssh_get_error(session));

		for (tunnel_t &tunnel : tunnels) pump(tunnel);
		tunnels.remove_if([](const tunnel_t &tunnel) { return tunnel.done; });

		if (clock_type::now() >= next_ignore) {
			ignored_at = clock_type::now();
			if (ssh_send_ignore(session, "") == SSH_ERROR) {
				down = QString::fromLocal8Bit(ssh_get_error(session));
				break;
			}
		}
		const int status = ssh_get_status(session);
		if (!ssh_is_connected(session) || (status & (SSH_CLOSED | SSH_CLOSED_ERROR))) {
			/*
			 * The error text only where the status says there was one, and
			 * not the one an empty accept leaves in the session, which
			 * would read as the cause.
			 */
			const QString said = QString::fromLocal8Bit(ssh_get_error(session));
			if ((status & SSH_CLOSED_ERROR) && said != empty_accept) down = said;
			break;
		}
	}

	for (tunnel_t &tunnel : tunnels) end_tunnel(tunnel);
	*stood_seconds = int(std::chrono::duration_cast<std::chrono::seconds>(
	        clock_type::now() - began).count());
	m_up = false;
	emit up_changed(false);
	if (!m_stopping) {
		emit logged(QStringLiteral("Reverse link down after %1 s: %2").arg(*stood_seconds).arg(down));
	}
	ssh_disconnect(session);
	ssh_free(session);
	close_socket();
	return true;
}
