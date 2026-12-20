#ifndef BSSH_SSH_SESSION_H
#define BSSH_SSH_SESSION_H

#include <QByteArray>
#include <QList>
#include <QStringList>

#include <functional>
#include <QDateTime>
#include <QMetaType>
#include <QObject>

#include <memory>
#include <QString>

#include "ssh/working_directory.h"

/*
 * One entry of a directory on the other end, as the file panel lists it
 * (project.md sec 6.4). Not "." or "..". A link is said as a link, and
 * whether it leads to a directory, so the panel can open it as one
 * without a second round trip per entry.
 */
struct bssh_remote_entry_t {
	enum kind_t { FILE, DIRECTORY, LINK, OTHER };

	QString name;
	kind_t kind = FILE;
	bool leads_to_directory = false;
	qint64 size = 0;
	QDateTime modified;
	quint32 permissions = 0;   /* the mode's permission bits, 07777 */
};

/*
 * bssh_ssh_session -- the SSH transport, behind an interface (project.md
 * sec 4).
 *
 * The design constraint this file exists to enforce: no libssh (or
 * libssh2) type may appear in this header, or in the terminal and UI
 * layers behind it. The library choice is still open -- libssh for its
 * higher-level PTY/keepalive handling, libssh2 for its BSD licence -- and
 * it stays swappable only for as long as nothing outside
 * src/ssh/ssh_session_libssh.cpp knows which one is in use.
 *
 * The second reason for the interface is testing: a fake implementation
 * replaying a captured byte stream is how the emulator and the input
 * router get tested without a server (sec 12.3). That fake lives in
 * test/, not here -- the shipping binary has no business carrying a
 * pretend SSH backend.
 *
 * There is no local PTY anywhere in this picture, on either platform. The
 * SSH channel IS the byte stream that feeds the emulator (sec 3, core
 * principle 1).
 */
class bssh_piece_map;

class bssh_ssh_session : public QObject {
	Q_OBJECT

public:
	/*
	 * Where this one session is, per project.md sec 5.3. The session only
	 * reports its state; the machine that drives reconnection -- backoff,
	 * jitter, network-change handling -- is bssh_conn_manager at M5, and
	 * deliberately not in here.
	 */
	enum state_t {
		DISCONNECTED,
		RESOLVING,
		CONNECTING,
		AUTHENTICATING,
		CONNECTED,
		FAILED
	};
	Q_ENUM(state_t)

	explicit bssh_ssh_session(QObject *parent = nullptr);
	~bssh_ssh_session() override;

	/*
	 * Builds the concrete transport. Defined by whichever backend is
	 * compiled in, which is how callers create a session without naming
	 * -- or including a header from -- the SSH library in use.
	 */
	static bssh_ssh_session *create(QObject *parent = nullptr);

	/*
	 * Builds a LOCAL transport -- a shell on a pseudo-terminal rather
	 * than an SSH connection (sec 2, sec 3). Empty shell means $SHELL,
	 * then /bin/sh.
	 *
	 * Beside create() rather than a flag on it, because the two build
	 * genuinely different things and a boolean parameter at every call
	 * site reads as a mode rather than as a choice of backend. Consults
	 * the same injected factory, so a test fakes a local session exactly
	 * as it fakes an SSH one.
	 */
	static bssh_ssh_session *create_local(const QString &shell,
	                                       const QString &working_directory = QString(),
	                                       QObject *parent = nullptr);

	/*
	 * Replaces what create() builds. This is the seam sec 12.3 asks for:
	 * "a fake implementation of this one interface, replaying a captured
	 * byte stream, is how the emulator gets tested without a server". The
	 * fake existed already, but nothing could get one INTO a
	 * bssh_session, so everything between the session and the transport
	 * -- reconnection, keepalive, how a clean exit differs from a drop --
	 * was reachable only by running against a real host.
	 *
	 * Null restores the built-in backend. Tests must do that in cleanup,
	 * or the next test builds a transport out of a factory whose captured
	 * state is gone.
	 */
	static void set_factory(std::function<bssh_ssh_session *(QObject *)> factory);

	state_t state() const { return m_state; }

	/*
	 * Named connect_to_host/disconnect_from_host rather than the obvious
	 * connect/disconnect: those two names are QObject's, and shadowing
	 * them in a QObject subclass is a trap for every caller that then has
	 * to qualify the base-class version.
	 */
	virtual void connect_to_host(const QString &host, quint16 port, const QString &user) = 0;
	virtual void authenticate_password(const QString &password) = 0;

	/* cols/rows, not pixels -- the remote side lays out a character grid. */
	virtual void open_shell(int cols, int rows) = 0;

	/*
	 * Run this instead of a shell (project.md sec 8.6's -e), argv-style
	 * and empty for the ordinary case. Set before the shell is opened;
	 * afterwards there is nothing left to decide.
	 *
	 * On the interface because both transports answer it, and they answer
	 * it the way their own tradition does. A local shell EXECS the words
	 * as given, with no shell between them, which is what xterm's -e
	 * means. SSH has no argv on the wire -- an exec request carries one
	 * string, which the far end hands to the account's shell -- so the
	 * words are joined with spaces there, which is what `ssh host ls -l`
	 * does and is why that one needs quoting and the local one does not.
	 * The difference is the protocols', not ours, and hiding it would
	 * mean pretending one of them can do what it cannot.
	 */
	virtual void set_command(const QStringList &command) = 0;

	/*
	 * The next shell is a byte stream rather than a terminal: no pty, so the
	 * far end's line discipline cannot rewrite what is carried, which is what
	 * a binary protocol needs (sec 5.6). Only SSH has one to leave out.
	 */
	virtual void set_raw_channel(bool raw) { Q_UNUSED(raw); }
	virtual void resize(int cols, int rows) = 0;
	/*
	 * A cell's size in pixels, told with the next size: a program reads the
	 * window's pixels to fit a picture to the cells, and kitten icat refuses
	 * a terminal that says none.
	 */
	void set_cell_pixels(int width, int height) {
		m_cell_width = qMax(0, width);
		m_cell_height = qMax(0, height);
	}

	virtual void send(const QByteArray &bytes) = 0;

	/* Bytes given to send() that the far end has not taken yet, for a sender
	 * with more than it wants held (bssh_tty_transfer). */
	virtual qint64 unsent() const { return 0; }
	virtual void disconnect_from_host() = 0;

	/*
	 * How often to prove the connection is still there, in seconds; 0
	 * disables it (project.md sec 4, sec 5.3).
	 *
	 * This is on the interface rather than inside one implementation
	 * because it is a property of the connection, not of the library: a
	 * libssh2 backend would satisfy it with libssh2_keepalive_config, and
	 * the fake used by the tests satisfies it by recording the value.
	 *
	 * The interval belongs to the host's preset (keepalive_seconds), so a
	 * jump box on a hostile NAT can be told to speak up more often than a
	 * machine on the LAN.
	 */
	virtual void set_keepalive(int seconds) = 0;

	/*
	 * The TERM string the remote is told about, and whether to ask for
	 * compression (sec 10.2). Both come from the host's preset and both
	 * must be set BEFORE the shell is opened -- TERM is sent with the PTY
	 * request, and compression is negotiated during the handshake, so
	 * neither can be changed on a live connection.
	 *
	 * TERM matters more than it looks: it is the whole contract with the
	 * remote about what this terminal can do, and a switch that only
	 * understands "vt100" gets a different answer from a modern box.
	 */
	virtual void set_term(const QString &term) = 0;
	virtual void set_compression(bool compression) = 0;

	/* Whether the weak algorithms of old equipment may be used
	 * (ssh/old_algorithms.h); SSH alone has any. */
	virtual void set_old_algorithms(bool allowed) { Q_UNUSED(allowed); }

	/* Whether the server may use this computer's agent (ssh/agent_forward.h);
	 * SSH alone has one. */
	virtual void set_forward_agent(bool forward) { Q_UNUSED(forward); }

	/* Whether to offer the media APC a channel of its own: a loopback
	 * port on the server forwarded here (ssh/media_forward.h). SSH alone. */
	virtual void set_want_media(bool want) { Q_UNUSED(want); }

	/* Which of the user and the port given to connect_to_host() nobody
	 * gave, and ~/.ssh/config may (bssh_profile_t::user_assumed). */
	virtual void set_assumed(bool user, bool port) { Q_UNUSED(user); Q_UNUSED(port); }

	/*
	 * A specific private key to offer, or empty for the default
	 * identities (sec 10.5, sec 11). Set before authentication; it is an
	 * ADDITION to what would be tried anyway rather than a restriction,
	 * which is what OpenSSH's IdentityFile means in the absence of
	 * IdentitiesOnly.
	 *
	 * On the interface for the same reason keepalive is: it is a property
	 * of the connection rather than of the library. This is the field an
	 * imported `~/.ssh/config` fills in -- without it, a host whose key is
	 * not one of the four default names silently falls through to a
	 * password prompt it may have no way to answer.
	 *
	 * The PATH only. The key itself is never read here, never copied into
	 * the profile store, and never leaves the disk it lives on.
	 */
	virtual void set_identity_file(const QString &path) = 0;

	/*
	 * BeerSSH's own private keys to offer (sec 11, model/key_ring.h), as
	 * text, before any file or agent and in this order. Set before
	 * connecting. The default offers none.
	 */
	virtual void set_offered_keys(const QList<QByteArray> &keys) { Q_UNUSED(keys); }

	/*
	 * The bastion to reach the host through, as OpenSSH's ProxyJump
	 * writes it, or empty for a direct connection (sec 10.5). Set before
	 * connecting -- the route to a host is chosen when the connection is
	 * made and cannot be changed under a live one.
	 *
	 * The SSH session to the host runs end-to-end INSIDE the tunnel: the
	 * host key checked, the credentials offered, and the shell opened are
	 * all the target's, and the bastion carries bytes it cannot read.
	 * That is the whole point of ProxyJump over logging in and typing
	 * ssh again, and it is why this is a transport option rather than a
	 * different way of spelling the host.
	 */
	virtual void set_proxy_jump(const QString &spec) = 0;

	/* Answers host_key_unknown/host_key_changed: trust it and continue. */
	virtual void accept_host_key() = 0;

	/* Answers key_passphrase_required. */
	virtual void supply_key_passphrase(const QString &passphrase) = 0;

	/*
	 * Answers questions_asked, one answer per prompt in its order. The
	 * default does nothing: a transport that never asks is never answered.
	 */
	virtual void answer_questions(const QStringList &answers) { Q_UNUSED(answers); }

	/* Answers jump_asks, and goes to the jump host and nowhere else. */
	virtual void answer_jump(const QStringList &answers) { Q_UNUSED(answers); }

	/*
	 * Moving this live connection to another process (project.md sec 8.4).
	 *
	 * The giving side calls export_transport(), which stops the connection
	 * between packets and hands back its state and the descriptors that
	 * carry it -- the SSH socket, or the pty master. Nothing is sent and
	 * nothing is consumed, so if the move does not happen,
	 * resume_transport() carries on as before. Once the receiver has it,
	 * release_transport() lets go without sending anything: no
	 * disconnect, no channel close, no SIGHUP. The connection is the
	 * receiver's now.
	 *
	 * The receiving side makes an empty transport of the same kind() with
	 * create_for_import() and calls import_transport() before anything
	 * else. On success it is CONNECTED and the descriptors are its own; on
	 * failure they are still the caller's to close.
	 *
	 * A kind() of "" cannot move: the default for a transport that has
	 * not been taught to, which says so rather than pretending.
	 */
	virtual QString kind() const { return QString(); }
	virtual bool export_transport(QByteArray &state, QList<int> &fds, QString *why);
	virtual void release_transport() {}
	virtual void resume_transport() {}
	virtual bool import_transport(const QByteArray &state, const QList<int> &fds, QString *why);
	static bssh_ssh_session *create_for_import(const QString &kind, QObject *parent = nullptr);

	/*
	 * Runs a short command beside the shell, never in it, and answers with
	 * side_output_ready(): what it printed on stdout, at most 64 KiB, after
	 * it ends or after `deadline_ms`, five seconds unless asked. Over SSH a
	 * second channel of the same connection; locally a process. What lists
	 * tmux and screen sessions on connect (model/multiplexer.h), and what
	 * pairs a host over fuzznet, which a phone's host takes longer over.
	 *
	 * The default answers empty, a turn of the event loop later: a
	 * transport that cannot run one says nothing ran, not something did.
	 */
	virtual void run_on_the_side(const QString &command, int deadline_ms = 5000);

	/*
	 * Ends the shell and starts this command in its place, on the same
	 * connection, at the same size -- without announcing an exit, since
	 * nothing ended as far as the session is concerned. How a tab
	 * switches to another tmux or screen session (sec 10.2a): the old
	 * client sees its terminal hang up and detaches, and the new command
	 * attaches. Words as set_command() takes them.
	 *
	 * The default does nothing: a transport that cannot is one where the
	 * drawer's choice has no effect, which is better than a guess.
	 */
	virtual void restart_shell(const QStringList &command) { Q_UNUSED(command); }

	/*
	 * Where the shell on the other end is, for a file dropped on its
	 * terminal (sec 6.4); answered by working_directory_found(). Over SSH
	 * the probe in ssh/working_directory.h on a channel of its own, so it
	 * never waits on the tmux listing; locally the child's /proc. The
	 * default answers that nothing is known, a turn later.
	 */
	virtual void find_working_directory();

	/*
	 * Copies local files and directories into `directory` on the other
	 * end -- empty for the home directory -- never replacing what is
	 * there (bssh_free_name). Over SSH by SFTP on this connection, a piece
	 * at a time so the shell beside it keeps running; locally a copy on
	 * a thread of its own. upload_progress() as it goes, upload_finished()
	 * once, with the names it wrote. The default refuses.
	 */
	virtual void upload(const QStringList &paths, const QString &directory);

	/*
	 * Stops the copy under way, removing the file it was half-way through
	 * -- a dropped file too large, or dropped by mistake, need not be sat
	 * out. upload_finished() follows with BSSH_COPY_STOPPED as the reason.
	 */
	virtual void cancel_upload() {}

	/*
	 * The file panel (sec 6.4): a directory on the other end, listed --
	 * empty for the home directory. Over SSH by SFTP on this connection, a
	 * session opened for the listing and freed after it, so nothing is
	 * held open while the panel shows; a piece at a time like upload().
	 * directory_listed() once, with the path as the server canonicalises
	 * it, and `why` set when it could not be read. The default answers
	 * that this connection has no files to list.
	 */
	virtual void list_directory(const QString &path);

	/*
	 * Copies remote files and directories into a local `directory`, never
	 * replacing what is there (bssh_free_name), as upload() is the other
	 * way: download_progress() as it goes, download_finished() once with
	 * the names it wrote. cancel_download() removes the file half-written.
	 * The default refuses.
	 */
	virtual void download(const QStringList &paths, const QString &directory);
	virtual void cancel_download() {}

	/*
	 * One file copied as download() copies it, but in the order `pieces`
	 * asks -- the piece its reader wants first (sec 6.4, *Playing a
	 * file*) -- each marked there once it is on disk. The staging file is
	 * `pieces->staging()`, in a `directory` made for it. The default copies
	 * in order with download() and says so on the map.
	 */
	virtual void download_pieces(const QString &path, const QString &directory,
	                             std::shared_ptr<bssh_piece_map> pieces);

	/*
	 * Holds the copy under way between two of its pieces, or lets it go
	 * on (the panel's transfer tiles, sec 6.4). Nothing is half-sent while
	 * held: each piece is a whole read or write. The default holds nothing.
	 */
	virtual void pause_upload(bool paused) { Q_UNUSED(paused); }
	virtual void pause_download(bool paused) { Q_UNUSED(paused); }

	/*
	 * The file panel's changes on the other end (sec 6.4): a rename to
	 * `to`, which never replaces what is there; a new directory; or a
	 * removal, a directory's contents with it, a piece at a time.
	 * remote_changed() once. The default refuses.
	 */
	enum change_t { RENAME, MAKE_DIRECTORY, REMOVE };
	virtual void change_remote(change_t change, const QString &path, const QString &to = QString());

signals:
	/* What the SSH config files set on the connection being made, each as
	 * OpenSSH writes it; empty when nothing (sec 10.5). */
	void config_used(const QStringList &used);

	void working_directory_found(const bssh_working_directory_t &found);
	void upload_progress(qint64 done, qint64 total);
	void upload_finished(bool ok, const QString &directory, const QStringList &written,
	                     const QString &why);
	void directory_listed(const QString &path, const QList<bssh_remote_entry_t> &entries,
	                      const QString &why);
	void download_progress(qint64 done, qint64 total);
	void download_finished(bool ok, const QString &directory, const QStringList &written,
	                       const QString &why);
	void remote_changed(bool ok, const QString &path, const QString &why);

	/* What run_on_the_side() printed; empty when it printed nothing or failed. */
	void side_output_ready(const QByteArray &output);

	void bytes_received(const QByteArray &bytes);

	/* The media channel: listening at `address`, for `token` first; and
	 * what arrived on it. */
	void media_socket_ready(const QString &address, const QByteArray &token);
	void media_opened(int stream, int rate, int channels);
	void media_pcm(int stream, const QByteArray &pcm);
	void media_closed(int stream);
	void state_changed(bssh_ssh_session::state_t state);
	void failed(const QString &reason);

	/*
	 * The remote shell ended by itself -- the user typed `exit`, or the
	 * command finished. This is NOT a dropped connection, and everything
	 * downstream has to be able to tell the difference: reconnecting a
	 * shell somebody deliberately exited reopens it forever.
	 */
	void shell_exited(int exit_status);

	/*
	 * Key authentication did not get us in, so a password is needed.
	 * Emitted instead of assuming one: prompting before trying a key is
	 * how a client asks for a credential the user does not need to give,
	 * and it is what every other SSH client gets right.
	 */
	void password_required();

	/*
	 * The server refused the password just offered. The connection stays
	 * open for another: a refusal is not an outage, and failing the
	 * connection here is what let the reconnect machinery dial again and
	 * offer the same wrong password, ten times, to a server counting
	 * failures -- the way to be blackholed (sec 11).
	 */
	void password_rejected();

	/*
	 * The server asks questions of its own (keyboard-interactive, RFC
	 * 4256): a one-time code, a choice of second factor, a new password.
	 * `note` is what it said around them, possibly empty; `echo` says
	 * which answers may be shown as they are typed. All of it is the
	 * server's text and nothing here vouches for it. A question that is
	 * plainly the account's password is asked as password_required
	 * instead, so a stored one answers it.
	 */
	void questions_asked(const QString &note, const QStringList &prompts, const QList<bool> &echo);

	/*
	 * The answers were refused, the password among them if one was asked
	 * for, and the server does not say which was wrong. The questions
	 * come again from the start, on this connection.
	 */
	void answers_rejected();

	/*
	 * The jump host's login (sec 10.5), before there is a route to the
	 * target: whatever it asks, with `who` it is as [user@]host[:port].
	 * `password` is its account's password, which a reconnect may answer
	 * with one it took before; a code or a key's passphrase is not.
	 */
	void jump_asks(const QString &who, const QString &note, const QStringList &prompts,
	               const QList<bool> &echo, bool password);

	/* It refused the last answer. What it wants comes again by itself. */
	void jump_refused();

	/*
	 * What the server says before anybody is in (SSH_MSG_USERAUTH_BANNER):
	 * a legal notice, or where to go to approve this login. Its text as it
	 * came; whoever shows it makes it fit to show.
	 */
	void banner_received(const QString &text);

	/*
	 * No way in that anything here could offer, such as a server taking
	 * only keys when none of ours is one it knows. Followed by failed()
	 * with the words for it; said apart from it because dialling again
	 * cannot change the answer.
	 */
	void login_refused();

	/*
	 * A private key exists but did not get us in unaided, which usually
	 * means it is passphrase-protected and no agent is loaded. Asked
	 * before falling back to a password, because unlocking the key is
	 * what the user almost certainly wants.
	 */
	void key_passphrase_required();

	/* The passphrase opens none of the locked keys; another may. Nothing
	 * was sent, so the server has counted no failure. */
	void key_passphrase_rejected();

	/*
	 * The host is not in our known-hosts store. The connection is HELD
	 * open, not failed: nothing continues until someone answers
	 * accept_host_key() or disconnects. Never accepted silently (sec 11).
	 */
	void host_key_unknown(const QString &fingerprint);

	/*
	 * The host's key is not the one we recorded. Same hold, different
	 * weight: this is what a man-in-the-middle looks like, and it is also
	 * what a reinstalled server looks like, so it must be answered by a
	 * person rather than by a policy.
	 */
	void host_key_changed(const QString &fingerprint);

	/*
	 * The host's key appears in a known-hosts file marked @revoked
	 * (sec 11). Not a prompt and never offered as one: somebody went out
	 * of their way to mark this key as no longer trusted, and the answer
	 * to "shall I trust it anyway?" is not the app's to ask. libssh
	 * reports such a key as merely unknown, so this is detected here
	 * rather than taken from it.
	 */
	void host_key_revoked(const QString &fingerprint);

protected:
	void set_state(state_t state);
	int m_cell_width = 0;
	int m_cell_height = 0;

	/* Null unless a test installed a factory; create() consults it first. */
	static bssh_ssh_session *create_from_factory(QObject *parent);

private:
	state_t m_state;
};

Q_DECLARE_METATYPE(bssh_working_directory_t)
Q_DECLARE_METATYPE(bssh_remote_entry_t)

#endif /* BSSH_SSH_SESSION_H */
