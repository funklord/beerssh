#ifndef BSSH_SESSION_H
#define BSSH_SESSION_H

#include <QSize>
#include <QDateTime>
#include <QElapsedTimer>
#include <QJsonObject>
#include <QObject>
#include <QSet>
#include <QString>

#include <memory>

#include "model/multiplexer.h"
#include "model/profile.h"
#include "model/tty_drag.h"
#include "model/tty_transfer.h"
#include "ssh/ssh_session.h"
#include "term/scrollback.h"

class QTimer;
class bssh_emulator;
class bssh_media_audio;
class bssh_input_router;

/*
 * bssh_session -- one connection and everything that belongs to it
 * (project.md sec 3, core principle 2).
 *
 * The transport, the emulator, the screen, the scrollback, the images and
 * the input router all live here, and NOT in a widget. A view attaches to
 * a session and can be destroyed and rebuilt at will: that is what makes
 * tabs, split panes, Android activity recreation and background survival
 * bookkeeping rather than surgery.
 *
 * The rule that keeps it true: if a piece of state would be wrong after
 * the window closed and reopened, it belongs here.
 */
class bssh_piece_map;

struct bssh_kitty_notification_t;

class bssh_session : public QObject {
	Q_OBJECT

public:
	explicit bssh_session(const bssh_profile_t &profile, QObject *parent = nullptr);
	~bssh_session() override;

	const bssh_profile_t &profile() const { return m_profile; }

	/*
	 * The host row was edited under a session that is already open.
	 *
	 * This copy is taken once, at construction, and used for everything
	 * the session does afterwards -- what a reconnect dials, which
	 * identity file and jump host it uses, what the tab is called, and
	 * which preset a propagation pass thinks it follows. Nothing used to
	 * refresh it, so an edit made while connected was inert until the tab
	 * was closed, and worse than inert in two places: a later preset edit
	 * re-resolved against the STALE overrides and undid the change for
	 * good, and storing a password wrote the whole stale row back over
	 * the edited one.
	 *
	 * The id is not allowed to change -- that would make this a different
	 * host rather than an edited one.
	 */
	void set_profile(const bssh_profile_t &profile);

	/*
	 * The resolved settings for this host: the preset's values with the
	 * host's own overrides applied (sec 10.1), as bssh_settings_resolver
	 * produced them.
	 *
	 * They live on the session rather than being looked up by whatever
	 * widget needs one, for the reason sec 3 puts all session state here:
	 * a pane can be destroyed and rebuilt by a layout change, and a view
	 * that resolved its own font would go back to the default every time
	 * the window was narrow enough to collapse the splits.
	 *
	 * Empty until someone sets them, which is honest -- a session created
	 * from a bare host:port has no preset behind it.
	 */
	const QJsonObject &settings() const { return m_settings; }

	/* Whether the person is to be told a clipboard write was refused: true
	 * the first time this session is asked. */
	bool note_clipboard_refused() {
		const bool first = !m_told_clipboard_refused;
		m_told_clipboard_refused = true;
		return first;
	}
	/* The same for a clipboard read: told the first time, then silent. */
	bool note_clipboard_read_refused() {
		const bool first = !m_told_clipboard_read_refused;
		m_told_clipboard_read_refused = true;
		return first;
	}

	/*
	 * Whether a clipboard question for this session is on screen: one at
	 * a time, so a program asking in a loop raises one question, and the
	 * rest go unanswered.
	 */
	bool clipboard_question_open = false;
	void set_settings(const QJsonObject &settings);

	/*
	 * How far the user has zoomed this session's text, in points on top
	 * of whatever the settings above resolve to (sec 9.5).
	 *
	 * It lives here for the reason the comment on settings() gives: a
	 * pane is destroyed and rebuilt by any layout change, so a zoom kept
	 * on the widget would be lost the first time the window was narrowed
	 * enough to collapse a split -- which is the moment somebody is most
	 * likely to want bigger text.
	 *
	 * Not persisted, and that is the deliberate half: a zoom is what this
	 * session looks like right now, while what a HOST should look like is
	 * a preset field with an editor and an override badge behind it
	 * (sec 10.1). Writing a zoom into either would quietly answer a
	 * question the user did not ask.
	 */
	int font_zoom() const { return m_font_zoom; }
	void set_font_zoom(int steps);

	bssh_emulator *emulator() const { return m_emulator; }
	bssh_media_audio *media_audio() const { return m_media_audio; }
	bssh_input_router *input_router() const { return m_input_router; }
	bssh_ssh_session *transport() const { return m_transport; }

	/*
	 * The tab label: the OSC title the remote set, falling back to the
	 * profile name (sec 8.3). Never the widget's idea of a title.
	 */
	QString title() const;

	/*
	 * title() with what a program's OSC 9;4 says in front of it -- "45% ",
	 * "failed 45% ", "busy ", "paused 45% " -- for a tab and a window
	 * title. Not part of title(), which is also what is saved.
	 */
	QString tab_title() const;
	QString progress_prefix() const;

	bssh_ssh_session::state_t state() const;
	bool is_live() const;


	/*
	 * Whether a view is showing this session right now (sec 8.4: exactly
	 * one place, or none at all).
	 *
	 * Readable because the registry has to know it: a notification is for
	 * the session you are NOT looking at, and the window-level handlers
	 * cannot answer it -- each one knows only whether IT is showing the
	 * session, so with two windows open every one of them would have to
	 * agree, and none of them holds a pointer to another.
	 */
	bool is_on_screen() const { return m_on_screen; }

	/*
	 * Stopped on a question only a person can answer: a host key, a password,
	 * a passphrase. It is not connecting, because nothing happens until
	 * somebody looks: the Fold read "1 session connecting" for an hour on
	 * 2026-11-07, at a key prompt on a locked phone.
	 */
	bool asking() const { return m_asking; }

	/*
	 * True when the remote shell ended by itself rather than the
	 * connection dropping. Reconnecting one of these reopens a shell the
	 * user deliberately exited, which is the difference between a
	 * terminal that survives a flaky network and one that will not let
	 * you leave.
	 */
	bool exited_cleanly() const { return m_remote_exited; }
	int exit_status() const { return m_exit_status; }

	/* How the transport reports each kind of ending. */
	void note_remote_exit(int exit_status);
	void note_connection_lost();

	/*
	 * Connects. No password up front: keys are tried first, and one is
	 * requested through needs_password() only if they fail.
	 */
	void connect_to_host();

	void supply_password(const QString &password);

	/* The server's own questions answered, one per prompt of needs_answers. */
	void supply_answers(const QStringList &answers);

	/*
	 * The jump host's, one per prompt of jump_needs_answers. Not the same
	 * call as the target's: an answer given for one machine must not be
	 * able to reach the other.
	 */
	void supply_jump_answers(const QStringList &answers);

	/* The jump host refused the last answer, since this session got in. */
	bool jump_refused() const { return m_jump_refused; }

	/*
	 * Whether this host's keys of BeerSSH's own wait for a fingerprint: it
	 * asks for one (sec 11), the device can, and there is a key to use.
	 * Withheld until the answer is given here, so a road to a connection
	 * that forgets to ask offers none. Given once it holds for the tab's
	 * life, as an accepted password does, for reconnects nobody watches.
	 */
	bool keys_want_a_fingerprint() const;
	void set_fingerprint_given(bool given) { m_fingerprint_given = given; }

	/* Trust the host key that is being asked about, and carry on. */
	void accept_host_key();

	/*
	 * Unlocks the private key. Not retained: unlike the password, this
	 * never needs replaying -- a reconnect re-runs key auth, and holding
	 * a key passphrase for the life of a session would be strictly worse
	 * than the password case sec 11 already dislikes.
	 */
	void supply_key_passphrase(const QString &passphrase);

	/* The last passphrase opened no key, so the question is asked again. */
	bool key_passphrase_refused() const { return m_key_passphrase_refused; }

	/* True when this session got in without a password at all. */
	bool used_key_auth() const { return m_used_key_auth; }

	/*
	 * The server refused a password since this session last got in
	 * (sec 11). The window asks the user rather than offering a stored
	 * password again, and the reconnect manager does not dial: a refusal
	 * is not an outage, and retrying it is how a server counting failures
	 * blackholes the client. Cleared only by getting in.
	 */
	bool password_refused() const { return m_password_refused; }

	/*
	 * The last refusal was of answers to the server's questions, which
	 * does not say which was wrong -- a code, or the password with it. No
	 * password is remembered as refused for it, since the one typed may
	 * have been right; but a kept or stored one is not offered again
	 * either, or a wrong one could never be put right.
	 */
	bool answers_refused() const { return m_answers_refused; }

	/*
	 * Nothing to gain by dialling again by ourselves: the server refused
	 * a password, or answers, or has no way in that we could offer. The
	 * reconnect manager's question; cleared by getting in.
	 */
	bool login_refused() const { return m_password_refused || m_login_refused || m_jump_refused; }

	/*
	 * Whether this password is one the server has refused, so offering it
	 * cannot work. supply_password() checks it too; the window asks first
	 * so it can say why it is asking.
	 */
	bool was_refused(const QString &password) const;

	/*
	 * Reconnect after a drop. A NEW remote shell: the running program and
	 * the working directory are gone, and only the local scrollback
	 * survives (sec 5.3). Callers must not present this as resumption.
	 */
	void reconnect();

	/*
	 * A device for BeerSSH paired to this host's beersshd over fuzznet
	 * (sec 5.6), asked over this SSH connection: `beersshd --fuzznet-pair`
	 * run beside the shell, in fuzznet's default store there. Answered by
	 * fuzznet_paired, with the image, or empty and why not.
	 */
	void pair_over_fuzznet();

	/*
	 * Puts a public key into this host's authorized_keys over the
	 * connection that is up (model/key_install.h); key_installed answers,
	 * once, whatever happens to the connection meanwhile.
	 */
	void install_key(const QString &public_line);

	/*
	 * Puts beerssh-session on this host, in ~/.local/share/beerssh, so that
	 * the next connection's shell outlives a drop (model/session_helper.h).
	 * session_helper_placed() says how it went. Only where somebody asked:
	 * it leaves a program on somebody's server.
	 */
	void install_session_helper();
	/* Whether this host has none, and could be given one. */
	bool can_place_session_helper() const;

	/* Whether install_key() has somewhere to put one: a shell over SSH. */
	bool can_install_key() const;

	void disconnect_from_host();

	/* True when the last disconnect was asked for rather than suffered. */
	bool disconnect_was_requested() const { return m_user_disconnected; }

	/* Grid size for this session, from whichever view is showing it. */
	void resize(int cols, int rows);

	/*
	 * While held -- by a pane container laying its panes out -- a resize
	 * reaches the screen and not the remote, which is told the size in
	 * force when the last hold goes, if it changed. Counted, so two
	 * holders do not release each other's.
	 */
	void hold_size(bool held);

	/* Shown or hidden -- drives whether a bell counts as unseen. */
	void set_on_screen(bool on_screen);
	/* A window gives it a pane, or takes one away: the size rule's question
	 * (hold_size). Counted, since one window may build before the other lets go. */
	void count_pane(bool given);

	/*
	 * What the connection has actually carried, for Connection Details
	 * (sec 5.3). Reported from the phone 2026-10-12: a session said
	 * "connected" and showed nothing, and telling a silent server from
	 * keys that never left from output that was never drawn took adb, a
	 * cable and an hour -- and the state was gone before the one test
	 * that separates them could run. These answer it from the session's
	 * own menu: since the last connect, how much each way and when.
	 */
	qint64 bytes_in() const { return m_bytes_in; }
	qint64 bytes_out() const { return m_bytes_out; }
	QDateTime last_in() const { return m_last_in; }
	QDateTime last_out() const { return m_last_out; }
	QDateTime connected_at() const { return m_connected_at; }
	int connections() const { return m_connections; }

	/*
	 * Which shell on the server is this session's (sec 5.6), for the saved
	 * layout. Empty for a session with none. Given back to a session restored
	 * from a layout, it finds that shell again: Android ends an app without
	 * asking, and a name kept only here would leave the shell running there,
	 * reachable from nothing, for ever.
	 */
	QByteArray kept_name() const { return m_resume_name; }

	/*
	 * Whether this session's shell is kept on the server now, and whether the
	 * host keeps every update for it (sec 5.6's Serial) or may drop the oldest
	 * when its log is full (Live). Switched during a session, with no reconnect.
	 * Serial pauses the program rather than lose anything.
	 */
	bool is_kept() const { return m_resume == RESUME_ACTIVE; }
	bool keeps_every_update() const { return m_keep_every_update; }
	void set_keeps_every_update(bool keep);
	void restore_kept_name(const QByteArray &name) {
		m_resume_name = name;
		m_resume_restored = !name.isEmpty();
	}

	/*
	 * Whether anything has ever asked this session to connect. Not the
	 * same as having connected: a host tapped while offline was asked and
	 * failed, and is worth retrying when the network returns; a restored
	 * tab was never asked, and is not (sec 8.4).
	 */
	bool was_asked_to_connect() const { return m_asked_to_connect; }

	/* All of it as text, with every time measured against `now`. */
	QString details(const QDateTime &now) const;

	/*
	 * Moving this session to another process (project.md sec 8.4).
	 *
	 * export_handoff() stops the connection between packets, delivers what
	 * had already arrived into the terminal, and returns the whole session
	 * -- the profile and settings, the connection's state, the terminal
	 * -- with the descriptors that carry it. Nothing is sent and nothing is
	 * consumed: until release_handoff() the session is still this
	 * process's, and resume_handoff() carries on as if nothing happened.
	 * Output the terminal produces in between is held, and travels.
	 *
	 * release_handoff() lets the connection go without a word to the far
	 * end; the session is then inert, and the caller removes it.
	 *
	 * import_handoff() is the other side: a session continuing the same
	 * connection, already CONNECTED. Null on failure, with why saying why,
	 * and the descriptors still the caller's.
	 */
	bool export_handoff(QByteArray &state, QList<int> &fds, QString *why);
	void release_handoff();
	void resume_handoff();
	static bssh_session *import_handoff(const QByteArray &state, const QList<int> &fds,
	                                    QObject *parent, QString *why);
	bool is_moving() const { return m_moving; }

	/* What another process names this session by when it asks for it: a
	 * random id fixed for the session's life, unlike its registry index,
	 * which shifts as tabs close. */
	QString handoff_id() const { return m_handoff_id; }

	/*
	 * tmux and screen on connect (model/multiplexer.h, sec 10.2a). The
	 * session lists them beside its shell when it connects and says what
	 * it found with multiplexers_found(); the drawer offers them.
	 *
	 * Choosing one switches this tab to it: the shell is replaced by a
	 * command that attaches (restart_shell()), and that command is the
	 * shell of every reconnect. The offer stays, refreshed, so another can
	 * be chosen after. Declining takes the offer away for this session.
	 */
	void choose_multiplexer(const bssh_mux_session_t &chosen);
	void decline_multiplexers();

	/*
	 * Asked for again from the terminal's menu: what is running is listed
	 * now and offered if there is any, after a dismissal or with the
	 * setting off -- the way back from the drawer's x.
	 */
	void offer_multiplexers_again();

	/*
	 * What is running listed again, for a drawer being looked at: its
	 * "(attached)", "(detached)" and names were "almost always" stale
	 * (the holder, 2026-11-20), since nothing listed them after the
	 * connect. Not after a decline, which took the drawer away.
	 */
	void relist_multiplexers();

	/*
	 * What screen and tmux have running on the host, whatever this session
	 * itself runs, for an ordered window's picker (sec 8.1a). Answered by
	 * what_runs_listed(); false, and no answer, when it cannot ask now.
	 */
	bool list_what_runs();

	/*
	 * The password that let `other` in, for this one's login to the same
	 * host as the same user: offered before anybody is asked, as a
	 * reconnect's is, and kept no longer or elsewhere than that one.
	 */
	void take_login_from(const bssh_session &other);

	/*
	 * The session this tab is attached to, as a line the layout keeps, and
	 * put back by a tab the app reopens, so its next connect attaches there
	 * again rather than giving a plain shell on the first host (the holder,
	 * 2026-12-25). Empty before any choice.
	 */
	QString saved_multiplexer() const;
	void restore_multiplexer(const QString &saved);

	/* Whether this tab can be offered them at all: live, and a shell
	 * rather than a command of the profile's own. */
	bool can_offer_multiplexers() const;

	/* What is on offer, with the one shown marked current, for a view
	 * built later. Empty once declined. */
	QList<bssh_mux_session_t> pending_multiplexers() const { return m_mux_pending; }

	/* The tab's command since a choice, its words joined; empty before. */
	QString multiplexer_attach() const { return m_mux_command.join(QLatin1Char(' ')); }

	/*
	 * Where a file dropped on this terminal would go (sec 6.4), answered
	 * by working_directory_found(): the transport's own finding, and the
	 * shell's OSC 7 report where that found nothing and the report names
	 * this host. upload() copies there, never over what is there.
	 */
	void find_working_directory();
	void upload(const QStringList &paths, const QString &directory);

	/* A copy under way: where to (empty for home), and stopping it. */
	bool upload_in_progress() const { return m_uploading; }
	QString upload_directory() const { return m_upload_directory; }
	void cancel_upload();

	/*
	 * The file panel (sec 6.4): a remote directory listed, empty for home,
	 * answered by directory_listed(); and files copied from the other end
	 * into a local directory, never over what is there.
	 */
	void list_directory(const QString &path);
	void download(const QStringList &paths, const QString &directory);
	/* One file, filled in the order `pieces` asks: a played file's copy,
	 * which fetches what its reader wants first (sec 6.4). */
	void download_pieces(const QString &path, const QString &directory, std::shared_ptr<bssh_piece_map> pieces);
	bool download_in_progress() const { return m_downloading; }
	void cancel_download();
	void change_remote(bssh_ssh_session::change_t change, const QString &path, const QString &to = QString());

	/*
	 * Every copy either way, as the file panel's transfer tiles show them
	 * (sec 6.4): an id each, the drop's upload and the drag's staging
	 * included. upload() and download() still run one at a time and
	 * refuse a second; queue_transfer() waits its turn instead, the next
	 * in a direction starting as the one before it ends. A running copy is
	 * held between pieces by pause_transfer(); a queued one held stays
	 * queued. cancel_transfer() stops a running one -- its half-written
	 * file removed -- or takes a queued one off the queue.
	 */
	enum transfer_direction_t { TRANSFER_UP, TRANSFER_DOWN };
	enum transfer_state_t { TRANSFER_QUEUED, TRANSFER_RUNNING, TRANSFER_PAUSED };
	struct transfer_t {
		int id = 0;
		transfer_direction_t direction = TRANSFER_DOWN;
		QStringList paths;
		QString destination;
		transfer_state_t state = TRANSFER_QUEUED;
		std::shared_ptr<bssh_piece_map> pieces;   /* a download filled out of order */
	};
	int queue_transfer(transfer_direction_t direction, const QStringList &paths, const QString &destination);
	void pause_transfer(int id, bool paused);
	void cancel_transfer(int id);
	QList<transfer_t> transfers() const { return m_transfers; }

	/*
	 * Whether this session's file panel is open, and the directory it
	 * showed: kept here, as the zoom is, because the pane's widgets are
	 * rebuilt on every layout change and the panel with them.
	 */
	bool file_panel_open() const { return m_file_panel_open; }
	void set_file_panel_open(bool open) { m_file_panel_open = open; }
	QString file_panel_path() const { return m_file_panel_path; }
	void set_file_panel_path(const QString &path) { m_file_panel_path = path; }
	int file_panel_width() const { return m_file_panel_width; }
	void set_file_panel_width(int width) { m_file_panel_width = width; }

	/* An SSH session; a local shell's files are this machine's own. */
	bool is_remote() const { return !m_profile.local; }

	/* A program's file transfer through this terminal, kitten transfer's
	 * (tty_transfer.h): what it wants is for the window to ask about. */
	bssh_tty_transfer *program_transfer() const { return m_program_transfer; }
	/* What a program takes that is dropped on it, and offers to be dragged. */
	bssh_tty_drag *program_drag() const { return m_program_drag; }

signals:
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
	void transfer_changed(int id);
	void transfer_progress(int id, qint64 done, qint64 total);
	void transfer_finished(int id, bool ok, const QString &destination, const QStringList &written,
	                       const QString &why);

	/* Sessions are running there; the window offers them. Never empty. */
	void multiplexers_found(const QList<bssh_mux_session_t> &found);

	/* list_what_runs()'s answer; not `answered` is not known, not none. */
	void what_runs_listed(bool answered, const QList<bssh_mux_session_t> &found);

	/* The offer was declined, or nothing is running any more: it goes. */
	void multiplexers_settled();

	/* pair_over_fuzznet()'s answer: the device image, or empty and `why`. */
	void fuzznet_paired(const QString &image, const QString &why);

	/* install_session_helper()'s answer: where it is on the host, or empty and why not. */
	void session_helper_placed(const QString &path, const QString &why);

	/* install_key()'s answer: a bssh_key_install_t, or -1 and why it was not asked. */
	void key_installed(int answer, const QString &why);

	/*
	 * The program rang the bell and this host wants bells (sec 5.5): every
	 * pane showing the session flashes and its window asks for attention.
	 * Whether anyone is looking does not enter into it.
	 */
	void bell_rang();

	/*
	 * The remote asked for a notification (OSC 9 or OSC 777, sec 7.0d),
	 * no more than one every BSSH_NOTIFICATION_GAP_MS: a loop printing
	 * them would otherwise bury the phone's shade. Whether it is shown,
	 * which depends on who is looking, is the registry's.
	 */
	void notification_requested(const QString &title, const QString &body);

	/* A notification of this session's was clicked and asked to bring it forward (OSC 99 a=focus). */
	void raise_requested();

	/* Asked a person something nobody is looking at; `what` says what. */
	void asking_while_away(const QString &what);

	void title_changed();
	void state_changed();

	/* A tmux or screen session chosen: what the layout keeps changed. */
	void multiplexer_changed();

	/*
	 * The resolved settings changed -- a preset was edited, or this host
	 * overrode a field. Whatever is showing the session re-reads them;
	 * the font and size are the ones that change the grid (sec 9.5), so
	 * this ends in a window-change rather than only a repaint.
	 */
	void settings_changed();

	/*
	 * The zoom moved. Separate from settings_changed because nothing was
	 * resolved: the host's answer is unchanged and only this session's
	 * view of it moved, so anything that re-reads settings on that signal
	 * would be re-reading the same values.
	 */
	void font_zoom_changed();

	/*
	 * Somebody closed this session on purpose (sec 5.3).
	 *
	 * Emitted BEFORE the transport is told, so that whatever is watching
	 * has the fact before the DISCONNECTED state arrives -- the reconnect
	 * manager decides from the state change, and learning afterwards
	 * would be learning one scheduled attempt too late.
	 */
	void user_disconnected();

	/* The shell ended: the window says so instead of silently retrying. */
	void shell_exited(int exit_status);

	/* Keys did not get in; the window should ask. */
	void needs_password();

	/*
	 * Questions of the server's own: a one-time code, say. `note` and the
	 * prompts are its text, not ours; `echo` says which answers may be
	 * shown as typed. Nothing answered here is kept or stored.
	 */
	void needs_answers(const QString &note, const QStringList &prompts, const QList<bool> &echo);

	/*
	 * The same of the jump host on the way there, `who` being its address
	 * (sec 10.5): its password, a code, or a key's passphrase.
	 */
	void jump_needs_answers(const QString &who, const QString &note, const QStringList &prompts,
	                        const QList<bool> &echo);

	/*
	 * What the server said before the login, made fit to show, where the
	 * terminal could not take it: the screen is a kept shell's (sec 5.6),
	 * and a line of ours on it would be there for good. Everywhere else it
	 * is in the terminal, above the shell, as ssh(1) prints it.
	 */
	void server_said(const QString &words);
	void needs_key_passphrase();

	/* A host key needs a person's answer -- see bssh_ssh_session. */
	void host_key_unknown(const QString &fingerprint);
	void host_key_changed(const QString &fingerprint);
	void host_key_revoked(const QString &fingerprint);
	void failed(const QString &reason);

private:
	bssh_profile_t m_profile;
	QJsonObject m_settings;
	int m_font_zoom;
	bssh_ssh_session *m_transport;
	bssh_emulator *m_emulator;
	bssh_input_router *m_input_router;
	QString m_remote_title;
	QString m_error;
	/* Only a password the server ACCEPTED, for a reconnect to replay. */
	QString m_password;

	/* The one offered and not yet answered. */
	QString m_offered;

	/*
	 * Every password the server refused, as salted hashes rather than
	 * the passwords: what is kept is only enough to recognise one, and a
	 * memory dump of a session holds no wrong guesses at the right one.
	 */
	QByteArray m_refused_salt;
	QSet<QByteArray> m_refused;
	bool m_password_refused = false;
	bool m_answers_refused = false;
	bool m_login_refused = false;

	/*
	 * The jump host's password, kept as the target's is: once a connection
	 * got all the way in with it, in memory, for the tab's life, so that a
	 * reconnect needs nobody. Never stored: there is nowhere that says
	 * whose it is.
	 */
	QString m_jump_password;
	QString m_jump_offered;
	bool m_jump_refused = false;
	bool m_jump_wants_password = false;
	bool m_key_passphrase_refused = false;

	/* The server's last notice: the same one is not repeated by every
	 * reconnect over a bad link. */
	QString m_notice;
	void show_banner(const QString &text);

	/* Why a key of BeerSSH's own could not be offered; see bssh_ring_offer. */
	QString m_key_problem;
	bool m_fingerprint_given = false;
	void offer_keys();
	QByteArray refused_key(const QString &password) const;
	bool m_user_disconnected;

	/* tmux and screen: the tab's command since a choice, the one chosen,
	 * what is on offer, whether it was declined, and whether a listing is
	 * out. */
	QStringList m_mux_command;
	bssh_mux_session_t m_mux_current;
	QList<bssh_mux_session_t> m_mux_pending;
	bool m_mux_answered = false;
	bool m_mux_listing = false;
	bool m_listing_what_runs = false;
	/* The second listing, one host on through the shell's ssh (sec 10.2a). */
	bool m_mux_onward_listing = false;
	bssh_mux_onward_t m_mux_onward;
	/* Where the title last said the shell was, and the wait before listing
	 * there (list_multiplexers_on_arriving). */
	QString m_mux_title_place;
	QElapsedTimer m_mux_listed_at;
	QTimer *m_mux_title_timer = nullptr;
	void list_multiplexers_on_arriving(const QString &title);
	QList<bssh_mux_session_t> m_mux_here;
	bool m_fuzznet_pairing = false;
	bool m_key_installing = false;

	/* install_session_helper(), as far as it has come. */
	enum helper_step_t { HELPER_NONE, HELPER_ASKING, HELPER_COPYING, HELPER_PLACING };
	helper_step_t m_helper_step = HELPER_NONE;
	QString m_helper_incoming;     /* the directory on the host made for the copy */
	bool m_helper_renewing = false;  /* a newer one in place of ours: said to nobody */
	void continue_session_helper(const QByteArray &output);
	void place_session_helper(bool copied, const QString &why);
	void end_session_helper(const QString &path, const QString &why);
	QString resume_program() const;
	bool is_asking_beside_the_shell() const;

	/* A session kept on the server (sec 5.6). */
	enum resume_t { RESUME_NONE, RESUME_PROBING, RESUME_ACTIVE, RESUME_REFUSED };
	bool wants_resume() const;
	void note_shell_not_kept();
	void note_asking(const QString &what);
	void note_answered();
	void open_remote_shell();
	void answer_resume_probe(const QByteArray &output);
	void take_resume_bytes(const QByteArray &bytes);
	resume_t m_resume = RESUME_NONE;

	/* Output gathered into a frame's worth (gather()), and whose it is. */
	void gather(const QByteArray &bytes);
	void take_gathered();
	QByteArray m_gathered;
	resume_t m_gathered_for = RESUME_NONE;
	QElapsedTimer m_frame;       /* since the last was taken */
	qsizetype m_frame_taken = 0;  /* and what has been, since it was quiet */
	bool m_flooding = false;
	class QTimer *m_gather_timer = nullptr;

	/* Asked for a kept shell, and the last connection could not give one. */
	bool m_shell_not_kept = false;
	bool m_told_shell_not_kept = false;
	bool m_shell_lost = false;       /* a shell nobody ended went with its connection */
	bool m_told_shell_lost = false;
	bool m_told_clipboard_refused = false;
	bool m_told_clipboard_read_refused = false;
	QByteArray m_resume_name;
	bool m_resume_restored = false;
	bool m_resume_replaying = false;
	bool m_resume_backlog = false;  /* from an attach until the host has caught up */

	/*
	 * The history as it stood when this kept session's screen stopped
	 * following the host: taken at the first resize after a link went,
	 * since a resize pushes and pulls rows the host never moved. A keyframe
	 * puts it back before the host's own lines go in; output on a replay
	 * means the screen follows from where it is, and it is dropped.
	 */
	bool m_resume_flowing = false;
	bool m_away_history_kept = false;
	bssh_scrollback m_away_history;
	void keep_history_while_away();
	void take_carried_size(int cols, int rows);
	bool m_keep_every_update = false;
	void send_output_mode();

	/* Here, not on the transport: it is the place in the stream, and a
	 * reconnect makes a new transport. */
	std::shared_ptr<struct bssh_session_client> m_resume_client;
	bool m_uploading = false;
	bool m_downloading = false;
	bool m_file_panel_open = false;
	QList<transfer_t> m_transfers;
	int m_next_transfer = 0;
	int m_running_up = 0;
	int m_running_down = 0;
	transfer_t *find_transfer(int id);
	void begin_transfer(transfer_t &transfer);
	void start_next(transfer_direction_t direction);
	void end_transfer(transfer_direction_t direction, bool ok, const QString &destination,
	                  const QStringList &written, const QString &why);
	bssh_tty_transfer *m_program_transfer = nullptr;
	bssh_tty_drag *m_program_drag = nullptr;
	QString m_file_panel_path;
	int m_file_panel_width = 0;   /* 0: its own size */
	QString m_download_directory;
	bool m_finding_directory = false;
	QString m_upload_directory;

	/* Lists what is running beside the shell, if it should; asked, even
	 * with the setting off. */
	void list_multiplexers(bool asked = false);

	bool m_remote_exited;
	int m_exit_status;
	bool m_used_key_auth;
	bool m_password_requested;
	bool m_on_screen;

	/* When the last notification went out; invalid before the first. */
	QElapsedTimer m_last_notification;

	/* kitty notifications shown, by the platform's handle: what to tell the program. */
	struct shown_notification_t {
		QByteArray id;
		bool focus;
		bool report;
		bool close_report;
	};
	QHash<quint32, shown_notification_t> m_shown_notifications;
	void show_kitty_notification(const bssh_kitty_notification_t &notification);
	void post_kitty_notification(const bssh_kitty_notification_t &notification);
	/* One that came too soon after the last, to be shown when the gap is past. */
	std::unique_ptr<bssh_kitty_notification_t> m_waiting_notification;

	/* The media APC's sound (doc/terminal-standards.md), this terminal's own. */
	bssh_media_audio *m_media_audio = nullptr;
	bool wants_media_socket() const;
	/* How many windows give it a pane, once one has (count_pane). */
	int m_panes = 0;
	bool m_pane_counted = false;
	bool m_asking = false;
	int m_cols;
	int m_rows;
	/* What the remote was last told, and the holds on telling it. */
	int m_sent_cols = 0;
	int m_sent_rows = 0;
	QSize m_sent_cell;
	int m_size_holds = 0;
	/* Holding for bssh_size_hold, one of m_size_holds. */
	bool m_process_held = false;
	void send_size();
	void fit_screen();
	void open_shell_at_its_size();
	void send_cell_pixels();

	/* Out through the transport, counted. */
	void send_out(const QByteArray &bytes);

	qint64 m_bytes_in = 0;
	qint64 m_bytes_out = 0;
	QDateTime m_last_in;
	QDateTime m_last_out;
	QDateTime m_connected_at;
	int m_connections = 0;
	QStringList m_config_used;   /* of the connection being made, or the last */
	bool m_asked_to_connect = false;

	/* A move in progress (export_handoff): output held, not sent. */
	bool m_moving = false;
	/* That move is of a kept shell: carried by name, reattached by the taker. */
	bool m_moving_kept = false;
	QString m_handoff_id;
	QByteArray m_held_output;

	/*
	 * Typed while the kept-shell probe is out (sec 5.6): there is no shell
	 * channel yet, and the transport drops what it cannot write. Delivered
	 * to whichever shell the answer opens.
	 */
	QByteArray m_typed_early;
	void deliver_typed_early();
	void wire_transport();
};

/*
 * Registered because signals carry it -- bssh_session_registry's
 * session_added/session_closing and the pane container's focus_changed.
 * Without this a queued connection cannot deliver it and QSignalSpy
 * cannot record it, and both fail at RUNTIME with a warning rather than
 * at compile time. It surfaced as a test that could not see a signal it
 * was watching.
 */
Q_DECLARE_METATYPE(bssh_session *)

#endif /* BSSH_SESSION_H */
