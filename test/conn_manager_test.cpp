#include <QSet>
#include <QSignalSpy>
#include <QtTest>

#include "conn_manager_test.h"
#include "fake_ssh_session.h"
#include "model/conn_manager.h"
#include "model/session.h"
#include "term/emulator.h"

static bssh_profile_t host(const QString &name) {
	bssh_profile_t profile;
	profile.name = name;
	profile.host = name + QStringLiteral(".example");
	return profile;
}

void conn_manager_test::backoff_grows_and_then_stops_growing() {
	/*
	 * 25 is the midpoint of the jitter input: the spread is
	 * (random % 51) - 25, so 25 maps to zero and the nominal schedule is
	 * what gets asserted here.
	 */
	const int no_jitter = 25;

	QCOMPARE(bssh_conn_manager::backoff_delay_ms(1, no_jitter),
	          bssh_conn_manager::base_delay_ms());
	QCOMPARE(bssh_conn_manager::backoff_delay_ms(2, no_jitter),
	          bssh_conn_manager::base_delay_ms() * 2);
	QCOMPARE(bssh_conn_manager::backoff_delay_ms(3, no_jitter),
	          bssh_conn_manager::base_delay_ms() * 4);

	/*
	 * Capped, and the cap has to hold at absurd attempt counts too: a
	 * session left retrying overnight must not shift its way into
	 * undefined behaviour or a delay measured in years.
	 */
	QCOMPARE(bssh_conn_manager::backoff_delay_ms(20, no_jitter),
	          bssh_conn_manager::max_delay_ms());
	QCOMPARE(bssh_conn_manager::backoff_delay_ms(4000, no_jitter),
	          bssh_conn_manager::max_delay_ms());

	/* Attempt 0 or negative is treated as the first attempt, not as 0ms. */
	QVERIFY(bssh_conn_manager::backoff_delay_ms(0, no_jitter) >= 100);
	QVERIFY(bssh_conn_manager::backoff_delay_ms(-5, no_jitter) >= 100);
}

void conn_manager_test::backoff_is_jittered_within_bounds() {
	const int nominal = bssh_conn_manager::base_delay_ms() * 4; /* attempt 3 */

	for (int random_percent = 0; random_percent < 100; ++random_percent) {
		const int delay = bssh_conn_manager::backoff_delay_ms(3, random_percent);

		/* Never zero, never wilder than a quarter either side. */
		QVERIFY(delay >= 100);
		QVERIFY(delay >= nominal * 3 / 4);
		QVERIFY(delay <= nominal * 5 / 4);
	}
}

void conn_manager_test::jitter_separates_sessions_dropped_together() {
	/*
	 * The storm sec 5.3 warns about: one network flap drops eight
	 * sessions, and an unjittered backoff reconnects all eight in the
	 * same millisecond. Different randomness must give different delays.
	 */
	QSet<int> delays;
	for (int i = 0; i < 8; ++i) {
		delays.insert(bssh_conn_manager::backoff_delay_ms(3, i * 12));
	}

	QVERIFY2(delays.size() > 1, "jitter collapsed: every session would retry at once");
}

void conn_manager_test::a_failing_reconnect_does_not_reset_its_own_backoff() {
	const bssh_factory_reset_t factory_reset;
	/*
	 * Sec 5.3's backoff, on the path a real outage takes.
	 *
	 * backoff_grows_and_then_stops_growing() measures the pure function
	 * and proves the CURVE is right. It cannot see whether the manager
	 * ever walks up it, and the manager did not: on_session_state_changed
	 * resets the attempt count whenever the session is_live(), and
	 * is_live() is "not DISCONNECTED and not FAILED" -- true of RESOLVING,
	 * CONNECTING and AUTHENTICATING, which is exactly what a reconnect
	 * attempt passes through on its way to failing.
	 *
	 * So every attempt reset the counter that was measuring it. The delay
	 * never left its first step and BSSH_MAX_ATTEMPTS was unreachable, so
	 * gave_up() could not fire. Against a host that is simply not there
	 * the app dials once a second for as long as it is left running,
	 * which on a phone is the radio kept awake all night -- the storm
	 * sec 5.3 exists to prevent rather than a variation on it.
	 *
	 * A REAL TRANSPORT is what makes this visible, and its absence is why
	 * the first version of this test could not fail: with none, the
	 * session reports DISCONNECTED throughout, is_live() is never true,
	 * and the reset under test is never reached at all.
	 */
	bssh_fake_ssh_session *fake = nullptr;
	bssh_ssh_session::set_factory([&fake](QObject *parent) -> bssh_ssh_session * {
		fake = new bssh_fake_ssh_session(parent);
		return fake;
	});

	bssh_session session(host(QStringLiteral("unreachable")));
	bssh_conn_manager manager(&session);
	session.connect_to_host();
	QVERIFY(fake != nullptr);

	QSignalSpy scheduled(&manager, &bssh_conn_manager::reconnect_scheduled);
	QSignalSpy started(&manager, &bssh_conn_manager::reconnect_started);

	/* Up, then dropped. */
	fake->simulate_key_auth_success();
	fake->simulate_connection_lost();
	QCOMPARE(scheduled.count(), 1);
	QCOMPARE(scheduled.at(0).at(1).toInt(), 1);

	/*
	 * Let the manager's own timer fire rather than invoking the slot: the
	 * timer is single-shot and stops itself when it fires, which is the
	 * state schedule_reconnect() needs in order to schedule again.
	 * Driving the slot by hand leaves the timer armed and the next
	 * schedule silently declines.
	 */
	QVERIFY2(started.wait(5000), "the scheduled reconnect never ran");

	/* The attempt walks RESOLVING/CONNECTING/AUTHENTICATING, then fails. */
	fake->simulate_connection_lost();

	QCOMPARE(scheduled.count(), 2);
	QVERIFY2(scheduled.at(1).at(1).toInt() == 2,
	          "the second failure has to be attempt two -- a reconnect that "
	          "resets the counter measuring it never backs off at all");

	bssh_ssh_session::set_factory(nullptr);
}

void conn_manager_test::a_dial_is_under_way_from_the_moment_it_is_asked_for() {
	/*
	 * The real transport: its worker's word that it is connecting comes by
	 * this thread's event loop, and whatever asks before then has to be told
	 * all the same. Nothing listens on port 1 here.
	 */
	const bssh_factory_reset_t factory_reset;
	bssh_session session(bssh_profile_t::from_target(QStringLiteral("nobody@127.0.0.1:1")));
	bssh_conn_manager manager(&session);
	QSignalSpy scheduled(&manager, &bssh_conn_manager::reconnect_scheduled);

	session.connect_to_host();
	QVERIFY(session.is_live());
	manager.note_network_changed();
	QCOMPARE(scheduled.count(), 0);

	/* And it ends as it did. */
	QTRY_COMPARE_WITH_TIMEOUT(session.state(), bssh_ssh_session::FAILED, 10000);
}

void conn_manager_test::a_retry_due_on_a_live_session_does_not_dial_again() {
	const bssh_factory_reset_t factory_reset;
	int dialled = 0;
	bssh_fake_ssh_session *fake = nullptr;
	bssh_ssh_session::set_factory([&](QObject *parent) -> bssh_ssh_session * {
		++dialled;
		fake = new bssh_fake_ssh_session(parent);
		return fake;
	});

	bssh_session session(host(QStringLiteral("cold")));
	bssh_conn_manager manager(&session);
	session.connect_to_host();
	fake->simulate_key_auth_success();
	fake->simulate_connection_lost();
	QCOMPARE(dialled, 1);

	/*
	 * A retry is armed, and a connection gets going before it is due: the
	 * cold start's order, a network event ahead of the first dial, with the
	 * same result. Left to the timer, it dialled a second one beside it.
	 */
	session.reconnect();
	QCOMPARE(dialled, 2);
	QVERIFY(session.is_live());

	QSignalSpy started(&manager, &bssh_conn_manager::reconnect_started);
	QVERIFY(!started.wait(2500));
	QCOMPARE(dialled, 2);
	QVERIFY(!manager.is_reconnecting());

	bssh_ssh_session::set_factory(nullptr);
}

void conn_manager_test::giving_up_still_waits_for_the_network() {
	const bssh_factory_reset_t factory_reset;
	bssh_fake_ssh_session *fake = nullptr;
	bssh_ssh_session::set_factory([&fake](QObject *parent) -> bssh_ssh_session * {
		fake = new bssh_fake_ssh_session(parent);
		return fake;
	});

	bssh_session session(host(QStringLiteral("away")));
	bssh_conn_manager manager(&session);
	manager.set_max_attempts(1);
	session.connect_to_host();
	fake->simulate_key_auth_success();

	QSignalSpy started(&manager, &bssh_conn_manager::reconnect_started);
	QSignalSpy gave_up(&manager, &bssh_conn_manager::gave_up);
	fake->simulate_connection_lost();
	QVERIFY(!manager.is_waiting_for_network());
	QVERIFY(started.wait(5000));
	fake->simulate_connection_lost();
	QCOMPARE(gave_up.count(), 1);

	/* Dialling no more, and what holds the process for the next network. */
	QVERIFY(!manager.is_reconnecting());
	QVERIFY(manager.is_waiting_for_network());

	manager.note_network_changed();
	QVERIFY(!manager.is_waiting_for_network());
	QVERIFY(manager.is_reconnecting());
	QVERIFY(started.wait(5000));
	fake->simulate_key_auth_success();
	QVERIFY(!manager.is_waiting_for_network());

	/* Given up again, and closed by the user: nothing left to wait for. */
	fake->simulate_connection_lost();
	QVERIFY(started.wait(5000));
	fake->simulate_connection_lost();
	QVERIFY(manager.is_waiting_for_network());
	manager.note_user_disconnect();
	QVERIFY(!manager.is_waiting_for_network());

	bssh_ssh_session::set_factory(nullptr);
}

void conn_manager_test::a_network_flap_staggers_the_sessions_rather_than_dialling_them() {
	const bssh_factory_reset_t factory_reset;
	/*
	 * The storm the test above is NAMED for, by the route that actually
	 * causes one. That test measures backoff_delay_ms and proves the
	 * jitter separates eight sessions -- on the backoff path. A network
	 * flap does not take the backoff path: note_network_changed called
	 * attempt_reconnect() directly, with no delay and no jitter, and
	 * every manager in the registry hangs off the one platform signal.
	 * So the eight reconnected in the same millisecond by the single
	 * route sec 5.3 singles out by name.
	 *
	 * A test can name the hazard and still cover only the path that was
	 * already safe. This asserts on the manager rather than on the pure
	 * function, which is the difference.
	 */
	/*
	 * Connected first, as a real drop is: a network change dials only a
	 * session something asked to connect (sec 8.4's restored tabs).
	 */
	bssh_fake_ssh_session *fake = nullptr;
	bssh_ssh_session::set_factory([&fake](QObject *parent) -> bssh_ssh_session * {
		fake = new bssh_fake_ssh_session(parent);
		return fake;
	});

	bssh_session session(host(QStringLiteral("flapping")));
	bssh_conn_manager manager(&session);

	QSignalSpy scheduled(&manager, &bssh_conn_manager::reconnect_scheduled);
	QSignalSpy started(&manager, &bssh_conn_manager::reconnect_started);

	session.connect_to_host();
	fake->simulate_connection_lost();
	QCOMPARE(scheduled.count(), 1);

	manager.note_network_changed();

	/* Nothing was dialled synchronously. */
	QCOMPARE(started.count(), 0);

	/* It was scheduled instead, with a delay to be staggered by. */
	QCOMPARE(scheduled.count(), 2);
	QVERIFY2(scheduled.at(1).at(0).toInt() > 0,
	          "a network flap scheduled a reconnect with no delay to stagger");

	/*
	 * And promptly: the point of noticing the network at all is not to
	 * sit out a delay computed for a network that has gone, so the reset
	 * must put this back near the base second rather than leaving it at
	 * whatever the last outage had climbed to.
	 */
	QVERIFY2(scheduled.at(1).at(0).toInt() < 4 * bssh_conn_manager::base_delay_ms(),
	          qPrintable(QStringLiteral("a flap waits %1ms")
	                             .arg(scheduled.at(1).at(0).toInt())));

	/*
	 * Eight sessions flapping together do not all come back at the same
	 * instant -- which is the requirement itself, measured through the
	 * manager.
	 */
	QSet<int> delays;
	for (int i = 0; i < 8; ++i) {
		bssh_session dropped(host(QStringLiteral("host%1").arg(i)));
		bssh_conn_manager one(&dropped);
		QSignalSpy spy(&one, &bssh_conn_manager::reconnect_scheduled);

		dropped.connect_to_host();
		fake->simulate_connection_lost();
		one.note_network_changed();

		QVERIFY(spy.count() >= 1);
		delays.insert(spy.last().at(0).toInt());
	}

	QVERIFY2(delays.size() > 1, "every session would come back in the same millisecond");

	bssh_ssh_session::set_factory(nullptr);
}

void conn_manager_test::an_exited_shell_is_not_reopened() {
	bssh_session session(host(QStringLiteral("exiting")));
	bssh_conn_manager manager(&session);

	QSignalSpy scheduled(&manager, &bssh_conn_manager::reconnect_scheduled);

	/*
	 * The regression. Typing `exit` at the prompt ends the remote shell,
	 * and reconnecting reopens the shell that was just left -- which,
	 * reported from a real session, looked like "when I exit it keeps
	 * restarting the terminal".
	 *
	 * The transport knew this was a clean end and kept it to itself; the
	 * manager saw only a session that was no longer live.
	 */
	session.note_remote_exit(0);

	QVERIFY(session.exited_cleanly());
	QCOMPARE(session.exit_status(), 0);
	QCOMPARE(scheduled.count(), 0);
	QVERIFY(!manager.is_reconnecting());

	/* Nor does a network change make it worth reopening. */
	manager.note_network_changed();
	QCOMPARE(scheduled.count(), 0);

	/* A non-zero status is still an exit, not a failure to retry. */
	bssh_session failed_shell(host(QStringLiteral("failing")));
	bssh_conn_manager other(&failed_shell);
	QSignalSpy other_scheduled(&other, &bssh_conn_manager::reconnect_scheduled);

	failed_shell.note_remote_exit(130);
	QCOMPARE(failed_shell.exit_status(), 130);
	QCOMPARE(other_scheduled.count(), 0);
}

void conn_manager_test::a_dropped_connection_is_still_retried() {
	bssh_session session(host(QStringLiteral("dropping")));
	bssh_conn_manager manager(&session);

	QSignalSpy scheduled(&manager, &bssh_conn_manager::reconnect_scheduled);

	/*
	 * The other half of the same distinction, and the reason the fix is
	 * not simply "never reconnect": a connection that dropped underneath
	 * a live shell is exactly what auto-reconnect exists for.
	 */
	session.note_connection_lost();

	QVERIFY(!session.exited_cleanly());
	QCOMPARE(scheduled.count(), 1);
	QVERIFY(manager.is_reconnecting());
}

void conn_manager_test::a_user_disconnect_is_not_retried() {
	bssh_session session(host(QStringLiteral("a")));
	bssh_conn_manager manager(&session);

	QSignalSpy scheduled(&manager, &bssh_conn_manager::reconnect_scheduled);

	/*
	 * Retrying a connection someone just closed is the most irritating
	 * bug available in this area, and the state that prevents it has to
	 * survive the disconnect that follows it.
	 */
	manager.note_user_disconnect();
	session.disconnect_from_host();

	QCOMPARE(scheduled.count(), 0);
	QVERIFY(!manager.is_reconnecting());

	/* A network change must not resurrect it either. */
	manager.note_network_changed();
	QCOMPARE(scheduled.count(), 0);
}

void conn_manager_test::a_user_disconnect_is_not_retried_when_nobody_calls_the_setter() {
	const bssh_factory_reset_t factory_reset;
	/*
	 * PRODUCTION'S WIRING, which is the difference between this and the
	 * test above it.
	 *
	 * That one calls note_user_disconnect() itself and then asserts the
	 * manager stays quiet, so it proves the flag works when it is set and
	 * says nothing about whether anything sets it -- `evidence.md`'s "a
	 * test that calls the helper it is verifying cannot see a wrong
	 * caller". note_user_disconnect() had no caller anywhere in src/.
	 *
	 * A REAL TRANSPORT, because the first version of this test had none
	 * and passed while proving nothing: with no transport
	 * disconnect_from_host() changes no state, state_changed never fires,
	 * and on_session_state_changed -- the code under test -- never runs
	 * at all. It was a vacuous pass of exactly the kind sec 12.3 keeps
	 * finding, written while looking for one.
	 */
	bssh_fake_ssh_session *fake = nullptr;
	bssh_ssh_session::set_factory([&fake](QObject *parent) -> bssh_ssh_session * {
		fake = new bssh_fake_ssh_session(parent);
		return fake;
	});

	bssh_session session(host(QStringLiteral("cancelled")));
	bssh_conn_manager manager(&session);
	session.connect_to_host();
	QVERIFY(fake);

	QSignalSpy scheduled(&manager, &bssh_conn_manager::reconnect_scheduled);

	/*
	 * What cancelling the password prompt does: main_window's
	 * ask_for_password() calls exactly this when the dialog is not
	 * accepted. Reported from the phone as a session that says
	 * "disconnected -- reconnecting..." after the prompt was dismissed.
	 */
	session.disconnect_from_host();

	QCOMPARE(scheduled.count(), 0);
	QVERIFY(!manager.is_reconnecting());

	bssh_ssh_session::set_factory(nullptr);
}

void conn_manager_test::auto_reconnect_can_be_switched_off() {
	bssh_session session(host(QStringLiteral("b")));
	bssh_conn_manager manager(&session);

	QVERIFY(manager.auto_reconnect());

	manager.set_auto_reconnect(false);
	QVERIFY(!manager.auto_reconnect());

	QSignalSpy scheduled(&manager, &bssh_conn_manager::reconnect_scheduled);
	manager.note_network_changed();

	QCOMPARE(scheduled.count(), 0);
	QVERIFY(!manager.is_reconnecting());
}

void conn_manager_test::a_refused_password_is_never_offered_again() {
	const bssh_factory_reset_t factory_reset;
	bssh_fake_ssh_session *fake = nullptr;
	bssh_ssh_session::set_factory([&fake](QObject *parent) -> bssh_ssh_session * {
		fake = new bssh_fake_ssh_session(parent);
		fake->set_accepted_password(QStringLiteral("right"));
		return fake;
	});

	bssh_session session(host(QStringLiteral("guarded")));
	QSignalSpy asked(&session, &bssh_session::needs_password);
	session.connect_to_host();
	QVERIFY(fake);
	fake->simulate_password_required();
	QCOMPARE(asked.count(), 1);

	session.supply_password(QStringLiteral("wrong"));
	QCOMPARE(asked.count(), 2);
	QVERIFY(session.password_refused());
	QVERIFY(session.was_refused(QStringLiteral("wrong")));
	QVERIFY(!session.was_refused(QStringLiteral("right")));

	/* The same one again is answered here, not sent. */
	session.supply_password(QStringLiteral("wrong"));
	QCOMPARE(asked.count(), 3);
	QCOMPARE(fake->passwords_offered(), QStringList({ QStringLiteral("wrong") }));

	session.supply_password(QStringLiteral("right"));
	QCOMPARE(session.state(), bssh_ssh_session::CONNECTED);
	QVERIFY(!session.password_refused());
	QCOMPARE(fake->passwords_offered(),
	         QStringList({ QStringLiteral("wrong"), QStringLiteral("right") }));

	bssh_ssh_session::set_factory(nullptr);
}

void conn_manager_test::a_refused_password_is_not_reconnected() {
	const bssh_factory_reset_t factory_reset;
	bssh_fake_ssh_session *fake = nullptr;
	bssh_ssh_session::set_factory([&fake](QObject *parent) -> bssh_ssh_session * {
		fake = new bssh_fake_ssh_session(parent);
		fake->set_accepted_password(QStringLiteral("right"));
		return fake;
	});

	bssh_session session(host(QStringLiteral("counting")));
	bssh_conn_manager manager(&session);
	QSignalSpy scheduled(&manager, &bssh_conn_manager::reconnect_scheduled);
	QSignalSpy failures(&session, &bssh_session::failed);
	session.connect_to_host();
	fake->simulate_password_required();
	session.supply_password(QStringLiteral("wrong"));

	/* The server's own MaxAuthTries: it hangs up. */
	fake->simulate_connection_lost();
	QCOMPARE(scheduled.count(), 0);

	/* Said as a refusal, not as whatever the closed socket looked like. */
	QCOMPARE(failures.count(), 1);
	QVERIFY2(failures.at(0).at(0).toString().contains(QStringLiteral("refused the password")),
	         qPrintable(failures.at(0).at(0).toString()));

	/* Nor does a network change dial it. */
	manager.note_network_changed();
	QCOMPARE(scheduled.count(), 0);

	bssh_ssh_session::set_factory(nullptr);
}

void conn_manager_test::a_reconnect_offers_only_the_password_that_got_in() {
	const bssh_factory_reset_t factory_reset;
	QList<bssh_fake_ssh_session *> fakes;
	bssh_ssh_session::set_factory([&fakes](QObject *parent) -> bssh_ssh_session * {
		bssh_fake_ssh_session *fake = new bssh_fake_ssh_session(parent);
		fake->set_accepted_password(QStringLiteral("right"));
		fakes.append(fake);
		return fake;
	});

	bssh_session session(host(QStringLiteral("flaky")));
	bssh_conn_manager manager(&session);
	QSignalSpy started(&manager, &bssh_conn_manager::reconnect_started);
	QSignalSpy asked(&session, &bssh_session::needs_password);

	session.connect_to_host();
	fakes.last()->simulate_password_required();
	session.supply_password(QStringLiteral("wrong"));
	session.supply_password(QStringLiteral("right"));
	QCOMPARE(session.state(), bssh_ssh_session::CONNECTED);

	/* A real drop, after getting in: that one is retried. */
	fakes.last()->simulate_connection_lost();
	QVERIFY2(started.wait(5000), "a drop after getting in was not retried");
	QCOMPARE(fakes.size(), 2);

	const int asked_before = asked.count();
	fakes.last()->simulate_password_required();
	QCOMPARE(fakes.last()->passwords_offered(), QStringList({ QStringLiteral("right") }));
	QCOMPARE(asked.count(), asked_before);

	/* And when the server stops taking it, nothing else is tried. */
	fakes.last()->simulate_connection_lost();
	QVERIFY(started.wait(5000));
	fakes.last()->set_accepted_password(QStringLiteral("changed"));
	fakes.last()->simulate_password_required();
	QCOMPARE(fakes.last()->passwords_offered(), QStringList({ QStringLiteral("right") }));
	QCOMPARE(asked.count(), asked_before + 1);
	QVERIFY(session.password_refused());

	bssh_ssh_session::set_factory(nullptr);
}

/*
 * A password the server never answered -- the link went first -- is not
 * one that got in, so the reconnect asks rather than replaying it.
 */
void conn_manager_test::a_password_never_answered_is_not_replayed() {
	const bssh_factory_reset_t factory_reset;
	QList<bssh_fake_ssh_session *> fakes;
	bssh_ssh_session::set_factory([&fakes](QObject *parent) -> bssh_ssh_session * {
		bssh_fake_ssh_session *fake = new bssh_fake_ssh_session(parent);
		fake->set_accepted_password(QStringLiteral("right"));
		fake->set_answers_held(fakes.isEmpty());
		fakes.append(fake);
		return fake;
	});

	bssh_session session(host(QStringLiteral("dropped")));
	bssh_conn_manager manager(&session);
	QSignalSpy started(&manager, &bssh_conn_manager::reconnect_started);
	QSignalSpy asked(&session, &bssh_session::needs_password);
	QSignalSpy failures(&session, &bssh_session::failed);

	session.connect_to_host();
	fakes.last()->simulate_password_required();
	session.supply_password(QStringLiteral("typed"));
	fakes.last()->simulate_connection_lost();

	/* Nothing was refused, so the drop keeps its own reason. */
	QCOMPARE(failures.count(), 1);
	QCOMPARE(failures.at(0).at(0).toString(), QStringLiteral("connection reset"));

	QVERIFY2(started.wait(5000), "a drop with nothing refused was not retried");
	QCOMPARE(fakes.size(), 2);
	fakes.last()->simulate_password_required();
	QCOMPARE(fakes.last()->passwords_offered(), QStringList());
	QCOMPARE(asked.count(), 2);

	bssh_ssh_session::set_factory(nullptr);
}

/*
 * A password and a code refused together: which was wrong is not said. So
 * the password is not marked as refused -- typing the same one again has
 * to be allowed -- and it is not answered for the user either, or a wrong
 * one kept could never be put right.
 */
void conn_manager_test::refused_answers_blame_no_password_and_are_not_dialled_again() {
	const bssh_factory_reset_t factory_reset;
	QList<bssh_fake_ssh_session *> fakes;
	bssh_ssh_session::set_factory([&fakes](QObject *parent) -> bssh_ssh_session * {
		fakes.append(new bssh_fake_ssh_session(parent));
		fakes.last()->set_answers_held(true);
		return fakes.last();
	});

	bssh_session session(host(QStringLiteral("coded")));
	bssh_conn_manager manager(&session);
	QSignalSpy scheduled(&manager, &bssh_conn_manager::reconnect_scheduled);
	QSignalSpy started(&manager, &bssh_conn_manager::reconnect_started);
	QSignalSpy asked(&session, &bssh_session::needs_password);
	QSignalSpy questions(&session, &bssh_session::needs_answers);
	QSignalSpy failures(&session, &bssh_session::failed);
	const QString code = QStringLiteral("Verification code:");

	/* In once, so that there is a password kept for reconnects. */
	session.connect_to_host();
	fakes.last()->simulate_password_required();
	session.supply_password(QStringLiteral("right"));
	fakes.last()->simulate_question(QString(), code);
	QCOMPARE(questions.count(), 1);
	QVERIFY(session.asking());
	session.supply_answers({ QStringLiteral("123456") });
	QVERIFY(!session.asking());
	QCOMPARE(fakes.last()->answers(), QList<QStringList>({ { QStringLiteral("123456") } }));
	fakes.last()->simulate_key_auth_success();
	QVERIFY(!session.used_key_auth());

	/* Dropped: the password is answered by itself, the code is asked. */
	fakes.last()->simulate_connection_lost();
	QVERIFY(started.wait(5000));
	const int scheduled_before = scheduled.count();
	fakes.last()->simulate_password_required();
	QCOMPARE(asked.count(), 1);
	QCOMPARE(fakes.last()->passwords_offered(), QStringList({ QStringLiteral("right") }));
	fakes.last()->simulate_question(QString(), code);
	session.supply_answers({ QStringLiteral("000000") });
	fakes.last()->simulate_answers_rejected();

	fakes.last()->simulate_password_required();
	QCOMPARE(asked.count(), 2);
	QVERIFY(session.answers_refused());
	QVERIFY2(!session.was_refused(QStringLiteral("right")), "the password took the blame for the code");
	session.supply_password(QStringLiteral("right"));
	QCOMPARE(fakes.last()->passwords_offered().size(), 2);

	/* The server's patience ends: said as what it was, and left alone. */
	fakes.last()->simulate_connection_lost();
	QCOMPARE(scheduled.count(), scheduled_before);
	manager.note_network_changed();
	QCOMPARE(scheduled.count(), scheduled_before);
	const QString why = failures.last().at(0).toString();
	QVERIFY2(why.contains(QStringLiteral("refused the answers")), qPrintable(why));
}

void conn_manager_test::a_login_with_no_way_in_is_not_dialled_again() {
	const bssh_factory_reset_t factory_reset;
	bssh_fake_ssh_session *fake = nullptr;
	bssh_ssh_session::set_factory([&fake](QObject *parent) -> bssh_ssh_session * {
		fake = new bssh_fake_ssh_session(parent);
		return fake;
	});

	bssh_session session(host(QStringLiteral("keys-only")));
	bssh_conn_manager manager(&session);
	QSignalSpy scheduled(&manager, &bssh_conn_manager::reconnect_scheduled);
	QSignalSpy failures(&session, &bssh_session::failed);
	session.connect_to_host();
	fake->simulate_login_refused(QStringLiteral("a key only"));
	QCOMPARE(scheduled.count(), 0);
	manager.note_network_changed();
	QCOMPARE(scheduled.count(), 0);
	QCOMPARE(failures.last().at(0).toString(), QStringLiteral("a key only"));

	/* Getting in is the answer having changed. */
	session.reconnect();
	fake->simulate_key_auth_success();
	fake->simulate_connection_lost();
	QCOMPARE(scheduled.count(), 1);
}

void conn_manager_test::a_jump_hosts_password_is_kept_for_reconnects_and_not_after_a_refusal() {
	const bssh_factory_reset_t factory_reset;
	QList<bssh_fake_ssh_session *> fakes;
	bssh_ssh_session::set_factory([&fakes](QObject *parent) -> bssh_ssh_session * {
		fakes.append(new bssh_fake_ssh_session(parent));
		return fakes.last();
	});
	const QString who = QStringLiteral("gate@bastion");
	const QString prompt = QStringLiteral("Password:");

	bssh_session session(host(QStringLiteral("behind")));
	bssh_conn_manager manager(&session);
	QSignalSpy scheduled(&manager, &bssh_conn_manager::reconnect_scheduled);
	QSignalSpy started(&manager, &bssh_conn_manager::reconnect_started);
	QSignalSpy asked(&session, &bssh_session::jump_needs_answers);
	QSignalSpy targets(&session, &bssh_session::needs_password);
	QSignalSpy failures(&session, &bssh_session::failed);

	session.connect_to_host();
	fakes.last()->simulate_jump_asks(who, prompt, true);
	QCOMPARE(asked.count(), 1);
	QCOMPARE(asked.last().at(0).toString(), who);
	QVERIFY(session.asking());
	session.supply_jump_answers({ QStringLiteral("gate") });
	QVERIFY(!session.asking());

	/* Not the target's: asked for on its own, and not answered with it. */
	fakes.last()->simulate_password_required();
	QCOMPARE(targets.count(), 1);
	QCOMPARE(fakes.last()->passwords_offered(), QStringList());
	fakes.last()->simulate_jump_asks(who, QStringLiteral("Verification code:"), false);
	session.supply_jump_answers({ QStringLiteral("123456") });
	fakes.last()->simulate_key_auth_success();
	QVERIFY(!session.used_key_auth());

	/* Dropped: the password by itself, the code from a person. */
	fakes.last()->simulate_connection_lost();
	QVERIFY(started.wait(5000));
	const int asked_before = asked.count();
	fakes.last()->simulate_jump_asks(who, prompt, true);
	QCOMPARE(fakes.last()->jump_answers(), QList<QStringList>({ { QStringLiteral("gate") } }));
	QCOMPARE(asked.count(), asked_before);
	fakes.last()->simulate_jump_asks(who, QStringLiteral("Verification code:"), false);
	QCOMPARE(asked.count(), asked_before + 1);

	/* Refused: forgotten, asked for, and not dialled after. */
	fakes.last()->simulate_jump_refused();
	fakes.last()->simulate_jump_asks(who, prompt, true);
	QCOMPARE(asked.count(), asked_before + 2);
	QCOMPARE(fakes.last()->jump_answers().size(), 1);
	const int dialled = scheduled.count();
	fakes.last()->simulate_connection_lost();
	manager.note_network_changed();
	QCOMPARE(scheduled.count(), dialled);
	const QString why = failures.last().at(0).toString();
	QVERIFY2(why.contains(QStringLiteral("jump host refused")), qPrintable(why));
}

void conn_manager_test::a_servers_notice_is_in_the_terminal_once() {
	const bssh_factory_reset_t factory_reset;
	QList<bssh_fake_ssh_session *> fakes;
	bssh_ssh_session::set_factory([&fakes](QObject *parent) -> bssh_ssh_session * {
		fakes.append(new bssh_fake_ssh_session(parent));
		return fakes.last();
	});

	bssh_session session(host(QStringLiteral("notified")));
	const auto shown = [&session] { return session.emulator()->screen().to_text(); };
	session.connect_to_host();

	/* A title, a colour and a clear, from whoever answered: letters only. */
	fakes.last()->simulate_banner(QStringLiteral("Authorised users only.\nVisit \x1b[2Jhttps://example.com/a\x07\n"));
	const QStringList lines = shown().split(QLatin1Char('\n'));
	QVERIFY2(lines.at(0).startsWith(QStringLiteral("Authorised users only.")), qPrintable(shown()));
	QVERIFY2(lines.at(1).startsWith(QStringLiteral("Visit [2Jhttps://example.com/a")), qPrintable(shown()));

	/* The shell starts under it, and a reconnect does not say it again. */
	fakes.last()->simulate_key_auth_success();
	fakes.last()->emit_chunk("prompt$ ");
	QVERIFY(shown().split(QLatin1Char('\n')).at(2).startsWith(QStringLiteral("prompt$")));
	session.reconnect();
	fakes.last()->simulate_banner(QStringLiteral("Authorised users only.\nVisit \x1b[2Jhttps://example.com/a\x07\n"));
	QCOMPARE(shown().count(QStringLiteral("Authorised")), 1);
	fakes.last()->simulate_banner(QStringLiteral("Something new.\n"));
	QCOMPARE(shown().count(QStringLiteral("Something new.")), 1);
}

void conn_manager_test::a_network_change_does_not_dial_a_session_never_connected() {
	const bssh_factory_reset_t factory_reset;
	/*
	 * sec 8.4: a restored tab connects when the user asks, and not before.
	 * A network change scheduled a reconnect for any session that was not
	 * live -- which a session nobody asked to connect is not -- so the
	 * first one dialled every restored host. Found by the store screenshots,
	 * whose demo sessions began connecting to their made-up hosts.
	 */
	bssh_fake_ssh_session *fake = nullptr;
	bssh_ssh_session::set_factory([&fake](QObject *parent) -> bssh_ssh_session * {
		fake = new bssh_fake_ssh_session(parent);
		return fake;
	});

	bssh_session session(host(QStringLiteral("restored")));
	bssh_conn_manager manager(&session);
	manager.set_auto_reconnect(true);
	QSignalSpy scheduled(&manager, &bssh_conn_manager::reconnect_scheduled);

	manager.note_network_changed();
	QCOMPARE(scheduled.count(), 0);
	QVERIFY2(!fake, "a network change opened a connection nobody asked for");

	/* Once it HAS been connected and dropped, a new network is worth a try. */
	session.connect_to_host();
	QVERIFY(fake);
	fake->simulate_key_auth_success();
	fake->simulate_connection_lost();
	const int after_drop = scheduled.count();
	manager.note_network_changed();
	QVERIFY(scheduled.count() > after_drop);

	bssh_ssh_session::set_factory(nullptr);
}

void conn_manager_test::a_search_cut_off_by_a_reconnect_is_answered() {
	/*
	 * A drop asks where the shell is and waits for one answer (sec 6.4).
	 * The transport is replaced before it comes -- the SSH worker's
	 * answer then arrives behind the old transport's deferred delete and
	 * is lost, which the held fake stands for -- and the session answers
	 * itself, with nothing found, once: otherwise the window's wait stays
	 * armed and the next drop opens this one's menu as well.
	 */
	const bssh_factory_reset_t reset;
	bssh_fake_ssh_session *fake = nullptr;
	bssh_ssh_session::set_factory([&fake](QObject *parent) -> bssh_ssh_session * {
		fake = new bssh_fake_ssh_session(parent);
		return fake;
	});

	bssh_session session(host(QStringLiteral("searching")));
	session.connect_to_host();
	QVERIFY(fake != nullptr);
	fake->simulate_key_auth_success();
	fake->set_find_held(true);

	QSignalSpy answered(&session, &bssh_session::working_directory_found);
	session.find_working_directory();
	session.reconnect();
	QTRY_COMPARE_WITH_TIMEOUT(answered.count(), 1, 2000);
	QVERIFY(answered.first().at(0).value<bssh_working_directory_t>().path.isEmpty());

	/* The new transport answers the next search, and only that. */
	bssh_working_directory_t there;
	there.path = QStringLiteral("/srv/next");
	fake->set_working_directory(there);
	session.find_working_directory();
	QTRY_COMPARE_WITH_TIMEOUT(answered.count(), 2, 2000);
	QCOMPARE(answered.at(1).at(0).value<bssh_working_directory_t>().path, QStringLiteral("/srv/next"));
	QTest::qWait(200);
	QCOMPARE(answered.count(), 2);
}
