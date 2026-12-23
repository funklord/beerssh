#ifndef BSSH_SSHD_REVERSE_H
#define BSSH_SSHD_REVERSE_H

#include <QByteArray>
#include <QObject>
#include <QString>

#include <atomic>
#include <mutex>
#include <thread>

class bssh_sshd;

struct bssh_sshd_reverse_config_t {
	/* The ssh server at home this dials, and the account there. */
	QByteArray host;
	int port = 22;
	QByteArray user;

	/* This end's ed25519 key for that login, created if it does not exist. */
	QString key_path;

	/*
	 * Home's host key, OpenSSH's format. The first key seen is written
	 * here and every later login must match it: a changed key is refused
	 * and the link stays down until the file is edited.
	 */
	QString known_hosts_path;

	/*
	 * The port home listens on, on its loopback, for this server: a login
	 * there to localhost at this port is a login here.
	 */
	int listen_port = 0;
};

/*
 * The reverse link (project.md sec 19.9): a server out of reach -- a phone
 * on a carrier's network, behind NAT -- logs in to an ssh server at home
 * and has it listen on a port of its loopback, `ssh -R` as OpenSSH does it.
 * Each connection home forwards back is handed to the server's adopt() and
 * served as any login is, with this server's keys and limits, so the link
 * grants nobody anything: home needs this server's key besides.
 *
 * It keeps itself up. A thread dials, and redials after any failure, 2 s
 * after the first and doubling to a minute; a link that stood for a minute
 * starts that count again. Dead links are noticed by the TCP options the
 * terminal uses (sec 5.3), about a minute, with an SSH_MSG_IGNORE every
 * 30 s to keep a NAT's mapping. nudge() redials at once, for a network that
 * has just come back.
 */
class bssh_sshd_reverse : public QObject {
	Q_OBJECT

public:
	explicit bssh_sshd_reverse(QObject *parent = nullptr);
	~bssh_sshd_reverse() override;

	/*
	 * Starts the thread, which serves into `server` until stop(). False,
	 * with `error`, where the key cannot be made or read or the
	 * configuration names no host, user or port.
	 */
	bool start(const bssh_sshd_reverse_config_t &config, bssh_sshd *server, QString *error);

	/* Drops the link and returns once the thread has ended. Before the server's stop(). */
	void stop();

	/* Redials now if the link is down and waiting. */
	void nudge();

	/*
	 * Drops the link if it is up and dials again at once, for a network
	 * that has just changed under it; as nudge() where it is down.
	 */
	void redial();

	bool running() const { return m_running.load(); }
	bool up() const { return m_up.load(); }

	/*
	 * This end's public key as an authorized_keys line for home, already
	 * limited to what the link needs: no shell, no other forwarding, only
	 * this port to listen on.
	 */
	QString authorized_line() const { return m_authorized; }

	/*
	 * The line above for `key_path`'s key, creating the key if it is not
	 * there; empty, with `error`, where that fails. For a window that
	 * shows it before the link has ever started.
	 */
	static QString authorized_line_for(const QString &key_path, int listen_port, QString *error);

signals:
	/* One line about the link: dialled, up, refused, down, and why. */
	void logged(const QString &line);

	/* up() changed, from the link's thread. */
	void up_changed(bool up);

private:
	void run();
	bool link_once(int *stood_seconds);
	void wait(int seconds);

	bssh_sshd_reverse_config_t m_config;
	bssh_sshd *m_server = nullptr;
	QString m_authorized;

	int m_wake[2] = {-1, -1};
	std::thread m_thread;
	std::atomic<bool> m_stopping{false};
	std::atomic<bool> m_running{false};
	std::atomic<bool> m_up{false};
	std::atomic<bool> m_redial_now{false};   /* redial(): no wait after this link */
	std::mutex m_lifecycle;
	std::mutex m_socket_mutex;
	int m_socket = -1;   /* the connection to home while one stands, for stop() */
};

#endif /* BSSH_SSHD_REVERSE_H */
