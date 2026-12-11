#ifndef BSSH_AGENT_FORWARD_H
#define BSSH_AGENT_FORWARD_H

#include <QByteArray>
#include <QObject>
#include <QString>

#include <memory>
#include <vector>

#include <libssh/libssh.h>

class QSocketNotifier;

/*
 * Agent forwarding, ssh -A (project.md sec 11, *Agent forwarding*): a shell on the server may
 * use the keys of the agent this program was started under, as `git` over
 * ssh from there does. Off, and per host, since whoever is root there can
 * use the keys while the connection lasts.
 *
 * The server opens a channel for each use; each is joined here to a new
 * connection to $SSH_AUTH_SOCK, and bytes go across both ways until either
 * end closes. A channel the server opens when nobody asked for forwarding
 * is refused: libssh's callback is answered with no channel.
 *
 * Everything runs on the thread of the session that owns it, as libssh
 * needs.
 */
class bssh_agent_forward : public QObject {
	Q_OBJECT

public:
	explicit bssh_agent_forward(QObject *parent = nullptr);
	~bssh_agent_forward() override;

	/* The agent's socket, from $SSH_AUTH_SOCK; empty where there is none,
	 * and always on Windows, which has no such socket. */
	static QString local_agent();

	/* Whether the server's channels are taken; off refuses them. */
	void set_allowed(bool allowed) { m_allowed = allowed; }
	bool allowed() const { return m_allowed; }

	/*
	 * libssh's channel_open_request_auth_agent_function: a new channel
	 * joined to the agent, or null to refuse it -- not allowed, or no
	 * agent to join it to.
	 */
	ssh_channel open(ssh_session session);

	/* Moves what is waiting each way, and closes what either end ended. */
	void pump();

	/* A request in flight, which a move to another process would cut. */
	bool busy() const { return !m_links.empty(); }

	/* Every channel and connection let go, as the session goes; before the
	 * session is freed, which frees its channels. */
	void clear();

signals:
	/* The agent said something: the owner should pump(). */
	void readable();

private:
	struct link_t;
	std::vector<std::unique_ptr<link_t>> m_links;
	bool m_allowed = false;

	void close_link(size_t index, bool tell_server);
};

#endif /* BSSH_AGENT_FORWARD_H */
