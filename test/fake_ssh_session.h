#ifndef BSSH_FAKE_SSH_SESSION_H
#define BSSH_FAKE_SSH_SESSION_H

#include <QList>
#include <QSize>

#include "ssh/ssh_session.h"

/*
 * A bssh_ssh_session that talks to nobody (project.md sec 4, sec 12.3).
 *
 * It replays a scripted byte stream as if a server had sent it, and
 * records everything the client wrote. That is the whole test seam for
 * three of the components most likely to regress: the emulator (bytes in,
 * screen out), the input router (keys in, bytes out -- M3), and the
 * reconnection FSM (state transitions without a network to flap).
 *
 * It lives in test/ on purpose. The shipping app must not carry a
 * pretend SSH backend that could ever be selected by accident.
 *
 * Delivery is synchronous: open_shell() emits the script immediately
 * rather than on a timer, so tests assert without waiting. When timing
 * itself is under test -- chunk boundaries splitting an escape sequence,
 * say -- feed the chunks by hand with emit_chunk() instead.
 */
class bssh_fake_ssh_session : public bssh_ssh_session {
	Q_OBJECT

public:
	explicit bssh_fake_ssh_session(QObject *parent = nullptr);

	/* What the "server" sends once a shell is opened. */
	void set_script(const QList<QByteArray> &chunks) { m_script = chunks; }

	/* The remote shell ends by itself -- `exit` at the prompt. */
	void simulate_remote_exit(int status) {
		emit shell_exited(status);
		set_state(DISCONNECTED);
	}

	/* Keys were tried and did not get in. */
	void simulate_password_required() { emit password_required(); }

	/* The server asks for a one-time code, or refuses the one it got. */
	void simulate_question(const QString &note, const QString &prompt, bool shown = false) {
		emit questions_asked(note, { prompt }, { shown });
	}
	void simulate_banner(const QString &text) { emit banner_received(text); }
	/* The jump host asks, or refuses what it got. */
	void simulate_jump_asks(const QString &who, const QString &prompt, bool password) {
		emit jump_asks(who, QString(), { prompt }, { false }, password);
	}
	void simulate_jump_refused() { emit jump_refused(); }
	void answer_jump(const QStringList &answers) override { m_jump_answers.append(answers); }
	QList<QStringList> jump_answers() const { return m_jump_answers; }

	void simulate_answers_rejected() { emit answers_rejected(); }
	void simulate_login_refused(const QString &why) {
		emit login_refused();
		set_state(FAILED);
		emit failed(why);
	}
	void answer_questions(const QStringList &answers) override { m_answers.append(answers); }
	QList<QStringList> answers() const { return m_answers; }

	/* Keys got in; no password was ever asked for. */
	void simulate_key_auth_success() { set_state(CONNECTED); }

	/* The connection drops underneath a live shell. */
	void simulate_connection_lost() {
		emit failed(QStringLiteral("connection reset"));
		set_state(DISCONNECTED);
	}

	/* Send one chunk now, whatever the script says. */
	void emit_chunk(const QByteArray &bytes) { emit bytes_received(bytes); }

	/* Everything the client has written, concatenated. */
	QByteArray written() const { return m_written; }

	/* sec 6.4's dropped files: where the probe says the shell is, and a
	 * copy that records what it was asked for and succeeds. */
	void set_working_directory(const bssh_working_directory_t &found) { m_found = found; }
	void find_working_directory() override {
		if (m_find_held) return;
		const bssh_working_directory_t found = m_found;
		QMetaObject::invokeMethod(this, [this, found] { emit working_directory_found(found); },
		                          Qt::QueuedConnection);
	}
	void upload(const QStringList &paths, const QString &directory) override {
		++m_upload_count;
		m_uploaded = paths;
		m_uploaded_to = directory;
		QStringList names;
		for (const QString &path : paths) names << path.section(QLatin1Char('/'), -1);
		if (m_upload_held) {
			QMetaObject::invokeMethod(this, [this] { emit upload_progress(10, 100); },
			                          Qt::QueuedConnection);
			return;
		}
		QMetaObject::invokeMethod(this, [this, directory, names] {
			emit upload_progress(50, 100);
			emit upload_finished(true, directory, names, QString());
		}, Qt::QueuedConnection);
	}
	/* A copy that runs until it is stopped. */
	void set_upload_held(bool held) { m_upload_held = held; }
	/* A search whose answer never comes, as the SSH worker's is lost
	 * when its transport is deleted before the answer is delivered. */
	void set_find_held(bool held) { m_find_held = held; }
	void cancel_upload() override {
		const QString directory = m_uploaded_to;
		QMetaObject::invokeMethod(this, [this, directory] {
			emit upload_finished(false, directory, QStringList(), QString::fromLatin1(BSSH_COPY_STOPPED));
		}, Qt::QueuedConnection);
	}
	QStringList uploaded() const { return m_uploaded; }
	int upload_count() const { return m_upload_count; }
	QString uploaded_to() const { return m_uploaded_to; }

	/*
	 * Forget it, so the next assertion is about one exchange rather than
	 * about everything since the connection opened. A test that asks
	 * several questions in turn otherwise has to match a growing
	 * haystack, and "the answer is in there somewhere" is a weaker claim
	 * than "this is what came back".
	 */
	void clear_written() { m_written.clear(); }

	int cols() const { return m_cols; }
	int rows() const { return m_rows; }
	int resize_count() const { return m_resize_count; }
	/* Every size the remote was told, in order. */
	QList<QSize> sizes_told() const { return m_sizes_told; }

	/*
	 * The one password this "server" takes; any other is refused with
	 * password_rejected(). Unset, every password gets in, as before.
	 */
	void set_accepted_password(const QString &password) { m_accepted_password = password; }

	/* Take passwords without answering, as a server that hangs up first. */
	void set_answers_held(bool held) { m_answers_held = held; }

	/* Every password offered to this transport, in order. */
	QStringList passwords_offered() const { return m_passwords_offered; }

	/* Make the next connect_to_host() fail, to exercise the sad path. */
	void set_fail_on_connect(const QString &reason) { m_fail_reason = reason; }

	void connect_to_host(const QString &host, quint16 port, const QString &user) override;
	void authenticate_password(const QString &password) override;
	void open_shell(int cols, int rows) override;
	void resize(int cols, int rows) override;
	void send(const QByteArray &bytes) override;
	void disconnect_from_host() override;

	/* Recorded rather than acted on -- what the tests check is that the
	 * host's interval reached the transport at all. */
	void set_keepalive(int seconds) override { m_keepalive_seconds = seconds; }
	int keepalive_seconds() const { return m_keepalive_seconds; }

	void set_term(const QString &term) override { m_term = term; }
	QString term() const { return m_term; }

	/* Recorded rather than run, so a test can ask what -e reached (sec 8.6). */
	void set_command(const QStringList &command) override { m_command = command; }
	void set_raw_channel(bool raw) override { m_raw_channel = raw; }

	/*
	 * Recorded, and answered only when the test says what it printed --
	 * except the kept-shell probe (sec 5.6), which a host following the
	 * default is asked on every connect since kept shells went on by
	 * default. The fake is a host without the program unless a test says
	 * it will answer: at once, as the shell's "not found", and unrecorded,
	 * so a test about something else sees the connection it always saw.
	 */
	void run_on_the_side(const QString &command, int deadline_ms = 5000) override {
		Q_UNUSED(deadline_ms);
		if (m_answers_probe && command == QLatin1String("beerssh-session version")) {
			emit side_output_ready(QByteArrayLiteral("sh: beerssh-session: not found\n"));
			return;
		}
		m_side_commands.append(command);
	}
	void set_answers_probe(bool answers) { m_answers_probe = answers; }
	QStringList side_commands() const { return m_side_commands; }
	bool raw_channel() const { return m_raw_channel; }
	int shells_opened() const { return m_shells_opened; }
	void simulate_side_output(const QByteArray &output) { emit side_output_ready(output); }

	/* Every restart_shell(), its words joined by spaces. */
	void restart_shell(const QStringList &command) override {
		m_restarts.append(command.join(QLatin1Char(' ')));
		m_command = command;
	}
	QStringList restarts() const { return m_restarts; }
	QStringList command() const { return m_command; }

	void set_compression(bool compression) override { m_compression = compression; }
	bool compression() const { return m_compression; }
	void set_old_algorithms(bool allowed) override { m_old_algorithms = allowed; }
	bool old_algorithms() const { return m_old_algorithms; }
	void set_forward_agent(bool forward) override { m_forward_agent = forward; }
	bool forward_agent() const { return m_forward_agent; }

	void set_identity_file(const QString &path) override { m_identity_file = path; }
	void set_proxy_jump(const QString &spec) override { m_proxy_jump = spec; }
	void set_offered_keys(const QList<QByteArray> &keys) override { m_offered_keys = keys; }
	QList<QByteArray> offered_keys() const { return m_offered_keys; }
	QString identity_file() const { return m_identity_file; }
	QString proxy_jump() const { return m_proxy_jump; }
	void accept_host_key() override { m_host_key_accepted = true; }
	void supply_key_passphrase(const QString &passphrase) override { m_passphrase = passphrase; }

	QString key_passphrase() const { return m_passphrase; }

	/* What was asked of the files there, in words. */
	void change_remote(change_t change, const QString &path, const QString &to = QString()) override {
		m_changes << (change == RENAME ? QStringLiteral("rename %1 %2").arg(path, to)
		              : change == MAKE_DIRECTORY ? QStringLiteral("mkdir %1").arg(path)
		                                         : QStringLiteral("remove %1").arg(path));
	}
	QStringList changes() const { return m_changes; }
	void simulate_key_passphrase_required() { emit key_passphrase_required(); }

	bool host_key_accepted() const { return m_host_key_accepted; }

	void simulate_host_key_unknown(const QString &fingerprint) { emit host_key_unknown(fingerprint); }
	void simulate_host_key_changed(const QString &fingerprint) { emit host_key_changed(fingerprint); }

private:
	QList<QStringList> m_answers;
	QList<QStringList> m_jump_answers;
	QList<QByteArray> m_offered_keys;
	QString m_identity_file;
	QString m_proxy_jump;
	QList<QByteArray> m_script;
	QByteArray m_written;
	bssh_working_directory_t m_found;
	QStringList m_uploaded;
	QString m_uploaded_to;
	bool m_upload_held = false;
	bool m_find_held = false;
	int m_upload_count = 0;
	QStringList m_side_commands;
	bool m_raw_channel = false;
	bool m_answers_probe = true;
	int m_shells_opened = 0;
	QStringList m_restarts;
	QString m_fail_reason;
	int m_cols;
	int m_rows;
	int m_resize_count;
	QList<QSize> m_sizes_told;
	bool m_host_key_accepted = false;
	int m_keepalive_seconds = 0;
	QString m_term;
	QStringList m_command;
	bool m_compression = false;
	bool m_old_algorithms = false;
	bool m_forward_agent = false;
	QString m_passphrase;
	QStringList m_changes;
	QString m_accepted_password;
	QStringList m_passwords_offered;
	bool m_answers_held = false;
};

/*
 * Puts the transport factory back however a test leaves -- a QVERIFY that
 * fails returns from the middle of it. The factories capture the test's
 * locals, so one left installed hands the next test to create a session a
 * lambda over a dead stack frame: a crash there, blamed on the wrong test.
 * Measured: a sabotage failing one tmux test segfaulted a later move test,
 * and QtTest's handler then printed "Received signal 11" 39 million times.
 */
struct bssh_factory_reset_t {
	bssh_factory_reset_t() = default;
	bssh_factory_reset_t(const bssh_factory_reset_t &) = delete;
	~bssh_factory_reset_t() { bssh_ssh_session::set_factory(nullptr); }
};

#endif /* BSSH_FAKE_SSH_SESSION_H */
