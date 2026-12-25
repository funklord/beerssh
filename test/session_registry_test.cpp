#include <QFile>
#include <QPointer>
#include <QSignalSpy>
#include <QtTest>

#include <QStandardPaths>
#include <QTemporaryDir>

#include "model/conn_manager.h"
#include "model/app_settings.h"
#include "model/multiplexer.h"
#include "model/session_helper.h"
#include "platform/platform.h"
#include "model/session.h"
#include "model/profile_store.h"
#include "model/session_registry.h"
#include "ui/main_window.h"
#include "model/window_title.h"
#include "session_registry_test.h"
#include "fake_ssh_session.h"
#include "term/emulator.h"
#include "ui/terminal_view.h"
#include "ui/multiplexer_drawer.h"
#include "ui/terminals_panel.h"
#include "ui/pane_container.h"
#include <QLineEdit>
#include <QListWidget>
#include <QProcess>
#include <QToolButton>
#include "ui/pane_corner.h"
#include "ui/store_view.h"

static bssh_profile_t profile_for(const QString &name, const QString &host) {
	bssh_profile_t profile;
	profile.name = name;
	profile.host = host;
	profile.user = QStringLiteral("nabbe");
	return profile;
}

void session_registry_test::creates_and_lists_sessions() {
	bssh_session_registry registry;
	QSignalSpy added(&registry, &bssh_session_registry::session_added);

	QCOMPARE(registry.count(), 0);

	bssh_session *first = registry.create(profile_for(QStringLiteral("one"),
	                                                   QStringLiteral("a.example")));
	bssh_session *second = registry.create(profile_for(QStringLiteral("two"),
	                                                    QStringLiteral("b.example")));

	QCOMPARE(registry.count(), 2);
	QCOMPARE(added.count(), 2);
	QCOMPARE(registry.at(0), first);
	QCOMPARE(registry.index_of(second), 1);
	QCOMPARE(registry.at(99), nullptr);
}

void session_registry_test::session_outlives_the_view_that_showed_it() {
	bssh_session_registry registry;
	bssh_session *session = registry.create(profile_for(QStringLiteral("keep"),
	                                                     QStringLiteral("host.example")));

	/*
	 * A view attaches, output arrives, the view is destroyed. This is
	 * exactly what a tab switch, a rotation and a collapsed split pane
	 * all do -- and what the background service leaves behind when the
	 * whole UI is gone (sec 5).
	 */
	{
		bssh_terminal_view view;
		view.show();
		view.resize(640, 320);
		view.attach_screen(&session->emulator()->screen());
		view.attach_emulator(session->emulator());

		session->emulator()->feed(QByteArrayLiteral("before the view went away\r\n"));
	}

	/* Output that arrives with NO view attached must still land. */
	session->emulator()->feed(QByteArrayLiteral("and after"));

	const QString text = session->emulator()->screen().to_text();
	QVERIFY(text.contains(QStringLiteral("before the view went away")));
	QVERIFY(text.contains(QStringLiteral("and after")));

	/* And a fresh view sees all of it, because it was never the view's. */
	bssh_terminal_view rebuilt;
	rebuilt.show();
	rebuilt.resize(640, 320);
	rebuilt.attach_screen(&session->emulator()->screen());
	QVERIFY(rebuilt.screen()->to_text().contains(QStringLiteral("and after")));
}

void session_registry_test::closing_announces_before_destroying() {
	bssh_session_registry registry;
	bssh_session *session = registry.create(profile_for(QStringLiteral("bye"),
	                                                     QStringLiteral("c.example")));

	QSignalSpy closing(&registry, &bssh_session_registry::session_closing);
	QSignalSpy changed(&registry, &bssh_session_registry::changed);

	/*
	 * Order matters and is not cosmetic: a view holds pointers into the
	 * session's screen, scrollback and images, so it has to be told to
	 * let go BEFORE the memory goes, or the next repaint reads freed
	 * cells.
	 */
	registry.close(session);

	QCOMPARE(closing.count(), 1);
	QVERIFY(changed.count() >= 1);
	QCOMPARE(registry.count(), 0);

	/* Closing something already gone is a no-op, not a crash. */
	registry.close(session);
	QCOMPARE(closing.count(), 1);
}

void session_registry_test::only_a_connected_keep_awake_host_keeps_the_computer_awake() {
	const bssh_factory_reset_t factory_reset;
	QList<bssh_fake_ssh_session *> fakes;
	bssh_ssh_session::set_factory([&fakes](QObject *parent) -> bssh_ssh_session * {
		bssh_fake_ssh_session *fake = new bssh_fake_ssh_session(parent);
		fakes.append(fake);
		return fake;
	});

	bssh_session_registry registry;

	bssh_profile_t awake = profile_for(QStringLiteral("build"), QStringLiteral("build.example"));
	awake.keep_awake = true;
	bssh_session *builder = registry.create(awake);

	bssh_session *plain = registry.create(profile_for(QStringLiteral("plain"),
	                                                   QStringLiteral("plain.example")));

	/* Asking is not enough: nothing is connected, so nothing is running. */
	QVERIFY(!registry.keeps_awake());

	/* A connected host that did not ask keeps nothing awake. */
	plain->connect_to_host();
	QCOMPARE(fakes.size(), 1);
	fakes.at(0)->simulate_key_auth_success();
	QVERIFY(plain->is_live());
	QVERIFY(!registry.keeps_awake());

	/* The one that asked, connected: now. */
	builder->connect_to_host();
	QCOMPARE(fakes.size(), 2);
	fakes.at(1)->simulate_key_auth_success();
	QVERIFY(builder->is_live());
	QVERIFY(registry.keeps_awake());

	/* Nor between two attempts, when a dropped session is not live. */
	fakes.at(1)->simulate_connection_lost();
	QVERIFY(!builder->is_live());
	QVERIFY(registry.keeps_awake());

	/* And not once it is gone. */
	registry.close(builder);
	QVERIFY(!registry.keeps_awake());

	bssh_ssh_session::set_factory(nullptr);
}

void session_registry_test::a_session_out_of_attempts_is_waiting_and_not_connecting() {
	const bssh_factory_reset_t factory_reset;
	QList<bssh_fake_ssh_session *> fakes;
	bssh_ssh_session::set_factory([&fakes](QObject *parent) -> bssh_ssh_session * {
		bssh_fake_ssh_session *fake = new bssh_fake_ssh_session(parent);
		fakes.append(fake);
		return fake;
	});

	bssh_session_registry registry;
	bssh_profile_t awake = profile_for(QStringLiteral("build"), QStringLiteral("build.example"));
	awake.keep_awake = true;
	bssh_session *session = registry.create(awake);
	session->connect_to_host();
	fakes.at(0)->simulate_key_auth_success();
	QCOMPARE(registry.waiting_count(), 0);

	/*
	 * Nothing dials until the network changes, which may be never: not
	 * "connecting", and not a reason to keep a laptop from sleeping. It
	 * does stay counted, because the count is what holds the foreground
	 * service, and the service is what hears the network come back.
	 */
	registry.conn_manager_for(session)->set_max_attempts(0);
	QList<int> held_when_told;
	connect(&registry, &bssh_session_registry::changed, this, [&] {
		held_when_told.append(registry.connected_count() + registry.connecting_count()
		                      + registry.waiting_count());
	});
	fakes.at(0)->simulate_connection_lost();
	QCOMPARE(registry.connected_count(), 0);
	QCOMPARE(registry.connecting_count(), 0);
	QCOMPARE(registry.waiting_count(), 1);
	QVERIFY(!registry.keeps_awake());
	QVERIFY(!held_when_told.isEmpty());
	QVERIFY(!held_when_told.contains(0));
	QVERIFY(registry.has_unfinished_sessions());

	/* The tab's own Reconnect dials now, so it is connecting again. */
	session->reconnect();
	QCOMPARE(registry.connecting_count(), 1);
	QCOMPARE(registry.waiting_count(), 0);
	QVERIFY(registry.keeps_awake());
}

void session_registry_test::live_count_ignores_dead_sessions() {
	bssh_session_registry registry;
	registry.create(profile_for(QStringLiteral("a"), QStringLiteral("a.example")));
	registry.create(profile_for(QStringLiteral("b"), QStringLiteral("b.example")));

	/*
	 * Neither has connected, so both are DISCONNECTED. The notification
	 * and tray tooltip count LIVE sessions (sec 5.2) -- "2 sessions
	 * connected" over two dead ones would be a lie told by the one piece
	 * of UI a backgrounded app still has.
	 */
	QCOMPARE(registry.count(), 2);
	QCOMPARE(registry.live_count(), 0);
}

void session_registry_test::only_a_connected_session_counts_as_connected() {
	const bssh_factory_reset_t factory_reset;
	QList<bssh_fake_ssh_session *> fakes;
	bssh_ssh_session::set_factory([&fakes](QObject *parent) -> bssh_ssh_session * {
		bssh_fake_ssh_session *fake = new bssh_fake_ssh_session(parent);
		fakes.append(fake);
		return fake;
	});

	bssh_session_registry registry;
	bssh_session *session = registry.create(profile_for(QStringLiteral("a"), QStringLiteral("a.example")));
	QCOMPARE(registry.connected_count(), 0);
	QCOMPARE(registry.connecting_count(), 0);

	/* Dialling is not connected, which is what the Fold's notification said. */
	session->connect_to_host();
	QVERIFY(session->is_live());
	QCOMPARE(registry.connected_count(), 0);
	QCOMPARE(registry.connecting_count(), 1);

	fakes.at(0)->simulate_key_auth_success();
	QCOMPARE(registry.connected_count(), 1);
	QCOMPARE(registry.connecting_count(), 0);

	/*
	 * Dropped, and waiting out the backoff: no longer live, still on its
	 * way back. And at EVERY `changed`, because that is when a window
	 * asks, and one answer of nothing connected and nothing coming stops
	 * the foreground service -- which Android will not let a backgrounded
	 * app start again.
	 */
	QList<int> held_when_told;
	connect(&registry, &bssh_session_registry::changed, this, [&] {
		held_when_told.append(registry.connected_count() + registry.connecting_count());
	});
	fakes.at(0)->simulate_connection_lost();
	QVERIFY(!session->is_live());
	QCOMPARE(registry.connected_count(), 0);
	QCOMPARE(registry.connecting_count(), 1);
	QVERIFY(!held_when_told.isEmpty());
	QVERIFY(!held_when_told.contains(0));

	/* Not live, and an upgrade's old program must not quit with it. */
	QCOMPARE(registry.live_count(), 0);
	QVERIFY(registry.has_unfinished_sessions());

	/* Told to stop retrying, it is on its way nowhere, and that is said too. */
	session->disconnect_from_host();
	QCOMPARE(held_when_told.last(), 0);
	QVERIFY(!registry.has_unfinished_sessions());
}

void session_registry_test::title_falls_back_from_osc_to_profile() {
	bssh_session_registry registry;
	bssh_session *session = registry.create(profile_for(QStringLiteral("work bastion"),
	                                                     QStringLiteral("bastion.example")));

	/* No OSC title yet: the profile name is the tab label. */
	QCOMPARE(session->title(), QStringLiteral("work bastion"));

	QSignalSpy titled(session, &bssh_session::title_changed);
	session->emulator()->feed(QByteArrayLiteral("\x1b]0;nabbe@bastion: ~\x07"));

	QCOMPARE(titled.count(), 1);
	QCOMPARE(session->title(), QStringLiteral("nabbe@bastion: ~"));

	/*
	 * A remote that CLEARS its title -- OSC 0 with an empty string, which
	 * tmux and a bare shell both do on exit -- must fall back down the
	 * chain again rather than leaving a nameless tab. The fallback is
	 * evaluated on every read for this reason; caching the resolved title
	 * would strand the empty one.
	 */
	session->emulator()->feed(QByteArrayLiteral("\x1b]0;\x07"));
	QCOMPARE(session->title(), QStringLiteral("work bastion"));

	/* A session with neither falls back to the target, never to blank. */
	bssh_profile_t bare;
	bare.host = QStringLiteral("plain.example");
	bare.user = QStringLiteral("root");
	QCOMPARE(registry.create(bare)->title(), QStringLiteral("root@plain.example"));
}

void session_registry_test::the_transport_reports_which_kind_of_ending_it_was() {
	bssh_fake_ssh_session transport;
	QSignalSpy exited(&transport, &bssh_ssh_session::shell_exited);
	QSignalSpy failed(&transport, &bssh_ssh_session::failed);

	/*
	 * The interface has to carry the distinction, or every implementation
	 * loses it the way the libssh one did: it knew the channel had closed
	 * cleanly and reported a plain disconnect, so nothing downstream could
	 * tell an exited shell from a dropped connection.
	 */
	transport.simulate_remote_exit(0);
	QCOMPARE(exited.count(), 1);
	QCOMPARE(exited.first().first().toInt(), 0);
	QCOMPARE(failed.count(), 0);
	QCOMPARE(transport.state(), bssh_ssh_session::DISCONNECTED);

	transport.simulate_connection_lost();
	QCOMPARE(failed.count(), 1);
	QCOMPARE(exited.count(), 1);
}

void session_registry_test::a_shell_that_ends_closes_its_session() {
	const bssh_factory_reset_t factory_reset;
	/*
	 * sec 8.6: a terminal whose program has finished closes, which is
	 * what every terminal since xterm does and what this did NOT do --
	 * the pane stayed with "session ended" written under it, xterm's
	 * -hold behaviour applied to everybody whether they asked or not.
	 *
	 * Asserted on the REGISTRY rather than on a window, because that is
	 * where the rule lives: a tab torn into another window, and a session
	 * no view is showing at all, have to end the same way.
	 */
	bssh_fake_ssh_session *fake = nullptr;
	bssh_ssh_session::set_factory([&fake](QObject *parent) -> bssh_ssh_session * {
		fake = new bssh_fake_ssh_session(parent);
		return fake;
	});

	bssh_session_registry registry;
	bssh_session *session = registry.create(profile_for(QStringLiteral("one"),
	                                                     QStringLiteral("a.example")));
	session->connect_to_host();
	QVERIFY(fake);

	QSignalSpy closing(&registry, &bssh_session_registry::session_closing);
	fake->simulate_remote_exit(0);

	/* Deferred by a turn of the event loop -- this arrives from inside
	 * the transport's own signal. */
	QTRY_COMPARE(registry.count(), 0);
	QCOMPARE(closing.count(), 1);

	bssh_ssh_session::set_factory(nullptr);
}

void session_registry_test::a_held_session_stays_when_its_shell_ends() {
	const bssh_factory_reset_t factory_reset;
	/*
	 * --hold, and the reason it exists: a command that fails prints why
	 * and exits, and closing the pane takes the message with it.
	 *
	 * The other half of the rule is asserted here too -- a session that
	 * DROPS is left alone whether it is held or not, because sec 5.3's
	 * reconnection machine owns that case and a registry that closed
	 * sessions on a lost link would undo it.
	 */
	bssh_fake_ssh_session *fake = nullptr;
	bssh_ssh_session::set_factory([&fake](QObject *parent) -> bssh_ssh_session * {
		fake = new bssh_fake_ssh_session(parent);
		return fake;
	});

	bssh_profile_t profile = profile_for(QStringLiteral("held"), QStringLiteral("a.example"));
	profile.hold = true;

	bssh_session_registry registry;
	bssh_session *session = registry.create(profile);
	session->connect_to_host();
	QVERIFY(fake);

	fake->simulate_remote_exit(3);

	/*
	 * Waited out rather than checked once: the closing this asserts the
	 * absence of would arrive one event-loop turn later, so a test that
	 * looked immediately would pass even with --hold ignored entirely.
	 */
	QTest::qWait(50);
	QCOMPARE(registry.count(), 1);
	QVERIFY(session->exited_cleanly());

	bssh_ssh_session::set_factory(nullptr);
}

void session_registry_test::a_password_is_requested_only_when_keys_fail() {
	bssh_fake_ssh_session transport;
	QSignalSpy asked(&transport, &bssh_ssh_session::password_required);

	/*
	 * Key authentication succeeding must not ask for anything. Prompting
	 * before trying a key -- which is what this did until now -- asks for
	 * a credential the user usually does not need to give, and forces the
	 * password to be kept in memory so a reconnect can reuse it (sec 11).
	 */
	transport.simulate_key_auth_success();
	QCOMPARE(transport.state(), bssh_ssh_session::CONNECTED);
	QCOMPARE(asked.count(), 0);

	/* And when they fail, the request is explicit rather than assumed. */
	transport.simulate_password_required();
	QCOMPARE(asked.count(), 1);
}

void session_registry_test::a_host_key_is_never_trusted_without_an_answer() {
	bssh_fake_ssh_session transport;
	QSignalSpy unknown(&transport, &bssh_ssh_session::host_key_unknown);
	QSignalSpy changed(&transport, &bssh_ssh_session::host_key_changed);

	transport.simulate_host_key_unknown(QStringLiteral("SHA256:abc"));
	QCOMPARE(unknown.count(), 1);
	QCOMPARE(unknown.first().first().toString(), QStringLiteral("SHA256:abc"));

	/*
	 * Asking is not accepting. Nothing may be written to the known-hosts
	 * store until someone actually answers (sec 11) -- the failure mode
	 * being guarded against is a prompt that records the key while it is
	 * still on screen.
	 */
	QVERIFY(!transport.host_key_accepted());

	transport.accept_host_key();
	QVERIFY(transport.host_key_accepted());

	/* A changed key is reported as its own thing, not as a first sighting. */
	transport.simulate_host_key_changed(QStringLiteral("SHA256:xyz"));
	QCOMPARE(changed.count(), 1);
	QCOMPARE(unknown.count(), 1);
}

void session_registry_test::an_encrypted_key_is_offered_before_a_password() {
	bssh_fake_ssh_session transport;
	QSignalSpy passphrase(&transport, &bssh_ssh_session::key_passphrase_required);
	QSignalSpy password(&transport, &bssh_ssh_session::password_required);

	/*
	 * A key on disk that did not work unaided is most likely encrypted
	 * with no agent loaded. Asking for the passphrase first matters
	 * because for a server that only accepts keys, a password prompt is
	 * not a fallback -- it is a prompt that cannot succeed.
	 */
	transport.simulate_key_passphrase_required();
	QCOMPARE(passphrase.count(), 1);
	QCOMPARE(password.count(), 0);

	transport.supply_key_passphrase(QStringLiteral("hunter2"));
	QCOMPARE(transport.key_passphrase(), QStringLiteral("hunter2"));
}

void session_registry_test::a_hosts_keepalive_interval_reaches_its_transport() {
	const bssh_factory_reset_t factory_reset;
	/*
	 * sec 5.3 wants a keepalive so a dead socket is noticed rather than
	 * typed into. It is only worth anything if the host's interval
	 * actually arrives at the transport, and the two travel in opposite
	 * directions: settings are resolved when the session is created,
	 * while the transport is not built until someone connects.
	 */
	bssh_fake_ssh_session *fake = nullptr;
	bssh_ssh_session::set_factory([&fake](QObject *parent) -> bssh_ssh_session * {
		fake = new bssh_fake_ssh_session(parent);
		return fake;
	});

	bssh_profile_t profile;
	profile.host = QStringLiteral("nat.example.com");

	bssh_session session(profile);

	QJsonObject settings;
	settings.insert(QStringLiteral("keepalive_seconds"), 45);
	session.set_settings(settings);

	/* Set before there was anything to set it on. */
	QVERIFY(fake == nullptr);

	session.connect_to_host();
	QVERIFY(fake != nullptr);

	/*
	 * The case this test exists for: applied at connect time from the
	 * settings the session was already carrying. Applying it only in
	 * set_settings would leave every FIRST connection without a
	 * keepalive, which is exactly the one most likely to be dropped.
	 */
	QCOMPARE(fake->keepalive_seconds(), 45);

	/* And a later preset edit retimes the live connection. */
	settings.insert(QStringLiteral("keepalive_seconds"), 15);
	session.set_settings(settings);
	QCOMPARE(fake->keepalive_seconds(), 15);

	bssh_ssh_session::set_factory(nullptr);
}

void session_registry_test::every_resolved_setting_reaches_something_that_uses_it() {
	const bssh_factory_reset_t factory_reset;
	/*
	 * The gap this test exists to close: bssh_preset_t had nine settable
	 * fields, a three-layer resolver, an editor and a config file, and
	 * NOTHING consumed any of them except the font. A setting a user can
	 * change and cannot observe is worse than one that is missing --
	 * missing looks unfinished, this looks broken.
	 */
	bssh_fake_ssh_session *fake = nullptr;
	bssh_ssh_session::set_factory([&fake](QObject *parent) -> bssh_ssh_session * {
		fake = new bssh_fake_ssh_session(parent);
		return fake;
	});

	bssh_profile_t profile;
	profile.host = QStringLiteral("box.example.com");
	/*
	 * From the profile rather than the preset, because a key path names
	 * one machine's access and sec 10.3 keeps that off the shareable
	 * preset -- but it has to reach the transport by the same connect.
	 */
	profile.identity_file = QStringLiteral("~/.ssh/id_work");
	profile.proxy_jump = QStringLiteral("me@bastion.example.com");
	bssh_session session(profile);

	QJsonObject settings;
	settings.insert(QStringLiteral("term"), QStringLiteral("xterm-direct"));
	settings.insert(QStringLiteral("compression"), true);
	settings.insert(QStringLiteral("keepalive_seconds"), 45);
	settings.insert(QStringLiteral("scrollback_lines"), 12345);
	session.set_settings(settings);

	session.connect_to_host();
	QVERIFY(fake != nullptr);

	QCOMPARE(fake->term(), QStringLiteral("xterm-direct"));
	QCOMPARE(fake->compression(), true);
	QCOMPARE(fake->keepalive_seconds(), 45);
	QCOMPARE(fake->identity_file(), QStringLiteral("~/.ssh/id_work"));
	QCOMPARE(fake->proxy_jump(), QStringLiteral("me@bastion.example.com"));
	QCOMPARE(session.emulator()->scrollback().max_lines(), 12345);

	/*
	 * `term` has TWO consumers and this test used to check only one. The
	 * channel got the resolved TERM while the emulator's own copy stayed
	 * at its default, so XTGETTCAP answered a different name than the
	 * environment carried -- which sec 7.1 calls worse than declining to
	 * answer, and which a terminfo-querying client (ncurses 6.3+, tmux)
	 * sees as the terminal contradicting itself.
	 *
	 * Asked the way a client asks -- DCS + q <hex name> ST, "TN" being
	 * 544E -- rather than through a getter, so what is checked is the
	 * answer that actually goes on the wire.
	 */
	const int written_before = fake->written().size();
	session.emulator()->feed(QByteArrayLiteral("\x1bP+q544E\x1b\\"));

	/*
	 * Read off the TRANSPORT, not the emulator: a live session drains
	 * take_output() into the channel itself, so asking the emulator here
	 * returns nothing and would have passed against any answer at all.
	 */
	const QByteArray reply = fake->written().mid(written_before);
	QCOMPARE(reply, QByteArrayLiteral("\x1bP1+r544E=")
	                 + QByteArrayLiteral("xterm-direct").toHex().toUpper()
	                 + QByteArrayLiteral("\x1b\\"));

	bssh_ssh_session::set_factory(nullptr);
}

void session_registry_test::the_on_connect_command_runs_on_every_connect() {
	const bssh_factory_reset_t factory_reset;
	bssh_fake_ssh_session *fake = nullptr;
	bssh_ssh_session::set_factory([&fake](QObject *parent) -> bssh_ssh_session * {
		fake = new bssh_fake_ssh_session(parent);
		return fake;
	});

	bssh_profile_t profile;
	profile.host = QStringLiteral("box.example.com");
	bssh_session session(profile);

	QJsonObject settings;
	settings.insert(QStringLiteral("on_connect_command"),
	                 QStringLiteral("tmux attach || tmux new"));
	session.set_settings(settings);

	session.connect_to_host();
	fake->simulate_key_auth_success();

	/*
	 * sec 5.3: a reconnect is a NEW shell, and attaching to tmux is the
	 * available answer. That only works if the command runs on the
	 * reconnect too -- which is precisely the connection where the user's
	 * work is sitting in a detached session waiting for it.
	 */
	QVERIFY(fake->written().contains("tmux attach || tmux new\n"));

	const qsizetype first = fake->written().size();
	fake->simulate_connection_lost();
	fake->simulate_key_auth_success();
	QVERIFY2(fake->written().size() > first, "it must run again on a reconnect");

	bssh_ssh_session::set_factory(nullptr);
}

namespace {

/* Everything on the emulator's screen, row by row. */
QString screen_text(const bssh_emulator *emulator) {
	QString text;
	const bssh_screen &screen = emulator->screen();
	for (int row = 0; row < screen.rows(); ++row) {
		for (int col = 0; col < screen.cols(); ++col) {
			const char32_t ch = screen.cell(row, col).ch;
			text += ch ? QString::fromUcs4(&ch, 1) : QStringLiteral(" ");
		}
		text += QLatin1Char('\n');
	}
	return text;
}

} /* namespace */

void session_registry_test::a_reconnected_session_shows_and_takes_the_new_shell() {
	const bssh_factory_reset_t factory_reset;
	/*
	 * Reported from the phone 2026-10-12: a session that dropped and
	 * reconnected said "connected" and then showed nothing of the new
	 * shell, not even its prompt, while the old screen stayed up. A
	 * reconnect is a NEW transport (sec 5.3), and nothing checked that
	 * the new one is wired both ways: its output onto the same screen,
	 * and the keys typed afterwards out through it rather than the one
	 * that died.
	 */
	QList<QPointer<bssh_fake_ssh_session>> made;
	bssh_ssh_session::set_factory([&made](QObject *parent) -> bssh_ssh_session * {
		bssh_fake_ssh_session *fake = new bssh_fake_ssh_session(parent);
		made.append(fake);
		return fake;
	});

	bssh_profile_t profile;
	profile.host = QStringLiteral("box.example.com");
	bssh_session session(profile);
	session.connect_to_host();
	QCOMPARE(made.size(), 1);
	made.at(0)->simulate_key_auth_success();
	made.at(0)->emit_chunk("old shell$ ");
	QVERIFY(screen_text(session.emulator()).contains(QStringLiteral("old shell$")));

	made.at(0)->simulate_connection_lost();
	session.reconnect();
	QCOMPARE(made.size(), 2);
	QPointer<bssh_fake_ssh_session> fresh = made.at(1);
	QVERIFY(fresh && fresh != made.at(0));
	fresh->simulate_key_auth_success();
	QCoreApplication::processEvents();
	QVERIFY(session.is_live());

	fresh->emit_chunk("\r\nnew shell$ ");
	QVERIFY2(screen_text(session.emulator()).contains(QStringLiteral("new shell$")),
	          "the reconnected shell's output never reached the screen");

	fresh->clear_written();
	session.input_router()->send_text(QStringLiteral("x"));
	QCoreApplication::processEvents();
	QVERIFY2(fresh->written().contains('x'),
	          "a key typed after the reconnect did not go out on the new connection");

	bssh_ssh_session::set_factory(nullptr);
}

void session_registry_test::connection_details_say_what_the_link_carried() {
	const bssh_factory_reset_t factory_reset;
	/*
	 * Connection Details exists to tell three things apart from the
	 * session's own menu: a server that went quiet, keys that never left,
	 * and a keyboard left encoding for a program that is gone. So each
	 * figure is asserted against what the fake actually carried.
	 */
	QList<QPointer<bssh_fake_ssh_session>> made;
	bssh_ssh_session::set_factory([&made](QObject *parent) -> bssh_ssh_session * {
		bssh_fake_ssh_session *fake = new bssh_fake_ssh_session(parent);
		made.append(fake);
		return fake;
	});

	bssh_profile_t profile;
	profile.host = QStringLiteral("box.example.com");
	bssh_session session(profile);

	const QDateTime start = QDateTime::currentDateTimeUtc();
	QVERIFY(session.details(start).contains(QStringLiteral("Received: 0 bytes, last never")));

	session.connect_to_host();
	made.at(0)->simulate_key_auth_success();
	QCOMPARE(session.connections(), 1);

	made.at(0)->emit_chunk("hello");
	QCOMPARE(session.bytes_in(), qint64(5));
	QVERIFY(session.last_in().isValid());

	session.input_router()->send_text(QStringLiteral("ab"));
	QCoreApplication::processEvents();
	QCOMPARE(session.bytes_out(), qint64(made.at(0)->written().size()));
	QVERIFY(session.bytes_out() >= 2);

	const QDateTime later = start.addSecs(125);
	const QString said = session.details(later);
	QVERIFY2(said.contains(QStringLiteral("Received: 5 bytes, last 2 min")), qPrintable(said));
	QVERIFY2(said.contains(QStringLiteral("Keyboard: plain")), qPrintable(said));

	/* A Ctrl tapped twice is locked, and every key after it a control character. */
	session.input_router()->cycle_modifier(bssh_emulator::MOD_CTRL);
	session.input_router()->cycle_modifier(bssh_emulator::MOD_CTRL);
	QVERIFY2(session.details(later).contains(QStringLiteral("Ctrl locked")),
	          qPrintable(session.details(later)));

	/* And counted afresh for a new connection: the question is about this one. */
	made.at(0)->simulate_connection_lost();
	session.reconnect();
	made.at(1)->simulate_key_auth_success();
	QCOMPARE(session.connections(), 2);
	QCOMPARE(session.bytes_in(), qint64(0));

	bssh_ssh_session::set_factory(nullptr);
}

void session_registry_test::a_shell_that_could_not_be_kept_is_said_so() {
	const bssh_factory_reset_t factory_reset;
	/*
	 * sec 5.6: "the fallback is not silent". A host set to On that gets a plain
	 * shell would otherwise show nothing until the connection drops and the
	 * shell is gone, which is the one moment it was asked to prevent.
	 */
	QList<QPointer<bssh_fake_ssh_session>> made;
	bssh_ssh_session::set_factory([&made](QObject *parent) -> bssh_ssh_session * {
		bssh_fake_ssh_session *fake = new bssh_fake_ssh_session(parent);
		fake->set_answers_probe(false);
		made.append(fake);
		return fake;
	});
	const QString notice = QStringLiteral("[shell not kept");
	const QDateTime now = QDateTime::currentDateTimeUtc();

	bssh_profile_t profile;
	profile.host = QStringLiteral("box.example.com");
	profile.resume_choice = bssh_profile_t::RESUME_ALWAYS;
	bssh_session session(profile);

	session.connect_to_host();
	made.at(0)->simulate_key_auth_success();
	made.at(0)->simulate_side_output("sh: beerssh-session: not found\n");
	QVERIFY2(screen_text(session.emulator()).contains(notice), "the fallback was silent");
	QVERIFY2(session.details(now).contains(QStringLiteral("no usable beerssh-session")),
	          qPrintable(session.details(now)));

	/* Not again: the reconnect says that the shell went, which is news, and
	 * what keeps the next. Once too. */
	const QString lost = QStringLiteral("shell ended with the connection");
	QVERIFY(!screen_text(session.emulator()).contains(lost));
	made.at(0)->simulate_connection_lost();
	session.reconnect();
	made.at(1)->simulate_key_auth_success();
	made.at(1)->simulate_side_output("sh: beerssh-session: not found\n");
	QCOMPARE(screen_text(session.emulator()).count(notice), 1);
	QCOMPARE(screen_text(session.emulator()).count(lost), 1);

	/* Installed meanwhile: the next connection is kept, and says that instead. */
	made.at(1)->simulate_connection_lost();
	session.reconnect();
	made.at(2)->simulate_key_auth_success();
	made.at(2)->simulate_side_output("beerssh-session 1\n");
	QVERIFY(session.is_kept());
	QVERIFY2(session.details(now).contains(QStringLiteral("Shell: kept on the server")),
	          qPrintable(session.details(now)));

	/* A host that never asked gets the fact on request and nothing on screen. */
	bssh_profile_t plain;
	plain.host = QStringLiteral("plain.example.com");
	bssh_session other(plain);
	other.connect_to_host();
	made.at(3)->simulate_key_auth_success();
	QVERIFY(!screen_text(other.emulator()).contains(notice));
	QVERIFY2(other.details(now).contains(QStringLiteral("Shell: ends with the connection\n")),
	          qPrintable(other.details(now)));

	/*
	 * One that follows the default while the probe is out, as every host would
	 * the day the default turns on: told on request, and nothing on screen.
	 */
	bssh_session following(profile);
	following.connect_to_host();
	made.at(4)->simulate_key_auth_success();
	bssh_profile_t follows = profile;
	follows.resume_choice = bssh_profile_t::RESUME_FOLLOW_DEFAULT;
	following.set_profile(follows);
	made.at(4)->simulate_side_output("sh: beerssh-session: not found\n");
	QVERIFY2(!screen_text(following.emulator()).contains(notice),
	          "a host that did not ask was told on screen");
	QVERIFY(following.details(now).contains(QStringLiteral("no usable beerssh-session")));

	/* A shell that was left, by `exit`, was not lost; one that was is said
	 * though nobody asked, unless the host attaches to something itself. */
	const auto come_back = [&made, &follows](bool by_exit, const QString &command) {
		bssh_session each(follows);
		QJsonObject settings = each.settings();
		settings.insert(QStringLiteral("on_connect_command"), command);
		each.set_settings(settings);
		each.connect_to_host();
		made.last()->simulate_key_auth_success();
		made.last()->simulate_side_output("sh: beerssh-session: not found\n");
		if (by_exit) emit made.last()->shell_exited(0);
		else made.last()->simulate_connection_lost();
		each.reconnect();
		made.last()->simulate_key_auth_success();
		made.last()->simulate_side_output("sh: beerssh-session: not found\n");
		return screen_text(each.emulator()).count(QStringLiteral("shell ended with the connection"));
	};
	QCOMPARE(come_back(false, QString()), 1);
	QCOMPARE(come_back(true, QString()), 0);
	QCOMPARE(come_back(false, QStringLiteral("tmux attach")), 0);

	bssh_ssh_session::set_factory(nullptr);
}

void session_registry_test::a_store_view_touches_nothing_of_the_users() {
	/*
	 * The store screenshots are published, so they must show nothing of
	 * the user's and write nothing into it (ui/store_view.h). Test mode
	 * moves every QStandardPaths location -- and the desktop's host list
	 * lives in ~/.ssh, which it does not move: run in a throwaway HOME,
	 * the first version created ~/.ssh/beerssh_hosts there, and on a real
	 * one would have shown the user's hosts and saved the demo ones among
	 * them. Asserted on the file, which is what was found.
	 */
	const QString home = QStandardPaths::writableLocation(QStandardPaths::HomeLocation);
	const QString shared = home + QStringLiteral("/.ssh/beerssh_hosts");
	const bool shared_before = QFile::exists(shared);

	/*
	 * Left as found: on Windows the whole suite runs in test mode
	 * (test/main.cpp), and turning it off here sent every later class to
	 * the account's real AppData. Off for the call itself, since the
	 * guard measures the real paths before it moves, as the app does
	 * when it starts.
	 */
	struct leave_test_mode_t {
		bool was = QStandardPaths::isTestModeEnabled();
		~leave_test_mode_t() { QStandardPaths::setTestModeEnabled(was); }
	} leave;
	QStandardPaths::setTestModeEnabled(false);
#ifdef Q_OS_MACOS
	/*
	 * Qt's test mode leaves ~/Library/Preferences where it is on macOS, so
	 * there the store view has nowhere safe to write and must refuse: the
	 * guard doing its job, and what this asserts there.
	 */
	QTest::ignoreMessage(QtWarningMsg, QRegularExpression(QStringLiteral("^store view: .* refusing$")));
	QVERIFY(!bssh_store_view_isolate());
	QCOMPARE(QFile::exists(shared), shared_before);
	return;
#endif
	QVERIFY(bssh_store_view_isolate());

	const QString config = QStandardPaths::writableLocation(QStandardPaths::AppConfigLocation);
	QVERIFY2(config.contains(QStringLiteral("qttest")), qPrintable(config));

	bssh_profile_store store;
	QVERIFY(store.is_open());

	bssh_profile_t demo;
	demo.name = QStringLiteral("store-demo");
	demo.host = QStringLiteral("demo.example.com");
	QVERIFY(store.save(demo) != 0);

	QVERIFY2(QFile::exists(config + QStringLiteral("/hosts.ini")),
	          "the demo host did not land in test mode's own directory");
	QVERIFY2(QFile::exists(shared) == shared_before,
	          "a store screenshot touched ~/.ssh/beerssh_hosts");
}

void session_registry_test::editing_a_host_reaches_the_session_already_open_on_it() {
	const bssh_factory_reset_t factory_reset;
	bssh_fake_ssh_session *fake = nullptr;
	bssh_ssh_session::set_factory([&fake](QObject *parent) -> bssh_ssh_session * {
		fake = new bssh_fake_ssh_session(parent);
		return fake;
	});

	bssh_main_window window;

	/*
	 * The window's OWN store, not a second one pointing at the same file:
	 * a different object emits nothing this window hears, and the test
	 * would then pass against no wiring at all.
	 */
	bssh_profile_store *store = window.profile_store();
	QVERIFY(store);

	bssh_profile_t host;
	host.name = QStringLiteral("prod");
	host.host = QStringLiteral("wrong.example");
	host.user = QStringLiteral("nabbe");
	QVERIFY(store->save(host));

	int id = 0;
	for (const bssh_profile_t &row : store->profiles()) {
		if (row.name == QStringLiteral("prod")) id = row.id;
	}
	QVERIFY(id > 0);

	/*
	 * Through the registry the WINDOW watches, which is process-wide, so
	 * the refresh reaches it exactly as it would for a session the window
	 * opened itself.
	 */
	bssh_session *session = window.registry()->create(store->profile(id));
	QVERIFY(session);
	QCOMPARE(session->profile().host, QStringLiteral("wrong.example"));

	/*
	 * The hostname is corrected while the session is open. Nothing used
	 * to carry that across: the session's profile is a copy taken at
	 * construction, and the store's changed() signal had no listener
	 * anywhere in src/. So a reconnect kept dialling the old name, a
	 * later preset edit re-resolved against the stale overrides and undid
	 * the correction for good, and storing a password wrote the whole
	 * stale row back over it.
	 */
	bssh_profile_t edited = store->profile(id);
	edited.host = QStringLiteral("right.example");
	QVERIFY(store->save(edited));

	QCOMPARE(session->profile().host, QStringLiteral("right.example"));

	/* The registry is shared, so this session must not outlive the test. */
	window.registry()->close(session);
	bssh_ssh_session::set_factory(nullptr);
}

void session_registry_test::a_reconnect_hands_the_new_shell_a_clean_terminal() {
	const bssh_factory_reset_t factory_reset;
	bssh_fake_ssh_session *fake = nullptr;
	bssh_ssh_session::set_factory([&fake](QObject *parent) -> bssh_ssh_session * {
		fake = new bssh_fake_ssh_session(parent);
		return fake;
	});

	bssh_session_registry registry;
	bssh_session *session = registry.create(profile_for(QStringLiteral("drops"),
	                                                     QStringLiteral("a.example")));
	session->connect_to_host();
	QVERIFY(fake);

	bssh_emulator *emulator = session->emulator();
	QVERIFY(emulator);

	emulator->feed(QByteArrayLiteral("history worth keeping\r\n"));

	/*
	 * What a full-screen program leaves behind when the link dies under
	 * it -- it never got to disable any of this.
	 */
	emulator->feed(QByteArrayLiteral("\x1b[?1049h\x1b[?1000h\x1b[?1006h\x1b[?2004h"));
	QVERIFY(emulator->mouse_reporting());
	QVERIFY(emulator->alternate_screen());

	/*
	 * sec 5.3 keeps the emulator across a reconnect so the user keeps
	 * their history, and the shell that comes back is genuinely new. This
	 * asserts on the SESSION rather than on the emulator, because
	 * emulator::reset_modes() being correct says nothing about whether
	 * anything calls it -- and a reset nothing invokes reads as fixed in
	 * every review. The sabotage runner reported exactly that: the three
	 * edits inside the reset were caught and removing the call site was
	 * MISSED, by a test that only ever asked the emulator directly.
	 */
	session->reconnect();

	QVERIFY(!emulator->mouse_reporting());
	QVERIFY(!emulator->alternate_screen());
	QVERIFY2(emulator->screen().to_text().contains(QStringLiteral("history worth keeping")),
	          qPrintable(emulator->screen().to_text()));

	bssh_ssh_session::set_factory(nullptr);
}

void session_registry_test::turning_scrollback_off_actually_turns_it_off() {
	/*
	 * Sec 10.2's scrollback size, at the one value the spin box offers
	 * that the session discarded.
	 *
	 * BSSH_PRESET_MIN_SCROLLBACK is 0 and the preset editor's range
	 * starts there, so "0 lines" is a value the UI invites. The session
	 * applied it behind `if (lines > 0)`, so the emulator kept its 5000
	 * default and the app went on retaining history the user had just
	 * asked it not to keep. For a terminal that is a privacy setting --
	 * somebody who turns scrollback off is asking for output not to be
	 * held -- and it silently did nothing.
	 *
	 * The guard was reading an ABSENT key, which QJsonValue::toInt()
	 * also reports as 0. Absent and zero are different, and every caller
	 * passes a RESOLVED object, where preset_t::to_json() always inserts
	 * the key -- so the case it protected against cannot occur and the
	 * case it discarded is the one a user can reach.
	 */
	bssh_profile_t profile = profile_for(QStringLiteral("quiet"),
	                                      QStringLiteral("quiet.example"));
	bssh_session session(profile);

	QJsonObject settings;
	settings.insert(QStringLiteral("scrollback_lines"), 120);
	session.set_settings(settings);
	QCOMPARE(session.emulator()->scrollback().max_lines(), 120);

	/*
	 * Asserted after a non-zero value, so this cannot pass by the setting
	 * never being applied at all: the ring has to be seen changing before
	 * it is seen going to zero.
	 */
	settings.insert(QStringLiteral("scrollback_lines"), 0);
	session.set_settings(settings);
	QCOMPARE(session.emulator()->scrollback().max_lines(), 0);

	/* And nothing is retained once it is off. */
	const qint64 before = session.emulator()->scrollback().base();

	/*
	 * Enough to SCROLL, which three lines are not: libvterm pushes to the
	 * scrollback only when a line leaves the top of the screen, so a
	 * short feed reaches none of this and would let the assertions below
	 * pass without the ring ever being asked to drop anything.
	 */
	QByteArray output;
	for (int i = 0; i < 60; ++i) {
		output += QByteArrayLiteral("line ") + QByteArray::number(i)
		        + QByteArrayLiteral("\r\n");
	}
	session.emulator()->feed(output);

	QCOMPARE(session.emulator()->scrollback().count(), 0);

	/*
	 * And the lines that went past are still COUNTED, which is what
	 * base() promises: "how many lines this ring has dropped off the
	 * front". At capacity nought every pushed line is dropped the instant
	 * it arrives, so the count has to move or `base() + count()` stops
	 * being the number of lines that have gone by -- and the emulator
	 * measures a resize with exactly that difference to keep images with
	 * their text (sec 7.1).
	 *
	 * Reachable only now: the session used to discard a scrollback size
	 * of 0 before it could ever get here.
	 */
	QVERIFY2(session.emulator()->scrollback().base() > before,
	          "a line dropped by a zero-length ring is still a line that "
	          "has gone past, and base() is what counts those");
}

void session_registry_test::a_bell_rings_whoever_is_looking_unless_silenced() {
	/*
	 * The holder (2026-11-17): the bell "has nothing to do with which one
	 * has focus or is being looked at. It always signals the user, unless
	 * turned off for that terminal." So it rings on screen and off it
	 * alike, and a host with bells off -- a build machine that rings every
	 * few minutes -- rings for nobody.
	 */
	bssh_profile_t profile;
	profile.host = QStringLiteral("noisy.example.com");
	bssh_session session(profile);
	QSignalSpy rang(&session, &bssh_session::bell_rang);

	QJsonObject settings;
	settings.insert(QStringLiteral("bell_enabled"), false);
	session.set_settings(settings);
	session.set_on_screen(false);
	session.emulator()->feed(QByteArrayLiteral("\a"));
	session.set_on_screen(true);
	session.emulator()->feed(QByteArrayLiteral("\a"));
	QVERIFY2(rang.isEmpty(), "a silenced bell rang");

	settings.insert(QStringLiteral("bell_enabled"), true);
	session.set_settings(settings);
	session.emulator()->feed(QByteArrayLiteral("\a"));
	QCOMPARE(rang.size(), 1);
	session.set_on_screen(false);
	session.emulator()->feed(QByteArrayLiteral("\a"));
	QCOMPARE(rang.size(), 2);
}

/*
 * OSC 9 and OSC 777 (sec 7.0d): a program saying a job is done reaches the
 * notification shade, titled with the session, when nobody is looking --
 * and not more than once in BSSH_NOTIFICATION_GAP_MS, however fast a
 * remote asks. The rule for "looking" is tested on its own, since a test
 * has no desktop to put an app in front.
 */
void session_registry_test::a_notification_reaches_whoever_is_not_looking() {
	QVERIFY(bssh_session_registry::shows_notification(false, Qt::ApplicationActive));
	QVERIFY(bssh_session_registry::shows_notification(true, Qt::ApplicationInactive));
	QVERIFY(bssh_session_registry::shows_notification(true, Qt::ApplicationSuspended));
	QVERIFY(!bssh_session_registry::shows_notification(true, Qt::ApplicationActive));

	QStringList told;
	QObject sink;
	QObject::connect(bssh_platform::instance(), &bssh_platform::notified, &sink,
	                  [&told](const QString &title, const QString &body) {
		told.append(title + QStringLiteral(": ") + body);
	});

	bssh_session_registry registry;
	bssh_session *session = registry.create(profile_for(QStringLiteral("build box"), QStringLiteral("build.example")));
	session->set_on_screen(false);
	session->emulator()->feed(QByteArrayLiteral("\x1b]777;notify;make;done in 4 min\x1b\\"));
	QCOMPARE(told, QStringList { QStringLiteral("build box -- make: done in 4 min") });

	/* Too soon after the last: dropped, not queued. */
	session->emulator()->feed(QByteArrayLiteral("\x1b]9;again\x07"));
	QCOMPARE(told.size(), 1);
}

void session_registry_test::the_window_title_expands_what_the_session_knows() {
	bssh_session_registry registry;

	bssh_profile_t profile = profile_for(QStringLiteral("build box"),
	                                      QStringLiteral("build.example"));
	profile.port = 2222;

	bssh_session *session = registry.create(profile);

	/*
	 * %t is what the session calls itself, which until the remote sets an
	 * OSC title is the saved name -- and that is the whole fix: a window
	 * showed "BeerSSH" and nothing else until a remote spoke up.
	 */
	QCOMPARE(bssh_expand_window_title(QStringLiteral("%t - BeerSSH"), session),
	          QStringLiteral("build box - BeerSSH"));

	QCOMPARE(bssh_expand_window_title(QStringLiteral("%u@%h:%p"), session),
	          QStringLiteral("nabbe@build.example:2222"));

	QCOMPARE(bssh_expand_window_title(QStringLiteral("%n on %a"), session),
	          QStringLiteral("build box on BeerSSH"));

	/* A literal per cent, and an unknown placeholder left as written --
	 * a title that silently loses characters cannot be debugged from
	 * outside the program. */
	QCOMPARE(bssh_expand_window_title(QStringLiteral("100%% %z"), session),
	          QStringLiteral("100% %z"));

	/*
	 * No session at all is the app's own name, not a format with holes in
	 * it: "%t - BeerSSH" with an empty %t leaves a stray dash in the task
	 * switcher.
	 */
	QCOMPARE(bssh_expand_window_title(QStringLiteral("%t - BeerSSH"), nullptr),
	          QStringLiteral("BeerSSH"));
}

/*
 * The Fold, 2026-11-07: a reconnect reached a server with a new key on a locked
 * phone and read "1 session connecting" for an hour with nothing happening.
 */
void session_registry_test::a_session_stopped_on_a_question_is_not_connecting() {
	QList<bssh_fake_ssh_session *> fakes;
	bssh_ssh_session::set_factory([&fakes](QObject *parent) -> bssh_ssh_session * {
		bssh_fake_ssh_session *fake = new bssh_fake_ssh_session(parent);
		fakes.append(fake);
		return fake;
	});

	QStringList told;
	QObject sink;
	QObject::connect(bssh_platform::instance(), &bssh_platform::notified, &sink,
	                  [&told](const QString &title, const QString &body) {
		told.append(title + QStringLiteral(": ") + body);
	});

	bssh_session_registry registry;
	bssh_profile_t awake = profile_for(QStringLiteral("kept"), QStringLiteral("kept.example"));
	awake.keep_awake = true;
	bssh_session *session = registry.create(awake);
	QList<int> asking_when_told;
	connect(&registry, &bssh_session_registry::changed, this, [&] {
		asking_when_told.append(registry.asking_count());
	});
	session->connect_to_host();
	QCOMPARE(registry.connecting_count(), 1);
	QCOMPARE(registry.asking_count(), 0);

	fakes.at(0)->simulate_host_key_changed(QStringLiteral("SHA256:new"));
	QCOMPARE(registry.asking_count(), 1);
	QCOMPARE(registry.connecting_count(), 0);
	QCOMPARE(registry.waiting_count(), 0);
	QVERIFY(registry.has_unfinished_sessions());

	/* Nothing moves until somebody comes, so no laptop stays up for it. */
	QVERIFY(!registry.keeps_awake());
	QVERIFY2(asking_when_told.contains(1), "the notification text was not told");
	QCOMPARE(told.size(), 1);
	QVERIFY(told.first().startsWith(QStringLiteral("Waiting for you: ")));
	QVERIFY(told.first().endsWith(QStringLiteral(" -- its host key has changed")));

	/* Answered, it is on its way again. */
	session->accept_host_key();
	QCOMPARE(registry.asking_count(), 0);
	QCOMPARE(registry.connecting_count(), 1);
	QVERIFY(registry.keeps_awake());

	/* Each question counts, and one in front of the user is not news. */
	session->set_on_screen(true);
	fakes.at(0)->set_answers_held(true);
	fakes.at(0)->simulate_password_required();
	QCOMPARE(registry.asking_count(), 1);
	QCOMPARE(told.size(), 1);
	session->supply_password(QStringLiteral("pw"));
	QCOMPARE(registry.asking_count(), 0);

	session->set_on_screen(false);
	fakes.at(0)->simulate_key_passphrase_required();
	QCOMPARE(registry.asking_count(), 1);
	QCOMPARE(told.size(), 2);
	QVERIFY(told.last().endsWith(QStringLiteral(" -- asks for the key's passphrase")));
	session->supply_key_passphrase(QStringLiteral("pp"));
	QCOMPARE(registry.asking_count(), 0);

	/* Unknown key, and the connection goes before anybody answers. */
	fakes.at(0)->simulate_host_key_unknown(QStringLiteral("SHA256:first"));
	QCOMPARE(registry.asking_count(), 1);
	QVERIFY(told.last().endsWith(QStringLiteral(" -- its host key is new")));
	session->disconnect_from_host();
	QCOMPARE(registry.asking_count(), 0);

	/* Nor does getting in leave the question standing. */
	bssh_session *second = registry.create(profile_for(QStringLiteral("two"), QStringLiteral("two.example")));
	second->connect_to_host();
	fakes.last()->simulate_password_required();
	QCOMPARE(registry.asking_count(), 1);
	fakes.last()->simulate_key_auth_success();
	QCOMPARE(registry.asking_count(), 0);
	QCOMPARE(registry.connected_count(), 1);

	bssh_ssh_session::set_factory(nullptr);
}

/*
 * sec 5.5 says a desktop notification carries three things: reconnecting,
 * reconnect failed, and a bell in a pane nobody is looking at.
 * bssh_platform::notify() was declared with that list written beside it,
 * implemented on both platforms, and called by nothing at all.
 *
 * Reading the interface could not find that, because the interface was
 * complete -- the declarations are exactly the part that is not missing.
 * Only asking each method who calls it does, which is sec 11's erase()
 * again: a method with no caller anywhere hides better than a signal with
 * no listener, because a dangling signal at least looks unfinished.
 */
void session_registry_test::the_three_events_sec_5_5_names_reach_the_platform() {
	QStringList titles;
	QObject sink;
	QObject::connect(bssh_platform::instance(), &bssh_platform::notified, &sink,
	                  [&titles](const QString &title, const QString &) {
		titles.append(title);
	});

	bssh_session_registry registry;
	bssh_profile_t profile;
	profile.host = QStringLiteral("box.example.com");
	bssh_session *session = registry.create(profile);

	bssh_conn_manager *manager = registry.conn_manager_for(session);
	QVERIFY(manager != nullptr);

	/*
	 * On screen first, and nothing is announced. A notification for the
	 * pane you are looking at is a popup about something already visible,
	 * and the window's own status line covers that case -- every one of
	 * its handlers for these signals opens `if (session != m_current)'.
	 */
	session->set_on_screen(true);
	emit manager->reconnect_started(1);
	QVERIFY2(titles.isEmpty(), "announced a reconnect the user was watching");

	/* Out of sight, and it is. */
	session->set_on_screen(false);
	emit manager->reconnect_started(2);
	QCOMPARE(titles.size(), 1);
	QCOMPARE(titles.first(), QStringLiteral("Reconnecting"));

	/*
	 * Giving up is announced either way, deliberately: it is terminal,
	 * and a pane that has quietly stopped retrying looks exactly like one
	 * still trying.
	 */
	session->set_on_screen(true);
	emit manager->gave_up();
	QCOMPARE(titles.size(), 2);
	QCOMPARE(titles.at(1), QStringLiteral("Reconnect failed"));

	/*
	 * And the bell, fed as a BEL byte, raises no notification on the
	 * desktop, on screen or off it: a bell is answered by a flash and the
	 * window's urgency hint, which do not linger (sec 5.5, the holder,
	 * 2026-11-17). Android, which has no urgency hint, still notifies for
	 * one rung while the app is away.
	 */
	QVERIFY(session->emulator() != nullptr);
	session->set_on_screen(false);
	session->emulator()->feed(QByteArrayLiteral("\a"));
	session->set_on_screen(true);
	session->emulator()->feed(QByteArrayLiteral("\a"));
#ifdef Q_OS_ANDROID
	QCOMPARE(titles.size(), 3);
	QCOMPARE(titles.at(2), QStringLiteral("Bell"));
#else
	QCOMPARE(titles.size(), 2);
#endif
}

static const QByteArray sample_listing =
        "work\t3\t1\n"
        "build\t1\t0\n"
        "@@bssh-screen@@\n"
        "There are screens on:\n"
        "\t12345.pts-0.host\t(10/23/2026 09:17:00 AM)\t(Detached)\n"
        "\t678.logs\t(Attached)\n"
        "2 Sockets in /run/screen/S-funk.\n";

void session_registry_test::tmux_and_screen_listings_are_read() {
	/* What the listing prints (model/multiplexer.h), read back. */
	const QList<bssh_mux_session_t> found = bssh_mux_parse(sample_listing);
	QCOMPARE(found.size(), 4);

	QCOMPARE(found.at(0).kind, bssh_mux_session_t::TMUX);
	QCOMPARE(found.at(0).name, QStringLiteral("work"));
	QVERIFY(found.at(0).attached);
	QCOMPARE(bssh_mux_label(found.at(0)), QStringLiteral("tmux  work  (3 windows, attached)"));
	QCOMPARE(bssh_mux_label(found.at(1)), QStringLiteral("tmux  build  (1 window)"));

	QCOMPARE(found.at(2).kind, bssh_mux_session_t::SCREEN);
	QCOMPARE(found.at(2).name, QStringLiteral("12345.pts-0.host"));
	QVERIFY(!found.at(2).attached);
	QCOMPARE(found.at(3).name, QStringLiteral("678.logs"));
	QVERIFY(found.at(3).attached);

	/* Attached by exact name, quoted for the shell it is typed into. */
	QCOMPARE(bssh_mux_attach_command(found.at(0)), QStringLiteral("tmux -u attach -t '=work'"));
	QCOMPARE(bssh_mux_attach_command(found.at(2)), QStringLiteral("screen -x '12345.pts-0.host'"));
	bssh_mux_session_t quote;
	quote.name = QStringLiteral("it's");
	QCOMPARE(bssh_mux_attach_command(quote), QStringLiteral("tmux -u attach -t '=it'\\''s'"));

	/* The tab's command: attach, then a login shell once detached; through
	 * sh -c over SSH, where the account's own shell may not be POSIX. */
	QCOMPARE(bssh_mux_switch_script(found.at(0)),
	         QStringLiteral("tmux -u attach -t '=work'; exec \"${SHELL:-/bin/sh}\" -l"));
	QCOMPARE(bssh_mux_switch_command(found.at(0), true),
	         (QStringList{ QStringLiteral("/bin/sh"), QStringLiteral("-c"),
	                       bssh_mux_switch_script(found.at(0)) }));
	QCOMPARE(bssh_mux_switch_command(found.at(0), false).size(), 1);
	QVERIFY(bssh_mux_switch_command(found.at(0), false).first().startsWith(QStringLiteral("sh -c '")));

	/* Neither one there, and lines that are not sessions, are nothing. */
	QVERIFY(bssh_mux_parse("@@bssh-screen@@\nNo Sockets found in /run/screen/S-funk.\n").isEmpty());
	QVERIFY(bssh_mux_parse("").isEmpty());
	QVERIFY(bssh_mux_parse("odd\tline\n\t12345.x\t(Detached)\n@@bssh-screen@@\nx\ty\n\tnot.a.pid\t(Detached)\n")
	                .isEmpty());
}

namespace {

/* Offering tmux and screen is off for the suite (test/main.cpp). */
struct offer_multiplexers_t {
	offer_multiplexers_t() { bssh_app_settings().set_offer_multiplexer_sessions(true); }
	~offer_multiplexers_t() { bssh_app_settings().set_offer_multiplexer_sessions(false); }
};

}

void session_registry_test::tmux_and_screen_are_offered_on_connect() {
	/*
	 * sec 10.2a: listed beside the shell once it is open and offered when
	 * there are any. Choosing one switches the tab to it by replacing the
	 * shell -- nothing is typed, since whatever runs there once attached
	 * would get the keystrokes -- and the offer stays, so another can be
	 * chosen after. A reconnect opens with the chosen command.
	 */
	const offer_multiplexers_t offer;
	QList<bssh_fake_ssh_session *> fakes;
	const bssh_factory_reset_t factory_reset;
	bssh_ssh_session::set_factory([&fakes](QObject *parent) -> bssh_ssh_session * {
		fakes.append(new bssh_fake_ssh_session(parent));
		return fakes.last();
	});

	bssh_session_registry registry;
	bssh_session *session = registry.create(profile_for(QStringLiteral("mux"),
	                                                     QStringLiteral("m.example")));
	QSignalSpy found(session, &bssh_session::multiplexers_found);
	session->connect_to_host();
	fakes.last()->simulate_key_auth_success();
	QCOMPARE(fakes.last()->side_commands(), QStringList{ bssh_mux_listing_command() });
	QVERIFY2(fakes.last()->written().isEmpty(), "something was typed before anything was chosen");

	fakes.last()->simulate_side_output(sample_listing);
	QCOMPARE(found.count(), 1);
	const auto offered = found.first().first().value<QList<bssh_mux_session_t>>();
	QCOMPARE(offered.size(), 4);

	/* Held for a view built after it was found. */
	QCOMPARE(session->pending_multiplexers(), offered);
	QSignalSpy settled(session, &bssh_session::multiplexers_settled);

	/* Switched: the shell replaced by an attach, and nothing typed. */
	const QStringList build = bssh_mux_switch_command(offered.at(1), false);
	session->choose_multiplexer(offered.at(1));
	QCOMPARE(fakes.last()->restarts(), QStringList{ build.join(QLatin1Char(' ')) });
	QVERIFY2(fakes.last()->written().isEmpty(), fakes.last()->written().constData());
	QCOMPARE(session->multiplexer_attach(), build.join(QLatin1Char(' ')));

	/* The offer stays, with the one shown marked, for the next switch. */
	QCOMPARE(settled.count(), 0);
	QCOMPARE(found.count(), 2);
	const auto marked = session->pending_multiplexers();
	QCOMPARE(marked.size(), 4);
	QVERIFY(marked.at(1).current);
	QVERIFY(!marked.at(0).current && !marked.at(2).current);

	/* And another: the shell replaced again. */
	session->choose_multiplexer(offered.at(2));
	QCOMPARE(fakes.last()->restarts().size(), 2);
	QVERIFY(session->pending_multiplexers().at(2).current);
	QVERIFY(!session->pending_multiplexers().at(1).current);

	/* Reconnected: the chosen command is the shell it opens with, and what
	 * is running is listed again so the drawer is current. The transport
	 * is the same object across a reconnect, so listings are counted
	 * from here. */
	const int listed = fakes.last()->side_commands().size();
	session->disconnect_from_host();
	/* A real reconnect builds a fresh transport with no command of its
	 * own; the fake is kept, so its command is cleared to match, or the
	 * switch above would still be there to be found. */
	fakes.last()->set_command(QStringList());
	session->connect_to_host();
	fakes.last()->clear_written();
	fakes.last()->simulate_key_auth_success();
	QCOMPARE(fakes.last()->command(), bssh_mux_switch_command(offered.at(2), false));
	QVERIFY(fakes.last()->written().isEmpty());
	QCOMPARE(fakes.last()->side_commands().size(), listed + 1);
	fakes.last()->simulate_side_output(sample_listing);
	QVERIFY2(session->pending_multiplexers().at(2).current,
	         "a fresh listing forgot which one this tab shows");

	/* Everything there ended: the offer goes. */
	session->choose_multiplexer(offered.at(2));
	QTest::qWait(900);
	fakes.last()->simulate_side_output("@@bssh-screen@@\nNo Sockets found.\n");
	QCOMPARE(settled.count(), 1);
	QVERIFY(session->pending_multiplexers().isEmpty());

	/* Nothing running there: nothing offered. */
	bssh_session *empty = registry.create(profile_for(QStringLiteral("none"),
	                                                   QStringLiteral("n.example")));
	QSignalSpy none(empty, &bssh_session::multiplexers_found);
	empty->connect_to_host();
	fakes.last()->simulate_key_auth_success();
	fakes.last()->simulate_side_output("@@bssh-screen@@\nNo Sockets found.\n");
	QCOMPARE(none.count(), 0);

	/* A listing lost with its connection does not stop the next one. */
	bssh_session *dropped = registry.create(profile_for(QStringLiteral("drop"),
	                                                     QStringLiteral("r.example")));
	dropped->connect_to_host();
	fakes.last()->simulate_key_auth_success();
	QCOMPARE(fakes.last()->side_commands().size(), 1);
	dropped->disconnect_from_host();
	dropped->connect_to_host();
	fakes.last()->simulate_key_auth_success();
	QCOMPARE(fakes.last()->side_commands().size(), 2);

	/* Declined: "Shell only" is not asked again on the next connect. */
	bssh_session *declined = registry.create(profile_for(QStringLiteral("no"),
	                                                      QStringLiteral("d.example")));
	QSignalSpy asked(declined, &bssh_session::multiplexers_found);
	declined->connect_to_host();
	fakes.last()->simulate_key_auth_success();
	QCOMPARE(fakes.last()->side_commands().size(), 1);
	fakes.last()->simulate_side_output(sample_listing);
	QCOMPARE(asked.count(), 1);
	declined->decline_multiplexers();
	declined->disconnect_from_host();
	declined->connect_to_host();
	fakes.last()->simulate_key_auth_success();
	QCOMPARE(fakes.last()->side_commands().size(), 1);

	/* Asked for again from the menu: listed, and offered once more. */
	declined->offer_multiplexers_again();
	QCOMPARE(fakes.last()->side_commands().size(), 2);
	fakes.last()->simulate_side_output(sample_listing);
	QCOMPARE(asked.count(), 2);
	QCOMPARE(declined->pending_multiplexers().size(), 4);

	/* A command of its own (sec 8.6's -e): nothing to offer it into. */
	bssh_profile_t with_command = profile_for(QStringLiteral("htop"), QStringLiteral("h.example"));
	with_command.command = { QStringLiteral("htop") };
	registry.create(with_command)->connect_to_host();
	fakes.last()->simulate_key_auth_success();
	QVERIFY(fakes.last()->side_commands().isEmpty());

	/* And with the setting off, nothing is listed at all. */
	bssh_app_settings().set_offer_multiplexer_sessions(false);
	registry.create(profile_for(QStringLiteral("off"), QStringLiteral("o.example")))->connect_to_host();
	fakes.last()->simulate_key_auth_success();
	QVERIFY(fakes.last()->side_commands().isEmpty());

	bssh_ssh_session::set_factory(nullptr);
}

void session_registry_test::an_open_drawer_lists_them_again() {
	const offer_multiplexers_t offer;
	const bssh_factory_reset_t factory_reset;
	bssh_fake_ssh_session *fake = nullptr;
	bssh_ssh_session::set_factory([&fake](QObject *parent) -> bssh_ssh_session * {
		fake = new bssh_fake_ssh_session(parent);
		return fake;
	});
	const auto unset = qScopeGuard([] { bssh_ssh_session::set_factory(nullptr); });

	bssh_main_window window;
	window.resize(900, 600);
	window.show();
	bssh_session *session = window.registry()->create(profile_for(QStringLiteral("mux"),
	                                                               QStringLiteral("m.example")));
	window.adopt_session(session);
	session->connect_to_host();
	QVERIFY(fake);
	fake->simulate_key_auth_success();
	fake->simulate_side_output(sample_listing);
	QTRY_VERIFY(window.panes()->view_for(session) && window.panes()->view_for(session)->multiplexer_drawer());
	bssh_multiplexer_drawer *drawer = window.panes()->view_for(session)->multiplexer_drawer();
	QListWidget *rows = drawer->findChild<QListWidget *>(QStringLiteral("multiplexer_sessions"));
	QVERIFY(rows);
	QVERIFY(!rows->item(1)->text().contains(QStringLiteral("attached")));

	/* Opened: listed now, and what changed meanwhile is what it shows. */
	const int listed = int(fake->side_commands().size());
	drawer->set_open(true);
	QCOMPARE(fake->side_commands().size(), listed + 1);
	QByteArray attached_elsewhere = sample_listing;
	attached_elsewhere.replace("build\t1\t0\n", "build\t1\t1\n");
	fake->simulate_side_output(attached_elsewhere);
	QVERIFY2(rows->item(1)->text().contains(QStringLiteral("attached")), qPrintable(rows->item(1)->text()));

	/* And again while it stays open. */
	QTRY_COMPARE_WITH_TIMEOUT(fake->side_commands().size(), listed + 2, 5000);
	rows->setCurrentRow(2);
	fake->simulate_side_output(sample_listing);
	QVERIFY(!rows->item(1)->text().contains(QStringLiteral("attached")));
	QCOMPARE(rows->currentRow(), 2);

	/* Closed: no more. */
	drawer->set_open(false);
	QTest::qWait(3500);
	QCOMPARE(fake->side_commands().size(), listed + 2);
}

/*
 * The Terminals list carries what the focused terminal's drawer offers,
 * under the terminals: screens, then tmux (the holder, 2026-11-21). A
 * row switches that terminal, as the drawer's does, and an open list
 * asks again for what is running.
 */
void session_registry_test::the_terminals_list_offers_screens_then_tmux() {
	const offer_multiplexers_t offer;
	const bssh_factory_reset_t factory_reset;
	bssh_fake_ssh_session *fake = nullptr;
	bssh_ssh_session::set_factory([&fake](QObject *parent) -> bssh_ssh_session * {
		fake = new bssh_fake_ssh_session(parent);
		return fake;
	});
	const auto unset = qScopeGuard([] { bssh_ssh_session::set_factory(nullptr); });

	bssh_main_window window;
	window.resize(900, 600);
	window.show();
	bssh_session *session = window.registry()->create(profile_for(QStringLiteral("mux"),
	                                                               QStringLiteral("m.example")));
	window.adopt_session(session);
	session->connect_to_host();
	QVERIFY(fake);
	fake->simulate_key_auth_success();
	fake->simulate_side_output(sample_listing);
	QTRY_COMPARE(session->pending_multiplexers().size(), 4);

	const int listed = int(fake->side_commands().size());
	window.set_terminals_panel_shown(true);
	QCOMPARE(fake->side_commands().size(), listed + 1);
	fake->simulate_side_output(sample_listing);

	QListWidget *rows = window.terminals_panel()->list();
	QStringList texts;
	for (int i = 0; i < rows->count(); ++i) texts << rows->item(i)->text();
	const int screens = int(texts.indexOf(QStringLiteral("screen sessions")));
	const int tmuxes = int(texts.indexOf(QStringLiteral("tmux sessions")));
	QVERIFY2(screens > 0 && tmuxes > screens, qPrintable(texts.join(QLatin1Char('|'))));
	QVERIFY2(texts.at(screens + 1).startsWith(QStringLiteral("12345.pts-0.host"))
	         && texts.at(screens + 2).startsWith(QStringLiteral("678.logs"))
	         && texts.at(tmuxes + 1).startsWith(QStringLiteral("work"))
	         && texts.at(tmuxes + 2).startsWith(QStringLiteral("build")),
	         qPrintable(texts.join(QLatin1Char('|'))));
	QCOMPARE(rows->count(), tmuxes + 3);

	/*
	 * The headings are labels: nothing selects or lands on them, and they
	 * stand apart from the rows by more than a slant (the holder,
	 * 2026-11-23). The keyboard steps over one.
	 */
	for (const int heading : { 0, screens, tmuxes }) {
		QListWidgetItem *item = rows->item(heading);
		QCOMPARE(item->flags(), Qt::NoItemFlags);
		QVERIFY2(item->font().bold(), qPrintable(item->text()));
		QCOMPARE(item->font().capitalization(), QFont::AllUppercase);
		QVERIFY2(item->background().style() != Qt::NoBrush
		                 && item->background().color() != rows->palette().color(QPalette::Base),
		         qPrintable(item->text() + QStringLiteral(" has no band of its own")));
	}
	rows->setCurrentRow(screens - 1);
	rows->setFocus();
	QTest::keyClick(rows, Qt::Key_Down);
	QCOMPARE(rows->currentRow(), screens + 1);

	/* A row switches the focused terminal, as the drawer's would. */
	QTest::mouseClick(rows->viewport(), Qt::LeftButton, {},
	                  rows->visualItemRect(rows->item(tmuxes + 2)).center());
	QTRY_COMPARE(fake->restarts().size(), 1);
	QVERIFY2(fake->restarts().first().contains(QStringLiteral("build")), qPrintable(fake->restarts().first()));
}

/*
 * On the desktop the corner's tmux/screen button opens the Terminals
 * list at its screen and tmux rows rather than the drawer, and
 * Ctrl+Shift+L shows and hides the list (the holder, 2026-11-21).
 */
void session_registry_test::the_corner_button_and_a_chord_open_the_list_over_the_pane() {
	const offer_multiplexers_t offer;
	const bssh_factory_reset_t factory_reset;
	bssh_fake_ssh_session *fake = nullptr;
	bssh_ssh_session::set_factory([&fake](QObject *parent) -> bssh_ssh_session * {
		fake = new bssh_fake_ssh_session(parent);
		return fake;
	});
	const auto unset = qScopeGuard([] { bssh_ssh_session::set_factory(nullptr); });

	bssh_main_window window;
	window.resize(900, 600);
	window.show();
	QVERIFY(QTest::qWaitForWindowExposed(&window));
	window.activateWindow();
	bssh_session *session = window.registry()->create(profile_for(QStringLiteral("mux"),
	                                                               QStringLiteral("m.example")));
	window.adopt_session(session);
	session->connect_to_host();
	QVERIFY(fake);
	fake->simulate_key_auth_success();
	fake->simulate_side_output(sample_listing);
	QTRY_VERIFY(window.panes()->view_for(session) && window.panes()->view_for(session)->multiplexer_drawer());
	bssh_terminal_view *view = window.panes()->view_for(session);
	QVERIFY(view->corner());
	QToolButton *button = view->corner()->multiplexer_button();
	QTRY_VERIFY(button->isVisible());
	QVERIFY(!window.terminals_panel_shown());

	/*
	 * The button opens the one list -- every terminal, then this
	 * terminal's screens and tmux sessions -- over this pane (the holder,
	 * 2026-11-23: two lists were one too many, and the one in the
	 * terminal stays). Not the drawer, not a column beside the panes.
	 * Focus leaving the terminal closes it; focus within it does not.
	 */
	QTest::mouseClick(button, Qt::LeftButton);
	QTRY_VERIFY(window.terminals_panel_shown());
	bssh_terminals_panel *panel = window.terminals_panel();
	view = window.panes()->view_for(session);
	QVERIFY2(panel->parentWidget() == view, "the list is not over the pane whose button opened it");
	QVERIFY(view->rect().contains(panel->geometry()));
	QVERIFY2(!view->multiplexer_drawer() || !view->multiplexer_drawer()->is_open(),
	         "the drawer opened as well as the list");
	QListWidget *rows = panel->list();
	QVERIFY(rows->currentItem());
	QCOMPARE(rows->item(rows->currentRow() - 1)->text(), QStringLiteral("screen sessions"));
	rows->setFocus();
	QTRY_VERIFY(rows->hasFocus());
	view->setFocus();
	QTRY_VERIFY(view->hasFocus());
	QVERIFY2(window.terminals_panel_shown(), "focus on its own terminal closed the list");
	QLineEdit elsewhere(&window);
	elsewhere.show();
	elsewhere.setFocus();
	QTRY_VERIFY2(!window.terminals_panel_shown(), "focus left the terminal and the list stayed");
	elsewhere.hide();

	/* A choice closes it, as the drawer's did: here a screen session,
	 * which switches this terminal and rebuilds nothing. */
	view = window.panes()->view_for(session);
	view->setFocus();
	QTRY_VERIFY(view->hasFocus());
	QTest::mouseClick(view->corner()->multiplexer_button(), Qt::LeftButton);
	QTRY_VERIFY(window.terminals_panel_shown());
	rows = window.terminals_panel()->list();
	QVERIFY(rows->currentItem());
	QTest::mouseClick(rows->viewport(), Qt::LeftButton, {}, rows->visualItemRect(rows->currentItem()).center());
	QTRY_VERIFY2(!window.terminals_panel_shown(), "the list stayed open after a choice");

	/* The chord, typed into the terminal: the list, and away again. */
	view = window.panes()->view_for(session);
	view->setFocus();
	QTest::keyClick(view, Qt::Key_L, Qt::ControlModifier | Qt::ShiftModifier);
	QTRY_VERIFY(window.terminals_panel_shown());
	view = window.panes()->view_for(session);
	view->setFocus();
	QTest::keyClick(view, Qt::Key_L, Qt::ControlModifier | Qt::ShiftModifier);
	QTRY_VERIFY(!window.terminals_panel_shown());

	/*
	 * And with the menu bar hidden, where the menu's own copy of the
	 * chord is gone with it and only the terminal's is left. Put back
	 * after, since the choice is saved.
	 */
	QAction *menu_bar = nullptr;
	for (QAction *action : window.findChildren<QAction *>())
		if (action->objectName() == QStringLiteral("show_menu_bar")) menu_bar = action;
	QVERIFY(menu_bar && menu_bar->isChecked());
	const auto restore = qScopeGuard([menu_bar] { menu_bar->setChecked(true); });
	menu_bar->setChecked(false);
	QCoreApplication::processEvents();
	for (const bool shown : { true, false }) {
		view = window.panes()->view_for(session);
		view->setFocus();
		QTest::keyClick(view, Qt::Key_L, Qt::ControlModifier | Qt::ShiftModifier);
		QTRY_COMPARE(window.terminals_panel_shown(), shown);
	}
}

/*
 * One host on (sec 10.2a, the holder, 2026-12-12): what the shell's ssh
 * was run with, read back into a login a listing can repeat -- or refused.
 */
void session_registry_test::an_onward_ssh_is_read_from_its_arguments() {
	const auto args = [](const QStringList &argv) { return bssh_mux_onward_from(argv).args; };
	const auto host = [](const QStringList &argv) { return bssh_mux_onward_from(argv).host; };

	QCOMPARE(args({ "ssh", "box" }), QStringList({ "box" }));
	QCOMPARE(host({ "/usr/bin/ssh", "-p", "2222", "-A", "me@box" }), QStringLiteral("me@box"));
	QCOMPARE(args({ "/usr/bin/ssh", "-p", "2222", "-A", "me@box" }),
	         QStringList({ "-p", "2222", "-A", "me@box" }));

	/* A value joined to its option, or in a cluster, comes apart. */
	QCOMPARE(args({ "ssh", "-p2222", "box" }), QStringList({ "-p", "2222", "box" }));
	QCOMPARE(args({ "ssh", "-oProxyJump=gate", "box" }), QStringList({ "-o", "ProxyJump=gate", "box" }));
	QCOMPARE(args({ "ssh", "-Ap", "22", "box" }), QStringList({ "-A", "-p", "22", "box" }));

	/* The terminal and input are the listing's to set. */
	QCOMPARE(args({ "ssh", "-tt", "box" }), QStringList({ "box" }));
	QCOMPARE(args({ "ssh", "-At", "box" }), QStringList({ "-A", "box" }));
	QCOMPARE(args({ "ssh", "--", "box" }), QStringList({ "box" }));

	/* Not a login to repeat: a command, a forward alone, a question. */
	QVERIFY(!bssh_mux_onward_from({ "ssh", "box", "top" }).usable());
	QVERIFY(!bssh_mux_onward_from({ "ssh", "-N", "-L", "1:a:2", "box" }).usable());
	QVERIFY(!bssh_mux_onward_from({ "ssh", "-G", "box" }).usable());
	QVERIFY(!bssh_mux_onward_from({ "ssh", "-W", "a:22", "gate" }).usable());
	QVERIFY(!bssh_mux_onward_from({ "ssh", "-p" }).usable());
	QVERIFY(!bssh_mux_onward_from({ "ssh" }).usable());
	QVERIFY(!bssh_mux_onward_from({ "mosh", "box" }).usable());

	/* As the listing prints it: after its mark, unit separators between. */
	const QByteArray printed = sample_listing + "@@bssh-onward@@\nonward\tssh\x1f-p\x1f" "2222\x1f" "box\x1f\n";
	QCOMPARE(bssh_mux_parse_onward(printed).args, QStringList({ "-p", "2222", "box" }));
	QCOMPARE(bssh_mux_parse(printed).size(), bssh_mux_parse(sample_listing).size());
	QVERIFY(!bssh_mux_parse_onward(sample_listing).usable());
	QVERIFY(!bssh_mux_parse_onward("onward\tssh\x1f" "box\n").usable());

	/* Shown with its host, and attached through the same ssh. */
	bssh_mux_session_t far;
	far.name = QStringLiteral("work");
	far.via = QStringList({ "-p", "2222", "box" });
	far.host = QStringLiteral("box");
	QVERIFY(bssh_mux_label(far).endsWith(QStringLiteral("on box")));
	const QString script = bssh_mux_switch_script(far);
	QVERIFY2(script.startsWith(QStringLiteral("ssh -t '-p' '2222' 'box' ")), qPrintable(script));
	QVERIFY2(script.contains(QStringLiteral("tmux -u attach")), qPrintable(script));
	QVERIFY2(script.endsWith(QStringLiteral("; exec \"${SHELL:-/bin/sh}\" -l")), qPrintable(script));
	bssh_mux_session_t here = far;
	here.via.clear();
	QVERIFY(!(here == far));
}

/*
 * And the session: a shell running ssh is listed again through it, and the
 * far host's sessions are offered after this one's, switched to through it.
 */
void session_registry_test::sessions_one_host_on_are_offered_too() {
	const offer_multiplexers_t offer;
	QList<bssh_fake_ssh_session *> fakes;
	const bssh_factory_reset_t factory_reset;
	bssh_ssh_session::set_factory([&fakes](QObject *parent) -> bssh_ssh_session * {
		fakes.append(new bssh_fake_ssh_session(parent));
		return fakes.last();
	});

	bssh_session_registry registry;
	bssh_session *session = registry.create(profile_for(QStringLiteral("hop"),
	                                                     QStringLiteral("gate.example")));
	QSignalSpy found(session, &bssh_session::multiplexers_found);
	session->connect_to_host();
	fakes.last()->simulate_key_auth_success();
	QCOMPARE(fakes.last()->side_commands().size(), 1);

	fakes.last()->simulate_side_output(sample_listing + "@@bssh-onward@@\nonward\tssh\x1f" "box\n");
	QCOMPARE(found.count(), 0);
	QCOMPARE(fakes.last()->side_commands().size(), 2);
	QCOMPARE(fakes.last()->side_commands().last(), bssh_mux_onward_listing_command({ "box" }));
	QVERIFY(fakes.last()->side_commands().last().contains(QStringLiteral("BatchMode=yes")));

	fakes.last()->simulate_side_output("far\t1\t0\n@@bssh-screen@@\n");
	QCOMPARE(found.count(), 1);
	const auto offered = found.first().first().value<QList<bssh_mux_session_t>>();
	const int near = int(bssh_mux_parse(sample_listing).size());
	QCOMPARE(offered.size(), near + 1);
	QCOMPARE(offered.last().name, QStringLiteral("far"));
	QCOMPARE(offered.last().host, QStringLiteral("box"));
	QVERIFY(offered.first().via.isEmpty());

	/* Switched to through the ssh; listed again through it while it shows
	 * it, though the shell's ssh now has a command of its own. */
	session->choose_multiplexer(offered.last());
	QCOMPARE(fakes.last()->restarts().last(),
	         bssh_mux_switch_command(offered.last(), false).join(QLatin1Char(' ')));
	QVERIFY(bssh_mux_switch_script(offered.last()).startsWith(QStringLiteral("ssh -t 'box' ")));
	session->relist_multiplexers();
	fakes.last()->simulate_side_output(sample_listing + "@@bssh-onward@@\nonward\tssh\x1f-t\x1f" "box\x1fsh -c x\n");
	QCOMPARE(fakes.last()->side_commands().last(), bssh_mux_onward_listing_command({ "box" }));
	fakes.last()->simulate_side_output("far\t1\t1\n@@bssh-screen@@\n");
	QVERIFY(session->pending_multiplexers().last().current);

	/* No ssh in front: one listing, as before. */
	session->decline_multiplexers();
}

/*
 * An ssh typed into the shell, which nothing announces but the title
 * (the holder, 2026-12-25: "when I ssh from the other machine to the next
 * it does not show its screen sessions"). The title's user@host changing
 * lists again; a change of directory does not. The hop's own agent socket
 * goes with the listing through it, which has no agent of its own.
 */
void session_registry_test::a_host_reached_by_ssh_is_listed_when_the_title_says_so() {
	QCOMPARE(bssh_mux_title_place(QStringLiteral("me@gate: ~/src")), QStringLiteral("me@gate"));
	QCOMPARE(bssh_mux_title_place(QStringLiteral("me@gate:~")), QStringLiteral("me@gate"));
	QVERIFY(bssh_mux_title_place(QStringLiteral("vim notes.txt")).isEmpty());
	QVERIFY(bssh_mux_title_place(QStringLiteral("mail to a@b: hi")).isEmpty());

	const QByteArray hop = sample_listing + "@@bssh-onward@@\nonward\tssh\x1f" "box\nagent\t/tmp/ssh-x/agent.7\n";
	QCOMPARE(bssh_mux_parse_agent(hop), QStringLiteral("/tmp/ssh-x/agent.7"));
	QVERIFY(bssh_mux_parse_agent(sample_listing).isEmpty());
	const QString with_agent = bssh_mux_onward_listing_command({ "box" }, QStringLiteral("/tmp/ssh-x/agent.7"));
	QVERIFY2(with_agent.indexOf(QStringLiteral("SSH_AUTH_SOCK=")) >= 0
	                 && with_agent.indexOf(QStringLiteral("SSH_AUTH_SOCK=")) < with_agent.indexOf(QStringLiteral("ssh -o"))
	                 && with_agent.contains(QStringLiteral("/tmp/ssh-x/agent.7")),
	         qPrintable(with_agent));
	QVERIFY(!bssh_mux_onward_listing_command({ "box" }).contains(QStringLiteral("SSH_AUTH_SOCK")));

	const offer_multiplexers_t offer;
	QList<bssh_fake_ssh_session *> fakes;
	const bssh_factory_reset_t factory_reset;
	bssh_ssh_session::set_factory([&fakes](QObject *parent) -> bssh_ssh_session * {
		fakes.append(new bssh_fake_ssh_session(parent));
		return fakes.last();
	});

	bssh_session_registry registry;
	bssh_session *session = registry.create(profile_for(QStringLiteral("hop"),
	                                                     QStringLiteral("gate.example")));
	QSignalSpy found(session, &bssh_session::multiplexers_found);
	session->connect_to_host();
	fakes.last()->simulate_key_auth_success();
	QCOMPARE(fakes.last()->side_commands().size(), 1);
	fakes.last()->simulate_side_output(sample_listing);
	QCOMPARE(found.count(), 1);

	/* The first title, while the connect's own listing is new, lists
	 * nothing more. */
	session->emulator()->feed(QByteArrayLiteral("\x1b]0;me@gate: ~\x07"));
	QTest::qWait(1800);
	QCOMPARE(fakes.last()->side_commands().size(), 1);

	/* Another directory there, once that listing is old: nothing. */
	QTest::qWait(3500);
	session->emulator()->feed(QByteArrayLiteral("\x1b]0;me@gate: /etc\x07"));
	QTest::qWait(1800);
	QCOMPARE(fakes.last()->side_commands().size(), 1);

	/* Another host, once that listing is old -- the first title another
	 * host's would be, where the first host's shell sets none: listed
	 * again, and through the hop with its agent. */
	session->emulator()->feed(QByteArrayLiteral("\x1b]0;me@box: ~\x07"));
	QTRY_COMPARE(fakes.last()->side_commands().size(), 2);
	fakes.last()->simulate_side_output(hop);
	QCOMPARE(fakes.last()->side_commands().size(), 3);
	QCOMPARE(fakes.last()->side_commands().last(),
	         bssh_mux_onward_listing_command({ "box" }, QStringLiteral("/tmp/ssh-x/agent.7")));
	fakes.last()->simulate_side_output("far\t1\t0\n@@bssh-screen@@\n");
	QCOMPARE(session->pending_multiplexers().last().name, QStringLiteral("far"));

	/* Back on the first host: listed again, and the far one is gone. */
	QTest::qWait(5100);
	session->emulator()->feed(QByteArrayLiteral("\x1b]0;me@gate: ~\x07"));
	QTRY_COMPARE(fakes.last()->side_commands().size(), 4);
	fakes.last()->simulate_side_output(sample_listing);
	QCOMPARE(session->pending_multiplexers().size(), bssh_mux_parse(sample_listing).size());
}

/*
 * The session a tab was attached to outlives the app: Android ends it
 * unasked, and the next start gave a plain shell on the first host (the
 * holder, 2026-12-25). Kept as a line with the layout; a tab given it back
 * attaches there at its connect, one host on as well.
 */
void session_registry_test::the_attached_session_is_kept_for_the_next_start() {
	bssh_mux_session_t far;
	far.kind = bssh_mux_session_t::SCREEN;
	far.name = QStringLiteral("4242.work");
	far.via = QStringList({ "-p", "2222", "box" });
	far.host = QStringLiteral("box");
	bssh_mux_session_t back;
	QVERIFY(bssh_mux_from_saved(bssh_mux_saved(far), &back));
	QVERIFY(back == far);
	QCOMPARE(back.host, far.host);
	QVERIFY(!bssh_mux_from_saved(QStringLiteral("{\"kind\":\"zellij\",\"name\":\"x\"}"), &back));
	QVERIFY(!bssh_mux_from_saved(QStringLiteral("not json"), &back));
	QVERIFY(bssh_mux_saved(bssh_mux_session_t()).isEmpty());

	const offer_multiplexers_t offer;
	QList<bssh_fake_ssh_session *> fakes;
	const bssh_factory_reset_t factory_reset;
	bssh_ssh_session::set_factory([&fakes](QObject *parent) -> bssh_ssh_session * {
		fakes.append(new bssh_fake_ssh_session(parent));
		return fakes.last();
	});

	bssh_session_registry registry;
	bssh_session *before = registry.create(profile_for(QStringLiteral("hop"), QStringLiteral("gate.example")));
	QVERIFY(before->saved_multiplexer().isEmpty());
	QSignalSpy changed(&registry, &bssh_session_registry::changed);
	before->connect_to_host();
	fakes.last()->simulate_key_auth_success();
	changed.clear();
	before->choose_multiplexer(far);
	QVERIFY(changed.count() >= 1);
	const QString saved = before->saved_multiplexer();
	QVERIFY(!saved.isEmpty());

	bssh_session *after = registry.create(profile_for(QStringLiteral("hop"), QStringLiteral("gate.example")));
	after->restore_multiplexer(saved);
	after->connect_to_host();
	fakes.last()->simulate_key_auth_success();
	QCOMPARE(fakes.last()->command(), bssh_mux_switch_command(far, false));
	QCOMPARE(after->saved_multiplexer(), saved);
}

/* The Terminals picker names a session one host on with its host. */
void session_registry_test::the_terminals_list_names_a_host_one_on() {
	const offer_multiplexers_t offer;
	const bssh_factory_reset_t factory_reset;
	bssh_fake_ssh_session *fake = nullptr;
	bssh_ssh_session::set_factory([&fake](QObject *parent) -> bssh_ssh_session * {
		fake = new bssh_fake_ssh_session(parent);
		return fake;
	});
	const auto unset = qScopeGuard([] { bssh_ssh_session::set_factory(nullptr); });

	bssh_main_window window;
	window.resize(900, 600);
	window.show();
	bssh_session *session = window.registry()->create(profile_for(QStringLiteral("hop"),
	                                                               QStringLiteral("gate.example")));
	window.adopt_session(session);
	session->connect_to_host();
	QVERIFY(fake);
	fake->simulate_key_auth_success();
	const QByteArray near = sample_listing + "@@bssh-onward@@\nonward\tssh\x1f" "box\n";
	const QByteArray far = "far\t1\t0\n@@bssh-screen@@\n";
	fake->simulate_side_output(near);
	fake->simulate_side_output(far);
	QTRY_COMPARE(session->pending_multiplexers().size(), 5);

	window.set_terminals_panel_shown(true);
	fake->simulate_side_output(near);
	fake->simulate_side_output(far);
	QListWidget *rows = window.terminals_panel()->list();
	QStringList texts;
	for (int i = 0; i < rows->count(); ++i) texts << rows->item(i)->text();
	QVERIFY2(texts.contains(QStringLiteral("far  (1 window)  on box")), qPrintable(texts.join(QLatin1Char('|'))));
	QVERIFY2(texts.contains(QStringLiteral("work  (3 windows)")), qPrintable(texts.join(QLatin1Char('|'))));
}

/* OSC 9;4 in front of the tab's title, and a change says the title changed. */
void session_registry_test::a_programs_progress_is_on_its_tab() {
	bssh_profile_t profile;
	profile.name = QStringLiteral("build");
	profile.host = QStringLiteral("example.invalid");
	bssh_session session(profile);
	QSignalSpy changed(&session, &bssh_session::title_changed);

	QCOMPARE(session.tab_title(), QStringLiteral("build"));
	session.emulator()->feed(QByteArrayLiteral("\x1b]9;4;1;45\x07"));
	QCOMPARE(session.tab_title(), QStringLiteral("45% build"));
	QCOMPARE(session.title(), QStringLiteral("build"));
	QCOMPARE(changed.count(), 1);
	session.emulator()->feed(QByteArrayLiteral("\x1b]9;4;3\x07"));
	QCOMPARE(session.tab_title(), QStringLiteral("busy build"));
	session.emulator()->feed(QByteArrayLiteral("\x1b]9;4;0\x07"));
	QCOMPARE(session.tab_title(), QStringLiteral("build"));
}

/*
 * kitty's OSC 99 end to end through a session, as kitty and foot answer
 * it (the holder, 2026-12-15): buttons, urgency and the session's title
 * shown; a button pressed and a close reported back to the program where
 * it asked (a=report, c=1); which are still up answered; and one closed
 * by its id taken down. The platform forced, so no desktop is asked.
 */
void session_registry_test::a_kitty_notification_answers_its_program() {
	bssh_fake_ssh_session *fake = nullptr;
	bssh_ssh_session::set_factory([&fake](QObject *parent) -> bssh_ssh_session * {
		fake = new bssh_fake_ssh_session(parent);
		return fake;
	});
	bssh_platform::force_rich_notifications(7);
	const auto restore = qScopeGuard([] {
		bssh_platform::force_rich_notifications(0);
		bssh_ssh_session::set_factory(nullptr);
	});

	bssh_profile_t profile;
	profile.host = QStringLiteral("build.example.com");
	bssh_session session(profile);
	session.connect_to_host();
	QVERIFY(fake);
	fake->simulate_key_auth_success();

	fake->emit_chunk("\x1b]99;i=job:a=report:c=1:u=2:d=0;Build done\x1b\\");
	fake->emit_chunk("\x1b]99;i=job:p=buttons;Open\xe2\x80\xa8" "Dismiss\x1b\\");
	const bssh_rich_notification_t shown = bssh_platform::last_forced_notification();
	QVERIFY2(shown.title.endsWith(QStringLiteral("Build done")), qPrintable(shown.title));
	QCOMPARE(shown.buttons, QStringList({ QStringLiteral("Open"), QStringLiteral("Dismiss") }));
	QCOMPARE(shown.urgency, 2);

	fake->clear_written();
	emit bssh_platform::instance()->notification_activated(7, 2);
	QCOMPARE(fake->written(), QByteArrayLiteral("\x1b]99;i=job;2\x1b\\"));

	fake->clear_written();
	fake->emit_chunk("\x1b]99;i=ask:p=alive;\x1b\\");
	QCOMPARE(fake->written(), QByteArrayLiteral("\x1b]99;i=ask:p=alive;job\x1b\\"));

	fake->emit_chunk("\x1b]99;i=job:p=close;\x1b\\");
	QCOMPARE(bssh_platform::forced_closes(), QList<quint32>({ 7 }));

	fake->clear_written();
	emit bssh_platform::instance()->notification_closed(7);
	QCOMPARE(fake->written(), QByteArrayLiteral("\x1b]99;i=job:p=close;\x1b\\"));

	/* Another session's handle is not this one's to answer. */
	fake->clear_written();
	emit bssh_platform::instance()->notification_activated(8, 0);
	QCOMPARE(fake->written(), QByteArray());
}

/*
 * Several at once: the first at once, and the last once the gap between
 * them has passed -- a job's "Done" after its "Building", under one id --
 * which a program waiting for an answer depends on.
 */
void session_registry_test::the_last_of_several_kitty_notifications_is_shown() {
	bssh_fake_ssh_session *fake = nullptr;
	bssh_ssh_session::set_factory([&fake](QObject *parent) -> bssh_ssh_session * {
		fake = new bssh_fake_ssh_session(parent);
		return fake;
	});
	bssh_platform::force_rich_notifications(5);
	const auto restore = qScopeGuard([] {
		bssh_platform::force_rich_notifications(0);
		bssh_ssh_session::set_factory(nullptr);
	});
	bssh_profile_t profile;
	profile.host = QStringLiteral("build.example.com");
	bssh_session session(profile);
	session.connect_to_host();
	QVERIFY(fake);
	fake->simulate_key_auth_success();

	const auto shown = [] { return bssh_platform::last_forced_notification().title.section(QStringLiteral(" -- "), -1); };
	fake->emit_chunk("\x1b]99;i=job;Building\x1b\\");
	QCOMPARE(shown(), QStringLiteral("Building"));
	fake->emit_chunk("\x1b]99;i=job;Linking\x1b\\\x1b]99;i=job;Done\x1b\\");
	QCOMPARE(shown(), QStringLiteral("Building"));
	QTRY_COMPARE_WITH_TIMEOUT(shown(), QStringLiteral("Done"), 5000);
	/* Updated, so the first of that id was taken down. */
	QCOMPARE(bssh_platform::forced_closes(), QList<quint32>({ 5 }));

	/* Closed by its program before it was shown, it never is. */
	fake->emit_chunk("\x1b]99;i=gone;Never\x1b\\\x1b]99;i=gone:p=close;\x1b\\");
	QTest::qWait(3200);
	QCOMPARE(shown(), QStringLiteral("Done"));
}

/*
 * A host's leave to set the clipboard reaches what its terminal says of
 * itself: 52 in the primary device attributes, which Neovim reads before it
 * copies through OSC 52. And is taken back with the leave.
 */
void session_registry_test::a_trusted_hosts_programs_are_told_they_may_copy() {
	bssh_fake_ssh_session *fake = nullptr;
	bssh_ssh_session::set_factory([&fake](QObject *parent) -> bssh_ssh_session * {
		fake = new bssh_fake_ssh_session(parent);
		return fake;
	});
	const auto restore = qScopeGuard([] { bssh_ssh_session::set_factory(nullptr); });
	bssh_profile_t profile;
	profile.host = QStringLiteral("edit.example.com");
	bssh_session session(profile);
	session.connect_to_host();
	QVERIFY(fake);
	fake->simulate_key_auth_success();

	for (const bool allowed : { true, false }) {
		QJsonObject settings = session.settings();
		settings.insert(QStringLiteral("allow_clipboard_write"), allowed);
		session.set_settings(settings);
		fake->clear_written();
		fake->emit_chunk("\x1b[c");
		QVERIFY2(fake->written().startsWith("\x1b[?1;2"), fake->written().toHex().constData());
		QCOMPARE(fake->written().contains(";52c"), allowed);
	}
}

/*
 * Output faster than a screen shows it is taken a frame's worth at a time
 * (bssh_session::gather), since each piece taken is a paint. What comes out
 * of the quiet is taken at once, nothing is lost or reordered, and what the
 * transport says next finds the bytes before it taken.
 */
void session_registry_test::a_flood_of_output_is_taken_a_frame_at_a_time() {
	bssh_fake_ssh_session *fake = nullptr;
	bssh_ssh_session::set_factory([&fake](QObject *parent) -> bssh_ssh_session * {
		fake = new bssh_fake_ssh_session(parent);
		return fake;
	});
	const auto restore = qScopeGuard([] { bssh_ssh_session::set_factory(nullptr); });
	bssh_profile_t profile;
	profile.host = QStringLiteral("flood.example.com");
	bssh_session session(profile);
	session.connect_to_host();
	QVERIFY(fake);
	fake->simulate_key_auth_success();
	QTest::qWait(150);

	/* A key's echo, and the redraw it brings, however long: at once. */
	fake->emit_chunk("e");
	QVERIFY(session.emulator()->screen().to_text().contains(QLatin1Char('e')));
	QTest::qWait(150);
	fake->emit_chunk("\x1b[H" + QByteArray(9000, '.') + "redrawn");
	QVERIFY(session.emulator()->screen().to_text().contains(QStringLiteral("redrawn")));
	QTest::qWait(150);

	/* Four hundred reads of a pty, as fast as they come. */
	QSignalSpy taken(session.emulator(), &bssh_emulator::damaged);
	int line = 0;
	for (int read = 0; read < 400; ++read) {
		QByteArray bytes;
		while (bytes.size() < 4000) bytes += "line " + QByteArray::number(++line) + "\r\n";
		fake->emit_chunk(bytes);
	}
	QVERIFY2(taken.count() < 100, qPrintable(QString::number(taken.count())));
	const QString last = QStringLiteral("line %1").arg(line);
	QTRY_VERIFY(session.emulator()->screen().to_text().contains(last));
	const bssh_scrollback &history = session.emulator()->scrollback();
	QString before;
	for (const bssh_cell_t &cell : history.line(history.count() - 1)) before += QChar(char16_t(cell.ch));
	const int rows = session.emulator()->screen().rows();
	QCOMPARE(before.trimmed(), QStringLiteral("line %1").arg(line - rows + 1));

	/* And the end of it, before the shell's exit is acted on. */
	fake->emit_chunk(QByteArray(8000, 'x') + "\r\n");
	fake->emit_chunk("the last words");
	emit fake->shell_exited(0);
	QVERIFY(session.emulator()->screen().to_text().contains(QStringLiteral("the last words")));
}

/*
 * The commands a host is sent to take beerssh-session (sec 5.6), run by the
 * shell here in a home of their own: the directory made, the copy run once
 * and given its name, nothing left beside it; one that does not run refused
 * in its own words; and no path from a host that could end the quoting.
 */
void session_registry_test::the_session_helpers_commands_do_what_they_say() {
#ifdef Q_OS_WIN
	QSKIP("no sh to run them");
#else
	QTemporaryDir home;
	QVERIFY(home.isValid());
	const auto run = [&home](const QString &command) {
		QProcess process;
		QProcessEnvironment environment = QProcessEnvironment::systemEnvironment();
		environment.insert(QStringLiteral("HOME"), home.path());
		process.setProcessEnvironment(environment);
		process.start(QStringLiteral("/bin/sh"), { QStringLiteral("-c"), command });
		process.waitForFinished(10000);
		return process.readAllStandardOutput();
	};
	const auto copy_in = [](const QString &incoming, const QByteArray &program) {
		QFile file(incoming + QStringLiteral("/beerssh-session"));
		return file.open(QIODevice::WriteOnly) && file.write(program) == program.size();
	};
	const QString kept = home.path() + QStringLiteral("/.local/share/beerssh");

	const bssh_helper_host_t host = bssh_session_helper_ask_answer("a login file's words\n" + run(bssh_session_helper_ask_command()));
	QVERIFY(host.ready());
	QCOMPARE(host.system, QSysInfo::kernelType() == QLatin1String("linux") ? QStringLiteral("Linux") : host.system);
	QVERIFY(host.incoming.startsWith(kept + QStringLiteral("/new.")));
	QVERIFY(copy_in(host.incoming, "#!/bin/sh\necho 'beerssh-session 1'\n"));
	const bssh_helper_placed_t placed = bssh_session_helper_place_answer(run(bssh_session_helper_place_command(host.incoming)));
	QCOMPARE(placed.path, kept + QStringLiteral("/beerssh-session"));
	QCOMPARE(run(bssh_session_helper_quoted(placed.path) + QStringLiteral(" version")), QByteArray("beerssh-session 1\n"));
	QCOMPARE(QDir(kept).entryList(QDir::AllEntries | QDir::NoDotAndDotDot), QStringList { QStringLiteral("beerssh-session") });

	/* One that does not run there leaves the one that does alone. */
	const bssh_helper_host_t again = bssh_session_helper_ask_answer(run(bssh_session_helper_ask_command()));
	QVERIFY(copy_in(again.incoming, "#!/bin/sh\necho no such luck >&2\nexit 1\n"));
	const bssh_helper_placed_t refused = bssh_session_helper_place_answer(run(bssh_session_helper_place_command(again.incoming)));
	QVERIFY(refused.path.isEmpty());
	QCOMPARE(refused.why, QStringLiteral("no such luck"));
	QCOMPARE(run(bssh_session_helper_quoted(placed.path) + QStringLiteral(" version")), QByteArray("beerssh-session 1\n"));

	/* And one that never came. */
	const bssh_helper_host_t third = bssh_session_helper_ask_answer(run(bssh_session_helper_ask_command()));
	run(bssh_session_helper_drop_command(third.incoming));
	QCOMPARE(QDir(kept).entryList(QDir::AllEntries | QDir::NoDotAndDotDot), QStringList { QStringLiteral("beerssh-session") });

	for (const char *path : { "/home/u/$(touch x)", "/home/u/a'b", "/home/u/`id`", "/home/u/a\"b", "relative", "/a/../b", "/a\nb" }) {
		QVERIFY2(bssh_session_helper_quoted(QString::fromLatin1(path)).isEmpty(), path);
		QVERIFY2(bssh_session_helper_place_command(QString::fromLatin1(path)).isEmpty(), path);
		/* A newline ends the path there, and what is left of it is plain. */
		if (!strchr(path, '\n'))
			QVERIFY2(!bssh_session_helper_ask_answer(QByteArray("bssh-helper Linux x86_64\n") + path).ready(), path);
	}
	QVERIFY(bssh_session_helper_outdated("beerssh-session 1\n", QStringLiteral("1.02-017")));
	QVERIFY(bssh_session_helper_outdated("beerssh-session 1\nbuild 1.02-016\n", QStringLiteral("1.02-017")));
	QVERIFY(bssh_session_helper_outdated("beerssh-session 1\nbuild 1.02\n", QStringLiteral("1.02-001")));
	QVERIFY(!bssh_session_helper_outdated("beerssh-session 1\nbuild 1.02-017\n", QStringLiteral("1.02-017")));
	QVERIFY(!bssh_session_helper_outdated("beerssh-session 1\nbuild 1.10\n", QStringLiteral("1.02-017")));
#endif
}

/* Asked for, and then: copied, run, kept in the host's entry, and the next
 * connection's shell started by it. */
void session_registry_test::a_host_without_the_session_helper_is_given_one() {
	QTemporaryDir helpers;
	QVERIFY(QDir(helpers.path()).mkpath(QStringLiteral("x86_64")));
	const QString ours = helpers.filePath(QStringLiteral("x86_64/beerssh-session"));
	{
		QFile file(ours);
		QVERIFY(file.open(QIODevice::WriteOnly));
		file.write("the helper");
	}
	bssh_session_helper_set_directory(helpers.path());
	bssh_fake_ssh_session *fake = nullptr;
	bssh_ssh_session::set_factory([&fake](QObject *parent) -> bssh_ssh_session * {
		fake = new bssh_fake_ssh_session(parent);
		return fake;
	});
	const auto restore = qScopeGuard([] {
		bssh_ssh_session::set_factory(nullptr);
		bssh_session_helper_set_directory(QString());
	});
	bssh_profile_t profile;
	profile.host = QStringLiteral("plain.example.com");
	bssh_session session(profile);
	QSignalSpy answered(&session, &bssh_session::session_helper_placed);
	QVERIFY(!session.can_place_session_helper());
	session.connect_to_host();
	QVERIFY(fake);
	fake->simulate_key_auth_success();
	QVERIFY(!session.is_kept());
	QVERIFY(session.can_place_session_helper());

	/* Nothing is asked of the host, or sent, until somebody asks for it. */
	const int before = fake->side_commands().size();
	const int sent = fake->upload_count();
	QTest::qWait(50);
	QCOMPARE(fake->side_commands().size(), before);
	QCOMPARE(fake->upload_count(), sent);

	/* A machine this build has none for: said, and the directory given back. */
	session.install_session_helper();
	fake->simulate_side_output("bssh-helper Linux riscv64\n/home/u/.local/share/beerssh/new.a1\n");
	QCOMPARE(answered.count(), 1);
	QVERIFY(answered.at(0).at(0).toString().isEmpty());
	QVERIFY(answered.at(0).at(1).toString().contains(QStringLiteral("riscv64")));
	QVERIFY(fake->side_commands().last().contains(QStringLiteral("rmdir")));
	QCOMPARE(fake->upload_count(), sent);

	session.install_session_helper();
	fake->simulate_side_output("bssh-helper Linux x86_64\n/home/u/.local/share/beerssh/new.b2\n");
	QTRY_COMPARE(fake->upload_count(), sent + 1);
	QCOMPARE(fake->uploaded(), QStringList { ours });
	QCOMPARE(fake->uploaded_to(), QStringLiteral("/home/u/.local/share/beerssh/new.b2"));
	QTRY_VERIFY(fake->side_commands().last().contains(QStringLiteral("new.b2")));
	fake->simulate_side_output("bssh-helper at /home/u/.local/share/beerssh/beerssh-session\n");
	QCOMPARE(answered.count(), 2);
	QCOMPARE(answered.at(1).at(0).toString(), QStringLiteral("/home/u/.local/share/beerssh/beerssh-session"));
	QCOMPARE(session.profile().session_helper, QStringLiteral("/home/u/.local/share/beerssh/beerssh-session"));

	/* Kept with the host, as itself. */
	QTemporaryDir directory;
	bssh_profile_store store(directory.path());
	const int id = store.save(session.profile());
	QVERIFY(id > 0);
	QCOMPARE(bssh_profile_store(directory.path()).profile(id).session_helper, session.profile().session_helper);

	/* The next connection asks for it by that path, and starts the shell with it. */
	bssh_session next(session.profile());
	next.connect_to_host();
	fake->set_answers_probe(false);
	fake->simulate_key_auth_success();
	QCOMPARE(fake->side_commands().last(), QStringLiteral("'/home/u/.local/share/beerssh/beerssh-session' version"));
	fake->simulate_side_output("beerssh-session 1\nbuild 999.0\n");
	QVERIFY(next.is_kept());
	QVERIFY(fake->command().first().contains(QStringLiteral("/.local/share/beerssh/beerssh-session")));
	QVERIFY(!next.can_place_session_helper());
}

/* What the host runs is ours to keep up to date, and only where we put it. */
void session_registry_test::an_older_session_helper_of_ours_is_replaced() {
	const QString version = QCoreApplication::applicationVersion();
	QCoreApplication::setApplicationVersion(QStringLiteral("1.02-017"));
	bssh_fake_ssh_session *fake = nullptr;
	bssh_ssh_session::set_factory([&fake](QObject *parent) -> bssh_ssh_session * {
		fake = new bssh_fake_ssh_session(parent);
		fake->set_answers_probe(false);
		return fake;
	});
	const auto restore = qScopeGuard([version] {
		bssh_ssh_session::set_factory(nullptr);
		QCoreApplication::setApplicationVersion(version);
	});
	const auto asks = [&fake](const QString &helper, const QByteArray &build, bool expected) {
		bssh_profile_t profile;
		profile.host = QStringLiteral("plain.example.com");
		profile.session_helper = helper;
		bssh_session session(profile);
		QSignalSpy answered(&session, &bssh_session::session_helper_placed);
		session.connect_to_host();
		fake->simulate_key_auth_success();
		fake->simulate_side_output("beerssh-session 1\n" + build);
		const auto is_asked = [&fake] { return fake->side_commands().last().contains(QStringLiteral("mktemp")); };
		/* Five seconds after the shell, and a busy machine's timers run late. */
		if (expected) (void)QTest::qWaitFor(is_asked, 30000);
		else QTest::qWait(5600);
		const bool asked = is_asked();
		if (asked) fake->simulate_side_output("nothing it knows\n");
		return asked && answered.isEmpty();
	};
	const QString ours = QStringLiteral("/home/u/.local/share/beerssh/beerssh-session");
	QVERIFY(asks(ours, "build 1.02-016\n", true));
	QVERIFY(!asks(ours, "build 1.02-017\n", false));
	QVERIFY(!asks(QString(), "build 1.02-016\n", false));
}

/*
 * Notifications from programs, as the setting says (the holder,
 * 2026-12-15, "post notifications but add options to deactivate"): their
 * own by default, where nothing is stored; plain shows the words and
 * nothing comes back; off shows none, OSC 99's or OSC 9's.
 */
void session_registry_test::program_notifications_follow_the_setting() {
	bssh_fake_ssh_session *fake = nullptr;
	bssh_ssh_session::set_factory([&fake](QObject *parent) -> bssh_ssh_session * {
		fake = new bssh_fake_ssh_session(parent);
		return fake;
	});
	bssh_platform::force_rich_notifications(9);
	const auto restore = qScopeGuard([] {
		bssh_platform::force_rich_notifications(0);
		bssh_ssh_session::set_factory(nullptr);
		bssh_app_settings().forget_program_notifications();
	});
	bssh_app_settings().forget_program_notifications();
	QVERIFY(!bssh_app_settings().program_notifications_chosen());
	QCOMPARE(bssh_app_settings().program_notifications(), bssh_app_settings::PROGRAM_NOTIFICATIONS_OWN);

	QSignalSpy notified(bssh_platform::instance(), &bssh_platform::notified);
	const auto ask = [&fake](const QByteArray &title) {
		bssh_profile_t profile;
		profile.host = QStringLiteral("jobs.example.com");
		auto *session = new bssh_session(profile);
		session->connect_to_host();
		fake->simulate_key_auth_success();
		fake->emit_chunk("\x1b]99;i=t:a=report;" + title + "\x1b\\");
		return session;
	};

	QScopedPointer<bssh_session> own(ask("own"));
	QVERIFY(bssh_platform::last_forced_notification().title.endsWith(QStringLiteral("own")));
	QCOMPARE(notified.count(), 1);

	bssh_platform::force_rich_notifications(9);
	bssh_app_settings().set_program_notifications(bssh_app_settings::PROGRAM_NOTIFICATIONS_PLAIN);
	QScopedPointer<bssh_session> plain(ask("plain"));
	QCOMPARE(notified.count(), 2);
	QVERIFY(bssh_platform::last_forced_notification().title.isEmpty());
	fake->clear_written();
	fake->emit_chunk("\x1b]99;i=q:p=?;\x1b\\");
	QVERIFY2(fake->written().contains("p=title,body,?") && !fake->written().contains("buttons"),
	         fake->written().constData());

	bssh_app_settings().set_program_notifications(bssh_app_settings::PROGRAM_NOTIFICATIONS_OFF);
	QScopedPointer<bssh_session> off(ask("off"));
	QCOMPARE(notified.count(), 2);
}

/*
 * `--load bastion -e htop -T Load`, and then the host edited: a window puts
 * the host's row on each of its sessions again, which took the command, the
 * title and --hold away, and the next reconnect ran a plain shell.
 */
void session_registry_test::a_host_edited_keeps_what_its_session_was_launched_with() {
	bssh_profile_t row;
	row.id = 7;
	row.name = QStringLiteral("bastion");
	row.host = QStringLiteral("old.example");
	bssh_profile_t launched = row;
	launched.command = QStringList{ QStringLiteral("htop") };
	launched.hold = true;
	bssh_session plain(launched);
	launched.name = QStringLiteral("Load");
	launched.name_given = true;
	bssh_session titled(launched);

	row.name = QStringLiteral("gate");
	row.host = QStringLiteral("new.example");
	for (bssh_session *each : { &plain, &titled }) {
		each->set_profile(row);
		QCOMPARE(each->profile().host, QStringLiteral("new.example"));
		QCOMPARE(each->profile().command, launched.command);
		QVERIFY(each->profile().hold);
	}
	QCOMPARE(plain.profile().name, QStringLiteral("gate"));
	QCOMPARE(titled.profile().name, QStringLiteral("Load"));
}
