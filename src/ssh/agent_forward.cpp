#include "ssh/agent_forward.h"

#include <QSocketNotifier>

#ifndef _WIN32
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#endif

struct bssh_agent_forward::link_t {
	ssh_channel channel = nullptr;
	int fd = -1;
	QSocketNotifier *notifier = nullptr;
	QByteArray to_agent;
	QByteArray to_server;
	bool agent_ended = false;
};

bssh_agent_forward::bssh_agent_forward(QObject *parent) : QObject(parent) {}

bssh_agent_forward::~bssh_agent_forward() {
	clear();
}

QString bssh_agent_forward::local_agent() {
#ifdef _WIN32
	return QString();
#else
	return qEnvironmentVariable("SSH_AUTH_SOCK");
#endif
}

ssh_channel bssh_agent_forward::open(ssh_session session) {
#ifdef _WIN32
	Q_UNUSED(session);
	return nullptr;
#else
	if (!m_allowed) return nullptr;
	const QByteArray path = local_agent().toLocal8Bit();
	sockaddr_un address;
	std::memset(&address, 0, sizeof(address));
	if (path.isEmpty() || size_t(path.size()) >= sizeof(address.sun_path)) return nullptr;
	address.sun_family = AF_UNIX;
	std::memcpy(address.sun_path, path.constData(), size_t(path.size()));

	/* FD_CLOEXEC afterwards: macOS has no SOCK_CLOEXEC. */
	const int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
	if (fd < 0) return nullptr;
	::fcntl(fd, F_SETFD, FD_CLOEXEC);
	/* Connected while blocking: a local socket answers at once or not at all. */
	if (::connect(fd, reinterpret_cast<const sockaddr *>(&address), sizeof(address)) != 0) {
		::close(fd);
		return nullptr;
	}
	::fcntl(fd, F_SETFL, ::fcntl(fd, F_GETFL) | O_NONBLOCK);

	ssh_channel channel = ssh_channel_new(session);
	if (!channel) {
		::close(fd);
		return nullptr;
	}
	auto link = std::make_unique<link_t>();
	link->channel = channel;
	link->fd = fd;
	link->notifier = new QSocketNotifier(fd, QSocketNotifier::Read, this);
	connect(link->notifier, &QSocketNotifier::activated, this, &bssh_agent_forward::readable);
	m_links.push_back(std::move(link));
	return channel;
#endif
}

void bssh_agent_forward::pump() {
#ifndef _WIN32
	char buffer[4096];
	/* By index, and the length read again each time: reading a channel can
	 * handle a packet that opens another. */
	for (size_t i = 0; i < m_links.size();) {
		link_t &link = *m_links[i];
		bool broken = false;

		/* The agent's side: what it answered, and whether it hung up. */
		while (!link.agent_ended) {
			const ssize_t n = ::read(link.fd, buffer, sizeof(buffer));
			if (n > 0) {
				link.to_server.append(buffer, int(n));
				continue;
			}
			if (n == 0) link.agent_ended = true;
			else if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) broken = true;
			break;
		}
		while (!broken && !link.to_server.isEmpty()) {
			const int n = ssh_channel_write(link.channel, link.to_server.constData(),
			                                uint32_t(link.to_server.size()));
			if (n == SSH_ERROR) broken = true;
			else if (n == 0) break;
			else link.to_server.remove(0, n);
		}

		/* The server's side: what it asked. */
		while (!broken) {
			const int n = ssh_channel_read_nonblocking(link.channel, buffer, sizeof(buffer), 0);
			if (n == SSH_ERROR) broken = true;
			if (n <= 0) break;
			link.to_agent.append(buffer, n);
		}
		while (!broken && !link.to_agent.isEmpty()) {
			const ssize_t n = ::write(link.fd, link.to_agent.constData(), size_t(link.to_agent.size()));
			if (n > 0) link.to_agent.remove(0, int(n));
			else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) break;
			else broken = true;
		}

		const bool server_ended = ssh_channel_is_eof(link.channel) || !ssh_channel_is_open(link.channel);
		if (!broken && link.agent_ended && link.to_server.isEmpty()) {
			ssh_channel_send_eof(link.channel);
			broken = true;
		}
		if (broken || (server_ended && link.to_agent.isEmpty())) {
			close_link(i, true);
			continue;
		}
		++i;
	}
#endif
}

void bssh_agent_forward::close_link(size_t index, bool tell_server) {
	link_t &link = *m_links[index];
	delete link.notifier;
#ifndef _WIN32
	if (link.fd >= 0) ::close(link.fd);
#endif
	if (tell_server && ssh_channel_is_open(link.channel)) ssh_channel_close(link.channel);
	ssh_channel_free(link.channel);
	m_links.erase(m_links.begin() + std::ptrdiff_t(index));
}

/* Freed only: the session is going, and may have no connection to say it
 * over. */
void bssh_agent_forward::clear() {
	while (!m_links.empty()) close_link(m_links.size() - 1, false);
}
