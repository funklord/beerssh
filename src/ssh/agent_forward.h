#ifndef BSSH_AGENT_FORWARD_H
#define BSSH_AGENT_FORWARD_H

#include <QByteArray>
#include <QList>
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
 * The server opens a channel for each use. Where the host has keys of
 * BeerSSH's own, this answers it itself, as an agent holding those keys
 * and nothing else -- the keys the host logs in with, and on a phone the
 * only ones there are. Otherwise the channel is joined to a new connection
 * to $SSH_AUTH_SOCK, and bytes go across both ways until either end
 * closes. The same order as the login's: BeerSSH's keys, then the agent.
 * A channel the server opens when nobody asked for forwarding is refused:
 * libssh's callback is answered with no channel.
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

	/*
	 * The host's own keys, as bssh_login is given them: a private key in
	 * OpenSSH's format, a certificate after it where there is one. With
	 * any, they are what the server is answered with.
	 */
	void set_keys(const QList<QByteArray> &keys) { m_keys = keys; }

	/* Whether there is anything to forward: keys of the host's, or an agent. */
	bool can_forward() const { return !m_keys.isEmpty() || !local_agent().isEmpty(); }

	/*
	 * One request of the agent protocol answered with `keys`: the reply
	 * without its length. Identities and signatures; anything else, an
	 * agent's FAILURE. Here for the test.
	 */
	static QByteArray answer(const QList<QByteArray> &keys, const QByteArray &request);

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
	QList<QByteArray> m_keys;
	bool m_allowed = false;

	/* The requests whole in `link`'s buffer answered, for a link served here. */
	bool serve(link_t &link);

	void close_link(size_t index, bool tell_server);
};

#endif /* BSSH_AGENT_FORWARD_H */
