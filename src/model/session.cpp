#include "model/session.h"
#include "model/size_hold.h"

#include <QLoggingCategory>

#include "model/key_install.h"
#include "model/session_helper.h"
#include "model/key_ring.h"
#include "model/server_words.h"
#include "model/piece_map.h"

#include "session/session_client.h"
#include "session/wire.h"

#include <QUuid>

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDataStream>
#include <QIODevice>
#include <QJsonDocument>
#include <QRandomGenerator>
#include <QStringList>
#include <QStandardPaths>
#include <QTimer>
#include <QUuid>

#include "input/input_router.h"
#include "media/media_audio.h"
#include "term/emulator.h"
#include "term/term_features.h"
#include "model/preset.h"
#include "model/app_settings.h"
#include "platform/platform.h"
#include <QGuiApplication>
#include "platform/secret_store.h"
#ifdef BSSH_FUZZNET
#include "ssh/fuzznet_session.h"
#endif

/* What a host runs for a session that outlives its connection (sec 5.6). */
#define BSSH_RESUME_PROGRAM "beerssh-session"
#define BSSH_RESUME_VERSION_LINE "beerssh-session 1\n"

/* Often enough that a faithful log keeps room, and rarely enough to cost nothing. */
static const uint64_t BSSH_RESUME_ACK_EVERY = 64 * 1024;

/* The least time between two notifications from one session (sec 7.0d):
 * "the build finished" is one event, and a remote printing them in a
 * loop is not a reason to bury the phone's notification shade. */
static const int BSSH_NOTIFICATION_GAP_MS = 3000;

/* A newer helper is copied once the shell and its listing have settled. */
static const int BSSH_HELPER_RENEW_MS = 5000;

/* beerssh-session put on a host that has none (sec 5.6). */
Q_LOGGING_CATEGORY(bssh_helper_log, "bssh.helper", QtInfoMsg)

/* What becomes of the notifications programs ask for. */
Q_LOGGING_CATEGORY(bssh_program_notify_log, "bssh.notify.program", QtInfoMsg)
Q_LOGGING_CATEGORY(bssh_mux_log, "bssh.mux", QtInfoMsg)

bssh_session::bssh_session(const bssh_profile_t &profile, QObject *parent)
    : QObject(parent),
      m_profile(profile),
      m_font_zoom(0),
      m_transport(nullptr),
      m_user_disconnected(false),
      m_remote_exited(false),
      m_exit_status(0),
      m_used_key_auth(false),
      m_password_requested(false),
      m_on_screen(false),
      m_cols(80),
      m_rows(24) {
	/*
	 * The emulator exists before the connection does, so output has
	 * somewhere to land from the first byte -- and so a session that
	 * never connects still has a screen to show its error on.
	 */
	m_handoff_id = QUuid::createUuid().toString(QUuid::WithoutBraces);
	m_emulator = new bssh_emulator(m_cols, m_rows, this);
	m_input_router = new bssh_input_router(m_emulator, this);

	/*
	 * Where this host was last left (sec 9.5), bounded like any other
	 * step. Before anything connects to this object, so it is a starting
	 * value and not a change anybody is told about.
	 */
	set_font_zoom(profile.font_zoom);

	/*
	 * The picture history the user set per terminal (sec 7.1), from the
	 * start and here rather than in a window: output -- pictures included
	 * -- lands in the emulator whether or not anything shows the session,
	 * so a terminal opened as a background tab would otherwise hold the
	 * built-in amount until something happened to rebuild a view of it.
	 * A window re-applies it to every session when the setting changes.
	 */
	m_emulator->set_image_budget(qint64(bssh_app_settings().image_history_mb()) * 1024 * 1024);

	/*
	 * Here and not beside the transport's wiring, which runs for each
	 * connection. Ahead of any window's handler too: those sit in a dialog's
	 * exec(), and the news has to be out before that starts.
	 */
	connect(this, &bssh_session::needs_password, this, [this] {
		note_asking(QStringLiteral("asks for a password"));
	});
	connect(this, &bssh_session::needs_answers, this, [this] {
		note_asking(QStringLiteral("asks a question to log in"));
	});
	connect(this, &bssh_session::jump_needs_answers, this, [this] {
		note_asking(QStringLiteral("its jump host asks a question to log in"));
	});
	connect(this, &bssh_session::needs_key_passphrase, this, [this] {
		note_asking(QStringLiteral("asks for the key's passphrase"));
	});
	connect(this, &bssh_session::host_key_unknown, this, [this] {
		note_asking(QStringLiteral("its host key is new"));
	});
	connect(this, &bssh_session::host_key_changed, this, [this] {
		note_asking(QStringLiteral("its host key has changed"));
	});

	connect(m_emulator, &bssh_emulator::bell, this, [this] {
		/*
		 * Every bell, unless this host has bells off (sec 10.2) -- a noisy
		 * build machine, say. Not only an unseen one: the holder
		 * (2026-11-17), "it has nothing to do with which one has focus or
		 * is being looked at. It always signals the user, unless turned
		 * off for that terminal." What a bell looks like is the listeners'
		 * (sec 5.5); this says only that it rang.
		 */
		if (!m_settings.value(QStringLiteral("bell_enabled")).toBool(true)) return;
		emit bell_rang();
	});

	connect(m_emulator, &bssh_emulator::notification_requested, this,
	        [this](const QString &title, const QString &body) {
		if (m_last_notification.isValid() && m_last_notification.elapsed() < BSSH_NOTIFICATION_GAP_MS) return;
		m_last_notification.start();
		emit notification_requested(title, body);
	});

	/*
	 * kitty's OSC 99, as kitty and foot answer it: shown when its o= says
	 * (always, unfocused, invisible), titled with the session; a click or
	 * a button reported back where a=report asked, the session brought
	 * forward where a=focus did, a close reported where c=1 did, one
	 * closed or asked after by its id. Where the platform shows only plain
	 * ones nothing comes back, and p=? says so.
	 */
	if (bssh_platform *platform = bssh_platform::instance()) {
		/* What p=? says: the platform's where they are its own, title and body otherwise. */
		m_emulator->set_kitty_notification_support(
		        bssh_app_settings().program_notifications() == bssh_app_settings::PROGRAM_NOTIFICATIONS_OWN
		                ? platform->notification_support()
		                : bssh_platform::plain_notification_support());
		connect(platform, &bssh_platform::notification_activated, this, [this](quint32 handle, int button) {
			const auto found = m_shown_notifications.constFind(handle);
			if (found == m_shown_notifications.constEnd()) return;
			if (found->report) m_emulator->answer_kitty_notification(found->id, button);
			if (found->focus) emit raise_requested();
		});
		connect(platform, &bssh_platform::notification_closed, this, [this](quint32 handle) {
			const shown_notification_t shown = m_shown_notifications.take(handle);
			if (shown.close_report) m_emulator->report_kitty_notification_closed(shown.id);
		});
	}
	connect(m_emulator, &bssh_emulator::kitty_notification_requested, this, &bssh_session::show_kitty_notification);
	connect(m_emulator, &bssh_emulator::kitty_notification_close_requested, this, [this](const QByteArray &id) {
		for (auto it = m_shown_notifications.cbegin(); it != m_shown_notifications.cend(); ++it)
			if (it->id == id && bssh_platform::instance()) bssh_platform::instance()->close_notification(it.key());
		/* One not shown yet is over before it began. */
		if (m_waiting_notification && m_waiting_notification->id == id) m_waiting_notification.reset();
	});
	connect(m_emulator, &bssh_emulator::kitty_notifications_alive_asked, this, [this](const QByteArray &asker) {
		QList<QByteArray> alive;
		for (const shown_notification_t &shown : m_shown_notifications) alive.append(shown.id);
		m_emulator->answer_notifications_alive(asker, alive);
	});

	/*
	 * The media APC: a program's sound, played here, and the clock its
	 * pictures wait on. A build without an output answers a=q with v=1
	 * alone, so a program knows the pictures will not wait for sound.
	 */
	m_media_audio = new bssh_media_audio(this);
	m_emulator->set_media_capabilities(bssh_media_audio::capabilities());
	{
		bssh_media_audio *audio = m_media_audio;
		m_emulator->set_media_clock([audio](int stream, qint64 sample) { return audio->wait_ms(stream, sample); });
	}
	connect(m_emulator, &bssh_emulator::media_stream_opened, m_media_audio,
	        [this](int stream, int rate, int channels) { m_media_audio->open(stream, rate, channels); });
	connect(m_emulator, &bssh_emulator::media_pcm, m_media_audio,
	        [this](int stream, const QByteArray &pcm) { m_media_audio->push(stream, pcm); });
	connect(m_emulator, &bssh_emulator::media_stream_closed, m_media_audio,
	        [this](int stream) { m_media_audio->close(stream); });

	m_program_transfer = new bssh_tty_transfer(this);
	connect(m_emulator, &bssh_emulator::file_transfer_received, m_program_transfer, &bssh_tty_transfer::take);
	connect(m_program_transfer, &bssh_tty_transfer::reply, this, &bssh_session::send_out);
	m_program_transfer->set_unsent([this] { return m_transport ? m_transport->unsent() : 0; });
#ifdef Q_OS_ANDROID
	/* An app's home is no place anybody can look in. */
	m_program_transfer->set_home(QStandardPaths::writableLocation(QStandardPaths::DownloadLocation));
#endif

	/* A new cell size is a new size in pixels, for a program fitting a picture. */
	connect(m_emulator, &bssh_emulator::cell_pixels_changed, this, &bssh_session::send_size);
	m_program_drag = new bssh_tty_drag(this);
	connect(m_emulator, &bssh_emulator::drag_command_received, m_program_drag, &bssh_tty_drag::take);
	connect(m_program_drag, &bssh_tty_drag::reply, this, &bssh_session::send_out);
	m_program_drag->set_unsent([this] { return m_transport ? m_transport->unsent() : 0; });
	/* One that ended without saying so would leave every drop to nobody: it
	 * has gone once the shell's own screen is back. */
	connect(m_emulator, &bssh_emulator::alternate_screen_changed, m_program_drag, [this](bool alternate) {
		if (!alternate) m_program_drag->reset();
	});

	/* OSC 9;4: a change of progress is a change of what the tab says. */
	connect(m_emulator, &bssh_emulator::progress_changed, this, [this] { emit title_changed(); });

	connect(m_emulator, &bssh_emulator::title_changed, this, [this](const QString &title) {
		m_remote_title = title;
		emit title_changed();
		list_multiplexers_on_arriving(title);
	});

	/*
	 * The process-wide hold a large operation takes (bssh_size_hold): this
	 * terminal keeps its size while it is held, and every terminal takes
	 * its settled size together when it is let go. Made while it is held,
	 * a session starts held.
	 */
	bssh_size_hold *process_hold = bssh_size_hold::instance();
	if (process_hold->held()) {
		m_process_held = true;
		hold_size(true);
	}
	connect(process_hold, &bssh_size_hold::held_changed, this, [this](bool held) {
		if (held == m_process_held) return;
		m_process_held = held;
		hold_size(held);
	});
}

bssh_session::~bssh_session() {
}

void bssh_session::set_font_zoom(int steps) {
	/*
	 * Bounded here as well as in the view, and not because one of them is
	 * a duplicate of the other: the view clamps against the size it is
	 * drawing, while this bound is what stops a held-down key or a fast
	 * wheel from walking the stored number away from anything the view
	 * will ever accept. Without it the two disagree after the first step
	 * past the limit, and every step back is then a step that does
	 * nothing.
	 *
	 * The range is the widest a preset's own font size may span (sec
	 * 10.5), which is the largest a zoom could ever need to be.
	 */
	const int span = BSSH_PRESET_MAX_POINT_SIZE - BSSH_PRESET_MIN_POINT_SIZE;
	const int bounded = qBound(-span, steps, span);

	if (bounded == m_font_zoom) return;

	m_font_zoom = bounded;
	emit font_zoom_changed();
}

void bssh_session::set_settings(const QJsonObject &settings) {
	if (settings == m_settings) return;

	m_settings = settings;

	/*
	 * Straight through to the transport (sec 5.3). The interval is a
	 * per-host setting because the right value is a property of the
	 * network in between: a box behind a mobile carrier's NAT needs to
	 * speak up every minute to keep its mapping, and one on the LAN does
	 * not need to speak at all.
	 */
	if (m_transport) {
		m_transport->set_keepalive(
		        m_settings.value(QStringLiteral("keepalive_seconds")).toInt());
		m_transport->set_term(m_settings.value(QStringLiteral("term")).toString());
		m_emulator->set_term_name(m_settings.value(QStringLiteral("term")).toString());
		m_transport->set_compression(
		        m_settings.value(QStringLiteral("compression")).toBool());
		offer_keys();
		m_transport->set_proxy_jump(m_profile.proxy_jump);
		m_transport->set_old_algorithms(m_profile.old_algorithms);
		m_transport->set_forward_agent(m_profile.forward_agent);
		m_transport->set_want_media(wants_media_socket());
	}


	/*
	 * Which of sec 7.1's extensions this session speaks. Applied in both
	 * places for the reason set_term_name records right below: settings
	 * resolve before a transport exists, so a setter applied only in the
	 * transport block is silently missed for a session that never
	 * reconnects.
	 */
	{
		bssh_term_features_t features;
		if (!bssh_term_features_t::process_override(features)) {
			QString ignored;
			features = bssh_term_features_t::from_spec(
			        m_settings.value(QStringLiteral("term_features")).toString(),
			        ignored);
		}
		m_emulator->set_features(features);
		m_emulator->set_clipboard_writable(m_settings.value(QStringLiteral("allow_clipboard_write")).toBool());
	}

	/*
	 * How much history this host keeps (sec 10.2). On the emulator rather
	 * than on a view, because it is session state: scrolling back through
	 * a pane that was just rebuilt by a layout change must still find the
	 * history (sec 3, core principle 2).
	 */
	/*
	 * ABSENT and ZERO are different, and toInt() reports both as 0.
	 *
	 * This read the value and applied it only when positive, so "0 lines"
	 * -- which BSSH_PRESET_MIN_SCROLLBACK offers and the preset editor's
	 * spin box invites -- was discarded and the emulator kept its 5000
	 * default. The app went on holding history the user had just asked it
	 * not to keep, which for a terminal is a privacy setting rather than
	 * a preference.
	 *
	 * The case the guard protected against cannot occur: every caller
	 * passes a RESOLVED object and preset_t::to_json() always inserts
	 * this key, so an absent one means no settings were applied at all.
	 * Asking whether the key is THERE separates the two properly.
	 */
	if (m_emulator && m_settings.contains(QStringLiteral("scrollback_lines"))) {
		m_emulator->set_scrollback_lines(
		        m_settings.value(QStringLiteral("scrollback_lines")).toInt());
	}

	emit settings_changed();
}

QString bssh_session::progress_prefix() const {
	const int state = m_emulator->progress_state();
	const int percent = m_emulator->progress_percent();
	switch (state) {
	case 1: return tr("%1% ").arg(percent);
	case 2: return tr("failed %1% ").arg(percent);
	case 3: return tr("busy ");
	case 4: return tr("paused %1% ").arg(percent);
	default: return QString();
	}
}

QString bssh_session::tab_title() const {
	return progress_prefix() + title();
}

QString bssh_session::title() const {
	if (!m_remote_title.isEmpty()) return m_remote_title;
	if (!m_profile.name.isEmpty()) return m_profile.name;
	return m_profile.target();
}

bssh_ssh_session::state_t bssh_session::state() const {
	return m_transport ? m_transport->state() : bssh_ssh_session::DISCONNECTED;
}

bool bssh_session::is_live() const {
	const bssh_ssh_session::state_t current = state();
	return current != bssh_ssh_session::DISCONNECTED && current != bssh_ssh_session::FAILED;
}

void bssh_session::connect_to_host() {
	if (m_transport) return;

	m_asked_to_connect = true;

	/* Whether the last shell here ended by itself, before that is forgotten. */
	if (m_shell_not_kept && m_connections > 0 && !m_remote_exited && !m_user_disconnected) m_shell_lost = true;
	m_shell_not_kept = false;
	m_user_disconnected = false;
	m_remote_exited = false;
	m_exit_status = 0;
	m_used_key_auth = false;
	m_password_requested = false;
	/*
	 * A local shell is a different transport, not a different session
	 * (sec 2, sec 3): everything above this line -- the emulator, the
	 * router, the scrollback, the tab -- is the same object either way,
	 * which is what keeps the terminal core free of any idea of a PTY.
	 *
	 * The injected factory still wins for both, so a test can fake a
	 * local session exactly as it fakes an SSH one.
	 */
#ifdef BSSH_FUZZNET
	/*
	 * A host reached over fuzznet (sec 5.6): its device image read from
	 * the secret store now, for this connection, and held no longer than
	 * the transport holds it. A store that is locked or has none gives an
	 * empty one, which the transport refuses saying why.
	 */
	if (m_profile.fuzznet) {
		const bssh_secret_store *secrets = bssh_secret_store::instance();
		const QString image = secrets && secrets->is_unlocked()
		                              ? secrets->load(bssh_profile_fuzznet_key(m_profile.id))
		                              : QString();
		m_transport = new bssh_fuzznet_session(image, this);
	}
#endif
	if (!m_transport) {
		m_transport = m_profile.local
		        ? bssh_ssh_session::create_local(m_profile.shell,
		                                          m_profile.working_directory, this)
		        : bssh_ssh_session::create(this);
	}

	/*
	 * The interval is applied HERE as well as in set_settings, because the
	 * two arrive in the other order: a session is created and has its
	 * settings resolved long before anyone presses connect, so at
	 * set_settings time there is no transport to tell. Applying it in only
	 * one of the two places leaves every first connection running without
	 * a keepalive -- which is precisely the connection a phone is most
	 * likely to lose.
	 */
	m_transport->set_keepalive(
	        m_settings.value(QStringLiteral("keepalive_seconds")).toInt());
	m_transport->set_term(m_settings.value(QStringLiteral("term")).toString());

	/*
	 * The emulator's copy too, and for the same reason the line above is
	 * here: settings resolve before anyone presses connect, so at
	 * set_settings() time there is no transport and that whole block is
	 * skipped. Every other member of it is re-applied here; this one was
	 * missed, so a preset naming a TERM of its own put it in the
	 * environment while XTGETTCAP went on answering "xterm-256color" --
	 * the terminal naming itself one thing to the shell and another when
	 * asked, which sec 7.1 calls worse than declining to answer.
	 */
	m_emulator->set_term_name(m_settings.value(QStringLiteral("term")).toString());

	/*
	 * Which of sec 7.1's extensions this session speaks. Applied in both
	 * places for the reason set_term_name records right below: settings
	 * resolve before a transport exists, so a setter applied only in the
	 * transport block is silently missed for a session that never
	 * reconnects.
	 */
	{
		bssh_term_features_t features;
		if (!bssh_term_features_t::process_override(features)) {
			QString ignored;
			features = bssh_term_features_t::from_spec(
			        m_settings.value(QStringLiteral("term_features")).toString(),
			        ignored);
		}
		m_emulator->set_features(features);
		m_emulator->set_clipboard_writable(m_settings.value(QStringLiteral("allow_clipboard_write")).toBool());
	}

	m_transport->set_compression(
	        m_settings.value(QStringLiteral("compression")).toBool());

	/*
	 * From the PROFILE, not the settings: a key path identifies one
	 * machine's access, so sec 10.3 keeps it off the shareable preset.
	 * Set in both places for the reason above -- this is the one that
	 * covers the first connection.
	 */
	offer_keys();
	m_transport->set_proxy_jump(m_profile.proxy_jump);
	m_transport->set_old_algorithms(m_profile.old_algorithms);
	m_transport->set_forward_agent(m_profile.forward_agent);
	m_transport->set_want_media(wants_media_socket());

	/*
	 * What to run instead of a shell (sec 8.6). From the profile like the
	 * two above, and applied here rather than at create_local() because
	 * the SSH transport wants it too -- the difference between the two is
	 * theirs to keep, not this function's.
	 */
	m_transport->set_command(m_profile.command);

	/* Counted per connection: the question is always about this one. */
	m_bytes_in = 0;
	m_bytes_out = 0;
	m_last_in = QDateTime();
	m_last_out = QDateTime();
	m_connected_at = QDateTime();
	wire_transport();
	m_transport->set_assumed(m_profile.user_assumed, m_profile.port_assumed);
	m_transport->connect_to_host(m_profile.host, m_profile.port, m_profile.user);
}

/*
 * What the session hears from its transport, and what its emulator sends
 * back. Shared by connect_to_host() and import_handoff(): an imported
 * transport arrives CONNECTED already, before this is wired, so the
 * handler below that opens a shell on CONNECTED does not open a second
 * one over the shell that moved.
 */
/*
 * Whether to ask the server for the media APC's own channel: only where
 * the terminal speaks the APC and this build plays sound -- otherwise
 * there is nobody to listen to what would arrive.
 */
bool bssh_session::wants_media_socket() const {
	return m_emulator->features().enabled(bssh_term_features_t::MEDIA) && bssh_media_audio::available();
}

void bssh_session::wire_transport() {
	/* Files and shared memory for kitty's pictures only from a program on this machine. */
	m_emulator->set_local_media(m_transport && m_transport->kind() == QStringLiteral("local"));

	/*
	 * The media channel: its address and token go into the a=q answer,
	 * and what arrives on it is played like the in-band sound. Gone with
	 * the connection, so a program asking afterwards is told no socket.
	 */
	connect(m_transport, &bssh_ssh_session::media_socket_ready, this,
	        [this](const QString &address, const QByteArray &token) {
		m_emulator->set_media_capabilities(bssh_media_audio::capabilities() + ",socket=" + address.toLatin1()
		                                   + ",token=" + token);
	});
	connect(m_transport, &bssh_ssh_session::state_changed, this, [this](bssh_ssh_session::state_t state) {
		if (state != bssh_ssh_session::CONNECTED)
			m_emulator->set_media_capabilities(bssh_media_audio::capabilities());
	});
	connect(m_transport, &bssh_ssh_session::media_opened, m_media_audio,
	        [this](int stream, int rate, int channels) { m_media_audio->open(stream, rate, channels); });
	connect(m_transport, &bssh_ssh_session::media_pcm, m_media_audio,
	        [this](int stream, const QByteArray &pcm) { m_media_audio->push(stream, pcm); });
	connect(m_transport, &bssh_ssh_session::media_closed, m_media_audio,
	        [this](int stream) { m_media_audio->close(stream); });


	connect(m_transport, &bssh_ssh_session::bytes_received,
	         this, [this](const QByteArray &bytes) {
		m_bytes_in += bytes.size();
		m_last_in = QDateTime::currentDateTimeUtc();
	});
	/* What the transport says next it says after the bytes before it. */
	connect(m_transport, &bssh_ssh_session::state_changed, this, &bssh_session::take_gathered);
	connect(m_transport, &bssh_ssh_session::failed, this, &bssh_session::take_gathered);
	connect(m_transport, &bssh_ssh_session::shell_exited, this, &bssh_session::take_gathered);
	connect(m_transport, &bssh_ssh_session::bytes_received, this, &bssh_session::gather);
	connect(m_transport, &bssh_ssh_session::failed, this, [this](const QString &reason) {
		note_connection_lost();

		/*
		 * Hung up on after a refused password: said as that. A server
		 * counting failures closes the connection, and what libssh makes
		 * of the closed socket -- "Socket error: No such file or
		 * directory", seen on the phone against beersshd -- names neither
		 * the password nor what to do next. Nothing reconnects after a
		 * refusal (conn_manager), so the way on is the user's.
		 */
		if (m_password_refused) {
			emit failed(m_answers_refused
			        ? QStringLiteral("The server refused the answers and closed the "
			                         "connection. Open the host again to try once more.")
			        : QStringLiteral("The server refused the password and closed the "
			                         "connection. Open the host again to try another."));
			return;
		}
		if (m_jump_refused && !m_login_refused) {
			emit failed(QStringLiteral("The jump host refused the answer and closed the "
			                            "connection. Open the host again to try once more."));
			return;
		}
		emit failed(m_login_refused && !m_key_problem.isEmpty()
		                    ? QStringLiteral("%1 (%2)").arg(reason, m_key_problem)
		                    : reason);
	});
	connect(m_transport, &bssh_ssh_session::shell_exited,
	         this, &bssh_session::note_remote_exit);

	connect(m_transport, &bssh_ssh_session::key_passphrase_required, this, [this] {
		m_key_passphrase_refused = false;
		emit needs_key_passphrase();
	});
	connect(m_transport, &bssh_ssh_session::key_passphrase_rejected, this, [this] {
		m_key_passphrase_refused = true;
		emit needs_key_passphrase();
	});
	connect(m_transport, &bssh_ssh_session::host_key_unknown,
	         this, &bssh_session::host_key_unknown);
	connect(m_transport, &bssh_ssh_session::host_key_changed,
	         this, &bssh_session::host_key_changed);
	connect(m_transport, &bssh_ssh_session::host_key_revoked,
	         this, &bssh_session::host_key_revoked);

	connect(m_transport, &bssh_ssh_session::password_required, this, [this] {
		m_password_requested = true;

		/*
		 * A reconnect can answer for itself with a password this host
		 * ACCEPTED before; a first connection has to ask. Kept only once
		 * the server took it -- it used to be kept as soon as it was
		 * typed, so a wrong one was replayed by every reconnect.
		 */
		if (!m_password.isEmpty() && !was_refused(m_password)) {
			m_offered = m_password;
			m_transport->authenticate_password(m_password);
			return;
		}

		emit needs_password();
	});

	/*
	 * Refused: remembered, never offered again, and the user asked --
	 * on this same connection, which is still authenticating.
	 */
	connect(m_transport, &bssh_ssh_session::password_rejected, this, [this] {
		if (m_refused_salt.isEmpty()) {
			quint32 salt[4];
			QRandomGenerator::system()->fillRange(salt);
			m_refused_salt = QByteArray(reinterpret_cast<const char *>(salt), sizeof(salt));
		}
		if (!m_offered.isEmpty()) m_refused.insert(refused_key(m_offered));
		if (m_offered == m_password) m_password.clear();
		m_offered.clear();
		m_password_refused = true;
		m_answers_refused = false;
		emit needs_password();
	});

	connect(m_transport, &bssh_ssh_session::questions_asked, this,
	         [this](const QString &note, const QStringList &prompts, const QList<bool> &echo) {
		m_password_requested = true;
		emit needs_answers(note, prompts, echo);
	});

	/* See answers_refused(). The questions come again by themselves. */
	connect(m_transport, &bssh_ssh_session::answers_rejected, this, [this] {
		m_password.clear();
		m_offered.clear();
		m_password_refused = true;
		m_answers_refused = true;
	});

	connect(m_transport, &bssh_ssh_session::banner_received, this, &bssh_session::show_banner);

	/*
	 * The jump host, before the target. A password it took before answers
	 * by itself; everything else, and a refusal, is the user's.
	 */
	connect(m_transport, &bssh_ssh_session::jump_asks, this,
	         [this](const QString &who, const QString &note, const QStringList &prompts,
	                const QList<bool> &echo, bool password) {
		m_password_requested = true;
		m_jump_wants_password = password;
		if (password && !m_jump_password.isEmpty()) {
			m_jump_offered = m_jump_password;
			m_transport->answer_jump({ m_jump_password });
			return;
		}
		emit jump_needs_answers(who, note, prompts, echo);
	});
	connect(m_transport, &bssh_ssh_session::jump_refused, this, [this] {
		m_jump_password.clear();
		m_jump_offered.clear();
		m_jump_refused = true;
	});

	connect(m_transport, &bssh_ssh_session::login_refused, this, [this] {
		m_login_refused = true;
	});

	/*
	 * The emulator's replies -- cursor reports, device attributes, and
	 * every keystroke the router encodes -- go back out the transport.
	 * Wired once here rather than in a window, so they keep flowing while
	 * no view is attached at all.
	 */
	connect(m_emulator, &bssh_emulator::output_ready, this, [this] {
		const QByteArray reply = m_emulator->take_output();

		/*
		 * Replaying a log into a new screen, whose questions were asked long
		 * ago and answered then: an answer now is typed into the live shell.
		 */
		if (!reply.isEmpty() && !m_resume_replaying) send_out(reply);
	});

	/* Where a dropped file goes, and the copy (sec 6.4). */
	connect(m_transport, &bssh_ssh_session::config_used, this,
	         [this](const QStringList &used) { m_config_used = used; });
	connect(m_transport, &bssh_ssh_session::working_directory_found, this,
	         [this](bssh_working_directory_t found) {
		m_finding_directory = false;
		if (found.path.isEmpty() && !found.elsewhere && m_emulator)
			found.path = bssh_reported_directory(m_emulator->reported_directory(), found.host);
		emit working_directory_found(found);
	});
	connect(m_transport, &bssh_ssh_session::upload_progress, this, [this](qint64 done, qint64 total) {
		emit upload_progress(done, total);
		if (m_running_up) emit transfer_progress(m_running_up, done, total);
	});
	connect(m_transport, &bssh_ssh_session::upload_finished, this,
	         [this](bool ok, const QString &directory, const QStringList &written, const QString &why) {
		m_uploading = false;
		m_upload_directory.clear();
		/*
		 * The transfer ended before the news goes out: a listener may start
		 * the next copy (the panel's XDS save, behind the staging it
		 * stopped), and end_transfer would otherwise end THAT one -- its
		 * tile said "Stopped" over a running copy and the stopped one's
		 * never finished (live test, 2026-11-12).
		 */
		end_transfer(TRANSFER_UP, ok, directory, written, why);
		emit upload_finished(ok, directory, written, why);
		if (m_helper_step == HELPER_COPYING && directory == m_helper_incoming)
			place_session_helper(ok && written.size() == 1, why);
	});

	/* The file panel's listing and copies back (sec 6.4). */
	connect(m_transport, &bssh_ssh_session::directory_listed, this, &bssh_session::directory_listed);
	connect(m_transport, &bssh_ssh_session::download_progress, this, [this](qint64 done, qint64 total) {
		emit download_progress(done, total);
		if (m_running_down) emit transfer_progress(m_running_down, done, total);
	});
	connect(m_transport, &bssh_ssh_session::remote_changed, this, &bssh_session::remote_changed);
	connect(m_transport, &bssh_ssh_session::download_finished, this,
	         [this](bool ok, const QString &directory, const QStringList &written, const QString &why) {
		m_downloading = false;
		m_download_directory.clear();
		/* Ended first, as the upload's above, for the same reason. */
		end_transfer(TRANSFER_DOWN, ok, directory, written, why);
		emit download_finished(ok, directory, written, why);
	});

	/*
	 * The tmux and screen listing coming back. Nothing found is nothing
	 * shown, and the question stays open: a reconnect lists again, in case
	 * one has been started there since.
	 */
	connect(m_transport, &bssh_ssh_session::side_output_ready, this,
	         [this](const QByteArray &output) {
		if (m_resume == RESUME_PROBING) {
			answer_resume_probe(output);
			return;
		}
		if (m_helper_step == HELPER_ASKING || m_helper_step == HELPER_PLACING) {
			continue_session_helper(output);
			return;
		}
		if (m_listing_what_runs) {
			m_listing_what_runs = false;
			emit what_runs_listed(bssh_mux_answered(output), bssh_mux_parse(output));
			return;
		}
		if (m_key_installing) {
			m_key_installing = false;
			emit key_installed(int(bssh_key_install_answer(output)), QString());
			return;
		}
		if (m_fuzznet_pairing) {
			m_fuzznet_pairing = false;
			const QString line = QString::fromLatin1(output).trimmed();
			if (line.startsWith(QLatin1String("FZD1:")) && !line.contains(QLatin1Char('\n')))
				emit fuzznet_paired(line, QString());
			else
				emit fuzznet_paired(QString(), tr("%1 did not pair: is beersshd installed there, with a "
				                                  "fuzznet host made by beersshd --fuzznet --new-root?")
				                                       .arg(m_profile.host));
			return;
		}
		if (!m_mux_listing) return;
		if (m_mux_answered) {
			m_mux_listing = false;
			m_mux_onward_listing = false;
			return;
		}

		/*
		 * One host on (sec 10.2a): a shell running ssh is listed again
		 * through that ssh, and both answers are offered, the far host's
		 * after. A tab already showing a session there runs an ssh with a
		 * command, which the listing will not repeat, so the way it took
		 * is kept while it shows it.
		 */
		QList<bssh_mux_session_t> found;
		if (m_mux_onward_listing) {
			m_mux_onward_listing = false;
			found = m_mux_here;
			for (bssh_mux_session_t each : bssh_mux_parse(output)) {
				each.via = m_mux_onward.args;
				each.host = m_mux_onward.host;
				found.append(each);
			}
		} else {
			found = bssh_mux_parse(output);
			bssh_mux_onward_t onward = bssh_mux_parse_onward(output);
			if (!onward.usable() && !m_mux_command.isEmpty() && !m_mux_current.via.isEmpty()) {
				onward.args = m_mux_current.via;
				onward.host = m_mux_current.host;
			}
			onward.agent = bssh_mux_parse_agent(output);
			if (onward.usable() && m_transport) {
				m_mux_here = found;
				m_mux_onward = onward;
				m_mux_onward_listing = true;
				m_transport->run_on_the_side(bssh_mux_onward_listing_command(onward.args, onward.agent),
				                             8000);
				return;
			}
		}
		m_mux_listing = false;
		if (found.isEmpty()) {
			/* Nothing left running there: the drawer has nothing to offer. */
			if (!m_mux_pending.isEmpty()) {
				m_mux_pending.clear();
				emit multiplexers_settled();
			}
			return;
		}
		for (bssh_mux_session_t &each : found)
			each.current = !m_mux_command.isEmpty() && each == m_mux_current;
		m_mux_pending = found;
		emit multiplexers_found(found);
	});

	connect(m_transport, &bssh_ssh_session::state_changed,
	         this, [this](bssh_ssh_session::state_t state) {
		/* Whatever was asked, this connection no longer waits for it. */
		if (state == bssh_ssh_session::CONNECTED || state == bssh_ssh_session::DISCONNECTED
		    || state == bssh_ssh_session::FAILED)
			m_asking = false;

		/* A kept session's screen stops following the host here. */
		if (state == bssh_ssh_session::DISCONNECTED || state == bssh_ssh_session::FAILED)
			m_resume_flowing = false;

		/* A pairing still asked goes with the connection, and is said to have. */
		if ((state == bssh_ssh_session::DISCONNECTED || state == bssh_ssh_session::FAILED)
		    && m_fuzznet_pairing) {
			m_fuzznet_pairing = false;
			emit fuzznet_paired(QString(), tr("the connection went before %1 answered").arg(m_profile.host));
		}

		if ((state == bssh_ssh_session::DISCONNECTED || state == bssh_ssh_session::FAILED)
		    && m_listing_what_runs) {
			m_listing_what_runs = false;
			emit what_runs_listed(false, {});
		}

		if ((state == bssh_ssh_session::DISCONNECTED || state == bssh_ssh_session::FAILED)
		    && m_key_installing) {
			m_key_installing = false;
			emit key_installed(-1, tr("the connection went before %1 answered").arg(m_profile.host));
		}
		if (state == bssh_ssh_session::DISCONNECTED || state == bssh_ssh_session::FAILED)
			end_session_helper(QString(), tr("the connection went before %1 answered").arg(m_profile.host));

		if (state == bssh_ssh_session::CONNECTED) {
			/*
			 * Reached without a password ever being asked for means the
			 * key worked -- and such a session holds no credential at
			 * all, so it can reconnect after a drop with nothing kept in
			 * memory (sec 11).
			 */
			if (!m_password_requested) m_used_key_auth = true;

			m_connected_at = QDateTime::currentDateTimeUtc();
			++m_connections;

			/* In: what was offered is the password worth replaying. */
			if (!m_offered.isEmpty()) m_password = m_offered;
			m_offered.clear();
			m_password_refused = false;
			m_answers_refused = false;
			m_login_refused = false;
			if (!m_jump_offered.isEmpty()) m_jump_password = m_jump_offered;
			m_jump_offered.clear();
			m_jump_refused = false;

			/*
			 * The shell waits for the answer when the host may keep it:
			 * opened first, there would be a plain shell to throw away.
			 */
			if (wants_resume()) {
				/*
				 * Named before anything is asked, and the state change below
				 * gets it saved with the layout: a process killed after this
				 * can still find its shell.
				 */
				if (m_resume_name.isEmpty())
					m_resume_name = QUuid::createUuid().toByteArray(QUuid::Id128);
				m_typed_early.clear();
				m_resume = RESUME_PROBING;
				m_transport->run_on_the_side(resume_program() + QLatin1String(" version"));
			} else {
				open_remote_shell();
			}
		}
		emit state_changed();
	});

}

/* A notice of a screenful or so; what is longer is cut, not refused. */
static const int BSSH_NOTICE_LIMIT = 4000;

void bssh_session::show_banner(const QString &text) {
	const QString words = bssh_server_words(text, BSSH_NOTICE_LIMIT);
	if (words.isEmpty() || words == m_notice) return;
	m_notice = words;

	if (m_resume_client && m_resume_client->next) {
		emit server_said(words);
		return;
	}
	QString lines = words;
	m_emulator->feed(lines.replace(QLatin1Char('\n'), QLatin1String("\r\n")).toUtf8() + "\r\n");
}

/*
 * The key this host names, a file's path or one of BeerSSH's own, or all
 * of those where it names nothing (model/key_ring.h). Read from the store
 * now, for this connection.
 */
void bssh_session::offer_keys() {
	m_key_problem.clear();
	const QString &identity = m_profile.identity_file;
	m_transport->set_identity_file(bssh_ring_name_in(identity).isEmpty() ? identity : QString());
	if (!m_fingerprint_given && keys_want_a_fingerprint()) {
		m_key_problem = QStringLiteral("this host's keys wait for a fingerprint");
		m_transport->set_offered_keys({});
		return;
	}
	m_transport->set_offered_keys(m_profile.local ? QList<QByteArray>()
	                                              : bssh_ring_offer(identity, &m_key_problem));
}

bool bssh_session::keys_want_a_fingerprint() const {
	const bssh_platform *platform = bssh_platform::instance();
	const QString &identity = m_profile.identity_file;
	if (!m_profile.require_biometric || m_profile.local || !platform || !platform->has_biometric()
	    || bssh_ring_keys().isEmpty())
		return false;
	QString unused;
	return !bssh_ring_offer(identity, &unused).isEmpty();
}

bool bssh_session::wants_resume() const {
	return m_profile.resume_session() && !m_profile.local && m_profile.command.isEmpty()
	       && m_mux_command.isEmpty() && m_resume != RESUME_REFUSED;
}

void bssh_session::open_remote_shell() {
	/*
	 * The tmux or screen session this tab switched to (sec 10.2a)
	 * is its shell on every connect, so a reconnect comes back
	 * attached to it. Never over a command of the profile's own.
	 */
	if (!m_mux_command.isEmpty() && m_profile.command.isEmpty())
		m_transport->set_command(m_mux_command);
	open_shell_at_its_size();

	/*
	 * The on-connect command (sec 10.2), and sec 5.3's practical
	 * answer to "a reconnect is a new shell": pointing it at
	 * tmux is what turns a dropped connection into a session
	 * that comes back with the work still in it.
	 *
	 * Sent on every connect, INCLUDING a reconnect, because a
	 * reconnect is exactly when it matters -- the new shell is
	 * the one that needs re-attaching.
	 */
	const QString command =
	        m_settings.value(QStringLiteral("on_connect_command")).toString();
	if (!command.isEmpty()) {
		send_out(command.toUtf8() + '\n');
	}

	/*
	 * A listing still out belongs to the connection before this
	 * one. Over SSH its channel went with that connection and will
	 * never answer, and left set this would keep every connection
	 * after it from listing.
	 */
	m_mux_title_place.clear();
	m_mux_listing = false;
	m_mux_onward_listing = false;

	/*
	 * tmux and screen (sec 10.2a): what is running is listed
	 * beside the shell, which opened above, so the prompt is not
	 * kept waiting for it -- on every connect, so the drawer is
	 * current after a reconnect too.
	 */
	list_multiplexers();
}

/*
 * sec 5.6: the fallback is not silent, or the first anyone hears of it is the
 * shell gone. Said on screen only to a host set to On, which asked for this:
 * one following the default must not get a line on every plain server the day
 * the default turns on. Once a tab, since a reconnect has nothing new to say.
 */
void bssh_session::show_kitty_notification(const bssh_kitty_notification_t &notification) {
	const bool app_active = QGuiApplication::applicationState() == Qt::ApplicationActive;
	const bool wanted = notification.occasion == "always"
	                    || (notification.occasion == "unfocused" && !app_active)
	                    || (notification.occasion == "invisible" && (!app_active || !is_on_screen()));
	if (!wanted) return;

	/*
	 * Too soon after the last, it waits for the gap to pass, and the
	 * newest takes the place of one waiting. Dropped, as OSC 9's are, it
	 * was the one that mattered: "Building" and then "Done" under the same
	 * id within three seconds stayed at "Building". A loop printing them
	 * still shows one a gap.
	 */
	const qint64 since = m_last_notification.isValid() ? m_last_notification.elapsed() : BSSH_NOTIFICATION_GAP_MS;
	if (since < BSSH_NOTIFICATION_GAP_MS) {
		if (m_waiting_notification) {
			qCInfo(bssh_program_notify_log, "%s: a notification was replaced by the next within %d ms, and not shown",
			       qPrintable(m_profile.name), BSSH_NOTIFICATION_GAP_MS);
		} else {
			QTimer::singleShot(int(BSSH_NOTIFICATION_GAP_MS - since), this, [this] {
				if (!m_waiting_notification) return;
				const bssh_kitty_notification_t waited = *m_waiting_notification;
				m_waiting_notification.reset();
				post_kitty_notification(waited);
			});
		}
		m_waiting_notification = std::make_unique<bssh_kitty_notification_t>(notification);
		return;
	}
	post_kitty_notification(notification);
}

void bssh_session::post_kitty_notification(const bssh_kitty_notification_t &notification) {
	bssh_platform *platform = bssh_platform::instance();
	const bssh_app_settings::program_notifications_t how = bssh_app_settings().program_notifications();
	if (!platform) return;
	if (how == bssh_app_settings::PROGRAM_NOTIFICATIONS_OFF) return;
	m_last_notification.start();

	bssh_platform::rich_notification_t shown;
	shown.title = notification.title.isEmpty() ? title() : title() + QStringLiteral(" -- ") + notification.title;
	shown.body = notification.body;
	shown.buttons = notification.buttons;
	shown.urgency = notification.urgency;
	shown.expire_ms = notification.expire_ms;

	/* An id shown again replaces the one before, as kitty's update does. */
	for (auto it = m_shown_notifications.begin(); it != m_shown_notifications.end();) {
		if (it->id == notification.id && !notification.id.isEmpty()) {
			platform->close_notification(it.key());
			it = m_shown_notifications.erase(it);
		} else {
			++it;
		}
	}
	/* Plain where the setting says: the words, and nothing comes back. */
	if (how == bssh_app_settings::PROGRAM_NOTIFICATIONS_PLAIN) {
		platform->notify(shown.title, shown.body);
		return;
	}
	const quint32 handle = platform->notify_rich(shown);
	if (handle == 0) return;
	while (m_shown_notifications.size() >= 64) m_shown_notifications.erase(m_shown_notifications.begin());
	m_shown_notifications.insert(handle, { notification.id, notification.focus, notification.report,
	                                       notification.close_report });
}

void bssh_session::note_shell_not_kept() {
	m_shell_not_kept = true;

	/*
	 * The shell this tab had went with its connection, and the prompt that
	 * follows looks like it: said here, once, with what prevents the next,
	 * since this is when somebody wants to know. Not where a command of the
	 * host's own attaches to tmux, which brings the work back.
	 */
	if (m_shell_lost && !m_told_shell_lost
	    && m_settings.value(QStringLiteral("on_connect_command")).toString().isEmpty()) {
		m_told_shell_lost = true;
		m_emulator->feed(QByteArrayLiteral("\r\n[the shell ended with the connection, and this is a new one; "
		                                    "Keep Shells on This Server, in the menu, keeps the next]\r\n"));
		return;
	}
	if (m_profile.resume_choice != bssh_profile_t::RESUME_ALWAYS || m_told_shell_not_kept) return;
	m_told_shell_not_kept = true;
	m_emulator->feed(QByteArrayLiteral("[shell not kept: this server has no usable "
	                                    BSSH_RESUME_PROGRAM "; Keep Shells on This Server, in the menu, "
	                                    "puts one there]\r\n"));
}

/*
 * The answer to the probe. Anything but the expected line is a host without
 * the program, or one that says so in words this does not know, and it is
 * plain SSH: the probe can delay a shell and must never prevent one.
 */
void bssh_session::answer_resume_probe(const QByteArray &output) {
	if (!output.startsWith(BSSH_RESUME_VERSION_LINE)) {
		/* Taken away since the last connection: what follows is a new shell. */
		if (m_resume_client && m_resume_client->next) m_emulator->reset_modes();
		m_resume = RESUME_NONE;
		note_shell_not_kept();
		open_remote_shell();
		deliver_typed_early();
		return;
	}

	/*
	 * A copy put here by a BeerSSH older than this one, replaced by this
	 * one's: what keeps a shell runs on the host with what any program
	 * there prints, and 1.02-016 was a fix the old copies need. The shells
	 * it keeps go on in it; the next one started is the new one's. Once
	 * the shell is up, and said only in the log.
	 */
	if (!m_profile.session_helper.isEmpty()
	    && bssh_session_helper_outdated(output, QCoreApplication::applicationVersion())) {
		QTimer::singleShot(BSSH_HELPER_RENEW_MS, this, [this] {
			if (m_resume != RESUME_ACTIVE || is_asking_beside_the_shell() || m_uploading) return;
			m_helper_renewing = true;
			install_session_helper();
		});
	}

	if (!m_resume_client) {
		m_resume_client = std::make_shared<bssh_session_client_t>();
		bssh_session_client_events_t events = {};
		events.context = this;
		events.output = [](void *self, const uint8_t *bytes, size_t len) {
			bssh_session *session = static_cast<bssh_session *>(self);
			session->m_resume_flowing = true;
			session->m_away_history_kept = false;
			session->m_away_history.clear();
			session->m_emulator->set_quiet(session->m_resume_backlog);
			session->m_emulator->feed(QByteArray(reinterpret_cast<const char *>(bytes), int(len)));
			session->m_emulator->set_quiet(false);
		};
		events.gap = [](void *self, uint64_t count, uint64_t lines) {
			const QString lost = lines == 1 ? QStringLiteral("1 line")
			                     : lines ? QStringLiteral("%1 lines").arg(lines)
			                             : QStringLiteral("%1 bytes").arg(count);
			static_cast<bssh_session *>(self)->m_emulator->feed(
			        QStringLiteral("\r\n[%1 lost]\r\n").arg(lost).toUtf8());
		};

		/* The channel ending says the rest, and it is that which is acted on. */
		events.exited = [](void *, int32_t) {};
		events.restarted = [](void *self) {
			bssh_session *session = static_cast<bssh_session *>(self);
			session->m_emulator->reset_modes();
			session->m_emulator->feed(QByteArrayLiteral("\r\n[a new shell: the old one has gone]\r\n"));
		};
		events.caught_up = [](void *self) {
			static_cast<bssh_session *>(self)->m_resume_replaying = false;
			static_cast<bssh_session *>(self)->m_resume_backlog = false;
		};

		/* What scrolled off while away, into the scrollback where it belongs. */
		events.history = [](void *self, bssh_wire_cells_t *cells, int continuation) {
			QList<bssh_screen_cell_t> line;
			bssh_screen_cell_t cell;
			while (bssh_wire_next_cell(cells, &cell) > 0) line.append(cell);
			static_cast<bssh_session *>(self)->m_emulator->push_history(line.constData(), int(line.size()),
			                                                             continuation != 0);
		};
		/*
		 * A resize while away pushed and pulled rows the host never moved, and
		 * the host is about to send its own: the history goes back to how it
		 * stood first, or the rows the resize pushed arrive twice.
		 */
		events.keyframe = [](void *self) {
			bssh_session *session = static_cast<bssh_session *>(self);
			session->m_resume_flowing = true;
			if (!session->m_away_history_kept) return;
			session->m_emulator->replace_history(session->m_away_history);
			session->m_away_history_kept = false;
			session->m_away_history.clear();
		};
		events.history_lost = [](void *self, uint64_t lines) {
			const QString text = lines == 0   ? QStringLiteral("[earlier lines lost]")
			                     : lines == 1 ? QStringLiteral("[1 line lost]")
			                                  : QStringLiteral("[%1 lines lost]").arg(lines);
			QList<bssh_cell_t> line;
			for (const char32_t ch : text.toUcs4()) {
				bssh_cell_t cell;
				cell.ch = ch;
				line.append(cell);
			}
			static_cast<bssh_session *>(self)->m_emulator->push_history(line, false);
		};
		bssh_session_client_init(m_resume_client.get(), &events);
	}
	bssh_session_client_reset_link(m_resume_client.get());
	m_resume_flowing = false;

	/* What the host sends before it says it has caught up was written while away. */
	m_resume_backlog = true;

	/*
	 * From the start of the log, for a name a saved layout gave back: the shell
	 * has been running all along and this is a new screen. So it is replayed
	 * in silence, and its on-connect command has run already.
	 */
	const bool first = !m_resume_client->next;
	m_resume_replaying = first && m_resume_restored;
	m_resume = RESUME_ACTIVE;
	m_shell_not_kept = false;
	m_transport->set_raw_channel(true);
	m_transport->set_command({ resume_program(), QStringLiteral("attach"),
	                           QString::fromLatin1(m_resume_name) });
	open_shell_at_its_size();

	/*
	 * Ahead of the attach, so a gap is answered with the screen and the
	 * lines missed rather than a replay of what is left. A host that
	 * predates them skips the frame, as it skips any kind it does not know.
	 */
	uint8_t frame[32];
	m_transport->send(QByteArray(reinterpret_cast<const char *>(frame),
	                             int(bssh_session_client_put_keyframes(frame, sizeof(frame)))));

	/*
	 * Every attach: a host started anew knows nothing of the last one's.
	 * Ahead of the attach too, since how a backlog is answered -- every
	 * byte, or the screen and the lines missed -- depends on it.
	 */
	send_output_mode();
	send_cell_pixels();
	m_transport->send(QByteArray(reinterpret_cast<const char *>(frame),
	                             int(bssh_wire_put_attach(frame, sizeof(frame), m_resume_client->next,
	                                                      uint16_t(m_cols), uint16_t(m_rows)))));

	/* The same shell on a return, which has run this already. */
	if (first && !m_resume_restored) {
		const QString command = m_settings.value(QStringLiteral("on_connect_command")).toString();
		if (!command.isEmpty()) send_out(command.toUtf8() + '\n');
	}
	deliver_typed_early();

	m_mux_listing = false;
	m_mux_onward_listing = false;
	m_mux_title_place.clear();
	list_multiplexers();
}

void bssh_session::send_output_mode() {
	const uint8_t mode = m_keep_every_update ? BSSH_WIRE_MODE_SERIAL : BSSH_WIRE_MODE_LIVE;
	uint8_t frame[8];
	m_transport->send(QByteArray(reinterpret_cast<const char *>(frame),
	                             int(bssh_wire_put(frame, sizeof(frame), BSSH_WIRE_MODE, &mode, 1))));
}

void bssh_session::set_keeps_every_update(bool keep) {
	m_keep_every_update = keep;
	if (m_resume == RESUME_ACTIVE && m_transport) send_output_mode();
}

void bssh_session::take_resume_bytes(const QByteArray &bytes) {
	const int status = bssh_session_client_feed(m_resume_client.get(),
	                                            reinterpret_cast<const uint8_t *>(bytes.constData()),
	                                            size_t(bytes.size()));
	if (status != 0) {
		/*
		 * A .bashrc printing ahead of the program, or something else answering
		 * to its name. The channel is no use for a protocol, and a plain shell
		 * still is, on this same connection.
		 */
		m_resume = RESUME_REFUSED;
		note_shell_not_kept();
		m_transport->set_raw_channel(false);
		m_transport->restart_shell(m_profile.command);
		return;
	}

	uint8_t frame[16];
	const size_t len = bssh_session_client_ack_due(m_resume_client.get(), BSSH_RESUME_ACK_EVERY, frame,
	                                               sizeof(frame));
	if (len) m_transport->send(QByteArray(reinterpret_cast<const char *>(frame), int(len)));
}

void bssh_session::pair_over_fuzznet() {
	/*
	 * One question beside the shell at a time: a listing or the helper's
	 * probe still out would take this one's answer.
	 */
	if (!m_transport || m_transport->state() != bssh_ssh_session::CONNECTED || m_profile.local
	    || m_profile.fuzznet) {
		emit fuzznet_paired(QString(), tr("pairing over fuzznet needs this host connected over SSH"));
		return;
	}
	if (is_asking_beside_the_shell()) {
		emit fuzznet_paired(QString(), tr("this connection is busy asking something else; try again"));
		return;
	}
	m_fuzznet_pairing = true;
	/* A minute, not the listing's five seconds: a phone's beersshd stops its
	 * host, runs fuzznet's four steps and starts it again. */
	m_transport->run_on_the_side(QStringLiteral("beersshd --fuzznet-pair"), 60000);
}

/* One question beside the shell at a time: the next answer is the last one's. */
bool bssh_session::is_asking_beside_the_shell() const {
	return m_fuzznet_pairing || m_key_installing || m_mux_listing || m_listing_what_runs || m_resume == RESUME_PROBING
	       || m_helper_step != HELPER_NONE;
}

/*
 * What keeps a shell on the host: the copy put there for this host, or
 * what its PATH finds. A stored path that is not one made here is not run.
 */
QString bssh_session::resume_program() const {
	const QString placed = bssh_session_helper_quoted(m_profile.session_helper);
	return placed.isEmpty() ? QStringLiteral(BSSH_RESUME_PROGRAM) : placed;
}

bool bssh_session::can_place_session_helper() const {
	return can_install_key() && m_profile.resume_session() && m_shell_not_kept && m_helper_step == HELPER_NONE;
}

void bssh_session::install_session_helper() {
	if (!can_install_key()) {
		emit session_helper_placed(QString(), tr("%1 is not connected over SSH").arg(m_profile.host));
		return;
	}
	if (is_asking_beside_the_shell() || m_uploading) {
		emit session_helper_placed(QString(), tr("this connection is busy with something else; try again"));
		return;
	}
	m_helper_step = HELPER_ASKING;
	m_helper_incoming.clear();
	m_transport->run_on_the_side(bssh_session_helper_ask_command(), 15000);
}

void bssh_session::continue_session_helper(const QByteArray &output) {
	if (m_helper_step == HELPER_PLACING) {
		const bssh_helper_placed_t placed = bssh_session_helper_place_answer(output);
		m_helper_incoming.clear();
		if (!placed.path.isEmpty()) {
			m_profile.session_helper = placed.path;
			end_session_helper(placed.path, QString());
		} else {
			/* A home that runs no programs (noexec), or another C library. */
			end_session_helper(QString(), placed.why.isEmpty()
			                                      ? tr("%1 did not run it").arg(m_profile.host)
			                                      : tr("%1 did not run it: %2").arg(m_profile.host, placed.why));
		}
		return;
	}

	const bssh_helper_host_t host = bssh_session_helper_ask_answer(output);
	if (!host.ready()) {
		end_session_helper(QString(), tr("%1 made no place for it in ~/.local/share/beerssh").arg(m_profile.host));
		return;
	}
	m_helper_incoming = host.incoming;
	const QString program = bssh_session_helper_for(host.system, host.machine);
	if (program.isEmpty()) {
		end_session_helper(QString(), tr("%1 is %2 on %3, which this BeerSSH has none for")
		                                      .arg(m_profile.host, host.system, host.machine));
		return;
	}
	m_helper_step = HELPER_COPYING;
	upload({ program }, m_helper_incoming);
}

void bssh_session::place_session_helper(bool copied, const QString &why) {
	if (!copied) {
		end_session_helper(QString(), why.isEmpty() ? tr("it was not copied") : why);
		return;
	}
	m_helper_step = HELPER_PLACING;
	m_transport->run_on_the_side(bssh_session_helper_place_command(m_helper_incoming), 15000);
}

/* Ended, either way. A directory still there for the copy is taken away. */
void bssh_session::end_session_helper(const QString &path, const QString &why) {
	if (m_helper_step == HELPER_NONE) return;
	m_helper_step = HELPER_NONE;
	const QString left = std::exchange(m_helper_incoming, QString());
	if (!left.isEmpty() && m_transport && m_transport->state() == bssh_ssh_session::CONNECTED)
		m_transport->run_on_the_side(bssh_session_helper_drop_command(left));
	qCInfo(bssh_helper_log, "%s: the session helper %s", qPrintable(m_profile.name),
	       path.isEmpty() ? qPrintable(QStringLiteral("was not placed: ") + why)
	                      : qPrintable(QStringLiteral("is at ") + path));
	const bool quiet = std::exchange(m_helper_renewing, false);
	if (quiet && path.isEmpty()) return;
	if (!quiet) emit session_helper_placed(path, why);
}

bool bssh_session::can_install_key() const {
	return m_transport && m_transport->state() == bssh_ssh_session::CONNECTED && !m_profile.local
	       && !m_profile.fuzznet;
}

void bssh_session::install_key(const QString &public_line) {
	if (!can_install_key()) {
		emit key_installed(-1, tr("%1 is not connected over SSH").arg(m_profile.host));
		return;
	}
	if (is_asking_beside_the_shell()) {
		emit key_installed(-1, tr("this connection is busy asking something else; try again"));
		return;
	}
	m_key_installing = true;
	m_transport->run_on_the_side(bssh_key_install_command(public_line), 15000);
}

void bssh_session::disconnect_from_host() {
	take_gathered();
	m_user_disconnected = true;

	/*
	 * The user closed it, which a drop is not: without this every closed tab
	 * would leave a shell on the server for ever.
	 */
	if (m_resume == RESUME_ACTIVE && m_transport) {
		uint8_t frame[4];
		m_transport->send(QByteArray(reinterpret_cast<const char *>(frame),
		                             int(bssh_wire_put(frame, sizeof(frame), BSSH_WIRE_HANGUP, nullptr, 0))));
	}

	/*
	 * Announced before the transport is touched, because the reconnect
	 * manager decides from the state change that is about to follow. Told
	 * afterwards it would already have scheduled an attempt, and the
	 * session would say "reconnecting..." about a connection nobody asked
	 * it to make.
	 */
	emit user_disconnected();

	if (m_transport) m_transport->disconnect_from_host();
}

void bssh_session::set_profile(const bssh_profile_t &profile) {
	if (profile.id != m_profile.id) return;

	const QString before = title();
	m_profile = m_profile.launched_as(profile);

	/*
	 * The title is derived from the profile (sec 8.3), so it can change
	 * with it -- but only when the remote has not set one of its own
	 * through OSC, which title() already decides.
	 */
	if (title() != before) emit title_changed();
}

void bssh_session::reconnect() {
	if (m_user_disconnected) return;

	/*
	 * A fresh transport rather than a revived one: the old libssh
	 * session's socket, channel and state are gone, and reusing the
	 * object would mean reasoning about which parts of it survived a
	 * failure. The screen and scrollback are untouched, so the user keeps
	 * their history across the drop -- but the remote shell is genuinely
	 * new (sec 5.3), and every MODE the old shell's programs set has to
	 * go with it. Left standing they belong to nobody: a stale mouse mode
	 * writes a report onto the new shell's command line at every click,
	 * and a link that dropped inside an editor comes back with the shell
	 * drawing into the alternate buffer.
	 */
	if (m_emulator && m_resume != RESUME_ACTIVE) m_emulator->reset_modes();
	if (m_program_transfer && m_resume != RESUME_ACTIVE) m_program_transfer->stop();
	if (m_program_drag && m_resume != RESUME_ACTIVE) m_program_drag->reset();

	if (m_transport) {
		/*
		 * What is in flight on the old transport ends with it (sec 6.4),
		 * and the session says so: the transport's own report would come
		 * after it is deleted -- dropped by a local copy's guard, or behind
		 * the deferred delete from the SSH worker -- and never arrive. A
		 * copy left "running" offers Stop for nothing; a search for the
		 * shell's directory left unanswered leaves the window's wait armed,
		 * and the next drop's answer opens this drop's menu too. The copy
		 * is stopped first, so a local one removes what it half wrote; the
		 * transport is cut loose so a late report cannot come twice; and
		 * the search is answered, with nothing found, from the event loop,
		 * since the answer opens a menu and this is no place for its loop.
		 */
		if (m_uploading || m_downloading || m_finding_directory)
			disconnect(m_transport, nullptr, this, nullptr);
		if (m_finding_directory) {
			m_finding_directory = false;
			QMetaObject::invokeMethod(this, [this] {
				emit working_directory_found(bssh_working_directory_t());
			}, Qt::QueuedConnection);
		}
		if (m_uploading) {
			m_transport->cancel_upload();
			const QString directory = m_upload_directory;
			m_uploading = false;
			m_upload_directory.clear();
			end_transfer(TRANSFER_UP, false, directory, QStringList(),
			             QStringLiteral("the connection closed during the copy"));
			emit upload_finished(false, directory, QStringList(),
			                     QStringLiteral("the connection closed during the copy"));
		}
		if (m_downloading) {
			m_transport->cancel_download();
			const QString directory = m_download_directory;
			m_downloading = false;
			m_download_directory.clear();
			end_transfer(TRANSFER_DOWN, false, directory, QStringList(),
			             QStringLiteral("the connection closed during the copy"));
			emit download_finished(false, directory, QStringList(),
			                       QStringLiteral("the connection closed during the copy"));
		}
		/* Queued copies wait for a connection that is going: said, not kept. */
		const QList<transfer_t> queued = m_transfers;
		m_transfers.clear();
		for (const transfer_t &left : queued)
			emit transfer_finished(left.id, false, left.destination, QStringList(),
			                       QStringLiteral("the connection closed before the copy began"));
		m_transport->disconnect_from_host();
		m_transport->deleteLater();
		m_transport = nullptr;
	}

	connect_to_host();
}

/*
 * Offered, and kept only if the server takes it (see CONNECTED above).
 *
 * A password the server has already refused is not sent: it cannot work,
 * and every refusal is a failure a server may be counting towards
 * blackholing this address (sec 11). The user is asked instead, which is
 * the same answer a refusal gets.
 */
void bssh_session::supply_password(const QString &password) {
	note_answered();
	if (was_refused(password)) {
		m_password_refused = true;
		m_answers_refused = false;
		emit needs_password();
		return;
	}

	m_offered = password;
	if (m_transport) m_transport->authenticate_password(password);
}

bool bssh_session::was_refused(const QString &password) const {
	return !m_refused.isEmpty() && m_refused.contains(refused_key(password));
}

/* Salted by the first refusal, which is the first time one is needed. */
QByteArray bssh_session::refused_key(const QString &password) const {
	return QCryptographicHash::hash(m_refused_salt + password.toUtf8(),
	                                QCryptographicHash::Sha256);
}

void bssh_session::supply_answers(const QStringList &answers) {
	note_answered();
	if (m_transport) m_transport->answer_questions(answers);
}

void bssh_session::supply_jump_answers(const QStringList &answers) {
	note_answered();
	if (m_jump_wants_password) m_jump_offered = answers.value(0);
	if (m_transport) m_transport->answer_jump(answers);
}

void bssh_session::supply_key_passphrase(const QString &passphrase) {
	note_answered();
	if (m_transport) m_transport->supply_key_passphrase(passphrase);
}

void bssh_session::note_asking(const QString &what) {
	m_asking = true;
	emit state_changed();
	if (!m_on_screen) emit asking_while_away(what);
}

void bssh_session::note_answered() {
	if (!m_asking) return;
	m_asking = false;
	emit state_changed();
}

void bssh_session::accept_host_key() {
	note_answered();
	if (m_transport) m_transport->accept_host_key();
}

void bssh_session::note_remote_exit(int exit_status) {
	m_remote_exited = true;
	if (m_program_transfer) m_program_transfer->stop();
	if (m_program_drag) m_program_drag->reset();
	m_exit_status = exit_status;

	emit shell_exited(exit_status);
	emit state_changed();
}

void bssh_session::note_connection_lost() {
	m_remote_exited = false;
	emit state_changed();
}

void bssh_session::set_on_screen(bool on_screen) {
	m_on_screen = on_screen;
}

void bssh_session::count_pane(bool given) {
	m_panes = qMax(0, m_panes + (given ? 1 : -1));
	m_pane_counted = true;
}

/*
 * Output faster than a screen shows it, a frame's worth at a time.
 *
 * Each read used to go to the emulator by itself, and each brought a
 * paint: 4 KB of a pty, a whole terminal drawn, 4 KB more, so `cat` of a
 * large file ran at a third of a megabyte a second with nine tenths of it
 * spent on frames nobody saw -- and the program writing waits for it. So
 * what comes within a frame of the last is kept until the frame is over.
 *
 * What comes after a quiet frame is taken at once, however much, and so is
 * a little more after it, so a key's echo and the redraw it brings do not
 * wait. And the most kept is bounded, which is how long a Ctrl+C can wait
 * behind it.
 */
static const int BSSH_FRAME_MS = 16;
/* In a flood half as many frames, nobody reading any one of them; and a
 * paint longer than a frame looks like quiet, so ending it takes more. */
static const int BSSH_FLOOD_FRAME_MS = 33;
static const int BSSH_FLOOD_OVER_MS = 100;
static const qsizetype BSSH_FRAME_AT_ONCE = 4096;
static const qsizetype BSSH_GATHER_MOST = 256 * 1024;
/* Output past this without a quiet frame is a flood. */
static const qsizetype BSSH_FLOOD_BYTES = 64 * 1024;

void bssh_session::gather(const QByteArray &bytes) {
	/* A shell's bytes and a kept shell's frames are not one stream. */
	if (!m_gathered.isEmpty() && m_gathered_for != m_resume) take_gathered();

	const qint64 since = m_frame.isValid() ? m_frame.elapsed() : BSSH_FRAME_MS;
	const bool quiet = m_gathered.isEmpty() && since >= (m_flooding ? BSSH_FLOOD_OVER_MS : BSSH_FRAME_MS);
	if (quiet) {
		m_frame_taken = 0;
		m_flooding = false;
	}
	m_gathered_for = m_resume;
	m_gathered += bytes;

	if (quiet || m_gathered.size() >= BSSH_GATHER_MOST
	    || (!m_flooding && m_frame_taken + m_gathered.size() <= BSSH_FRAME_AT_ONCE)) {
		take_gathered();
		return;
	}
	if (!m_gather_timer) {
		m_gather_timer = new QTimer(this);
		m_gather_timer->setSingleShot(true);
		m_gather_timer->setTimerType(Qt::PreciseTimer);
		connect(m_gather_timer, &QTimer::timeout, this, &bssh_session::take_gathered);
	}
	m_flooding = true;
	const int frame = m_frame_taken > BSSH_FLOOD_BYTES ? BSSH_FLOOD_FRAME_MS : BSSH_FRAME_MS;
	if (!m_gather_timer->isActive()) m_gather_timer->start(int(qMax<qint64>(0, frame - since)));
}

void bssh_session::take_gathered() {
	if (m_gather_timer) m_gather_timer->stop();
	if (m_gathered.isEmpty()) return;
	const QByteArray bytes = std::exchange(m_gathered, QByteArray());
	m_frame_taken += bytes.size();
	if (m_gathered_for == RESUME_ACTIVE) take_resume_bytes(bytes);
	else m_emulator->feed(bytes);
	/* From the end of it: what the emulator took is not the paint's time. */
	m_frame.start();
}

/*
 * Each size a remote is told, with QT_LOGGING_RULES=bssh.size=true: how
 * one sees whether an operation told a terminal one size or several.
 */
Q_LOGGING_CATEGORY(bssh_size_log, "bssh.size", QtWarningMsg)

void bssh_session::resize(int cols, int rows) {
	take_gathered();
	if (cols <= 0 || rows <= 0) return;
	if (cols == m_cols && rows == m_rows) return;

	m_cols = cols;
	m_rows = rows;

	/* Held, the screen waits too (below), and takes the size it settles at
	 * when the hold is released. */
	if (m_size_holds) return;
	keep_history_while_away();
	m_emulator->resize(cols, rows);
	send_size();
}

/*
 * The size a terminal arrives with from another process, which its
 * carried screen is: put on the screen at once, held or not, since this
 * is the screen being restored rather than a size passing through. A
 * start-up holds every size (bssh_size_hold), and an import that waited
 * found the screen 80x24 and refused a state of another size.
 */
void bssh_session::take_carried_size(int cols, int rows) {
	resize(cols, rows);
	m_emulator->resize(cols, rows);
}

/*
 * The shell is opened at the size of its pane, which may still be held
 * (hold_size), and the screen takes that size with it. Left at its old one
 * until the hold went, what a fast program drew at 160 columns was put on a
 * screen of 80, and the size it was told on release was the one it had
 * been started with: no SIGWINCH, no redraw, and a terminal in disorder
 * until somebody resized it (an ordered window joining screens, 2026-12-30).
 */
void bssh_session::open_shell_at_its_size() {
	fit_screen();
	if (m_emulator) m_transport->set_cell_pixels(m_emulator->cell_pixel_width(), m_emulator->cell_pixel_height());
	m_transport->open_shell(m_cols, m_rows);
	m_sent_cols = m_cols;
	m_sent_rows = m_rows;
}

/* The screen made the size the session has. */
void bssh_session::fit_screen() {
	if (!m_emulator || m_cols <= 0 || m_rows <= 0) return;
	const bssh_screen &screen = m_emulator->screen();
	if (screen.cols() == m_cols && screen.rows() == m_rows) return;
	qCDebug(bssh_size_log, "%s: the screen goes from %dx%d to %dx%d", qPrintable(m_profile.name), screen.cols(),
	        screen.rows(), m_cols, m_rows);
	keep_history_while_away();
	m_emulator->resize(m_cols, m_rows);
}

void bssh_session::keep_history_while_away() {
	take_gathered();
	if (m_away_history_kept || m_resume_flowing || !m_resume_client || !m_resume_client->next) return;
	m_away_history = m_emulator->scrollback();
	m_away_history_kept = true;
}

/*
 * The remote is told the size the terminal settles at, not every size it
 * passes through while panes are rebuilt (2026-10-31): a split laid a new
 * pane out at its minimum width for a moment, the shell was told 20
 * columns and then 64, and bash, redrawing a prompt that had wrapped at
 * 20, moved up past it and cleared the lines above -- the terminal came
 * out of the split showing only a prompt. The remote waits while held.
 *
 * And so does the screen here, since 2026-11-13. It followed every size,
 * so that what is drawn fits, and a passing narrow size -- the 20 columns
 * above -- cut the line with the cursor at its edge (vterm-patch/0021:
 * cut for the shell to redraw), but the program is not told a held size,
 * so nothing is redrawn for it: output still being written on that line
 * kept the cut. For the moment of the hold the view draws the screen it
 * had, which a view already does with a screen of another size; it takes
 * the settled size on release.
 */
void bssh_session::hold_size(bool held) {
	m_size_holds = qMax(0, m_size_holds + (held ? 1 : -1));
	if (m_size_holds) return;
	const bssh_screen &screen = m_emulator->screen();
	/*
	 * A terminal the operation left without a pane keeps the size it had:
	 * what it was given while held came from a pane on its way out -- the
	 * rest under Maximise Pane, a workspace's panes as its bar took a row
	 * -- and a hidden terminal resized for nothing redraws for nothing
	 * (the holder, 2026-12-13). Given a pane again, the pane says its size.
	 * Only one a window has taken its pane from: one no window has placed
	 * yet takes what it was given. A pane, not "on screen", which also
	 * asks whether the app is in front: a window behind a browser still
	 * lays its panes out.
	 */
	if (m_pane_counted && m_panes == 0 && screen.cols() > 0 && screen.rows() > 0) {
		m_cols = screen.cols();
		m_rows = screen.rows();
	}
	fit_screen();
	send_size();
}

/*
 * A kept shell's helper is told a cell's size in pixels ahead of each size,
 * for the program's window size: kitten icat refuses a terminal that says
 * none. A helper older than the frame skips it, as it skips any it does not
 * know, and its programs read 0 as before.
 */
void bssh_session::send_cell_pixels() {
	if (!m_transport || !m_emulator) return;
	uint8_t frame[16];
	m_transport->send(QByteArray(reinterpret_cast<const char *>(frame),
	                             int(bssh_wire_put_pixels(frame, sizeof(frame),
	                                                      uint16_t(qBound(0, m_emulator->cell_pixel_width(), 65535)),
	                                                      uint16_t(qBound(0, m_emulator->cell_pixel_height(), 65535))))));
}

void bssh_session::send_size() {
	if (m_size_holds || !m_transport) return;
	const QSize cell(m_emulator ? m_emulator->cell_pixel_width() : 0, m_emulator ? m_emulator->cell_pixel_height() : 0);
	if (m_cols == m_sent_cols && m_rows == m_sent_rows && cell == m_sent_cell) return;
	m_sent_cols = m_cols;
	m_sent_rows = m_rows;
	m_sent_cell = cell;
	m_transport->set_cell_pixels(cell.width(), cell.height());
	qCDebug(bssh_size_log, "%s told %dx%d", qPrintable(m_profile.name), m_cols, m_rows);
	if (m_resume == RESUME_ACTIVE) {
		uint8_t frame[16];
		send_cell_pixels();
		m_transport->send(QByteArray(reinterpret_cast<const char *>(frame),
		                             int(bssh_wire_put_resize(frame, sizeof(frame), uint16_t(m_cols),
		                                                      uint16_t(m_rows)))));
		return;
	}
	m_transport->resize(m_cols, m_rows);
}

/* A paste's worth: more, typed into a shell not yet there, is dropped. */
static const qsizetype BSSH_TYPED_EARLY_MAX = 64 * 1024;

void bssh_session::deliver_typed_early() {
	const QByteArray typed = m_typed_early;
	m_typed_early.clear();
	send_out(typed);
}

void bssh_session::send_out(const QByteArray &bytes) {
	if (!m_transport || bytes.isEmpty()) return;

	/* Mid-move the connection is stopped and belongs to nobody for a
	 * moment: a write now would advance a sequence number the receiver
	 * also holds. Held, and carried (export_handoff). */
	if (m_moving) {
		m_held_output.append(bytes);
		return;
	}
	/* No shell yet to write to, kept or plain: the probe decides which.
	 * Bounded, since nothing reads it until the answer comes. */
	if (m_resume == RESUME_PROBING) {
		if (m_typed_early.size() + bytes.size() <= BSSH_TYPED_EARLY_MAX) m_typed_early.append(bytes);
		return;
	}
	m_bytes_out += bytes.size();
	m_last_out = QDateTime::currentDateTimeUtc();

	if (m_resume != RESUME_ACTIVE) {
		m_transport->send(bytes);
		return;
	}
	QByteArray frame(int(BSSH_WIRE_FRAME_MAX), Qt::Uninitialized);
	for (qsizetype at = 0; at < bytes.size(); at += BSSH_WIRE_BODY_MAX) {
		const size_t len = size_t(qMin<qsizetype>(BSSH_WIRE_BODY_MAX, bytes.size() - at));
		const size_t used = bssh_wire_put(reinterpret_cast<uint8_t *>(frame.data()), size_t(frame.size()),
		                                  BSSH_WIRE_INPUT, bytes.constData() + at, len);
		m_transport->send(frame.left(int(used)));
	}
}

namespace {

/* "never", or how long ago, to the second: the question is "recently?". */
QString ago(const QDateTime &then, const QDateTime &now) {
	if (!then.isValid()) return QStringLiteral("never");
	qint64 seconds = qMax<qint64>(0, then.secsTo(now));
	if (seconds < 60) return QStringLiteral("%1 s ago").arg(seconds);
	const qint64 minutes = seconds / 60;
	seconds %= 60;
	if (minutes < 60) return QStringLiteral("%1 min %2 s ago").arg(minutes).arg(seconds);
	return QStringLiteral("%1 h %2 min ago").arg(minutes / 60).arg(minutes % 60);
}

const char *state_name(bssh_ssh_session::state_t state) {
	switch (state) {
	case bssh_ssh_session::DISCONNECTED:   return "disconnected";
	case bssh_ssh_session::RESOLVING:      return "resolving";
	case bssh_ssh_session::CONNECTING:     return "connecting";
	case bssh_ssh_session::AUTHENTICATING: return "authenticating";
	case bssh_ssh_session::CONNECTED:      return "connected";
	case bssh_ssh_session::FAILED:         return "failed";
	}
	return "unknown";
}

} /* namespace */

QString bssh_session::details(const QDateTime &now) const {
	QStringList lines;
	lines << QStringLiteral("State: %1").arg(QLatin1String(state_name(state())));
	lines << QStringLiteral("Connected: %1, connection %2 of this tab")
	                 .arg(ago(m_connected_at, now)).arg(m_connections);
	lines << QStringLiteral("Received: %1 bytes, last %2")
	                 .arg(m_bytes_in).arg(ago(m_last_in, now));
	lines << QStringLiteral("Sent: %1 bytes, last %2")
	                 .arg(m_bytes_out).arg(ago(m_last_out, now));
	if (!m_config_used.isEmpty())
		lines << QStringLiteral("Set by your SSH config files: %1").arg(m_config_used.join(QStringLiteral(", ")));
	if (is_kept()) {
		lines << QStringLiteral("Shell: kept on the server");
	} else if (m_shell_not_kept) {
		lines << QStringLiteral("Shell: ends with the connection, no usable "
		                        BSSH_RESUME_PROGRAM " on the server");
	} else if (!m_profile.local) {
		lines << QStringLiteral("Shell: ends with the connection");
	}

	/*
	 * Anything that changes what a key sends. A program that turns one of
	 * these on and dies, or is detached from, leaves every key encoded
	 * for it -- which reads as a keyboard gone wrong.
	 */
	QStringList keys;
	if (m_emulator) {
		if (m_emulator->kitty_keyboard_flags() != 0)
			keys << QStringLiteral("kitty keyboard flags %1").arg(m_emulator->kitty_keyboard_flags());
		if (m_emulator->modify_other_keys_level() != 0)
			keys << QStringLiteral("modifyOtherKeys %1").arg(m_emulator->modify_other_keys_level());
		if (m_emulator->mouse_reporting()) keys << QStringLiteral("mouse reporting");
		if (m_emulator->alternate_screen()) keys << QStringLiteral("alternate screen");
	}
	if (m_input_router) {
		const struct { quint8 bit; const char *name; } held[] = {
			{ bssh_emulator::MOD_CTRL, "Ctrl" },
			{ bssh_emulator::MOD_ALT, "Alt" },
			{ bssh_emulator::MOD_SHIFT, "Shift" },
		};
		for (const auto &each : held) {
			const auto state = m_input_router->modifier_state(each.bit);
			if (state == bssh_input_router::MODIFIER_ONCE)
				keys << QStringLiteral("%1 armed").arg(QLatin1String(each.name));
			else if (state == bssh_input_router::MODIFIER_LOCKED)
				keys << QStringLiteral("%1 locked").arg(QLatin1String(each.name));
			else if (state != bssh_input_router::MODIFIER_OFF)
				keys << QStringLiteral("%1 held").arg(QLatin1String(each.name));
		}
	}
	lines << QStringLiteral("Keyboard: %1")
	                 .arg(keys.isEmpty() ? QStringLiteral("plain") : keys.join(QStringLiteral(", ")));

	return lines.join(QLatin1Char('\n'));
}

/* ---- moving a session to another process (sec 8.4) -------------------- */

namespace {

const char BSSH_SESSION_HANDOFF_MAGIC[] = "bssh-session";
const quint32 BSSH_SESSION_HANDOFF_FORMAT = 1;
/*
 * A kept shell's move (sec 8.4, sec 5.6): no connection and no descriptors,
 * only the shell's name on the server, the screen and the settings. The
 * giver detaches as a drop would, without the hang-up a closed tab sends,
 * and the taker reconnects and attaches to the same shell by that name.
 */
const quint32 BSSH_SESSION_HANDOFF_KEPT_FORMAT = 2;

void write_profile(QDataStream &out, const bssh_profile_t &profile) {
	out << qint32(profile.id) << profile.name << profile.host << profile.user << profile.port
	    << profile.identity_file << profile.proxy_jump << profile.has_stored_password
	    << profile.require_biometric << qint32(profile.font_zoom) << profile.keep_scrollback
	    << profile.keep_awake << profile.folder << qint32(profile.preset_id)
	    << QJsonDocument(profile.overrides).toJson(QJsonDocument::Compact) << profile.local
	    << profile.shell << profile.command << profile.working_directory << profile.hold;
}

void read_profile(QDataStream &in, bssh_profile_t &profile) {
	qint32 id = 0, font_zoom = 0, preset_id = 0;
	QByteArray overrides;
	in >> id >> profile.name >> profile.host >> profile.user >> profile.port
	   >> profile.identity_file >> profile.proxy_jump >> profile.has_stored_password
	   >> profile.require_biometric >> font_zoom >> profile.keep_scrollback
	   >> profile.keep_awake >> profile.folder >> preset_id >> overrides >> profile.local
	   >> profile.shell >> profile.command >> profile.working_directory >> profile.hold;
	profile.id = id;
	profile.font_zoom = font_zoom;
	profile.preset_id = preset_id;
	profile.overrides = QJsonDocument::fromJson(overrides).object();
	/* Not carried, as the format is fixed: one with a command was launched. */
	profile.name_given = !profile.command.isEmpty();
}

}  // namespace

bool bssh_session::export_handoff(QByteArray &state, QList<int> &fds, QString *why) {
	take_gathered();
	state.clear();
	fds.clear();
	if (!m_transport || m_transport->state() != bssh_ssh_session::CONNECTED) {
		if (why) *why = QStringLiteral("the session is not connected");
		return false;
	}

	/* Copies waiting their turn live here, and nothing carries them. */
	if (!m_transfers.isEmpty()) {
		if (why) *why = QStringLiteral("a copy is still running or waiting; stop it or let it finish");
		return false;
	}

	/*
	 * A kept shell moves by its name rather than its connection: its place
	 * in the stream lives here and nothing carries that, but the shell on
	 * the server keeps everything a fresh attach needs (sec 5.6). So kept
	 * shells move too -- which they could not until 2026-12-12, a new
	 * version's takeover among them.
	 */
	if (m_resume == RESUME_ACTIVE) {
		if (m_profile.fuzznet) {
			if (why) *why = QStringLiteral("a session kept over fuzznet cannot move yet");
			return false;
		}
		if (m_resume_name.isEmpty()) {
			if (why) *why = QStringLiteral("the session is kept on the server under no name");
			return false;
		}
		QDataStream out(&state, QIODevice::WriteOnly);
		out.setVersion(QDataStream::Qt_6_0);
		out << QByteArray(BSSH_SESSION_HANDOFF_MAGIC) << BSSH_SESSION_HANDOFF_KEPT_FORMAT;
		write_profile(out, m_profile);
		QJsonObject settings = m_settings;
		settings.insert(QStringLiteral("old_algorithms"), m_profile.old_algorithms);
		settings.insert(QStringLiteral("forward_agent"), m_profile.forward_agent);
		if (!m_profile.session_helper.isEmpty())
			settings.insert(QStringLiteral("session_helper"), m_profile.session_helper);
		out << QJsonDocument(settings).toJson(QJsonDocument::Compact) << qint32(m_font_zoom)
		    << qint32(m_emulator->screen().cols()) << qint32(m_emulator->screen().rows())
		    << m_remote_title << m_password << m_used_key_auth << m_password_requested
		    << qint32(m_profile.resume_choice) << m_resume_name << m_keep_every_update
		    << m_emulator->export_state();
		m_moving = true;
		m_moving_kept = true;
		return true;
	}

	m_moving = true;
	QByteArray transport;
	if (!m_transport->export_transport(transport, fds, why)) {
		m_moving = false;
		const QByteArray held = m_held_output;
		m_held_output.clear();
		send_out(held);
		return false;
	}

	/*
	 * What the transport had already read and queued for this thread, into
	 * the terminal now: the stop was between packets on the connection,
	 * and those bytes are on this side of it.
	 */
	QCoreApplication::sendPostedEvents(m_transport, QEvent::MetaCall);

	QDataStream out(&state, QIODevice::WriteOnly);
	out.setVersion(QDataStream::Qt_6_0);
	out << QByteArray(BSSH_SESSION_HANDOFF_MAGIC) << BSSH_SESSION_HANDOFF_FORMAT;
	write_profile(out, m_profile);
	/*
	 * Among the settings, where a BeerSSH that does not know it passes it
	 * by, and in no preset: without it the next renewal of the keys would
	 * end a connection to old equipment in the process that took it.
	 */
	QJsonObject settings = m_settings;
	settings.insert(QStringLiteral("old_algorithms"), m_profile.old_algorithms);
	/* The server keeps its agent socket for the connection, and asks the
	 * process that has it next. */
	settings.insert(QStringLiteral("forward_agent"), m_profile.forward_agent);
	if (!m_profile.session_helper.isEmpty())
		settings.insert(QStringLiteral("session_helper"), m_profile.session_helper);
	out << QJsonDocument(settings).toJson(QJsonDocument::Compact) << qint32(m_font_zoom)
	    /*
	     * The size the screen has, not the one asked for: a pane laid out
	     * again holds its size for a moment (hold_size), and asked then --
	     * as the next of several taken at once is, the panes closing up
	     * behind the first -- the two differ, and the taker refused the
	     * terminal as not fitting (the holder, 2026-11-20: two of four).
	     * The screen's is also the size the shell was last told.
	     */
	    << qint32(m_emulator->screen().cols()) << qint32(m_emulator->screen().rows())
	    << m_remote_title << m_password
	    /* Where the unseen-bell mark was, which a session no longer keeps;
	     * held so a handoff between two builds still reads. */
	    << m_used_key_auth << m_password_requested << false
	    << m_bytes_in << m_bytes_out << m_last_in << m_last_out << m_connected_at
	    << qint32(m_connections);
	out << m_transport->kind() << transport << m_emulator->export_state();
	/* Last, after the terminal's export, which can itself produce output
	 * that is held. */
	out << m_held_output;
	/*
	 * And after all of it, the terminal again as plain sequences, for a
	 * taker that cannot read the export: a build whose libvterm is laid
	 * out otherwise still gets the screen (1.02-008 to 1.02-013 lost it,
	 * the holder, 2026-12-15). A BeerSSH older than this refuses state
	 * with anything after the held output, so a restart into an older
	 * version moves nothing; one into a newer moves everything.
	 */
	out << m_emulator->export_rendering();
	return true;
}

void bssh_session::release_handoff() {
	/*
	 * A kept shell: detached, as a drop would leave it -- no hang-up, which
	 * would end the shell the taker is about to attach to.
	 */
	if (m_moving && m_moving_kept) {
		m_moving_kept = false;
		m_held_output.clear();
		m_user_disconnected = true;
		if (m_transport) m_transport->disconnect_from_host();
		return;
	}
	if (!m_moving || !m_transport) return;
	m_transport->release_transport();
	m_held_output.clear();
	/* Inert from here. Not DISCONNECTED by request: nobody asked for the
	 * connection to end, and it has not. */
	m_user_disconnected = true;
}

void bssh_session::resume_handoff() {
	if (!m_moving) return;
	m_moving = false;
	/* A kept shell's move paused no connection: what it held goes out. */
	if (m_moving_kept) {
		m_moving_kept = false;
		const QByteArray held = m_held_output;
		m_held_output.clear();
		send_out(held);
		return;
	}
	if (m_transport) m_transport->resume_transport();
	const QByteArray held = m_held_output;
	m_held_output.clear();
	send_out(held);
}

/*
 * A session taken from another BeerSSH whose terminal state this build
 * cannot read -- an older one, before a field was added or libvterm's
 * structures grew -- is still taken, on a fresh screen: the connection or
 * the kept shell is what an upgrade must not lose. Refusing it, as this
 * did until 2026-12-15, left every window of 1.02-008 unable to restart
 * into 1.02-013, the old program keeping all its sessions and nothing
 * saying why on screen.
 */
Q_LOGGING_CATEGORY(bssh_handoff_log, "bssh.handoff", QtInfoMsg)

bssh_session *bssh_session::import_handoff(const QByteArray &state, const QList<int> &fds,
                                           QObject *parent, QString *why) {
	QDataStream in(state);
	in.setVersion(QDataStream::Qt_6_0);
	QByteArray magic;
	quint32 format = 0;
	in >> magic >> format;
	if (in.status() != QDataStream::Ok || magic != BSSH_SESSION_HANDOFF_MAGIC ||
	    (format != BSSH_SESSION_HANDOFF_FORMAT && format != BSSH_SESSION_HANDOFF_KEPT_FORMAT)) {
		if (why) *why = QStringLiteral("the session's state is not one this BeerSSH reads");
		return nullptr;
	}

	if (format == BSSH_SESSION_HANDOFF_KEPT_FORMAT) {
		bssh_profile_t profile;
		read_profile(in, profile);
		QByteArray settings, name, terminal;
		qint32 font_zoom = 0, cols = 0, rows = 0, choice = 0;
		QString title, password;
		bool used_key_auth = false, password_requested = false, every_update = false;
		in >> settings >> font_zoom >> cols >> rows >> title >> password >> used_key_auth
		   >> password_requested >> choice >> name >> every_update >> terminal;
		if (in.status() != QDataStream::Ok || !in.atEnd() || cols <= 0 || rows <= 0 || name.isEmpty()
		    || choice < bssh_profile_t::RESUME_FOLLOW_DEFAULT || choice > bssh_profile_t::RESUME_NEVER) {
			if (why) *why = QStringLiteral("the session's state is damaged");
			return nullptr;
		}
		QJsonObject carried_settings = QJsonDocument::fromJson(settings).object();
		profile.old_algorithms = carried_settings.take(QStringLiteral("old_algorithms")).toBool();
		profile.forward_agent = carried_settings.take(QStringLiteral("forward_agent")).toBool();
		profile.session_helper = carried_settings.take(QStringLiteral("session_helper")).toString();
		/* Kept, whatever the taker's default: the shell is there to attach to. */
		profile.resume_choice = bssh_profile_t::RESUME_ALWAYS;
		bssh_session *session = new bssh_session(profile, parent);
		session->set_settings(carried_settings);
		session->set_font_zoom(font_zoom);
		session->take_carried_size(cols, rows);
		/*
		 * A kept shell's screen comes back from its log: the attach below
		 * starts at the log's beginning, as after a restart.
		 */
		if (!session->m_emulator->import_state(terminal))
			qCInfo(bssh_handoff_log, "a kept shell's terminal state (%lld bytes) does not fit this "
			                         "build; taken with its screen rebuilt from the shell's log",
			       static_cast<long long>(terminal.size()));
		session->restore_kept_name(name);
		session->m_keep_every_update = every_update;
		session->m_remote_title = title;
		session->m_password = password;
		session->m_used_key_auth = used_key_auth;
		session->m_password_requested = password_requested;

		/*
		 * Connected once the giver has let go: the handoff waits for its
		 * "released" before this turn of the loop comes, and a session
		 * dropped for want of it is deleted first, which cancels this.
		 */
		QTimer::singleShot(0, session, [session] { session->connect_to_host(); });
		return session;
	}

	bssh_profile_t profile;
	read_profile(in, profile);
	QByteArray settings, transport, terminal, held;
	qint32 font_zoom = 0, cols = 0, rows = 0, connections = 0;
	QString title, password, kind;
	bool used_key_auth = false, password_requested = false, unseen_bell = false;
	qint64 bytes_in = 0, bytes_out = 0;
	QDateTime last_in, last_out, connected_at;
	in >> settings >> font_zoom >> cols >> rows >> title >> password >> used_key_auth
	   >> password_requested >> unseen_bell >> bytes_in >> bytes_out >> last_in >> last_out
	   >> connected_at >> connections;
	in >> kind >> transport >> terminal >> held;
	/* From 1.02-015 on; a giver before it sends none. */
	QByteArray rendering;
	if (!in.atEnd()) in >> rendering;
	if (in.status() != QDataStream::Ok || !in.atEnd() || cols <= 0 || rows <= 0) {
		if (why) *why = QStringLiteral("the session's state is damaged");
		return nullptr;
	}

	QJsonObject carried_settings = QJsonDocument::fromJson(settings).object();
	profile.old_algorithms = carried_settings.take(QStringLiteral("old_algorithms")).toBool();
	profile.forward_agent = carried_settings.take(QStringLiteral("forward_agent")).toBool();
	profile.session_helper = carried_settings.take(QStringLiteral("session_helper")).toString();
	bssh_session *session = new bssh_session(profile, parent);
	session->set_settings(carried_settings);
	session->set_font_zoom(font_zoom);
	session->take_carried_size(cols, rows);
	const bool imported = session->m_emulator->import_state(terminal);
	if (!imported && !rendering.isEmpty()) {
		qCInfo(bssh_handoff_log, "a session's terminal state (%lld bytes) does not fit this build; "
		                         "drawn again from its rendering (%lld bytes)",
		       static_cast<long long>(terminal.size()), static_cast<long long>(rendering.size()));
		session->m_emulator->feed(rendering);
		session->m_emulator->take_output();
	} else if (!imported) {
		qCInfo(bssh_handoff_log, "a session's terminal state (%lld bytes) does not fit this build; "
		                         "taken on a fresh screen", static_cast<long long>(terminal.size()));
		session->m_emulator->feed((QLatin1Char('[')
		                           + tr("the screen could not be carried over from the other version "
		                                "of BeerSSH; it comes back when the program draws it again")
		                           + QLatin1String("]\r\n")).toUtf8());
	}

	bssh_ssh_session *carried = bssh_ssh_session::create_for_import(kind, session);
	if (!carried || !carried->import_transport(transport, fds, why)) {
		if (why && !carried) *why = QStringLiteral("this BeerSSH cannot take a %1 connection").arg(kind);
		delete session;
		return nullptr;
	}

	session->m_transport = carried;
	session->m_transport->set_keepalive(
	        session->m_settings.value(QStringLiteral("keepalive_seconds")).toInt());
	session->m_transport->set_term(session->m_settings.value(QStringLiteral("term")).toString());
	session->offer_keys();
	session->m_transport->set_proxy_jump(profile.proxy_jump);
	session->m_transport->set_old_algorithms(profile.old_algorithms);
	session->m_transport->set_forward_agent(profile.forward_agent);
	session->m_transport->set_want_media(session->wants_media_socket());
	session->m_transport->set_command(profile.command);
	session->m_asked_to_connect = true;
	session->m_remote_title = title;
	session->m_password = password;
	session->m_used_key_auth = used_key_auth;
	session->m_password_requested = password_requested;
	session->m_bytes_in = bytes_in;
	session->m_bytes_out = bytes_out;
	session->m_last_in = last_in;
	session->m_last_out = last_out;
	session->m_connected_at = connected_at;
	session->m_connections = connections;
	session->wire_transport();
	session->send_out(held);

	/*
	 * tmux and screen are listed on connecting (sec 10.2a), and a session
	 * taken from another process never connects here -- it arrives
	 * connected, and what was listed stayed behind. So the holder saw two
	 * tabs side by side and the screen button on only one of them. Listed
	 * again once the taker has wired it up.
	 */
	QTimer::singleShot(0, session, [session] { session->list_multiplexers(); });
	return session;
}

void bssh_session::choose_multiplexer(const bssh_mux_session_t &chosen) {
	if (!m_profile.command.isEmpty()) return;

	m_mux_current = chosen;
	m_mux_command = bssh_mux_switch_command(chosen, m_profile.local);

	/*
	 * The shell replaced rather than typed at: once attached, whatever runs
	 * in the terminal -- vim inside tmux -- is what keystrokes would reach.
	 * The old client's terminal hangs up and it detaches; its session runs
	 * on and is still offered.
	 */
	if (m_transport && is_live()) m_transport->restart_shell(m_mux_command);
	emit multiplexer_changed();

	for (bssh_mux_session_t &each : m_mux_pending) each.current = each == chosen;
	if (!m_mux_pending.isEmpty()) emit multiplexers_found(m_mux_pending);

	/* And listed again once it has attached, so who is attached where is
	 * what the drawer says. */
	QTimer::singleShot(800, this, [this] { list_multiplexers(); });
}

void bssh_session::decline_multiplexers() {
	m_mux_answered = true;
	if (!m_mux_pending.isEmpty()) {
		m_mux_pending.clear();
		emit multiplexers_settled();
	}
}

void bssh_session::list_multiplexers_on_arriving(const QString &title) {
	/*
	 * An ssh typed into the shell reaches another host, and nothing else
	 * says so: the drawer offered the first host's sessions and never the
	 * next one's (the holder, 2026-12-25: "when I ssh from the other
	 * machine to the next it does not show its screen sessions"). Shells
	 * name where they are in the title -- "user@host: ~/dir" -- so the
	 * part before the colon changing is a host arrived at, or left, and
	 * the listing runs again a moment later, once the shell has settled.
	 * A change of directory alone lists nothing.
	 */
	const QString where = bssh_mux_title_place(title);
	if (where.isEmpty() || where == m_mux_title_place) return;
	m_mux_title_place = where;
	/* A listing just begun -- the connect's own -- has it already. Not
	 * "the first title": a first host that sets none would make the
	 * next host's title the first, and it would be skipped. */
	if (m_mux_listing || (m_mux_listed_at.isValid() && m_mux_listed_at.elapsed() < 5000)) return;
	qCDebug(bssh_mux_log) << "the title names" << where << "now; tmux and screen listed again";
	if (!m_mux_title_timer) {
		m_mux_title_timer = new QTimer(this);
		m_mux_title_timer->setSingleShot(true);
		m_mux_title_timer->setInterval(1500);
		connect(m_mux_title_timer, &QTimer::timeout, this, [this] { list_multiplexers(); });
	}
	m_mux_title_timer->start();
}

QString bssh_session::saved_multiplexer() const {
	return m_mux_command.isEmpty() ? QString() : bssh_mux_saved(m_mux_current);
}

void bssh_session::restore_multiplexer(const QString &saved) {
	bssh_mux_session_t chosen;
	if (!m_profile.command.isEmpty() || !bssh_mux_from_saved(saved, &chosen)) return;
	qCInfo(bssh_mux_log) << "the tab attaches to" << chosen.name << "again, as before the app ended";
	chosen.current = true;
	m_mux_current = chosen;
	m_mux_command = bssh_mux_switch_command(chosen, m_profile.local);
}

void bssh_session::relist_multiplexers() {
	list_multiplexers(true);
}

void bssh_session::offer_multiplexers_again() {
	m_mux_answered = false;
	list_multiplexers(true);
}

bool bssh_session::can_offer_multiplexers() const {
	return m_transport && is_live() && m_profile.command.isEmpty();
}

void bssh_session::find_working_directory() {
	if (m_transport) {
		m_finding_directory = true;
		m_transport->find_working_directory();
	}
	else emit working_directory_found(bssh_working_directory_t());
}

void bssh_session::cancel_upload() {
	if (m_transport && m_uploading) m_transport->cancel_upload();
}

void bssh_session::upload(const QStringList &paths, const QString &directory) {
	/*
	 * One at a time (the drop menu offers no second, and one started
	 * while that menu was open ends here): a refusal reported through
	 * upload_finished would read as the end of the copy running.
	 */
	if (m_uploading) return;
	if (m_transport) {
		transfer_t transfer;
		transfer.id = ++m_next_transfer;
		transfer.direction = TRANSFER_UP;
		transfer.paths = paths;
		transfer.destination = directory;
		m_transfers << transfer;
		begin_transfer(m_transfers.last());
	}
	else emit upload_finished(false, directory, QStringList(), QStringLiteral("not connected"));
}

void bssh_session::list_directory(const QString &path) {
	if (m_transport) m_transport->list_directory(path);
	else emit directory_listed(path, QList<bssh_remote_entry_t>(), QStringLiteral("not connected"));
}

void bssh_session::change_remote(bssh_ssh_session::change_t change, const QString &path, const QString &to) {
	if (m_transport) m_transport->change_remote(change, path, to);
	else emit remote_changed(false, path, QStringLiteral("not connected"));
}

void bssh_session::cancel_download() {
	if (m_transport && m_downloading) m_transport->cancel_download();
}

void bssh_session::download(const QStringList &paths, const QString &directory) {
	/* One at a time, as upload(). */
	if (m_downloading) return;
	if (m_transport) {
		transfer_t transfer;
		transfer.id = ++m_next_transfer;
		transfer.direction = TRANSFER_DOWN;
		transfer.paths = paths;
		transfer.destination = directory;
		m_transfers << transfer;
		begin_transfer(m_transfers.last());
	}
	else emit download_finished(false, directory, QStringList(), QStringLiteral("not connected"));
}

void bssh_session::download_pieces(const QString &path, const QString &directory,
                                   std::shared_ptr<bssh_piece_map> pieces) {
	if (m_downloading) return;
	if (m_transport) {
		transfer_t transfer;
		transfer.id = ++m_next_transfer;
		transfer.direction = TRANSFER_DOWN;
		transfer.paths = { path };
		transfer.destination = directory;
		transfer.pieces = std::move(pieces);
		m_transfers << transfer;
		begin_transfer(m_transfers.last());
	}
	else emit download_finished(false, directory, QStringList(), QStringLiteral("not connected"));
}

bssh_session::transfer_t *bssh_session::find_transfer(int id) {
	for (transfer_t &transfer : m_transfers)
		if (transfer.id == id) return &transfer;
	return nullptr;
}

void bssh_session::begin_transfer(transfer_t &transfer) {
	transfer.state = TRANSFER_RUNNING;
	const int id = transfer.id;
	const QStringList paths = transfer.paths;
	const QString destination = transfer.destination;
	const std::shared_ptr<bssh_piece_map> pieces = transfer.pieces;
	if (transfer.direction == TRANSFER_UP) {
		m_running_up = id;
		m_uploading = true;
		m_upload_directory = destination;
		emit transfer_changed(id);
		m_transport->upload(paths, destination);
	} else {
		m_running_down = id;
		m_downloading = true;
		m_download_directory = destination;
		emit transfer_changed(id);
		if (pieces) m_transport->download_pieces(paths.value(0), destination, pieces);
		else m_transport->download(paths, destination);
	}
}

int bssh_session::queue_transfer(transfer_direction_t direction, const QStringList &paths,
                                 const QString &destination) {
	if (!m_transport || paths.isEmpty()) return 0;
	transfer_t transfer;
	transfer.id = ++m_next_transfer;
	transfer.direction = direction;
	transfer.paths = paths;
	transfer.destination = destination;
	m_transfers << transfer;
	emit transfer_changed(transfer.id);
	start_next(direction);
	return transfer.id;
}

void bssh_session::start_next(transfer_direction_t direction) {
	/* One running a direction; the first queued that is not held next. */
	if ((direction == TRANSFER_UP ? m_uploading : m_downloading) || !m_transport) return;
	for (transfer_t &transfer : m_transfers) {
		if (transfer.direction != direction || transfer.state != TRANSFER_QUEUED) continue;
		begin_transfer(transfer);
		return;
	}
}

void bssh_session::end_transfer(transfer_direction_t direction, bool ok, const QString &destination,
                                const QStringList &written, const QString &why) {
	int &running = direction == TRANSFER_UP ? m_running_up : m_running_down;
	const int id = running;
	running = 0;
	if (id) {
		for (int i = 0; i < m_transfers.size(); ++i)
			if (m_transfers.at(i).id == id) m_transfers.removeAt(i--);
		emit transfer_finished(id, ok, destination, written, why);
	}
	/* From the event loop: whoever listens to this end may start a copy. */
	QMetaObject::invokeMethod(this, [this, direction] { start_next(direction); }, Qt::QueuedConnection);
}

void bssh_session::pause_transfer(int id, bool paused) {
	transfer_t *transfer = find_transfer(id);
	if (!transfer) return;
	const bool running = (transfer->direction == TRANSFER_UP ? m_running_up : m_running_down) == id;
	transfer->state = paused ? TRANSFER_PAUSED : (running ? TRANSFER_RUNNING : TRANSFER_QUEUED);
	if (running && m_transport) {
		/* Held between pieces by the transport; let go, it goes on. */
		if (transfer->direction == TRANSFER_UP) m_transport->pause_upload(paused);
		else m_transport->pause_download(paused);
	}
	const transfer_direction_t direction = transfer->direction;
	emit transfer_changed(id);
	/* A queued one held is passed over by start_next(); let go, its turn
	 * may have come. */
	if (!running && !paused) start_next(direction);
}

void bssh_session::cancel_transfer(int id) {
	transfer_t *transfer = find_transfer(id);
	if (!transfer) return;
	const bool running = (transfer->direction == TRANSFER_UP ? m_running_up : m_running_down) == id;
	if (running) {
		/* Stopped by the transport, its half-written file removed; the end
		 * is reported through its own finish, as Stop's always was. */
		if (transfer->direction == TRANSFER_UP) m_transport->cancel_upload();
		else m_transport->cancel_download();
		if (transfer->state == TRANSFER_PAUSED && m_transport) {
			if (transfer->direction == TRANSFER_UP) m_transport->pause_upload(false);
			else m_transport->pause_download(false);
		}
		return;
	}
	const transfer_t taken = *transfer;
	for (int i = 0; i < m_transfers.size(); ++i)
		if (m_transfers.at(i).id == id) m_transfers.removeAt(i--);
	emit transfer_finished(id, false, taken.destination, QStringList(), QString::fromLatin1(BSSH_COPY_STOPPED));
}

bool bssh_session::list_what_runs() {
	if (!m_transport || state() != bssh_ssh_session::CONNECTED || is_asking_beside_the_shell()) return false;
	m_listing_what_runs = true;
	m_transport->run_on_the_side(bssh_mux_here_command());
	return true;
}

void bssh_session::take_login_from(const bssh_session &other) {
	m_password = other.m_password;
	m_jump_password = other.m_jump_password;
}

void bssh_session::list_multiplexers(bool asked) {
	if (!can_offer_multiplexers() || m_mux_answered || m_mux_listing || m_listing_what_runs) return;
	if (!asked && !bssh_app_settings().offer_multiplexer_sessions()) return;
	m_mux_listing = true;
	m_mux_listed_at.start();
	m_transport->run_on_the_side(bssh_mux_listing_command());
}
