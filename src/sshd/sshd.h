#ifndef BSSH_SSHD_H
#define BSSH_SSHD_H

#include <QByteArray>
#include <QObject>
#include <QString>

#include <atomic>
#include <functional>
#include <list>
#include <memory>
#include <mutex>
#include <thread>

#include "sshd/login_throttle.h"

struct bssh_sshd_config_t {
	/* The directory served as "/". */
	QByteArray root;

	/* Created, as ed25519, if it does not exist. */
	QString host_key_path;

	/* OpenSSH's format; re-read at every login, so an edit applies to the next one. */
	QString authorized_keys_path;

	/*
	 * A password's salted hash, written by set_password(); re-read at every
	 * login like the keys. No file, or an empty path, is no password login.
	 */
	QString password_path;

	QByteArray bind_address = "0.0.0.0";

	/* 0 asks the system for any free port; port() says which. */
	int port = 8022;

	/* A connection beyond this is closed at once, before key exchange. */
	int max_connections = 4;

	/*
	 * How long a client has to finish the key exchange, in seconds.
	 * Generous for a phone on bad Wi-Fi; see serve().
	 */
	long exchange_seconds = 30;
	/*
	 * The session helper (project.md sec 5.6), or empty for none, which is
	 * the default: with one, a login may also run "beerssh-session version"
	 * and "beerssh-session attach NAME" -- that program and nothing else --
	 * which is a shell as this user, outside the folder above.
	 */
	QByteArray session_helper;

	/*
	 * Android's logcat, dumpsys and getprop answered for exactly the
	 * command lines src/sshd/device_tools.h takes (sec 19.8): what adb's
	 * shell was asked for, on a phone whose debugging is off. Off unless
	 * switched on.
	 */
	bool device_tools = false;

	/*
	 * Where the helper is served and this host can pair a device for
	 * fuzznet (sec 5.6): a login may also run "beersshd --fuzznet-pair",
	 * BeerSSH's Pair Over Fuzznet, and is answered with the device image
	 * as the desktop's beersshd prints it. Called on the connection's
	 * thread, it must not block: it starts the pairing wherever the host
	 * is kept and calls `done` once, from any thread, with the image or
	 * with empty and why. It may be called after the client has gone.
	 */
	using pair_done_t = std::function<void(const QByteArray &image, const QString &why)>;
	std::function<void(pair_done_t done)> pair_device;

	/*
	 * Where device_tools is on and this platform can install (sec 19.8):
	 * a login may run "install PATH" for an APK in the folder, adb's own
	 * word (device_tools.h), and is answered with what the installer
	 * said. Called on the connection's thread with the APK's full path,
	 * it must not block: it calls `done` once, from any thread, with
	 * whether the package was installed and a line saying so or why. It
	 * may be called after the client has gone.
	 */
	using install_done_t = std::function<void(bool installed, const QString &message)>;
	std::function<void(const QString &apk, install_done_t done)> install_package;

	/*
	 * Where device_tools is on, the tunnel to adb (sec 19.8): a login's
	 * direct-tcpip channel -- `ssh -L 5555:adb:5555`, `ssh -W adb:5555` -- to
	 * "adb" or "adb-pair" reaches this machine's adbd on the loopback, at
	 * the port this answers for wireless debugging's connecting (false) or
	 * pairing (true) service, -1 for none. A channel to 127.0.0.1, ::1 or
	 * localhost is taken only at one of those ports, and every other is
	 * refused: nothing else on the loopback is the login's to reach. Called
	 * on the connection's thread.
	 */
	std::function<int(bool pairing)> adb_port;
};

/*
 * beersshd's server: SFTP and nothing else, inside one directory, to keys
 * listed in one file (project.md sec 19).
 *
 * No shell, no exec, no forwarding -- except, where session_helper is set,
 * the helper's two commands, and where device_tools is, adb's tools and a
 * tunnel to adb. Keys, and a password where one is set
 * (the holder, 2026-10-09: a key has to be carried to the phone first, and
 * a password does not). Modern scp runs over
 * SFTP and so works; `scp -O`, the legacy protocol, is an exec request
 * and is refused with the rest.
 *
 * A thread accepts, and each connection gets its own thread for the life
 * of the connection -- libssh's SFTP server reads the channel blocking,
 * and the connection limit is what bounds the threads.
 */
class bssh_sshd : public QObject {
	Q_OBJECT

public:
	explicit bssh_sshd(QObject *parent = nullptr);
	~bssh_sshd() override;

	/* Listens. On failure nothing is left running and `error` says why. */
	bool start(const bssh_sshd_config_t &config, QString *error);

	/*
	 * Stops listening and drops every connection; returns once all have
	 * ended. Safe from any thread, and against a start() on another: on
	 * Android the time limit arrives on the platform's main thread, which
	 * is not Qt's, and has to stop the server there and then (sec 19.5).
	 */
	void stop();

	bool running() const { return m_running.load(); }

	/*
	 * Serves a socket somebody else connected, as if it had been accepted:
	 * the same logins, keys and limits. The reverse link's (sec 19.9),
	 * whose connections arrive over its login at home rather than at the
	 * listener. `peer` is what the log calls it. Takes the descriptor,
	 * which is closed when served or refused; false, leaving it to the
	 * caller, when the server is not running.
	 */
	bool adopt(int fd, const QString &peer);

	/*
	 * Whether a socket is listening now. A running server whose listener
	 * the system took away -- Android does, when the network goes --
	 * runs on without one and listens again, by itself, once the address
	 * can be bound again; this is false in between.
	 */
	bool listening() const { return m_running.load() && m_listening.load(); }
	int port() const { return m_port; }
	int connections() const { return m_live.load(); }

	/* Wrong passwords across connections, for the login callback. */
	bssh_login_throttle &throttle() { return m_throttle; }

	/* "SHA256:..." as ssh(1) prints it, for the user to check on first connect. */
	QString host_key_fingerprint() const { return m_fingerprint; }

	const bssh_sshd_config_t &config() const { return m_config; }

	/*
	 * How many lines of an authorized-keys file would let a key in, by
	 * the same parse a login uses -- so a line with options, which a
	 * login skips, is not counted either.
	 */
	static int usable_keys(const QByteArray &text);

	/*
	 * Sets the login password, or with an empty one removes it. What is
	 * written is PBKDF2-SHA256 over a random salt -- never the password --
	 * to a file only the owner can read. False, with `error`, when that
	 * could not be done.
	 */
	static bool set_password(const QString &path, const QString &password, QString *error);

	/* Whether `path` holds a password a login could match. */
	static bool has_password(const QString &path);

	/* Whether `password` is the one `path` holds; constant time in the hash. */
	static bool password_matches(const QString &path, const QByteArray &password);

	/* Opaque; named here only so libssh's C callbacks can reach it. */
	struct connection_t;

signals:
	void connections_changed(int count);

	/* One line about a connection: who logged in, what was refused. */
	void logged(const QString &line);

	/* listening() changed, from the accepting thread. */
	void listening_changed(bool listening);

	/*
	 * A file a client wrote, removed or renamed, by its path on this
	 * device; from the connection's thread. The keeper hands it to the
	 * platform, which on Android tells MediaStore (sec 19.6).
	 */
	void file_changed(const QString &path);

private:
	void accept_loop();
	void take(void *session, const QString &peer);
	void take_adopted(void *bind);
	void serve(connection_t *connection);
	void serve_channels(connection_t *connection);
	void reap(bool all);

	bssh_sshd_config_t m_config;
	void *m_bind = nullptr;   /* ssh_bind, kept out of this header */
	int m_port = 0;
	QString m_fingerprint;

	int m_wake[2] = {-1, -1};
	bssh_login_throttle m_throttle;
	std::atomic<bool> m_stopping{false};
	std::thread m_accepting;
	std::atomic<bool> m_running{false};
	std::atomic<bool> m_listening{false};
	std::mutex m_lifecycle;   /* start() and stop() against each other */

	std::mutex m_mutex;
	std::list<std::unique_ptr<connection_t>> m_connections;
	std::list<std::pair<int, QString>> m_adopted;   /* adopt()'s, for the accepting thread */
	std::atomic<int> m_live{0};
};

#endif /* BSSH_SSHD_H */
