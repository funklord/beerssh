#include <QDir>
#include "media/media_bytes.h"
#include "model/piece_map.h"
#include "media/media_player.h"
#include "media/media_audio.h"
#include <QLabel>
#include <QFile>
#include <QStandardPaths>
#include <QElapsedTimer>
#include <QRegularExpression>
#include <QEventLoop>
#include <QTimer>
#include <QScopeGuard>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QProcess>
#include <QtTest>

#include "live_ssh_test.h"
#include "ssh/key_material.h"
#include "model/key_ring.h"
#include "model/multiplexer.h"
#include "platform/secret_store.h"
#include "ssh/ssh_session.h"
#include "model/session.h"
#include "model/session_helper.h"
#include "model/app_settings.h"
#include "model/conn_manager.h"
#include "input/input_router.h"
#include "term/emulator.h"
#include "ui/file_panel.h"
#include "ui/remote_drag.h"
#include "platform/fuse_shelf.h"

#include <atomic>
#include <thread>
#include <vector>

#include <QFrame>
#include <QToolButton>
#include <QTreeWidget>

#include <pwd.h>
#include <QGuiApplication>
#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusPendingCall>
#if QT_CONFIG(xcb)
#include <xcb/xcb.h>
#endif
#include <unistd.h>

namespace {

struct outcome_t {
	bool connected = false;
	bool password_asked = false;
	bool passphrase_asked = false;
	bool shell_replied = false;
	bool key_unknown = false;
	bool key_changed = false;
	bool key_revoked = false;

	/* The far end's channel closed on its own -- sec 8.6's -e finishing. */
	bool exited = false;
	int exit_status = -1;

	/* Everything the far end sent, for a test that wants to read it. */
	QByteArray output;

	QString reason;
};

/*
 * Which half of the run this is. The host key can only be seen to CHANGE
 * across a restart of the server on the same port, so tool/check-ssh.sh
 * runs the binary twice -- once to establish trust, once after swapping
 * the host key -- and the tests that do not belong to a phase skip.
 */
QString phase() {
	return qEnvironmentVariable("BSSH_TEST_SSH_PHASE");
}

/*
 * Whether this is a phase that should run the ordinary connection tests.
 *
 * The phases that break something from outside -- the black hole, the
 * dropped link, the killed jump host -- are waiting on a file this binary
 * writes once its session is up, and a script cannot wait forever. Running
 * five tunnelled connections first pushes that past any sensible timeout,
 * so tests that belong to the plain phase say so.
 *
 * An unset phase means somebody ran the binary by hand, which must still
 * exercise everything it can rather than skipping in silence.
 */
bool ordinary_phase() {
	const QString which = phase();
	return which.isEmpty() || which == QStringLiteral("trust");
}

/*
 * Whether a test that opens a FRESH connection can still expect one, which
 * is a weaker question than ordinary_phase() and a different one.
 *
 * QTest runs slots in declaration order, so it is decided by where a
 * phase's link-killing test sits relative to the test asking. `drop` and
 * `reconnect` black-hole the link from slots above this file's midpoint,
 * so anything below them meets a dead server; `tunnel_drop` and
 * `tunnel_black_hole` kill from slots below, so a test in between still
 * gets a working one. `rekeyed` leaves the link up and the key wrong,
 * which refuses authentication just as thoroughly.
 *
 * Named positively so an unrecognised phase SKIPS rather than fails. The
 * guard this replaces named `rekeyed` alone, and check-keepalive's three
 * phases -- which did not exist when it was written -- therefore ran a
 * connection test through a link the harness had just black-holed on
 * purpose. It failed on `out.connected`, an assertion about
 * authentication, describing a link that was dead by design. A phase
 * added later would do the same again; skipping an unknown one costs
 * coverage that a run says out loud, and this cost a red check nobody
 * could read.
 */
bool fresh_connection_expected() {
	const QString which = phase();
	return which.isEmpty() ||
	        which == QStringLiteral("trust") ||
	        which == QStringLiteral("tunnel_drop") ||
	        which == QStringLiteral("tunnel_black_hole");
}

quint16 test_port() {
	return static_cast<quint16>(qEnvironmentVariableIntValue("BSSH_TEST_SSH_PORT"));
}

QString test_key() {
	return qEnvironmentVariable("BSSH_TEST_SSH_KEY");
}

/*
 * One connection attempt, driven to a conclusion.
 *
 * Every ending is a signal rather than a return value, so this waits for
 * whichever arrives and gives up after a timeout -- a hang here would
 * otherwise stall the whole run, and "the server never answered" is a
 * result worth reporting rather than one to wait forever for.
 */
outcome_t attempt(const QString &identity, bool trust_host_key = true,
                   const QString &jump = QString(),
                   const QStringList &command = QStringList())
{
	outcome_t out;

	bssh_ssh_session *session = bssh_ssh_session::create();
	QEventLoop loop;
	QByteArray received;

	QObject::connect(session, &bssh_ssh_session::bytes_received,
	                  [&received](const QByteArray &bytes) { received += bytes; });
	QObject::connect(session, &bssh_ssh_session::host_key_unknown,
	                  [&out, session, trust_host_key, &loop](const QString &) {
		out.key_unknown = true;
		/*
		 * Held, not accepted, unless this attempt says otherwise: the whole
		 * point of sec 11's prompt is that nothing continues until somebody
		 * answers it.
		 */
		if (trust_host_key) session->accept_host_key();
		else loop.quit();
	});
	QObject::connect(session, &bssh_ssh_session::host_key_revoked,
	                  [&out, &loop](const QString &) {
		out.key_revoked = true;
		loop.quit();
	});
	QObject::connect(session, &bssh_ssh_session::host_key_changed,
	                  [&out, &loop](const QString &) {
		out.key_changed = true;
		loop.quit();
	});
	QObject::connect(session, &bssh_ssh_session::password_required,
	                  [&out, &loop] { out.password_asked = true; loop.quit(); });
	QObject::connect(session, &bssh_ssh_session::key_passphrase_required,
	                  [&out, &loop] { out.passphrase_asked = true; loop.quit(); });
	QObject::connect(session, &bssh_ssh_session::failed,
	                  [&out, &loop](const QString &reason) {
		out.reason = reason;
		loop.quit();
	});
	QObject::connect(session, &bssh_ssh_session::shell_exited,
	                  [&out, &loop](int status) {
		out.exited = true;
		out.exit_status = status;
		loop.quit();
	});

	QObject::connect(session, &bssh_ssh_session::state_changed,
	                  [&](bssh_ssh_session::state_t state) {
		if (state != bssh_ssh_session::CONNECTED) return;

		out.connected = true;
		session->open_shell(80, 24);
		/*
		 * Echoed rather than merely connected: authentication succeeding
		 * proves the key was accepted, and a shell answering proves the
		 * channel and the byte path behind it work too.
		 *
		 * A command (sec 8.6's -e) needs none of that: it runs on its
		 * own and its output is what comes back, so nothing is typed at
		 * a shell that was never asked for.
		 */
		if (command.isEmpty()) {
			QTimer::singleShot(600, session, [session] {
				session->send(QByteArrayLiteral("echo BSSH_LIVE_OK\n"));
			});
		}
		QTimer::singleShot(2500, &loop, [&loop] { loop.quit(); });
	});

	if (!identity.isEmpty()) session->set_identity_file(identity);
	if (!jump.isEmpty()) session->set_proxy_jump(jump);
	if (!command.isEmpty()) session->set_command(command);
	session->connect_to_host(qEnvironmentVariable("BSSH_TEST_SSH_HOST", QStringLiteral("127.0.0.1")),
	                          test_port(), qEnvironmentVariable("USER"));

	QTimer guard;
	guard.setSingleShot(true);
	QObject::connect(&guard, &QTimer::timeout, &loop, &QEventLoop::quit);
	guard.start(15000);

	loop.exec();

	out.shell_replied = received.contains("BSSH_LIVE_OK");
	out.output = received;
	session->disconnect_from_host();
	delete session;
	return out;
}

/*
 * The known-hosts store this run is using -- a throwaway one, put in
 * place by tool/check-ssh.sh through XDG_DATA_HOME.
 */
QString known_hosts_file() {
	return QStandardPaths::writableLocation(QStandardPaths::AppDataLocation) +
	        QStringLiteral("/known_hosts");
}

/*
 * Forgets every trusted host, so a test that needs an UNKNOWN one gets
 * one. Without this these tests would depend on running before the
 * authentication tests above, which accept the key as a side effect --
 * and a test that passes only in a particular order is a test that will
 * fail for a reason nobody can see.
 */
void forget_all_hosts() {
	QFile::remove(known_hosts_file());
}

/*
 * The user's OpenSSH file is consulted read-only during verification
 * (sec 11), so a test that needs a genuinely UNKNOWN host has to put it
 * out of reach -- otherwise it is testing a host something already
 * vouches for. Moving it aside rather than deleting it keeps the file the
 * later test needs.
 */
void hide_openssh_known_hosts(bool hidden) {
	const QString real = qEnvironmentVariable("BSSH_TEST_OPENSSH_KNOWN_HOSTS");
	if (real.isEmpty()) return;

	const QString aside = real + QStringLiteral(".aside");
	if (hidden) {
		QFile::remove(aside);
		QFile::rename(real, aside);
	} else if (QFile::exists(aside)) {
		QFile::remove(real);
		QFile::rename(aside, real);
	}
}

bool server_available()
{
	if (test_port() == 0 || test_key().isEmpty()) {
		QTest::qSkip("no live sshd; run via tool/check-ssh.sh (make check-ssh)",
		              __FILE__, __LINE__);
		return false;
	}
	return true;
}

} /* namespace */

void live_ssh_test::a_named_key_authenticates()
{
	if (!server_available()) return;
	if (phase() == QStringLiteral("rekeyed")) {
		QSKIP("the host key has been swapped; authentication is refused by design here");
	}

	const outcome_t out = attempt(test_key());

	QVERIFY2(out.connected, "a key named by IdentityFile must authenticate");
	QVERIFY2(!out.password_asked, "a key that works must not fall back to a password");
	QVERIFY2(!out.passphrase_asked, "an unencrypted key must not ask for a passphrase");
	QVERIFY2(out.shell_replied, "the shell behind the authenticated channel must answer");
}

/*
 * As far as the shell: the one on the channel, and the one a helper starts
 * and keeps (sec 5.6). LC_PAPER stands for the locale, since a login
 * profile here may set LANG itself.
 */
void live_ssh_test::a_shell_there_has_the_locale_and_the_colours()
{
	if (!server_available()) return;
	if (!ordinary_phase()) QSKIP("this belongs to the plain phase");
	const QByteArray before = qgetenv("LC_PAPER");
	qputenv("LC_PAPER", "sv_SE.UTF-8");
	const auto back = qScopeGuard([&before] {
		if (before.isNull()) qunsetenv("LC_PAPER");
		else qputenv("LC_PAPER", before);
	});

	const bool helper = QFile::exists(qEnvironmentVariable("BSSH_TEST_SESSION_BIN"));
	for (const bool kept : { false, true }) {
		if (kept && !helper) continue;
		bssh_profile_t profile;
		profile.host = QStringLiteral("127.0.0.1");
		profile.port = test_port();
		profile.user = qEnvironmentVariable("USER");
		profile.identity_file = test_key();
		profile.resume_choice = kept ? bssh_profile_t::RESUME_ALWAYS : bssh_profile_t::RESUME_NEVER;
		bssh_session session(profile);
		session.resize(100, 20);
		connect(&session, &bssh_session::host_key_unknown, &session, [&session] { session.accept_host_key(); });
		session.connect_to_host();
		const QRegularExpression said(QStringLiteral("got=([^\\s]*)\\."));
		QRegularExpressionMatch match;
		for (int tries = 0; tries < 10 && !match.hasMatch(); ++tries) {
			session.emulator()->send_paste(QStringLiteral("echo \"go\"\"t=$LC_PAPER/$COLORTERM/$TERM.\""));
			session.emulator()->send_char(U'\r', 0);
			(void)QTest::qWaitFor([&] {
				match = said.match(session.emulator()->screen().to_text());
				return match.hasMatch();
			}, 2000);
		}
		QVERIFY2(match.hasMatch(), qPrintable(session.emulator()->screen().to_text()));
		QCOMPARE(match.captured(1), QStringLiteral("sv_SE.UTF-8/truecolor/xterm-256color"));
		/* However it ends, a kept shell is not left on the host. */
		session.disconnect_from_host();
		QTest::qWait(300);
	}
}

/*
 * The window's size in pixels reaches a shell over SSH, in the pty request
 * and again in a window change when the cell's size changes (libssh-patch
 * 0007): kitten icat on a server refuses a terminal that says none.
 */
void live_ssh_test::a_shell_there_is_told_the_size_in_pixels()
{
	if (!server_available()) return;
	if (!ordinary_phase()) QSKIP("this belongs to the plain phase");
	if (QStandardPaths::findExecutable(QStringLiteral("python3")).isEmpty()) QSKIP("no python3 to read the size");
	bssh_profile_t profile;
	profile.host = QStringLiteral("127.0.0.1");
	profile.port = test_port();
	profile.user = qEnvironmentVariable("USER");
	profile.identity_file = test_key();
	profile.resume_choice = bssh_profile_t::RESUME_NEVER;
	bssh_session session(profile);
	session.emulator()->set_cell_pixels(10, 20);
	session.resize(100, 20);
	connect(&session, &bssh_session::host_key_unknown, &session, [&session] { session.accept_host_key(); });
	session.connect_to_host();
	const auto size_said = [&session](const QString &wanted) {
		for (int tries = 0; tries < 10; ++tries) {
			session.emulator()->send_paste(QStringLiteral(
			        "python3 -c \"import fcntl,struct,termios; print('px', struct.unpack('HHHH', "
			        "fcntl.ioctl(0, termios.TIOCGWINSZ, bytes(8))))\""));
			session.emulator()->send_char(U'\r', 0);
			if (QTest::qWaitFor([&] { return session.emulator()->screen().to_text().contains(wanted); }, 2000))
				return true;
		}
		return false;
	};
	QVERIFY2(size_said(QStringLiteral("px (20, 100, 1000, 400)")), qPrintable(session.emulator()->screen().to_text()));
	session.emulator()->set_cell_pixels(9, 18);
	QVERIFY2(size_said(QStringLiteral("px (20, 100, 900, 360)")), qPrintable(session.emulator()->screen().to_text()));
	session.disconnect_from_host();
}

/*
 * The key alone is refused, by the server that takes it signed: as one of
 * BeerSSH's own, and as a file with its certificate beside it, locked too.
 */
void live_ssh_test::a_certificate_lets_in_a_key_the_server_does_not_know()
{
	if (!server_available()) return;
	if (!ordinary_phase()) QSKIP("this belongs to the plain phase");
	const QString path = qEnvironmentVariable("BSSH_TEST_SSH_SIGNED");
	if (path.isEmpty()) QSKIP("needs a key an authority signed; run make check-ssh");

	const auto contents = [](const QString &name) {
		QFile file(name);
		return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
	};
	const auto gets_in = [](const QList<QByteArray> &keys, const QString &identity) {
		std::unique_ptr<bssh_ssh_session> session(bssh_ssh_session::create());
		QObject::connect(session.get(), &bssh_ssh_session::host_key_unknown, session.get(),
		                 [&session] { session->accept_host_key(); });
		QObject::connect(session.get(), &bssh_ssh_session::key_passphrase_required, session.get(),
		                 [&session] { session->supply_key_passphrase(QStringLiteral("open sesame")); });
		QSignalSpy failed(session.get(), &bssh_ssh_session::failed);
		session->set_offered_keys(keys);
		session->set_identity_file(identity);
		session->connect_to_host(QStringLiteral("127.0.0.1"), test_port(), qEnvironmentVariable("USER"));
		return QTest::qWaitFor([&] {
			return session->state() == bssh_ssh_session::CONNECTED || failed.count();
		}, 20000) && session->state() == bssh_ssh_session::CONNECTED;
	};

	bssh_certificate_t certificate;
	for (const QString &name : { path + QStringLiteral("_rsa"), path }) {
		const QByteArray key = contents(name);
		QString why;
		QVERIFY2(bssh_read_certificate(contents(name + QStringLiteral("-cert.pub")), &certificate, &why),
		         qPrintable(why));
		QVERIFY2(!gets_in({ key }, QString()), "the server takes this key unsigned, so nothing here is shown");
		QVERIFY2(gets_in({ bssh_with_certificate(key, certificate.line) }, QString()), qPrintable(name));
	}

	/* A key the server knows still gets in beside a certificate that does
	 * not fit it. */
	QVERIFY(gets_in({ bssh_with_certificate(contents(test_key()), certificate.line) }, QString()));

	QVERIFY(gets_in({}, path));
	QVERIFY(gets_in({}, path + QStringLiteral("_locked")));
}

void live_ssh_test::the_same_key_works_through_a_tilde()
{
	if (!server_available()) return;
	if (phase() == QStringLiteral("rekeyed")) {
		QSKIP("the host key has been swapped; authentication is refused by design here");
	}

	/*
	 * OpenSSH configs are written with tildes and carrying one across is
	 * this field's whole purpose (sec 10.5), so the expansion is checked
	 * against a server rather than against a string comparison. HOME is
	 * pointed at the throwaway tree by the script, so this touches
	 * nobody's real ~/.ssh.
	 */
	const QString home = qEnvironmentVariable("HOME");
	const QString key = test_key();
	if (!key.startsWith(home)) {
		QSKIP("the test key is not under HOME, so a tilde cannot address it");
	}

	QString tilde = key;
	tilde.replace(0, home.size(), QStringLiteral("~"));

	const outcome_t out = attempt(tilde);
	QVERIFY2(out.connected, "a ~ path must expand to the same key");
	QVERIFY(out.shell_replied);
}

void live_ssh_test::without_the_key_it_does_not_get_in()
{
	if (!server_available()) return;
	if (phase() == QStringLiteral("rekeyed")) {
		QSKIP("the host key has been swapped; authentication is refused by design here");
	}

	/*
	 * The other half of the proof. Without this the first test passes on
	 * a server that would have let anyone in, and says nothing about
	 * whether the option did any work. The server takes this key and no
	 * password, so omitting it must not connect -- which of the two
	 * prompts appears depends on whether the machine has default
	 * identities of its own, and neither is a way in.
	 */
	const outcome_t out = attempt(QString());

	QVERIFY2(!out.connected, "without the named key the server must refuse");
	QVERIFY2(!out.shell_replied, "no shell without authentication");
}

/*
 * OpenSSH and PAM rather than the suite's scripted server (login_test): a
 * wrong code first, then the right ones, on one connection, to a shell.
 */
void live_ssh_test::a_real_sshd_takes_a_password_and_a_code()
{
	const int port = qEnvironmentVariableIntValue("BSSH_TEST_LOGIN_PORT");
	if (!port) QSKIP("needs an sshd asking for one-time codes; run make check-login");
	const QStringList codes = qEnvironmentVariable("BSSH_TEST_LOGIN_CODES").split(QLatin1Char(','));
	const QString password = qEnvironmentVariable("BSSH_TEST_LOGIN_PASSWORD");
	QVERIFY(codes.size() >= 2);

	std::unique_ptr<bssh_ssh_session> session(bssh_ssh_session::create());
	QSignalSpy asked(session.get(), &bssh_ssh_session::password_required);
	QSignalSpy questions(session.get(), &bssh_ssh_session::questions_asked);
	QSignalSpy refused(session.get(), &bssh_ssh_session::answers_rejected);
	QSignalSpy banner(session.get(), &bssh_ssh_session::banner_received);
	QSignalSpy failed(session.get(), &bssh_ssh_session::failed);
	QByteArray output;
	connect(session.get(), &bssh_ssh_session::bytes_received, session.get(),
	        [&output](const QByteArray &bytes) { output += bytes; });
	connect(session.get(), &bssh_ssh_session::host_key_unknown, session.get(),
	        [&session] { session->accept_host_key(); });
	session->connect_to_host(QStringLiteral("127.0.0.1"), quint16(port), QStringLiteral("alice"));

	for (int round = 1; round <= 2; ++round) {
		QTRY_VERIFY_WITH_TIMEOUT(asked.count() == round || failed.count(), 20000);
		/* Debian's /etc/issue.net, which the server's Banner names. */
		QCOMPARE(banner.count(), 1);
		QVERIFY(banner.first().first().toString().contains(QStringLiteral("Debian")));
		QVERIFY2(!failed.count(), qPrintable(failed.value(0).value(0).toString()));
		session->authenticate_password(password);
		QTRY_VERIFY_WITH_TIMEOUT(questions.count() == round || failed.count(), 20000);
		QVERIFY2(!failed.count(), qPrintable(failed.value(0).value(0).toString()));
		qInfo("asked: %s", qPrintable(questions.last().at(1).toStringList().join(QLatin1Char('|'))));
		session->answer_questions({ round == 1 ? QStringLiteral("00000000") : codes.at(round - 1) });
		if (round == 1) QTRY_COMPARE_WITH_TIMEOUT(refused.count(), 1, 20000);
	}
	QTRY_COMPARE_WITH_TIMEOUT(session->state(), bssh_ssh_session::CONNECTED, 20000);
	session->open_shell(80, 24);
	QTest::qWait(600);
	session->send(QByteArrayLiteral("echo BSSH_$((40+2))_IN\n"));
	QTRY_VERIFY_WITH_TIMEOUT(output.contains("BSSH_42_IN"), 10000);
}

/*
 * The same server as the jump host, and as the target behind it: two
 * logins, each a password and a code of its own, over sshd's forwarding.
 * After the test above, which recorded its host key.
 */
void live_ssh_test::a_real_jump_host_takes_a_password_and_a_code()
{
	const int port = qEnvironmentVariableIntValue("BSSH_TEST_LOGIN_PORT");
	if (!port) QSKIP("needs an sshd asking for one-time codes; run make check-login");
	const QStringList codes = qEnvironmentVariable("BSSH_TEST_LOGIN_CODES").split(QLatin1Char(','));
	const QString password = qEnvironmentVariable("BSSH_TEST_LOGIN_PASSWORD");
	QVERIFY(codes.size() >= 4);

	std::unique_ptr<bssh_ssh_session> session(bssh_ssh_session::create());
	QSignalSpy jump(session.get(), &bssh_ssh_session::jump_asks);
	QSignalSpy asked(session.get(), &bssh_ssh_session::password_required);
	QSignalSpy questions(session.get(), &bssh_ssh_session::questions_asked);
	QSignalSpy failed(session.get(), &bssh_ssh_session::failed);
	QByteArray output;
	connect(session.get(), &bssh_ssh_session::bytes_received, session.get(),
	        [&output](const QByteArray &bytes) { output += bytes; });
	session->set_proxy_jump(QStringLiteral("alice@127.0.0.1:%1").arg(port));
	session->connect_to_host(QStringLiteral("127.0.0.1"), quint16(port), QStringLiteral("alice"));

	const auto why = [&failed] { return failed.value(0).value(0).toString(); };
	QTRY_VERIFY_WITH_TIMEOUT(jump.count() == 1 || failed.count(), 20000);
	QVERIFY2(!failed.count(), qPrintable(why()));
	session->answer_jump({ password });
	QTRY_VERIFY_WITH_TIMEOUT(jump.count() == 2 || failed.count(), 20000);
	QVERIFY2(!failed.count(), qPrintable(why()));
	QCOMPARE(asked.count(), 0);
	session->answer_jump({ codes.at(2) });

	QTRY_VERIFY_WITH_TIMEOUT(asked.count() == 1 || failed.count(), 20000);
	QVERIFY2(!failed.count(), qPrintable(why()));
	session->authenticate_password(password);
	QTRY_VERIFY_WITH_TIMEOUT(questions.count() == 1 || failed.count(), 20000);
	QVERIFY2(!failed.count(), qPrintable(why()));
	session->answer_questions({ codes.at(3) });
	QTRY_COMPARE_WITH_TIMEOUT(session->state(), bssh_ssh_session::CONNECTED, 20000);
	session->open_shell(80, 24);
	QTest::qWait(600);
	session->send(QByteArrayLiteral("echo BSSH_$((40+2))_IN\n"));
	QTRY_VERIFY_WITH_TIMEOUT(output.contains("BSSH_42_IN"), 10000);
}

void live_ssh_test::a_missing_key_fails_rather_than_hangs()
{
	if (!server_available()) return;
	if (phase() == QStringLiteral("rekeyed")) {
		QSKIP("the host key has been swapped; authentication is refused by design here");
	}

	const outcome_t out = attempt(test_key() + QStringLiteral(".does-not-exist"));

	QVERIFY2(!out.connected, "a key that is not there cannot authenticate");
	/*
	 * Reaching here at all is most of the point: a path libssh cannot
	 * open must end the attempt, not sit in the handshake until the
	 * guard timer gives up.
	 */
}

void live_ssh_test::an_unknown_host_is_held_until_accepted()
{
	if (!server_available()) return;
	if (phase() != QStringLiteral("trust")) {
		QSKIP("this phase runs before the host key is trusted");
	}

	/*
	 * A host nobody has vouched for is announced and the connection is
	 * HELD -- not failed, and emphatically not accepted (sec 11). This
	 * runs against a store that was created seconds ago, so the server
	 * genuinely is unknown rather than merely assumed to be.
	 */
	forget_all_hosts();
	hide_openssh_known_hosts(true);
	const outcome_t out = attempt(test_key(), false);
	hide_openssh_known_hosts(false);

	QVERIFY2(out.key_unknown, "an unseen host key must be announced");
	QVERIFY2(!out.connected, "nothing continues until the prompt is answered");
	QVERIFY2(!out.shell_replied, "and no shell is opened behind it");
}

void live_ssh_test::accepting_once_is_remembered()
{
	if (!server_available()) return;
	if (phase() != QStringLiteral("trust")) {
		QSKIP("this phase establishes the trust the next one contradicts");
	}

	forget_all_hosts();
	hide_openssh_known_hosts(true);

	/* Accepting gets in... */
	const outcome_t first = attempt(test_key(), true);
	QVERIFY(first.key_unknown);
	QVERIFY2(first.connected, "accepting the key must let the connection proceed");

	/* ...and is remembered, so the second time asks nothing. */
	const outcome_t second = attempt(test_key(), false);
	QVERIFY2(!second.key_unknown, "a key accepted once must not be asked about again");
	QVERIFY2(second.connected, "a remembered host connects without a prompt");

	/*
	 * Into BeerSSH's own store, never the user's ~/.ssh/known_hosts
	 * (sec 11): two tools with two different trust prompts writing one
	 * database is how an entry accepted by one becomes an entry the other
	 * never asks about.
	 */
	/*
	 * Recorded somewhere the next attempt can find it. Which file that is
	 * depends on whether ~/.ssh is reachable -- it is preferred, so the
	 * user's other client sees the same decision, and this app's own
	 * store is the fallback (sec 11). Either satisfies "remembered"; the
	 * WHERE is the next test's business.
	 */
	const QString theirs = qEnvironmentVariable("HOME") + QStringLiteral("/.ssh/known_hosts");
	QVERIFY2(QFile::exists(known_hosts_file()) || QFile::exists(theirs),
	          "an accepted key must be recorded somewhere");

	hide_openssh_known_hosts(false);
}

void live_ssh_test::a_changed_host_key_is_refused()
{
	if (!server_available()) return;
	if (phase() != QStringLiteral("rekeyed")) {
		QSKIP("this phase needs the server restarted with a different host key");
	}

	/*
	 * The same host and port, a different key, and a store that already
	 * holds the old one. This is both what a rebuilt server and what an
	 * interception attack look like (sec 11), and the one thing that must
	 * never happen is connecting anyway without saying so.
	 */
	const outcome_t out = attempt(test_key(), false);

	QVERIFY2(out.key_changed, "a host key that changed must be reported as CHANGED");
	QVERIFY2(!out.key_unknown, "a changed key is not an unknown one -- the difference is the warning");
	QVERIFY2(!out.connected, "a changed host key must not connect silently");
	QVERIFY2(!out.shell_replied, "and must not reach a shell");
}

void live_ssh_test::a_black_holed_link_is_noticed()
{
	if (!server_available()) return;
	if (phase() != QStringLiteral("drop")) {
		QSKIP("this phase needs the link black-holed from outside");
	}

	/*
	 * sec 5.3's budget: TCP keepalive after 30s idle, three probes 10s
	 * apart, and TCP_USER_TIMEOUT bounding unacknowledged data at 60s --
	 * "fail in about a minute". Measured against a real black hole it is
	 * 62s; with the socket options removed the same link is still
	 * believed good after 240s, which is what says the options rather
	 * than the defaults are doing the work.
	 *
	 * The window is wide because it is checking that the design holds,
	 * not that a kernel timer is punctual: anything under half a minute
	 * would mean something is failing early, and anything past two and a
	 * half means the socket options stopped being applied.
	 */
	bssh_ssh_session *session = bssh_ssh_session::create();
	QEventLoop loop;
	QElapsedTimer since_ready;
	bool failed = false;

	QObject::connect(session, &bssh_ssh_session::host_key_unknown,
	                  [session](const QString &) { session->accept_host_key(); });
	QObject::connect(session, &bssh_ssh_session::failed,
	                  [&](const QString &) { failed = true; loop.quit(); });
	QObject::connect(session, &bssh_ssh_session::state_changed,
	                  [&](bssh_ssh_session::state_t state) {
		if (state == bssh_ssh_session::CONNECTED) {
			session->open_shell(80, 24);
			/*
			 * The file is how the script knows the session is up and it
			 * is safe to drop the link. Written after the shell rather
			 * than on CONNECTED, so the drop lands on an established
			 * session rather than mid-handshake.
			 */
			QTimer::singleShot(500, [&] {
				QFile ready(qEnvironmentVariable("BSSH_TEST_SSH_READY"));
				if (ready.open(QIODevice::WriteOnly)) ready.close();
				since_ready.start();
			});
			return;
		}
		if (state == bssh_ssh_session::DISCONNECTED && since_ready.isValid()) {
			failed = true;
			loop.quit();
		}
	});

	session->set_identity_file(test_key());
	session->set_keepalive(0);
	session->connect_to_host(QStringLiteral("127.0.0.1"), test_port(),
	                          qEnvironmentVariable("USER"));

	QTimer guard;
	guard.setSingleShot(true);
	QObject::connect(&guard, &QTimer::timeout, &loop, &QEventLoop::quit);
	guard.start(200000);
	loop.exec();

	const double seconds = since_ready.isValid() ? since_ready.elapsed() / 1000.0 : -1.0;
	session->disconnect_from_host();
	delete session;

	QVERIFY2(failed,
	          qPrintable(QStringLiteral("a black-holed link must be noticed; still alive after %1s")
	                             .arg(seconds, 0, 'f', 1)));
	QVERIFY2(seconds >= 30.0 && seconds <= 150.0,
	          qPrintable(QStringLiteral("noticed after %1s, outside sec 5.3's budget")
	                             .arg(seconds, 0, 'f', 1)));
}

void live_ssh_test::a_dropped_session_reconnects_when_the_link_returns()
{
	if (!server_available()) return;
	if (phase() != QStringLiteral("reconnect")) {
		QSKIP("this phase needs the link dropped and then restored from outside");
	}

	/*
	 * The whole loop, end to end: a live session, a link whose packets
	 * vanish, dead-peer detection noticing, the backoff scheduling a
	 * retry, and a connection actually coming back when the link does.
	 *
	 * bssh_conn_manager's schedule is a pure function and is unit-tested
	 * as one (sec 12.3). What no unit test can show is that it ENGAGES on
	 * a real drop -- the failure mode being a session that goes quiet and
	 * stays quiet -- or that what it reconnects is usable afterwards.
	 *
	 * Key authentication is what makes this seamless: the password was
	 * consumed at first connect and deliberately not kept (sec 11), so a
	 * password-authenticated session could only reconnect as far as
	 * asking again. This host authenticates with a named key, which is
	 * the case sec 5.3 says makes reconnection silent.
	 */
	bssh_profile_t profile;
	profile.name = QStringLiteral("drop-test");
	profile.host = QStringLiteral("127.0.0.1");
	profile.port = test_port();
	profile.user = qEnvironmentVariable("USER");
	profile.identity_file = test_key();

	bssh_session session(profile);
	bssh_conn_manager manager(&session);
	manager.set_auto_reconnect(true);

	QEventLoop loop;
	QElapsedTimer since_ready;
	bool scheduled = false;
	int reconnects = 0;
	bool back = false;

	QObject::connect(&manager, &bssh_conn_manager::reconnect_scheduled,
	                  [&](int, int) {
		if (scheduled) return;
		scheduled = true;

		/*
		 * Telling the script the drop has been noticed is what lets it
		 * restore the link at the right moment. Restoring it earlier
		 * would prove nothing about detection; leaving it dropped would
		 * only ever prove the backoff can count.
		 */
		QFile noticed(qEnvironmentVariable("BSSH_TEST_SSH_NOTICED"));
		if (noticed.open(QIODevice::WriteOnly)) noticed.close();
	});
	QObject::connect(&manager, &bssh_conn_manager::reconnect_started,
	                  [&](int) { ++reconnects; });

	QObject::connect(&session, &bssh_session::state_changed, [&] {
		if (session.state() != bssh_ssh_session::CONNECTED) return;

		if (!since_ready.isValid()) {
			/* First connection: tell the script it may drop the link. */
			QFile ready(qEnvironmentVariable("BSSH_TEST_SSH_READY"));
			if (ready.open(QIODevice::WriteOnly)) ready.close();
			since_ready.start();
			return;
		}

		back = true;
		loop.quit();
	});

	session.connect_to_host();

	QTimer guard;
	guard.setSingleShot(true);
	QObject::connect(&guard, &QTimer::timeout, &loop, &QEventLoop::quit);
	guard.start(220000);
	loop.exec();

	QVERIFY2(since_ready.isValid(), "the session never came up in the first place");
	QVERIFY2(scheduled, "a dropped link must schedule a reconnection, not go quiet");
	QVERIFY2(reconnects > 0, "the scheduled reconnection must actually be attempted");
	QVERIFY2(back, "the session must come back once the link does");
	QCOMPARE(session.state(), bssh_ssh_session::CONNECTED);
}

void live_ssh_test::a_host_openssh_already_trusts_is_not_asked_about()
{
	if (!server_available()) return;
	if (phase() != QStringLiteral("trust")) {
		QSKIP("this phase has a server whose key is the one OpenSSH recorded");
	}

	/*
	 * It is the same person deciding about the same hosts, so a
	 * fingerprint they already checked in OpenSSH should not be put to
	 * them again (sec 11). Two costs to asking: the prompt fatigue that
	 * makes people stop reading prompts, and -- worse -- a CHANGED key
	 * reading as a first contact, because with no previous key on file
	 * there is nothing to notice a change against.
	 *
	 * The script hands us the file OpenSSH itself wrote, hashed by the
	 * system's own HashKnownHosts default, so this also checks libssh
	 * reads that format rather than quietly finding nothing.
	 */
	const QString openssh_file = qEnvironmentVariable("BSSH_TEST_OPENSSH_KNOWN_HOSTS");
	if (openssh_file.isEmpty() || !QFile::exists(openssh_file)) {
		QSKIP("no OpenSSH-written known_hosts to consult");
	}

	hide_openssh_known_hosts(false);
	forget_all_hosts();
	const outcome_t out = attempt(test_key(), false);

	QVERIFY2(!out.key_unknown,
	          "a host OpenSSH already trusts must not be presented as unknown");
	QVERIFY2(out.connected, "and must connect without a prompt");

	/*
	 * Read, never written. Their file is hashed by system default and
	 * libssh writes plaintext, so appending to it would silently undo
	 * the setting that keeps a leaked copy from listing someone's
	 * machines.
	 */
	QFile theirs(openssh_file);
	QVERIFY(theirs.open(QIODevice::ReadOnly));
	const QByteArray after = theirs.readAll();
	theirs.close();

	/* Trimmed: the snapshot travels through the environment, which drops
	 * the trailing newline, and that is not a change to the file. */
	QCOMPARE(after.trimmed(), qgetenv("BSSH_TEST_OPENSSH_SNAPSHOT").trimmed());
	QVERIFY2(!after.contains("\n[127.0.0.1]"),
	          "nothing unhashed may be appended to the user's file");
}

void live_ssh_test::accepting_writes_a_hashed_entry_openssh_can_use()
{
	if (!server_available()) return;
	if (phase() != QStringLiteral("trust")) {
		QSKIP("this phase has the server whose key is being recorded");
	}

	const QString theirs = qEnvironmentVariable("BSSH_TEST_OPENSSH_KNOWN_HOSTS");
	if (theirs.isEmpty()) QSKIP("no OpenSSH known_hosts location for this run");

	/*
	 * Accepting a host records it where the user's other SSH client will
	 * see it (sec 11) -- one store, because the same person is deciding
	 * about the same hosts and a decision only half their tools know
	 * about is one they have to make twice.
	 *
	 * Two things have to be true of what gets written, and neither is
	 * obvious from the code: it must be HASHED, because libssh writes
	 * host names in the clear and the system hashes them on purpose; and
	 * it must be something OpenSSH can actually read back, which is
	 * checked in check-ssh.sh by having ssh(1) connect against it with
	 * StrictHostKeyChecking=yes -- a mode that prompts for nothing and so
	 * can only succeed on a match.
	 */
	/*
	 * The host has to be UNKNOWN for accepting to record anything, and it
	 * is currently in this very file. So the file is replaced with one
	 * unrelated entry: enough to make the host unknown again, and enough
	 * that "appends rather than rewrites" has something to be true about.
	 *
	 * Hiding the file instead -- the trick the first-contact tests use --
	 * cannot work here, because restoring it afterwards would discard the
	 * entry this test exists to inspect. That is exactly what the first
	 * version did.
	 */
	const QByteArray unrelated =
	        QByteArrayLiteral("|1|dGVzdHNhbHRzYWx0c2FsdHNhbA==|dGVzdGhhc2hoYXNoaGFzaGhhcw== "
	                           "ssh-ed25519 AAAAC3NzaC1lZDI1NTE5AAAAIH0000000000000000000000"
	                           "0000000000000000000\n");
	{
		QFile seed(theirs);
		QVERIFY(seed.open(QIODevice::WriteOnly | QIODevice::Truncate));
		seed.write(unrelated);
		seed.close();
	}
	const QList<QByteArray> existing = QList<QByteArray>() << unrelated.trimmed();

	forget_all_hosts();
	const outcome_t out = attempt(test_key(), true);
	QVERIFY2(out.key_unknown, "the host had to be unknown for this to record anything");

	QFile after(theirs);
	QVERIFY(after.open(QIODevice::ReadOnly));
	const QList<QByteArray> lines = after.readAll().split('\n');
	after.close();

	int added = 0;
	for (const QByteArray &line : lines) {
		if (line.trimmed().isEmpty()) continue;
		if (existing.contains(line)) continue;
		++added;
		QVERIFY2(line.startsWith("|1|"),
		          "an entry written into the user's file must be hashed like the rest");
		QVERIFY2(!line.contains("127.0.0.1"),
		          "a hashed entry must not carry the host name in the clear");
	}
	QCOMPARE(added, 1);

	/*
	 * Append only. Somebody else's file is not ours to rewrite, and the
	 * entries already in it must survive untouched.
	 */
	for (const QByteArray &line : existing) {
		if (line.trimmed().isEmpty()) continue;
		QVERIFY2(lines.contains(line), "an existing entry must not be disturbed");
	}
}

void live_ssh_test::a_revoked_key_is_refused_not_offered()
{
	if (!server_available()) return;
	if (phase() != QStringLiteral("trust")) {
		QSKIP("this phase has the server whose key is being revoked");
	}

	const QString theirs = qEnvironmentVariable("BSSH_TEST_OPENSSH_KNOWN_HOSTS");
	if (theirs.isEmpty()) QSKIP("no known_hosts location for this run");

	/*
	 * libssh reports a revoked key as UNKNOWN, so without the check this
	 * covers the app would put a friendly "trust this new host?" prompt
	 * in front of a key somebody went out of their way to revoke -- and
	 * accepting would write it back as trusted. Reading OpenSSH's file
	 * (sec 11) while disagreeing about what a line MEANS is worse than
	 * not reading it at all.
	 *
	 * The entry is written the way ssh-keygen -R would leave it: the
	 * host's own line, marked. Hashed, because that is what is actually
	 * in these files, and a revocation nobody can match is a revocation
	 * that does nothing.
	 */
	forget_all_hosts();
	hide_openssh_known_hosts(true);
	const outcome_t discover = attempt(test_key(), true);
	hide_openssh_known_hosts(false);
	QVERIFY2(discover.key_unknown, "the host had to be recorded before it can be revoked");

	/* Whatever accepting wrote is now the entry to revoke. */
	QFile written(theirs);
	QVERIFY(written.open(QIODevice::ReadOnly));
	QList<QByteArray> lines = written.readAll().split('\n');
	written.close();

	QByteArray ours;
	for (const QByteArray &line : lines) {
		if (line.startsWith("|1|")) ours = line.trimmed();
	}
	QVERIFY2(!ours.isEmpty(), "the accepted key should have been recorded hashed");

	QFile revoke(theirs);
	QVERIFY(revoke.open(QIODevice::WriteOnly | QIODevice::Truncate));
	revoke.write("@revoked " + ours + "\n");
	revoke.close();

	forget_all_hosts();
	const outcome_t out = attempt(test_key(), true);

	/*
	 * And revoked for every host while still recorded as trusted, as sshd(8)
	 * writes it: for the server, and for the same one as a jump host, whose
	 * key nobody is asked about.
	 */
	QFile both(theirs);
	QVERIFY(both.open(QIODevice::WriteOnly | QIODevice::Truncate));
	both.write(ours + "\n@revoked *" + ours.mid(ours.indexOf(' ')) + "\n");
	both.close();
	const outcome_t every = attempt(test_key(), true);
	const outcome_t through = attempt(test_key(), true, QStringLiteral("%1@127.0.0.1:%2")
	                                                            .arg(qEnvironmentVariable("USER")).arg(test_port()));

	/*
	 * Put the file back before asserting. This test deliberately leaves a
	 * revocation in a file other checks read afterwards, and a test that
	 * changes the world and then fails leaves the next one failing for
	 * its reason rather than its own.
	 */
	QFile restore(theirs);
	if (restore.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
		restore.write(ours + "\n");
		restore.close();
	}

	QVERIFY2(out.key_revoked, "a key marked @revoked must be reported as revoked");
	QVERIFY2(!out.key_unknown,
	          "and must NOT be offered as a new host -- accepting would re-trust it");
	QVERIFY2(!out.connected, "a revoked key must not connect");
	QVERIFY2(every.key_revoked && !every.connected, "a key revoked for every host was taken");
	QVERIFY2(!through.connected, "a jump host with a revoked key was used");
	QVERIFY2(through.reason.contains(QStringLiteral("REVOKED")), qPrintable(through.reason));
}

void live_ssh_test::a_host_is_reachable_through_a_jump_host()
{
	if (!server_available()) return;
	if (!ordinary_phase()) {
		QSKIP("this phase is waiting on a session of its own; see ordinary_phase()");
	}

	/*
	 * The one sshd is both bastion and target: it carries a direct-tcpip
	 * channel to itself, and a SECOND, independent SSH session runs
	 * inside that channel. Two hosts would prove nothing this does not --
	 * the tunnel cannot tell where the far end is -- and needing two
	 * servers would make this check something nobody runs.
	 *
	 * Trust first, deliberately. The bastion is verified and never
	 * prompted about, so its key has to be recorded before it can be used
	 * as one; doing it here rather than relying on an earlier test keeps
	 * this from passing only in a particular order.
	 */
	const outcome_t direct = attempt(test_key());
	QVERIFY2(direct.connected, "the server has to be reachable directly first");

	const QString jump = QStringLiteral("%1@127.0.0.1:%2")
	                             .arg(qEnvironmentVariable("USER"))
	                             .arg(test_port());

	/*
	 * And a bastion that is not there must NOT connect. Without this the
	 * check below passes on a build that ignores the jump host entirely
	 * and simply dials the target -- which is exactly what it looked like
	 * when this was written, since the target here is the same machine.
	 */
	const outcome_t nowhere =
	        attempt(test_key(), true, QStringLiteral("127.0.0.1:1"));
	QVERIFY2(!nowhere.connected,
	          "a jump host that is not listening must stop the connection");

	const outcome_t out = attempt(test_key(), true, jump);

	QVERIFY2(out.connected, qPrintable(QStringLiteral(
	                 "a session must run inside the jump host's channel: %1").arg(out.reason)));
	QVERIFY2(out.shell_replied,
	          "bytes must travel both ways through the tunnel, not just the handshake");
	QVERIFY2(!out.password_asked,
	          "the target's own key authentication must happen inside the tunnel");
	/*
	 * The target's key was already trusted by the direct attempt above,
	 * and it is the SAME key seen through the tunnel -- which is the
	 * point. A jump host that terminated the session would present its
	 * own key here, and this would come back unknown.
	 */
	QVERIFY2(!out.key_unknown,
	          "the key seen through the tunnel must be the target's own");
}

void live_ssh_test::an_unknown_jump_host_is_refused_rather_than_prompted_about()
{
	if (!server_available()) return;
	if (!ordinary_phase()) {
		QSKIP("this phase is waiting on a session of its own; see ordinary_phase()");
	}

	/*
	 * A trust-on-first-use prompt for a machine the user did not ask to
	 * visit, while the connection they DID ask for waits behind it, is a
	 * prompt nobody can answer sensibly -- so an unknown bastion is a
	 * refusal with a reason. What this guards against is the easy
	 * alternative: connecting to it anyway.
	 */
	hide_openssh_known_hosts(true);
	forget_all_hosts();

	const QString jump = QStringLiteral("%1@127.0.0.1:%2")
	                             .arg(qEnvironmentVariable("USER"))
	                             .arg(test_port());
	const outcome_t out = attempt(test_key(), true, jump);

	hide_openssh_known_hosts(false);

	QVERIFY2(!out.connected, "an unknown jump host must not be used anyway");
	QVERIFY2(!out.key_unknown,
	          "an unknown jump host must be refused, not prompted about");
	QVERIFY2(out.reason.contains(QStringLiteral("jump host")),
	          qPrintable(QStringLiteral("the reason must name what went wrong: %1")
	                             .arg(out.reason)));
}

namespace {

/*
 * Opens a shell at a given size, runs a command, and returns everything
 * that came back. Separate from attempt() because the question here is
 * not whether the connection works -- that is settled above -- but what
 * the far end believes about the terminal it is drawing into.
 */
QByteArray shell_output(int cols, int rows, const QByteArray &command,
                         int resize_cols = 0, int resize_rows = 0)
{
	bssh_ssh_session *session = bssh_ssh_session::create();
	QEventLoop loop;
	QByteArray received;

	QObject::connect(session, &bssh_ssh_session::bytes_received,
	                  [&received](const QByteArray &bytes) { received += bytes; });
	QObject::connect(session, &bssh_ssh_session::host_key_unknown,
	                  [session](const QString &) { session->accept_host_key(); });
	QObject::connect(session, &bssh_ssh_session::failed,
	                  [&loop](const QString &) { loop.quit(); });

	QObject::connect(session, &bssh_ssh_session::state_changed,
	                  [&](bssh_ssh_session::state_t state) {
		if (state != bssh_ssh_session::CONNECTED) return;

		session->open_shell(cols, rows);

		/*
		 * The resize, when one is asked for, goes AFTER the shell is up
		 * and before the question -- which is the order a user produces
		 * by rotating the phone while looking at a prompt.
		 */
		if (resize_cols > 0) {
			QTimer::singleShot(600, session, [session, resize_cols, resize_rows] {
				session->resize(resize_cols, resize_rows);
			});
		}

		QTimer::singleShot(1200, session, [session, command] {
			session->send(command + QByteArrayLiteral("\n"));
		});
		QTimer::singleShot(3000, &loop, [&loop] { loop.quit(); });
	});

	session->set_identity_file(test_key());
	session->connect_to_host(QStringLiteral("127.0.0.1"), test_port(),
	                          qEnvironmentVariable("USER"));

	QTimer guard;
	guard.setSingleShot(true);
	QObject::connect(&guard, &QTimer::timeout, &loop, &QEventLoop::quit);
	guard.start(15000);
	loop.exec();

	session->disconnect_from_host();
	delete session;
	return received;
}

} /* namespace */

/*
 * A host with no beerssh-session given one (sec 5.6): asked what it is,
 * the program sent by SFTP, run there and named, and the next connection's
 * shell kept by it through a drop. In a home of this run's own.
 */
void live_ssh_test::a_plain_host_is_given_the_session_helper() {
	if (!server_available()) return;
	if (!ordinary_phase()) QSKIP("this belongs to the plain phase");
	const QString program = qEnvironmentVariable("BSSH_TEST_SESSION_BIN");
	const QString remote_home = qEnvironmentVariable("BSSH_TEST_REMOTE_HOME");
	if (!QFile::exists(program) || remote_home.isEmpty())
		QSKIP("no beerssh-session: run this through make check-ssh");

	/* Off the host's PATH, and into what this side has to send. */
	QTemporaryDir here;
	const QString machine = QSysInfo::currentCpuArchitecture() == QLatin1String("arm64")
	                                ? QStringLiteral("aarch64") : QSysInfo::currentCpuArchitecture();
	QVERIFY(QDir(here.path()).mkpath(machine));
	QVERIFY(QFile::copy(program, here.filePath(machine + QStringLiteral("/beerssh-session"))));
	const QString aside = program + QStringLiteral(".aside");
	QVERIFY(QFile::rename(program, aside));
	{
		/* Ahead of one this machine has installed: a host that has none. */
		QFile none(program);
		QVERIFY(none.open(QIODevice::WriteOnly));
		none.write("#!/bin/sh\necho 'beerssh-session: not found' >&2\nexit 127\n");
		none.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
	}
	bssh_session_helper_set_directory(here.path());
	const auto restore = qScopeGuard([&] {
		QFile::remove(program);
		QFile::rename(aside, program);
		bssh_session_helper_set_directory(QString());
	});

	bssh_profile_t profile;
	profile.name = QStringLiteral("plain");
	profile.host = QStringLiteral("127.0.0.1");
	profile.port = test_port();
	profile.user = qEnvironmentVariable("USER");
	profile.identity_file = test_key();

	bssh_session session(profile);
	connect(&session, &bssh_session::host_key_unknown, &session,
	        [&session](const QString &) { session.accept_host_key(); });
	QSignalSpy answered(&session, &bssh_session::session_helper_placed);
	session.connect_to_host();
	QTRY_VERIFY_WITH_TIMEOUT(session.can_place_session_helper(), 15000);
	/* The listing of tmux sessions has the side channel first. */
	QElapsedTimer waited;
	for (waited.start(); answered.isEmpty() && waited.elapsed() < 20000; QTest::qWait(200)) {
		session.install_session_helper();
		QTRY_VERIFY_WITH_TIMEOUT(!answered.isEmpty(), 20000);
		if (answered.last().at(1).toString().contains(QStringLiteral("busy"))) answered.clear();
	}
	QCOMPARE(answered.count(), 1);
	QVERIFY2(answered.at(0).at(1).toString().isEmpty(), qPrintable(answered.at(0).at(1).toString()));
	const QString placed = answered.at(0).at(0).toString();
	QCOMPARE(placed, remote_home + QStringLiteral("/.local/share/beerssh/beerssh-session"));
	QVERIFY(QFileInfo(placed).isExecutable());
	QCOMPARE(QDir(QFileInfo(placed).path()).entryList(QDir::AllEntries | QDir::NoDotAndDotDot).size(), 1);
	const bssh_profile_t given = session.profile();
	session.disconnect_from_host();

	bssh_session kept(given);
	connect(&kept, &bssh_session::host_key_unknown, &kept, [&kept](const QString &) { kept.accept_host_key(); });
	const auto hang_up = qScopeGuard([&kept] {
		kept.disconnect_from_host();
		QTest::qWait(300);
	});
	kept.connect_to_host();
	QTRY_VERIFY_WITH_TIMEOUT(kept.is_kept(), 15000);
	const auto says = [&kept](const QString &what) { return kept.emulator()->screen().to_text().contains(what); };
	const auto type = [&kept](const QString &text) {
		kept.emulator()->send_paste(text);
		kept.emulator()->send_char(U'\r', 0);
	};
	QTest::qWait(500);
	type(QStringLiteral("kept_by=the_helper; echo is-$kept_by"));
	QTRY_VERIFY_WITH_TIMEOUT(says(QStringLiteral("is-the_helper")), 10000);
	kept.reconnect();
	QTRY_VERIFY_WITH_TIMEOUT(kept.is_kept() && kept.state() == bssh_ssh_session::CONNECTED, 15000);
	QTest::qWait(500);
	type(QStringLiteral("clear; echo still-$kept_by"));
	QTRY_VERIFY_WITH_TIMEOUT(says(QStringLiteral("still-the_helper")), 10000);
}

void live_ssh_test::a_kept_session_comes_back_to_the_same_shell()
{
	if (!server_available()) return;
	if (!ordinary_phase()) QSKIP("this belongs to the plain phase");
	if (!QFile::exists(qEnvironmentVariable("BSSH_TEST_SESSION_BIN")))
		QSKIP("no beerssh-session: run this through make check-ssh");

	/*
	 * sec 5.6 over the real transport: what no fake can show is that libssh
	 * opens an exec with no pty, since a pty would turn a frame's newline byte
	 * into two and the very first frames would stop making sense.
	 */
	bssh_profile_t profile;
	profile.name = QStringLiteral("kept");
	profile.host = QStringLiteral("127.0.0.1");
	profile.port = test_port();
	profile.user = qEnvironmentVariable("USER");
	profile.identity_file = test_key();
	profile.resume_choice = bssh_profile_t::RESUME_ALWAYS;

	bssh_session session(profile);
	connect(&session, &bssh_session::host_key_unknown, &session,
	        [&session](const QString &) { session.accept_host_key(); });

	const auto shows = [&session](const QRegularExpression &pattern, int ms) {
		QElapsedTimer timer;
		timer.start();
		QRegularExpressionMatch match;
		while (timer.elapsed() < ms) {
			QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
			match = pattern.match(session.emulator()->screen().to_text());
			if (match.hasMatch()) return match;
			QTest::qWait(20);
		}
		return match;
	};

	/* Enter as a key: bash's bracketed paste would keep a pasted newline. */
	const auto type = [&session](const QString &text) {
		session.emulator()->send_paste(text);
		session.emulator()->send_char(U'\r', 0);
	};

	/* However this test ends: a failure must not leave a shell on the host. */
	struct hang_up_t {
		bssh_session &session;
		~hang_up_t() {
			session.disconnect_from_host();
			QTest::qWait(300);
		}
	} hang_up{ session };

	session.connect_to_host();

	/*
	 * Quoted apart, so that the echo of the typing cannot satisfy this. Typed
	 * until answered: a login profile takes its time, and may read its input.
	 */
	QRegularExpressionMatch first;
	for (int tries = 0; tries < 10 && !first.hasMatch(); ++tries) {
		type(QStringLiteral("export KEPT=$$; echo \"kept\"\"=$KEPT.\""));
		first = shows(QRegularExpression(QStringLiteral("kept=(\\d+)\\.")), 2000);
	}
	QVERIFY2(first.hasMatch(), qPrintable(session.emulator()->screen().to_text()));
	const QString shell = first.captured(1);

	/* A job, and the connection goes from under it. */
	type(QStringLiteral("(sleep 2; echo \"while\"\"-away:$KEPT.\") &"));
	QTest::qWait(300);
	session.reconnect();

	const QString away = QStringLiteral("while-away:") + shell + QStringLiteral("\\.");
	QVERIFY2(shows(QRegularExpression(away), 10000).hasMatch(),
	         qPrintable(session.emulator()->screen().to_text()));

	type(QStringLiteral("echo \"sa\"\"me:$$.\""));
	const QString same = QStringLiteral("same:") + shell + QStringLiteral("\\.");
	QVERIFY2(shows(QRegularExpression(same), 8000).hasMatch(),
	         qPrintable(session.emulator()->screen().to_text()));

	/*
	 * Closed by the user, which a drop is not: nothing of this shell stays on
	 * the host. Its own socket and agent link, by its name: another test's
	 * session deleted without a close is a drop, and its shell rightly stays.
	 */
	const QString name = QString::fromLatin1(session.kept_name());
	QVERIFY(!name.isEmpty());
	const QDir sockets(qEnvironmentVariable("BSSH_TEST_SESSION_DIR"));
	const auto own = [&] {
		return sockets.entryList({ name + QStringLiteral("*") },
		                         QDir::AllEntries | QDir::NoDotAndDotDot | QDir::System);
	};
	QVERIFY2(!own().isEmpty(), "the kept shell's socket is not where the test looks");
	session.disconnect_from_host();
	QTRY_VERIFY_WITH_TIMEOUT(own().isEmpty(), 5000);
}

void live_ssh_test::a_remote_command_runs_instead_of_a_shell()
{
	if (!server_available()) return;
	if (!fresh_connection_expected()) {
		QSKIP("this phase has taken the link down or swapped the key before "
		       "here; a fresh connection cannot authenticate by design");
	}

	/*
	 * `beerssh user@host -e echo ...` (sec 8.6), which is what `ssh -t
	 * host echo ...` does. Two things are being shown at once and both
	 * matter: the words reach the far end joined, because an exec request
	 * carries one string and its shell splits it; and the channel ENDS
	 * when the command does, which is what closes the pane.
	 */
	const QStringList command({ QStringLiteral("echo"), QStringLiteral("BSSH_EXEC_OK") });
	const outcome_t out = attempt(test_key(), true, QString(), command);

	QVERIFY2(out.connected, "the command attempt must still authenticate");
	QVERIFY2(out.output.contains("BSSH_EXEC_OK"),
	          qPrintable(QStringLiteral("the remote command did not run; saw: %1")
	                             .arg(QString::fromLocal8Bit(out.output.left(200)))));
	QVERIFY2(out.exited, "a command that finished must report the channel closing");
	QCOMPARE(out.exit_status, 0);
}

void live_ssh_test::a_command_runs_beside_the_shell_without_disturbing_it()
{
	if (!server_available()) return;
	if (!fresh_connection_expected()) {
		QSKIP("this phase has taken the link down or swapped the key before "
		       "here; a fresh connection cannot authenticate by design");
	}

	/*
	 * sec 10.2a's listing of tmux and screen sessions: a second channel
	 * on the connection the shell is using, read beside it. Its output
	 * comes back whole, and the shell answers afterwards as it did
	 * before -- one channel must not starve or swallow the other.
	 */
	bssh_ssh_session *session = bssh_ssh_session::create();
	QEventLoop loop;
	QByteArray shell;
	QByteArray side;
	bool side_done = false;

	QObject::connect(session, &bssh_ssh_session::host_key_unknown,
	                  [session](const QString &) { session->accept_host_key(); });
	QObject::connect(session, &bssh_ssh_session::failed, &loop, &QEventLoop::quit);
	QObject::connect(session, &bssh_ssh_session::bytes_received,
	                  [&shell, &loop](const QByteArray &bytes) {
		shell += bytes;
		if (shell.contains("BSSH_AFTER_OK")) loop.quit();
	});
	QObject::connect(session, &bssh_ssh_session::side_output_ready,
	                  [&](const QByteArray &output) {
		side = output;
		side_done = true;
		session->send(QByteArrayLiteral("echo BSSH_AFTER_\"OK\"\n"));
	});
	QObject::connect(session, &bssh_ssh_session::state_changed,
	                  [session](bssh_ssh_session::state_t state) {
		if (state != bssh_ssh_session::CONNECTED) return;
		session->open_shell(80, 24);
		session->run_on_the_side(QStringLiteral("echo side-one; echo side-two"));
	});

	session->set_identity_file(test_key());
	session->connect_to_host(QStringLiteral("127.0.0.1"), test_port(),
	                          qEnvironmentVariable("USER"));
	QTimer guard;
	guard.setSingleShot(true);
	QObject::connect(&guard, &QTimer::timeout, &loop, &QEventLoop::quit);
	guard.start(15000);
	loop.exec();

	QVERIFY2(side_done, "the command beside the shell never answered");
	QCOMPARE(side, QByteArrayLiteral("side-one\nside-two\n"));
	QVERIFY2(shell.contains("BSSH_AFTER_OK"),
	         qPrintable(QStringLiteral("the shell did not answer after it; saw: %1")
	                            .arg(QString::fromLocal8Bit(shell.right(200)))));

	session->disconnect_from_host();
	delete session;
}

/*
 * sec 10.2a, one host on (the holder, 2026-12-12): a shell running ssh is
 * found by the listing on a real server, with what that ssh was run with,
 * and the listing then runs on the far side through the same arguments.
 * The far host is this server again, reached from its own shell.
 */
void live_ssh_test::a_shells_onward_ssh_is_listed_through()
{
	if (!server_available()) return;
	if (!fresh_connection_expected()) {
		QSKIP("this phase has taken the link down or swapped the key before "
		       "here; a fresh connection cannot authenticate by design");
	}
	if (!QFileInfo::exists(QStringLiteral("/proc/self"))) QSKIP("no /proc to find the shell's foreground in");

	bssh_ssh_session *session = bssh_ssh_session::create();
	QEventLoop loop;
	QList<QByteArray> sides;
	QByteArray shell;
	QObject::connect(session, &bssh_ssh_session::host_key_unknown,
	                  [session](const QString &) { session->accept_host_key(); });
	QObject::connect(session, &bssh_ssh_session::failed, &loop, &QEventLoop::quit);
	QObject::connect(session, &bssh_ssh_session::bytes_received,
	                  [&shell](const QByteArray &bytes) { shell += bytes; });
	QObject::connect(session, &bssh_ssh_session::side_output_ready, &loop,
	                  [&](const QByteArray &output) {
		sides.append(output);
		loop.quit();
	});
	QObject::connect(session, &bssh_ssh_session::state_changed,
	                  [&](bssh_ssh_session::state_t state) {
		if (state == bssh_ssh_session::CONNECTED) loop.quit();
	});
	QTimer guard;
	guard.setSingleShot(true);
	QObject::connect(&guard, &QTimer::timeout, &loop, &QEventLoop::quit);

	session->set_identity_file(test_key());
	const QString user = qEnvironmentVariable("USER");
	session->connect_to_host(QStringLiteral("127.0.0.1"), test_port(), user);
	guard.start(15000);
	loop.exec();
	QCOMPARE(session->state(), bssh_ssh_session::CONNECTED);
	session->open_shell(80, 24);

	/* ssh onward from the shell, and in front until the test ends. */
	const QString destination = user + QStringLiteral("@127.0.0.1");
	/* With an agent socket of its own, which the listing through it takes
	 * (a hop logging in by a forwarded key, the holder, 2026-12-25). None
	 * is there, and ssh goes on with the key it was given. */
	const QString agent = QStringLiteral("/nonexistent/bssh-agent.sock");
	session->send(QStringLiteral("SSH_AUTH_SOCK=%4 ssh -i %1 -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null "
	                             "-p %2 %3\n")
	                      .arg(test_key()).arg(test_port()).arg(destination).arg(agent).toUtf8());
	/* Until the shell there answers: counting prompts let the listing run
	 * before the ssh had started on a loaded machine (2026-12-25). */
	session->send(QByteArrayLiteral("echo BSSH_FAR_\"OK\"\n"));
	QTRY_VERIFY_WITH_TIMEOUT(shell.contains("BSSH_FAR_OK"), 30000);

	session->run_on_the_side(bssh_mux_listing_command());
	guard.start(10000);
	loop.exec();
	QCOMPARE(sides.size(), 1);
	const bssh_mux_onward_t onward = bssh_mux_parse_onward(sides.first());
	QVERIFY2(onward.usable(), sides.first().constData());
	QCOMPARE(onward.host, destination);
	QCOMPARE(onward.args, QStringList({ "-i", test_key(), "-o", "StrictHostKeyChecking=no", "-o",
	                                    "UserKnownHostsFile=/dev/null", "-p", QString::number(test_port()),
	                                    destination }));

	QCOMPARE(bssh_mux_parse_agent(sides.first()), agent);

	/* And through it: the far side's listing, its screen mark and all. */
	session->run_on_the_side(bssh_mux_onward_listing_command(onward.args, agent), 8000);
	guard.start(12000);
	loop.exec();
	QCOMPARE(sides.size(), 2);
	QVERIFY2(sides.last().contains("@@bssh-screen@@"), sides.last().constData());

	session->disconnect_from_host();
	delete session;
}

/*
 * A kept shell moves between processes by its name (sec 8.4, sec 5.6): the
 * giver detaches without hanging up, the taker reconnects and attaches to
 * the same shell. It was refused until 2026-12-12 -- "the session is kept on
 * the server" -- a new version's takeover included, and was why kept shells
 * could not become the default.
 */
void live_ssh_test::a_kept_session_moves_to_another_process()
{
	if (!server_available()) return;
	if (!ordinary_phase()) QSKIP("this belongs to the plain phase");
	if (!QFile::exists(qEnvironmentVariable("BSSH_TEST_SESSION_BIN")))
		QSKIP("no beerssh-session: run this through make check-ssh");

	bssh_profile_t profile;
	profile.name = QStringLiteral("kept-move");
	profile.host = QStringLiteral("127.0.0.1");
	profile.port = test_port();
	profile.user = qEnvironmentVariable("USER");
	profile.identity_file = test_key();
	profile.resume_choice = bssh_profile_t::RESUME_ALWAYS;

	const auto shows = [](bssh_session *session, const QRegularExpression &pattern, int ms) {
		QElapsedTimer timer;
		timer.start();
		QRegularExpressionMatch match;
		while (timer.elapsed() < ms) {
			QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
			match = pattern.match(session->emulator()->screen().to_text());
			if (match.hasMatch()) return match;
			QTest::qWait(20);
		}
		return match;
	};
	const auto type = [](bssh_session *session, const QString &text) {
		session->emulator()->send_paste(text);
		session->emulator()->send_char(U'\r', 0);
	};

	auto *from = new bssh_session(profile);
	connect(from, &bssh_session::host_key_unknown, from, [from](const QString &) { from->accept_host_key(); });
	from->connect_to_host();
	QRegularExpressionMatch first;
	for (int tries = 0; tries < 10 && !first.hasMatch(); ++tries) {
		type(from, QStringLiteral("export KEPT=$$; echo \"kept\"\"=$KEPT.\""));
		first = shows(from, QRegularExpression(QStringLiteral("kept=(\\d+)\\.")), 2000);
	}
	QVERIFY2(first.hasMatch(), qPrintable(from->emulator()->screen().to_text()));
	QVERIFY(from->is_kept());
	const QString shell = first.captured(1);

	QByteArray state;
	QList<int> fds;
	QString why;
	QVERIFY2(from->export_handoff(state, fds, &why), qPrintable(why));
	QVERIFY2(fds.isEmpty(), "a kept shell's move carries no descriptors");
	bssh_session *to = bssh_session::import_handoff(state, fds, nullptr, &why);
	QVERIFY2(to, qPrintable(why));
	from->release_handoff();
	delete from;

	/* However this test ends: a failure must not leave a shell on the host. */
	struct hang_up_t {
		bssh_session *session;
		~hang_up_t() {
			session->disconnect_from_host();
			QTest::qWait(300);
			delete session;
		}
	} hang_up{ to };
	connect(to, &bssh_session::host_key_unknown, to, [to](const QString &) { to->accept_host_key(); });

	/* The same shell: its pid, and the variable set before the move. */
	QRegularExpressionMatch after;
	for (int tries = 0; tries < 10 && !after.hasMatch(); ++tries) {
		type(to, QStringLiteral("echo \"sa\"\"me:$$:$KEPT.\""));
		after = shows(to, QRegularExpression(QStringLiteral("same:(\\d+):(\\d+)\\.")), 2000);
	}
	QVERIFY2(after.hasMatch(), qPrintable(to->emulator()->screen().to_text()));
	QCOMPARE(after.captured(1), shell);
	QCOMPARE(after.captured(2), shell);
	QVERIFY(to->is_kept());
}

/*
 * Typed the moment the connection is up, once: a kept shell is asked about
 * first (sec 5.6), and there is no shell channel while the question is out.
 * The transport drops what it cannot write, so this was lost, and only the
 * tests that typed in a loop got through.
 */
void live_ssh_test::typing_before_a_kept_shell_attaches_reaches_it()
{
	if (!server_available()) return;
	if (!ordinary_phase()) QSKIP("this belongs to the plain phase");
	if (!QFile::exists(qEnvironmentVariable("BSSH_TEST_SESSION_BIN")))
		QSKIP("no beerssh-session: run this through make check-ssh");

	bssh_profile_t profile;
	profile.name = QStringLiteral("kept-early");
	profile.host = QStringLiteral("127.0.0.1");
	profile.port = test_port();
	profile.user = qEnvironmentVariable("USER");
	profile.identity_file = test_key();
	profile.resume_choice = bssh_profile_t::RESUME_ALWAYS;

	auto *session = new bssh_session(profile);
	struct hang_up_t {
		bssh_session *session;
		~hang_up_t() {
			session->disconnect_from_host();
			QTest::qWait(300);
			delete session;
		}
	} hang_up{ session };
	connect(session, &bssh_session::host_key_unknown, session,
	        [session](const QString &) { session->accept_host_key(); });
	bool typed = false;
	connect(session, &bssh_session::state_changed, session, [session, &typed] {
		if (typed || session->state() != bssh_ssh_session::CONNECTED) return;
		typed = true;
		session->emulator()->send_paste(QStringLiteral("echo \"ear\"\"ly:$$.\""));
		session->emulator()->send_char(U'\r', 0);
	});
	session->connect_to_host();

	const QRegularExpression pattern(QStringLiteral("early:\\d+\\."));
	QElapsedTimer timer;
	timer.start();
	while (timer.elapsed() < 15000 && !pattern.match(session->emulator()->screen().to_text()).hasMatch())
		QTest::qWait(50);
	QVERIFY2(typed, "the session never connected");
	QVERIFY2(pattern.match(session->emulator()->screen().to_text()).hasMatch(),
	         qPrintable(session->emulator()->screen().to_text()));
	QVERIFY(session->is_kept());
}

void live_ssh_test::a_dropped_file_goes_to_the_shells_directory_by_sftp()
{
	if (!server_available()) return;
	if (!fresh_connection_expected()) {
		QSKIP("this phase has taken the link down or swapped the key before "
		       "here; a fresh connection cannot authenticate by design");
	}

	/*
	 * sec 6.4 against a real sshd: the shell cd's somewhere, the probe on
	 * a channel beside it finds that directory without the shell's help,
	 * and a file and a directory go there by SFTP on the same connection
	 * -- keeping both where the name is taken -- while the shell goes on
	 * answering.
	 */
	QTemporaryDir from;
	QTemporaryDir into;
	QVERIFY(from.isValid() && into.isValid());
	const auto write = [](const QString &path, const QByteArray &bytes) {
		QFile file(path);
		QVERIFY(file.open(QIODevice::WriteOnly));
		file.write(bytes);
	};
	write(from.filePath(QStringLiteral("notes.txt")), QByteArray(200 * 1024, 'x'));
	QVERIFY(QDir(from.path()).mkpath(QStringLiteral("tree/inner")));
	write(from.filePath(QStringLiteral("tree/inner/leaf")), "leaf");
	write(into.filePath(QStringLiteral("notes.txt")), "already here");

	bssh_ssh_session *session = bssh_ssh_session::create();
	QEventLoop loop;
	QByteArray shell;
	bssh_working_directory_t found;
	bool probed = false;
	bool copied = false;
	bool copied_ok = false;
	QStringList written;
	QString why;

	QObject::connect(session, &bssh_ssh_session::host_key_unknown,
	                  [session](const QString &) { session->accept_host_key(); });
	QObject::connect(session, &bssh_ssh_session::failed, &loop, &QEventLoop::quit);
	QObject::connect(session, &bssh_ssh_session::bytes_received, [&](const QByteArray &bytes) {
		shell += bytes;
		if (shell.contains("BSSH_CD_OK") && !probed) {
			probed = true;
			session->find_working_directory();
		}
		if (shell.contains("BSSH_AFTER_OK")) loop.quit();
	});
	QObject::connect(session, &bssh_ssh_session::working_directory_found,
	                  [&](const bssh_working_directory_t &answer) {
		found = answer;
		session->upload({ from.filePath(QStringLiteral("notes.txt")), from.filePath(QStringLiteral("tree")) },
		                answer.path);
	});
	QObject::connect(session, &bssh_ssh_session::upload_finished,
	                  [&](bool ok, const QString &, const QStringList &names, const QString &reason) {
		copied = true;
		copied_ok = ok;
		written = names;
		why = reason;
		session->send(QByteArrayLiteral("echo BSSH_AFTER_\"OK\"\n"));
	});
	QObject::connect(session, &bssh_ssh_session::state_changed,
	                  [&](bssh_ssh_session::state_t state) {
		if (state != bssh_ssh_session::CONNECTED) return;
		session->open_shell(80, 24);
		session->send(QStringLiteral("cd %1 && echo BSSH_CD_\"OK\"\n").arg(into.path()).toUtf8());
	});

	session->set_identity_file(test_key());
	session->connect_to_host(QStringLiteral("127.0.0.1"), test_port(), qEnvironmentVariable("USER"));
	QTimer guard;
	guard.setSingleShot(true);
	QObject::connect(&guard, &QTimer::timeout, &loop, &QEventLoop::quit);
	guard.start(20000);
	loop.exec();
	session->disconnect_from_host();
	delete session;

	QVERIFY2(probed, qPrintable(QStringLiteral("the shell never cd'd; saw: %1")
	                                    .arg(QString::fromLocal8Bit(shell.right(200)))));
	QVERIFY(found.proc);
	QCOMPARE(QFileInfo(found.path).canonicalFilePath(), QFileInfo(into.path()).canonicalFilePath());
	QVERIFY2(copied && copied_ok, qPrintable(why));
	QCOMPARE(written, QStringList({ QStringLiteral("notes (1).txt"), QStringLiteral("tree") }));
	QVERIFY2(shell.contains("BSSH_AFTER_OK"), "the shell did not answer after the copy");

	const auto read = [](const QString &path) {
		QFile file(path);
		return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray("<missing>");
	};
	QCOMPARE(read(into.filePath(QStringLiteral("notes.txt"))), QByteArray("already here"));
	QCOMPARE(read(into.filePath(QStringLiteral("notes (1).txt"))).size(), 200 * 1024);
	QCOMPARE(read(into.filePath(QStringLiteral("tree/inner/leaf"))), QByteArray("leaf"));
}

void live_ssh_test::a_copy_cut_off_by_a_disconnect_says_so()
{
	if (!server_available()) return;
	if (!fresh_connection_expected()) {
		QSKIP("this phase has taken the link down or swapped the key before "
		       "here; a fresh connection cannot authenticate by design");
	}

	/*
	 * The connection closing during a copy (sec 6.4): the SFTP session and
	 * the file open on it are freed by the teardown, a piece already
	 * scheduled finds nothing to do, and the copy is reported as cut off
	 * -- once, not never and not twice. The disconnect is asked for, so
	 * the connection is still there to remove the half-written file over,
	 * and it goes.
	 */
	QTemporaryDir from;
	QTemporaryDir into;
	QVERIFY(from.isValid() && into.isValid());
	{
		QFile big(from.filePath(QStringLiteral("big.bin")));
		QVERIFY(big.open(QIODevice::WriteOnly));
		const QByteArray block(1024 * 1024, 'z');
		for (int i = 0; i < 20; ++i) big.write(block);
	}

	bssh_ssh_session *session = bssh_ssh_session::create();
	QEventLoop loop;
	int finished = 0;
	bool finished_ok = true;
	QString why;
	bool cut = false;

	QObject::connect(session, &bssh_ssh_session::host_key_unknown,
	                  [session](const QString &) { session->accept_host_key(); });
	QObject::connect(session, &bssh_ssh_session::failed, &loop, &QEventLoop::quit);
	QObject::connect(session, &bssh_ssh_session::upload_progress, [&](qint64 done, qint64) {
		if (done <= 0 || cut) return;
		cut = true;
		session->disconnect_from_host();
	});
	QObject::connect(session, &bssh_ssh_session::upload_finished,
	                  [&](bool ok, const QString &, const QStringList &, const QString &reason) {
		++finished;
		finished_ok = ok;
		why = reason;
		QTimer::singleShot(500, &loop, &QEventLoop::quit);
	});
	QObject::connect(session, &bssh_ssh_session::state_changed,
	                  [&](bssh_ssh_session::state_t state) {
		if (state != bssh_ssh_session::CONNECTED) return;
		session->open_shell(80, 24);
		session->upload({ from.filePath(QStringLiteral("big.bin")) }, into.path());
	});

	session->set_identity_file(test_key());
	session->connect_to_host(QStringLiteral("127.0.0.1"), test_port(), qEnvironmentVariable("USER"));
	QTimer guard;
	guard.setSingleShot(true);
	QObject::connect(&guard, &QTimer::timeout, &loop, &QEventLoop::quit);
	guard.start(20000);
	loop.exec();
	delete session;

	QVERIFY2(cut, "the copy never reported a piece sent, so it was not cut off");
	QCOMPARE(finished, 1);
	QVERIFY2(!finished_ok, "a copy cut off by a disconnect reported success");
	QVERIFY2(!why.isEmpty(), "and said nothing about why");
	QVERIFY2(!QFileInfo::exists(into.filePath(QStringLiteral("big.bin"))),
	         "a disconnect left the half-written file behind");
}

void live_ssh_test::a_copy_can_be_stopped_and_leaves_nothing_half_written()
{
	if (!server_available()) return;
	if (!fresh_connection_expected()) {
		QSKIP("this phase has taken the link down or swapped the key before "
		       "here; a fresh connection cannot authenticate by design");
	}

	/* Stopped mid-copy: reported as stopped, the half-written file gone,
	 * and the shell on the same connection still answering. */
	QTemporaryDir from;
	QTemporaryDir into;
	QVERIFY(from.isValid() && into.isValid());
	{
		QFile big(from.filePath(QStringLiteral("big.bin")));
		QVERIFY(big.open(QIODevice::WriteOnly));
		const QByteArray block(1024 * 1024, 'z');
		for (int i = 0; i < 20; ++i) big.write(block);
	}

	bssh_ssh_session *session = bssh_ssh_session::create();
	QEventLoop loop;
	QByteArray shell;
	bool stopped_once = false;
	bool finished = false;
	bool finished_ok = true;
	QString why;

	QObject::connect(session, &bssh_ssh_session::host_key_unknown,
	                  [session](const QString &) { session->accept_host_key(); });
	QObject::connect(session, &bssh_ssh_session::failed, &loop, &QEventLoop::quit);
	QObject::connect(session, &bssh_ssh_session::bytes_received, [&](const QByteArray &bytes) {
		shell += bytes;
		if (shell.contains("BSSH_AFTER_OK")) loop.quit();
	});
	QObject::connect(session, &bssh_ssh_session::upload_progress, [&](qint64 done, qint64) {
		if (done <= 0 || stopped_once) return;
		stopped_once = true;
		session->cancel_upload();
	});
	QObject::connect(session, &bssh_ssh_session::upload_finished,
	                  [&](bool ok, const QString &, const QStringList &, const QString &reason) {
		finished = true;
		finished_ok = ok;
		why = reason;
		session->send(QByteArrayLiteral("echo BSSH_AFTER_\"OK\"\n"));
	});
	QObject::connect(session, &bssh_ssh_session::state_changed,
	                  [&](bssh_ssh_session::state_t state) {
		if (state != bssh_ssh_session::CONNECTED) return;
		session->open_shell(80, 24);
		session->upload({ from.filePath(QStringLiteral("big.bin")) }, into.path());
	});

	session->set_identity_file(test_key());
	session->connect_to_host(QStringLiteral("127.0.0.1"), test_port(), qEnvironmentVariable("USER"));
	QTimer guard;
	guard.setSingleShot(true);
	QObject::connect(&guard, &QTimer::timeout, &loop, &QEventLoop::quit);
	guard.start(20000);
	loop.exec();
	session->disconnect_from_host();
	delete session;

	QVERIFY2(stopped_once, "the copy never reported a piece sent");
	QVERIFY2(finished && !finished_ok, "a stopped copy did not say it stopped");
	QCOMPARE(why, QString::fromLatin1(BSSH_COPY_STOPPED));
	QVERIFY2(!QFileInfo::exists(into.filePath(QStringLiteral("big.bin"))), "a stopped copy left its file");
	QVERIFY2(shell.contains("BSSH_AFTER_OK"), "the shell did not answer after the stop");
}

void live_ssh_test::a_session_copying_a_file_is_not_moved_to_another_process()
{
	if (!test_port()) QSKIP("no test server; run make check-ssh");
	if (!ordinary_phase()) QSKIP("the host key has been swapped; authentication is refused by design here");

	/*
	 * A move carries the shell's channel and nothing else (sec 8.4). A
	 * copy under way (sec 6.4) has an SFTP channel of its own, whose next
	 * piece would be written into a connection another process owned by
	 * then -- so the move is refused, naming the copy, and goes ahead once
	 * the copy is over.
	 */
	QTemporaryDir from;
	QTemporaryDir into;
	QVERIFY(from.isValid() && into.isValid());
	{
		QFile big(from.filePath(QStringLiteral("big.bin")));
		QVERIFY(big.open(QIODevice::WriteOnly));
		const QByteArray block(1024 * 1024, 'z');
		for (int i = 0; i < 20; ++i) big.write(block);
	}

	bssh_profile_t profile;
	profile.name = QStringLiteral("copy-move-test");
	profile.host = QStringLiteral("127.0.0.1");
	profile.port = test_port();
	profile.user = qEnvironmentVariable("USER");
	profile.identity_file = test_key();

	bssh_session *session = new bssh_session(profile);
	session->resize(80, 12);
	QObject::connect(session, &bssh_session::host_key_unknown, session, [session] { session->accept_host_key(); });
	session->connect_to_host();
	QTRY_COMPARE_WITH_TIMEOUT(session->state(), bssh_ssh_session::CONNECTED, 15000);

	QSignalSpy progress(session, &bssh_session::upload_progress);
	QSignalSpy finished(session, &bssh_session::upload_finished);
	session->upload({ from.filePath(QStringLiteral("big.bin")) }, into.path());
	QTRY_VERIFY_WITH_TIMEOUT(!progress.isEmpty() && progress.last().at(0).toLongLong() > 0, 15000);

	QByteArray state;
	QList<int> fds;
	QString why;
	if (finished.isEmpty()) {
		QVERIFY2(!session->export_handoff(state, fds, &why), "moved with a copy running on the connection");
		QVERIFY2(why.contains(QStringLiteral("copy")), qPrintable(why));
	}

	QTRY_VERIFY_WITH_TIMEOUT(!finished.isEmpty(), 30000);
	QVERIFY2(finished.first().at(0).toBool(), qPrintable(finished.first().at(3).toString()));
	QCOMPARE(QFileInfo(into.filePath(QStringLiteral("big.bin"))).size(), qint64(20 * 1024 * 1024));

	/* Over, the move is allowed again. */
	QVERIFY2(session->export_handoff(state, fds, &why), qPrintable(why));
	session->resume_handoff();
	delete session;
}

namespace {

/* A session to the test server, connected; null when it did not connect. */
bssh_session *connected_session(const QString &name) {
	bssh_profile_t profile;
	profile.name = name;
	profile.host = QStringLiteral("127.0.0.1");
	profile.port = test_port();
	profile.user = qEnvironmentVariable("USER");
	profile.identity_file = test_key();

	bssh_session *session = new bssh_session(profile);
	session->resize(80, 12);
	QObject::connect(session, &bssh_session::host_key_unknown, session, [session] { session->accept_host_key(); });
	session->connect_to_host();
	QElapsedTimer waited;
	waited.start();
	while (session->state() != bssh_ssh_session::CONNECTED && waited.elapsed() < 15000)
		QTest::qWait(50);
	if (session->state() == bssh_ssh_session::CONNECTED) return session;
	delete session;
	return nullptr;
}

const bssh_remote_entry_t *entry_named(const QList<bssh_remote_entry_t> &entries, const QString &name) {
	for (const bssh_remote_entry_t &entry : entries)
		if (entry.name == name) return &entry;
	return nullptr;
}

}

void live_ssh_test::the_file_panel_lists_a_remote_directory()
{
	if (!server_available()) return;
	/* The plain phase's: the phases that break the link wait on a session of
	 * their own, and these copies ran first and outlasted that wait. */
	if (!ordinary_phase()) QSKIP("this belongs to the plain phase");
	if (!fresh_connection_expected()) {
		QSKIP("this phase has taken the link down or swapped the key before "
		       "here; a fresh connection cannot authenticate by design");
	}

	/*
	 * The file panel's listing (sec 6.4), over SFTP on the session's own
	 * connection: every entry but . and .., each said for what it is, a
	 * link to a directory said to lead to one, the path as the server
	 * canonicalises it, the home directory for an empty path, and a
	 * directory that is not there said so rather than listed empty.
	 */
	QTemporaryDir there;
	QVERIFY(there.isValid());
	{
		QFile file(there.filePath(QStringLiteral("notes.txt")));
		QVERIFY(file.open(QIODevice::WriteOnly));
		file.write(QByteArray(1234, 'n'));
	}
	QVERIFY(QFile::setPermissions(there.filePath(QStringLiteral("notes.txt")),
	                              QFileDevice::ReadOwner | QFileDevice::WriteOwner));
	QVERIFY(QDir(there.path()).mkdir(QStringLiteral("inner")));
	QVERIFY(QFile::link(there.filePath(QStringLiteral("inner")), there.filePath(QStringLiteral("to-inner"))));
	QVERIFY(QFile::link(there.filePath(QStringLiteral("notes.txt")), there.filePath(QStringLiteral("to-notes"))));

	bssh_session *session = connected_session(QStringLiteral("list-test"));
	QVERIFY2(session, "the test server did not take the connection");
	QSignalSpy listed(session, &bssh_session::directory_listed);

	/* By a path with a dot in it, to see it canonicalised. */
	session->list_directory(there.path() + QStringLiteral("/inner/.."));
	QTRY_VERIFY_WITH_TIMEOUT(listed.size() == 1, 15000);
	QCOMPARE(listed.at(0).at(2).toString(), QString());
	QCOMPARE(listed.at(0).at(0).toString(), QFileInfo(there.path()).canonicalFilePath());
	const auto entries = listed.at(0).at(1).value<QList<bssh_remote_entry_t>>();
	QCOMPARE(entries.size(), 4);
	const bssh_remote_entry_t *notes = entry_named(entries, QStringLiteral("notes.txt"));
	QVERIFY(notes);
	QCOMPARE(notes->kind, bssh_remote_entry_t::FILE);
	QCOMPARE(notes->size, qint64(1234));
	QCOMPARE(notes->permissions, quint32(0600));
	QCOMPARE(notes->modified.toSecsSinceEpoch(),
	         QFileInfo(there.filePath(QStringLiteral("notes.txt"))).lastModified().toSecsSinceEpoch());
	QCOMPARE(entry_named(entries, QStringLiteral("inner"))->kind, bssh_remote_entry_t::DIRECTORY);
	QCOMPARE(entry_named(entries, QStringLiteral("to-inner"))->kind, bssh_remote_entry_t::LINK);
	QVERIFY(entry_named(entries, QStringLiteral("to-inner"))->leads_to_directory);
	QVERIFY(!entry_named(entries, QStringLiteral("to-notes"))->leads_to_directory);

	/* Two asked at once: both answered, in order. */
	session->list_directory(QString());
	session->list_directory(there.filePath(QStringLiteral("not-here")));
	QTRY_VERIFY_WITH_TIMEOUT(listed.size() == 3, 15000);
	/* The account's home as sshd knows it: the suite moves HOME elsewhere. */
	const struct passwd *account = getpwuid(getuid());
	QVERIFY(account);
	QCOMPARE(listed.at(1).at(0).toString(), QFileInfo(QString::fromLocal8Bit(account->pw_dir)).canonicalFilePath());
	QCOMPARE(listed.at(1).at(2).toString(), QString());
	QVERIFY2(!listed.at(2).at(2).toString().isEmpty(), "a missing directory was listed as empty");
	QVERIFY(listed.at(2).at(1).value<QList<bssh_remote_entry_t>>().isEmpty());

	/* Nothing held open after a listing: the move is allowed. */
	QByteArray state;
	QList<int> fds;
	QString why;
	QVERIFY2(session->export_handoff(state, fds, &why), qPrintable(why));
	session->resume_handoff();
	delete session;
}

void live_ssh_test::files_come_back_from_the_remote_never_over_what_is_here()
{
	if (!server_available()) return;
	/* The plain phase's: the phases that break the link wait on a session of
	 * their own, and these copies ran first and outlasted that wait. */
	if (!ordinary_phase()) QSKIP("this belongs to the plain phase");
	if (!fresh_connection_expected()) {
		QSKIP("this phase has taken the link down or swapped the key before "
		       "here; a fresh connection cannot authenticate by design");
	}

	/*
	 * The upload's mirror (sec 6.4): a file and a tree copied from the
	 * other end into a local directory. A name already here is kept and
	 * the copy takes a free one beside it, as a drop does; a tree comes
	 * whole, a link to a file as the file and a link to a directory left
	 * out, as the upload leaves one out.
	 */
	QTemporaryDir there;
	QTemporaryDir here;
	QVERIFY(there.isValid() && here.isValid());
	const auto write = [](const QString &path, const QByteArray &bytes) {
		QFile file(path);
		QVERIFY(file.open(QIODevice::WriteOnly));
		file.write(bytes);
	};
	QByteArray big(300 * 1024, '\0');
	for (int i = 0; i < big.size(); ++i) big[i] = char(i * 7);
	write(there.filePath(QStringLiteral("notes.txt")), big);
	QVERIFY(QDir(there.path()).mkpath(QStringLiteral("tree/inner")));
	write(there.filePath(QStringLiteral("tree/inner/leaf")), "leaf");
	write(there.filePath(QStringLiteral("tree/top")), "top");
	QVERIFY(QFile::link(there.filePath(QStringLiteral("tree/top")), there.filePath(QStringLiteral("tree/to-top"))));
	QVERIFY(QFile::link(there.filePath(QStringLiteral("tree/inner")), there.filePath(QStringLiteral("tree/to-inner"))));
	write(here.filePath(QStringLiteral("notes.txt")), "already here");

	bssh_session *session = connected_session(QStringLiteral("download-test"));
	QVERIFY2(session, "the test server did not take the connection");
	QSignalSpy finished(session, &bssh_session::download_finished);
	session->download({ there.filePath(QStringLiteral("notes.txt")), there.filePath(QStringLiteral("tree")) },
	                  here.path());
	QVERIFY(session->download_in_progress());
	QTRY_VERIFY_WITH_TIMEOUT(!finished.isEmpty(), 20000);
	QVERIFY2(finished.at(0).at(0).toBool(), qPrintable(finished.at(0).at(3).toString()));
	QCOMPARE(finished.at(0).at(2).toStringList(),
	         QStringList({ QStringLiteral("notes (1).txt"), QStringLiteral("tree") }));
	QVERIFY(!session->download_in_progress());
	delete session;

	const auto read = [](const QString &path) {
		QFile file(path);
		return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray("<missing>");
	};
	QCOMPARE(read(here.filePath(QStringLiteral("notes.txt"))), QByteArray("already here"));
	QVERIFY(read(here.filePath(QStringLiteral("notes (1).txt"))) == big);
	QCOMPARE(read(here.filePath(QStringLiteral("tree/inner/leaf"))), QByteArray("leaf"));
	QCOMPARE(read(here.filePath(QStringLiteral("tree/top"))), QByteArray("top"));
	QCOMPARE(read(here.filePath(QStringLiteral("tree/to-top"))), QByteArray("top"));
	QVERIFY2(!QFileInfo::exists(here.filePath(QStringLiteral("tree/to-inner"))),
	         "a link to a directory was followed");
}

void live_ssh_test::a_copy_back_can_be_stopped_and_leaves_nothing_half_written()
{
	if (!server_available()) return;
	/* The plain phase's: the phases that break the link wait on a session of
	 * their own, and these copies ran first and outlasted that wait. */
	if (!ordinary_phase()) QSKIP("this belongs to the plain phase");
	if (!fresh_connection_expected()) {
		QSKIP("this phase has taken the link down or swapped the key before "
		       "here; a fresh connection cannot authenticate by design");
	}

	/* Stopped mid-copy: reported as stopped, the half-written local file
	 * gone, and the move of the session allowed again after it. */
	QTemporaryDir there;
	QTemporaryDir here;
	QVERIFY(there.isValid() && here.isValid());
	{
		QFile big(there.filePath(QStringLiteral("big.bin")));
		QVERIFY(big.open(QIODevice::WriteOnly));
		const QByteArray block(1024 * 1024, 'z');
		for (int i = 0; i < 20; ++i) big.write(block);
	}

	bssh_session *session = connected_session(QStringLiteral("download-stop-test"));
	QVERIFY2(session, "the test server did not take the connection");
	QSignalSpy finished(session, &bssh_session::download_finished);
	QByteArray state;
	QList<int> fds;
	QString why;
	bool stopped = false;
	bool refused = false;
	QString refusal;
	/* Stopped from the first piece's report, so it cannot finish first. */
	QObject::connect(session, &bssh_session::download_progress, session, [&](qint64 done, qint64) {
		if (done <= 0 || stopped) return;
		stopped = true;
		refused = !session->export_handoff(state, fds, &refusal);
		session->cancel_download();
	});
	session->download({ there.filePath(QStringLiteral("big.bin")) }, here.path());
	QTRY_VERIFY_WITH_TIMEOUT(!finished.isEmpty(), 15000);
	QVERIFY2(stopped, "the copy never reported a piece");
	QVERIFY2(refused, "moved with a copy running on the connection");
	QVERIFY2(refusal.contains(QStringLiteral("copy")), qPrintable(refusal));
	QVERIFY2(!finished.at(0).at(0).toBool(), "a stopped copy said it finished");
	QCOMPARE(finished.at(0).at(3).toString(), QString::fromLatin1(BSSH_COPY_STOPPED));
	QVERIFY2(!QFileInfo::exists(here.filePath(QStringLiteral("big.bin"))), "a stopped copy left its file");

	QVERIFY2(session->export_handoff(state, fds, &why), qPrintable(why));
	session->resume_handoff();
	delete session;
}

void live_ssh_test::the_file_panel_browses_and_copies_both_ways()
{
	if (!server_available()) return;
	/* The plain phase's: the phases that break the link wait on a session of
	 * their own, and these copies ran first and outlasted that wait. */
	if (!ordinary_phase()) QSKIP("this belongs to the plain phase");
	if (!fresh_connection_expected()) {
		QSKIP("this phase has taken the link down or swapped the key before "
		       "here; a fresh connection cannot authenticate by design");
	}

	/*
	 * The panel itself (sec 6.4), on a real connection: directories
	 * before files whatever their names, a directory opened by
	 * activating it, Up back out, a file activated copied into the
	 * download directory, and local files dropped on it copied into the
	 * directory it shows -- and shown there.
	 */
	QTemporaryDir there;
	QTemporaryDir here;
	QTemporaryDir from;
	QVERIFY(there.isValid() && here.isValid() && from.isValid());
	const auto write = [](const QString &path, const QByteArray &bytes) {
		QFile file(path);
		QVERIFY(file.open(QIODevice::WriteOnly));
		file.write(bytes);
	};
	write(there.filePath(QStringLiteral("a-file")), "a");
	QVERIFY(QDir(there.path()).mkdir(QStringLiteral("z-dir")));
	write(there.filePath(QStringLiteral("z-dir/inside")), "inside");
	write(from.filePath(QStringLiteral("sent.txt")), "sent");

	bssh_session *session = connected_session(QStringLiteral("panel-test"));
	QVERIFY2(session, "the test server did not take the connection");
	bssh_file_panel panel(session);
	panel.set_download_directory(here.path());
	QSignalSpy listed(&panel, &bssh_file_panel::listed);

	panel.open_directory(there.path());
	QTRY_VERIFY_WITH_TIMEOUT(listed.size() == 1, 15000);
	QCOMPARE(panel.path(), QFileInfo(there.path()).canonicalFilePath());
	QCOMPARE(panel.entries().size(), 2);
	QCOMPARE(panel.entries().at(0).name, QStringLiteral("z-dir"));
	QCOMPARE(panel.entries().at(1).name, QStringLiteral("a-file"));

	QTreeWidget *list = panel.findChild<QTreeWidget *>(QStringLiteral("file-panel-list"));
	QVERIFY(list);
	emit list->itemActivated(list->topLevelItem(0), 0);
	QTRY_VERIFY_WITH_TIMEOUT(listed.size() == 2, 15000);
	QCOMPARE(panel.path(), QFileInfo(there.filePath(QStringLiteral("z-dir"))).canonicalFilePath());
	QCOMPARE(panel.entries().size(), 1);

	QSignalSpy finished(session, &bssh_session::download_finished);
	list->setCurrentItem(list->topLevelItem(0));
	emit list->itemActivated(list->topLevelItem(0), 0);
	QTRY_VERIFY_WITH_TIMEOUT(!finished.isEmpty(), 15000);
	QVERIFY2(finished.at(0).at(0).toBool(), qPrintable(finished.at(0).at(3).toString()));
	QFile came(here.filePath(QStringLiteral("inside")));
	QVERIFY(came.open(QIODevice::ReadOnly));
	QCOMPARE(came.readAll(), QByteArray("inside"));

	/* What a drop on it does; Qt swallows a synthetic QDropEvent. */
	QSignalSpy uploaded(session, &bssh_session::upload_finished);
	QVERIFY(panel.copy_here({ from.filePath(QStringLiteral("sent.txt")) }));
	QTRY_VERIFY_WITH_TIMEOUT(!uploaded.isEmpty(), 15000);
	QVERIFY2(uploaded.at(0).at(0).toBool(), qPrintable(uploaded.at(0).at(3).toString()));
	QTRY_VERIFY_WITH_TIMEOUT(listed.size() == 3, 15000);
	QCOMPARE(panel.entries().size(), 2);
	QFile sent(there.filePath(QStringLiteral("z-dir/sent.txt")));
	QVERIFY(sent.open(QIODevice::ReadOnly));
	QCOMPARE(sent.readAll(), QByteArray("sent"));

	QToolButton *up = nullptr;
	for (QToolButton *button : panel.findChildren<QToolButton *>())
		if (button->accessibleName() == QStringLiteral("Up a directory")) up = button;
	QVERIFY(up);
	up->click();
	QTRY_VERIFY_WITH_TIMEOUT(listed.size() == 4, 15000);
	QCOMPARE(panel.path(), QFileInfo(there.path()).canonicalFilePath());
	delete session;
}

void live_ssh_test::the_file_panel_renames_makes_and_removes()
{
	if (!server_available()) return;
	/* The plain phase's: the phases that break the link wait on a session of
	 * their own, and these copies ran first and outlasted that wait. */
	if (!ordinary_phase()) QSKIP("this belongs to the plain phase");
	if (!fresh_connection_expected()) {
		QSKIP("this phase has taken the link down or swapped the key before "
		       "here; a fresh connection cannot authenticate by design");
	}

	/*
	 * The panel's changes (sec 6.4), each followed by the listing: a
	 * rename, refused where the new name is taken -- the server's
	 * posix-rename would replace it -- and refused for a name with a
	 * slash; a new folder; and a removal of a file and a tree together,
	 * the tree's link to a directory outside it removed as a link and
	 * what it led to left alone.
	 */
	QTemporaryDir there;
	QTemporaryDir outside;
	QVERIFY(there.isValid() && outside.isValid());
	const auto write = [](const QString &path, const QByteArray &bytes) {
		QFile file(path);
		QVERIFY(file.open(QIODevice::WriteOnly));
		file.write(bytes);
	};
	write(there.filePath(QStringLiteral("old.txt")), "old");
	write(there.filePath(QStringLiteral("taken.txt")), "taken");
	QVERIFY(QDir(there.path()).mkpath(QStringLiteral("tree/deep/deeper")));
	write(there.filePath(QStringLiteral("tree/deep/deeper/leaf")), "leaf");
	write(outside.filePath(QStringLiteral("keep")), "keep");
	QVERIFY(QFile::link(outside.path(), there.filePath(QStringLiteral("tree/out"))));

	bssh_session *session = connected_session(QStringLiteral("panel-change-test"));
	QVERIFY2(session, "the test server did not take the connection");
	bssh_file_panel panel(session);
	QSignalSpy listed(&panel, &bssh_file_panel::listed);
	QSignalSpy changed(session, &bssh_session::remote_changed);
	panel.open_directory(there.path());
	QTRY_VERIFY_WITH_TIMEOUT(listed.size() == 1, 15000);

	QVERIFY(!panel.rename_entry(QStringLiteral("old.txt"), QStringLiteral("a/b")));
	QVERIFY(panel.rename_entry(QStringLiteral("old.txt"), QStringLiteral("taken.txt")));
	QTRY_VERIFY_WITH_TIMEOUT(listed.size() == 2, 15000);
	QVERIFY2(!changed.last().at(0).toBool(), "a rename replaced what was there");
	QFile taken(there.filePath(QStringLiteral("taken.txt")));
	QVERIFY(taken.open(QIODevice::ReadOnly));
	QCOMPARE(taken.readAll(), QByteArray("taken"));

	QVERIFY(panel.rename_entry(QStringLiteral("old.txt"), QStringLiteral("new.txt")));
	QTRY_VERIFY_WITH_TIMEOUT(listed.size() == 3, 15000);
	QVERIFY2(changed.last().at(0).toBool(), qPrintable(changed.last().at(2).toString()));
	QVERIFY(QFileInfo::exists(there.filePath(QStringLiteral("new.txt"))));
	QVERIFY(!QFileInfo::exists(there.filePath(QStringLiteral("old.txt"))));

	QVERIFY(panel.make_folder(QStringLiteral("made")));
	QTRY_VERIFY_WITH_TIMEOUT(listed.size() == 4, 15000);
	QVERIFY(QFileInfo(there.filePath(QStringLiteral("made"))).isDir());

	QVERIFY(panel.remove_entries({ QStringLiteral("new.txt"), QStringLiteral("tree") }));
	QTRY_VERIFY_WITH_TIMEOUT(listed.size() == 5, 20000);
	QVERIFY2(changed.last().at(0).toBool(), qPrintable(changed.last().at(2).toString()));
	QVERIFY(!QFileInfo::exists(there.filePath(QStringLiteral("new.txt"))));
	QVERIFY(!QFileInfo::exists(there.filePath(QStringLiteral("tree"))));
	QVERIFY2(QFileInfo::exists(outside.filePath(QStringLiteral("keep"))), "a removal followed a link out");
	QStringList names;
	for (const bssh_remote_entry_t &entry : panel.entries()) names << entry.name;
	QCOMPARE(names, QStringList({ QStringLiteral("made"), QStringLiteral("taken.txt") }));
	delete session;
}

void live_ssh_test::browsing_goes_on_while_a_copy_runs()
{
	if (!server_available()) return;
	/* The plain phase's: the phases that break the link wait on a session of
	 * their own, and these copies ran first and outlasted that wait. */
	if (!ordinary_phase()) QSKIP("this belongs to the plain phase");
	if (!fresh_connection_expected()) {
		QSKIP("this phase has taken the link down or swapped the key before "
		       "here; a fresh connection cannot authenticate by design");
	}

	/*
	 * The panel browses while a copy runs (sec 6.4): the copy and a
	 * listing are separate jobs on the worker, each a piece per turn, so
	 * a listing asked for mid-copy is answered between the copy's pieces
	 * rather than after it. Five listings, one after another from the
	 * copy's first report, every one answered while the copy is still
	 * going -- a listing that waited for the copy would arrive after it.
	 */
	QTemporaryDir there;
	QTemporaryDir here;
	QVERIFY(there.isValid() && here.isValid());
	{
		QFile big(there.filePath(QStringLiteral("big.bin")));
		QVERIFY(big.open(QIODevice::WriteOnly));
		const QByteArray block(1024 * 1024, 'b');
		for (int i = 0; i < 100; ++i) big.write(block);
	}
	QVERIFY(QDir(there.path()).mkdir(QStringLiteral("inner")));

	bssh_session *session = connected_session(QStringLiteral("browse-while-copying"));
	QVERIFY2(session, "the test server did not take the connection");
	bool copying = false;
	bool copied = false;
	int answered_mid_copy = 0;
	int answered = 0;
	qint64 slowest = 0;
	QElapsedTimer asked;
	QObject::connect(session, &bssh_session::directory_listed, session,
	                  [&](const QString &, const QList<bssh_remote_entry_t> &, const QString &) {
		++answered;
		slowest = qMax(slowest, asked.elapsed());
		if (!copied) ++answered_mid_copy;
		if (answered < 5) {
			asked.restart();
			session->list_directory(answered % 2 ? there.filePath(QStringLiteral("inner")) : there.path());
		}
	});
	QObject::connect(session, &bssh_session::download_progress, session, [&](qint64 done, qint64) {
		if (done <= 0 || copying) return;
		copying = true;
		asked.start();
		session->list_directory(there.path());
	});
	QObject::connect(session, &bssh_session::download_finished, session,
	                  [&](bool, const QString &, const QStringList &, const QString &) { copied = true; });
	session->download({ there.filePath(QStringLiteral("big.bin")) }, here.path());
	QTRY_VERIFY_WITH_TIMEOUT(copied && answered == 5, 60000);
	QVERIFY2(answered_mid_copy == 5,
	         qPrintable(QStringLiteral("%1 of 5 listings were answered while the copy ran; the slowest took %2 ms")
	                            .arg(answered_mid_copy).arg(slowest)));
	QCOMPARE(QFileInfo(here.filePath(QStringLiteral("big.bin"))).size(), qint64(100 * 1024 * 1024));
	qInfo("browsing during a 100 MB copy: the slowest of 5 listings took %lld ms", slowest);
	delete session;
}

void live_ssh_test::a_file_dragged_out_is_staged_before_it_is_dropped()
{
	if (!server_available()) return;
	/* The plain phase's: the phases that break the link wait on a session of
	 * their own, and these copies ran first and outlasted that wait. */
	if (!ordinary_phase()) QSKIP("this belongs to the plain phase");
	if (!fresh_connection_expected()) {
		QSKIP("this phase has taken the link down or swapped the key before "
		       "here; a fresh connection cannot authenticate by design");
	}

	/*
	 * A drag out of the panel (sec 6.4): the drop is answered when it is
	 * asked, with the best there is by then. Before the staged copy is
	 * whole, an sftp:// link naming the host as the profile does; once it
	 * is, a file:// URL to a copy identical to the host's. While another
	 * copy back runs, nothing is staged and the link is all there is.
	 */
	QTemporaryDir there;
	QVERIFY(there.isValid());
	QByteArray bytes(256 * 1024, '\0');
	for (int i = 0; i < bytes.size(); ++i) bytes[i] = char(i * 13 + 5);
	{
		QFile file(there.filePath(QStringLiteral("dragged.bin")));
		QVERIFY(file.open(QIODevice::WriteOnly));
		file.write(bytes);
	}

	bssh_session *session = connected_session(QStringLiteral("drag-test"));
	QVERIFY2(session, "the test server did not take the connection");
	bssh_file_panel panel(session);
	QSignalSpy listed(&panel, &bssh_file_panel::listed);
	panel.open_directory(there.path());
	QTRY_VERIFY_WITH_TIMEOUT(listed.size() == 1, 15000);
	QTreeWidget *list = panel.findChild<QTreeWidget *>(QStringLiteral("file-panel-list"));
	QVERIFY(list && list->topLevelItemCount() == 1);
	list->topLevelItem(0)->setSelected(true);

	QSignalSpy finished(session, &bssh_session::download_finished);
	QPointer<bssh_remote_drag> data = panel.drag_data_for_selection();
	QVERIFY(data);
	const QString remote_path = QFileInfo(there.filePath(QStringLiteral("dragged.bin"))).canonicalFilePath();
	if (!data->staged()) {
		/* Not whole yet: the mounted copy where FUSE is to be had, else
		 * the link naming the host as the profile does. */
		const QUrl first = data->urls_now().value(0);
		if (bssh_fuse_shelf::available()) {
			QVERIFY2(first.isLocalFile() && first.toLocalFile().startsWith(bssh_fuse_shelf::mount_point()),
			         qPrintable(first.toString()));
		} else {
			QCOMPARE(first.scheme(), QStringLiteral("sftp"));
			QCOMPARE(first.host(), QStringLiteral("127.0.0.1"));
			QCOMPARE(first.port(22), int(test_port()));
			QCOMPARE(first.path(), remote_path);
		}
	}
	QTRY_VERIFY_WITH_TIMEOUT(!finished.isEmpty(), 15000);
	QVERIFY(data->staged());
	const QList<QUrl> dropped = data->urls_now();
	QCOMPARE(dropped.size(), 1);
	QVERIFY(dropped.first().isLocalFile());
	QVERIFY2(QString::fromUtf8(data->data(QStringLiteral("text/uri-list"))).startsWith(QStringLiteral("file://")),
	         "the drop's URL list is not the staged copy");
	QFile staged(dropped.first().toLocalFile());
	QVERIFY(staged.open(QIODevice::ReadOnly));
	QVERIFY2(staged.readAll() == bytes, "the staged copy differs from the host's");

	/* A drag let go over nothing: its staging stops and what it wrote
	 * goes -- a 40 MB file abandoned is not copied for nothing. */
	{
		QFile big(there.filePath(QStringLiteral("abandoned.bin")));
		QVERIFY(big.open(QIODevice::WriteOnly));
		const QByteArray block(1024 * 1024, 'a');
		for (int i = 0; i < 40; ++i) big.write(block);
	}
	panel.open_directory(there.path());
	QTRY_VERIFY_WITH_TIMEOUT(listed.size() == 2, 15000);
	list->clearSelection();
	for (int i = 0; i < list->topLevelItemCount(); ++i)
		if (list->topLevelItem(i)->text(0) == QStringLiteral("abandoned.bin")) list->topLevelItem(i)->setSelected(true);
	QPointer<bssh_remote_drag> abandoned = panel.drag_data_for_selection();
	QVERIFY(abandoned && session->download_in_progress());
	QSignalSpy stopped(session, &bssh_session::download_finished);
	panel.drag_ended(Qt::IgnoreAction);
	QTRY_VERIFY_WITH_TIMEOUT(!stopped.isEmpty(), 15000);
	QCOMPARE(stopped.last().at(3).toString(), QString::fromLatin1(BSSH_COPY_STOPPED));
	const QString staged_dir = stopped.last().at(1).toString();
	QVERIFY2(!QFileInfo::exists(staged_dir), qPrintable(staged_dir + QStringLiteral(" was left behind")));
	delete abandoned;

	/* Past the limit and with no mount to show it on, nothing is staged
	 * and the link is all there is; with the mount, a large file is what
	 * staging is for, and it is staged. */
	panel.set_staging_limit(1024);
	QPointer<bssh_remote_drag> large = panel.drag_data_for_selection();
	QVERIFY(large);
	if (bssh_fuse_shelf::available()) {
		QVERIFY(session->download_in_progress());
		panel.drag_ended(Qt::IgnoreAction);
		QTRY_VERIFY_WITH_TIMEOUT(!session->download_in_progress(), 15000);
	} else {
		QVERIFY(!session->download_in_progress());
		QCOMPARE(large->urls_now().value(0).scheme(), QStringLiteral("sftp"));
	}
	panel.set_staging_limit(64 * 1024 * 1024);
	delete large;

	/* With a copy back running, the drag has the link alone. */
	QTemporaryDir here;
	QVERIFY(here.isValid());
	{
		QFile big(there.filePath(QStringLiteral("big.bin")));
		QVERIFY(big.open(QIODevice::WriteOnly));
		const QByteArray block(1024 * 1024, 'g');
		for (int i = 0; i < 40; ++i) big.write(block);
	}
	session->download({ there.filePath(QStringLiteral("big.bin")) }, here.path());
	QVERIFY(session->download_in_progress());
	list->clearSelection();
	for (int i = 0; i < list->topLevelItemCount(); ++i)
		if (list->topLevelItem(i)->text(0) == QStringLiteral("dragged.bin")) list->topLevelItem(i)->setSelected(true);
	QPointer<bssh_remote_drag> busy = panel.drag_data_for_selection();
	QVERIFY(busy);
	QVERIFY(!busy->staged());
	QCOMPARE(busy->urls_now().value(0).scheme(), QStringLiteral("sftp"));
	session->cancel_download();
	QTRY_VERIFY_WITH_TIMEOUT(!session->download_in_progress(), 15000);
	delete data;
	delete busy;
	delete session;
}

#if QT_CONFIG(xcb)
namespace {

xcb_atom_t test_atom(xcb_connection_t *connection, const char *name) {
	xcb_intern_atom_reply_t *reply = xcb_intern_atom_reply(connection,
	        xcb_intern_atom(connection, 0, uint16_t(qstrlen(name)), name), nullptr);
	const xcb_atom_t atom = reply ? reply->atom : xcb_atom_t(XCB_ATOM_NONE);
	free(reply);
	return atom;
}

QByteArray read_direct_save(xcb_connection_t *connection, xcb_window_t window) {
	xcb_get_property_reply_t *reply = xcb_get_property_reply(connection,
	        xcb_get_property(connection, 0, window, test_atom(connection, "XdndDirectSave0"),
	                         XCB_GET_PROPERTY_TYPE_ANY, 0, 4096), nullptr);
	QByteArray value;
	if (reply) {
		value = QByteArray(static_cast<const char *>(xcb_get_property_value(reply)),
		                   xcb_get_property_value_length(reply));
		free(reply);
	}
	return value;
}

/* What a file manager does at an XDS drop: its answer, on the source. */
void write_direct_save(xcb_connection_t *connection, xcb_window_t window, const QByteArray &url) {
	xcb_change_property(connection, XCB_PROP_MODE_REPLACE, window, test_atom(connection, "XdndDirectSave0"),
	                    test_atom(connection, "text/plain"), 8, uint32_t(url.size()), url.constData());
	xcb_flush(connection);
}

}
#endif

void live_ssh_test::a_file_dragged_out_is_saved_where_the_file_manager_says()
{
#if QT_CONFIG(xcb)
	if (QGuiApplication::platformName() != QLatin1String("xcb"))
		QSKIP("XDS is X11's: run under a virtual X server (check-ssh does, where xvfb-run is installed)");
	if (!server_available()) return;
	if (!fresh_connection_expected()) {
		QSKIP("this phase has taken the link down or swapped the key before "
		       "here; a fresh connection cannot authenticate by design");
	}

	/*
	 * XDS (sec 6.4): offered first, the file's name proposed on the
	 * dragging window; a file manager writes the folder it wants and asks,
	 * and is answered at once with "S" -- the copy then runs here, in the
	 * panel's copy-back row, into the folder it named, its staging stopped
	 * and gone. A destination on another machine is answered "E".
	 */
	QTemporaryDir there;
	QTemporaryDir here;
	QVERIFY(there.isValid() && here.isValid());
	/*
	 * Two saves, one down each road: the first asked while its staging is
	 * still copying (40 MB on loopback is not done in the moment the ask
	 * comes), so the save waits for the staging to stop; the second with
	 * staging off, so it begins at once.
	 */
	QByteArray bytes(40 * 1024 * 1024, '\0');
	for (int i = 0; i < bytes.size(); ++i) bytes[i] = char(i * 31 + 7);
	{
		QFile file(there.filePath(QStringLiteral("saved.bin")));
		QVERIFY(file.open(QIODevice::WriteOnly));
		file.write(bytes);
		QFile small(there.filePath(QStringLiteral("small.txt")));
		QVERIFY(small.open(QIODevice::WriteOnly));
		small.write("small");
	}

	bssh_session *session = connected_session(QStringLiteral("xds-test"));
	QVERIFY2(session, "the test server did not take the connection");
	bssh_file_panel panel(session);
	panel.resize(400, 300);
	panel.show();
	QVERIFY(QTest::qWaitForWindowExposed(&panel));
	QSignalSpy listed(&panel, &bssh_file_panel::listed);
	panel.open_directory(there.path());
	QTRY_VERIFY_WITH_TIMEOUT(listed.size() == 1, 15000);
	QTreeWidget *list = panel.findChild<QTreeWidget *>(QStringLiteral("file-panel-list"));
	QVERIFY(list && list->topLevelItemCount() == 2);
	const auto select = [list](const QString &name) {
		list->clearSelection();
		for (int i = 0; i < list->topLevelItemCount(); ++i)
			if (list->topLevelItem(i)->text(0) == name) list->topLevelItem(i)->setSelected(true);
	};
	select(QStringLiteral("saved.bin"));

	auto *x11 = qApp->nativeInterface<QNativeInterface::QX11Application>();
	QVERIFY(x11 && x11->connection());
	xcb_connection_t *connection = x11->connection();
	/*
	 * The drag's source as a target sees it: not the top level but the
	 * window Qt drags from, which it makes XdndSelection's owner as the
	 * drag starts and names in XdndEnter. One of this connection's, made
	 * here to stand in for it. pcmanfm-qt read and wrote that window and
	 * found nothing when BeerSSH used its top level (2026-11-12).
	 */
	const xcb_window_t top_level = xcb_window_t(panel.window()->winId());
	const xcb_window_t source = xcb_generate_id(connection);
	xcb_create_window(connection, XCB_COPY_FROM_PARENT, source, top_level, 0, 0, 1, 1, 0,
	                  XCB_WINDOW_CLASS_INPUT_ONLY, XCB_COPY_FROM_PARENT, 0, nullptr);
	xcb_set_selection_owner(connection, source, test_atom(connection, "XdndSelection"), XCB_CURRENT_TIME);
	xcb_flush(connection);
	struct window_t {
		xcb_connection_t *connection;
		xcb_window_t id;
		~window_t() {
			xcb_destroy_window(connection, id);
			xcb_flush(connection);
		}
	} held_source{connection, source};

	QSignalSpy finished(session, &bssh_session::download_finished);
	QPointer<bssh_remote_drag> data = panel.drag_data_for_selection();
	QVERIFY(data && data->direct_save());
	QVERIFY2(session->download_in_progress(), "the staging was not running when the save was asked");
	QCOMPARE(data->formats().value(0), QStringLiteral("XdndDirectSave0"));
	QCOMPARE(read_direct_save(connection, source), QByteArray("saved.bin"));
	QVERIFY2(read_direct_save(connection, top_level).isEmpty(), "the name went on the top level, where no target looks");

	/* The file manager's answer, then its ask. */
	write_direct_save(connection, source, QUrl::fromLocalFile(here.filePath(QStringLiteral("saved.bin"))).toEncoded());
	QCOMPARE(data->data(QStringLiteral("XdndDirectSave0")), QByteArray("S"));

	QTRY_VERIFY_WITH_TIMEOUT(!session->download_in_progress() && !finished.isEmpty()
	                         && finished.last().at(1).toString() == here.path(), 20000);
	QVERIFY2(finished.last().at(0).toBool(), qPrintable(finished.last().at(3).toString()));
	QFile arrived(here.filePath(QStringLiteral("saved.bin")));
	QVERIFY(arrived.open(QIODevice::ReadOnly));
	QVERIFY2(arrived.readAll() == bytes, "the saved copy differs from the host's");
	for (const QList<QVariant> &done : finished)
		if (done.at(1).toString() != here.path())
			QVERIFY2(!QFileInfo::exists(done.at(1).toString()), "the staging an XDS save replaced was left behind");

	const auto drag_tiles = [&panel] {
		int count = 0;
		for (QLabel *label : panel.findChildren<QLabel *>(QStringLiteral("transfer-label")))
			if (label->text().endsWith(QStringLiteral(", for the drag"))) ++count;
		return count;
	};
	/* The staging the save stopped: its tile goes with it. */
	QTRY_COMPARE(drag_tiles(), 0);

	/*
	 * A staging already whole when the save is asked -- the common case for
	 * a small file -- goes too: its copy, and its tile, which would say
	 * "Ready to drop" over a file nobody will read (pcmanfm-qt, 2026-11-12).
	 */
	select(QStringLiteral("small.txt"));
	finished.clear();
	QPointer<bssh_remote_drag> whole = panel.drag_data_for_selection();
	QVERIFY(whole && whole->direct_save());
	QTRY_VERIFY_WITH_TIMEOUT(!finished.isEmpty() && !session->download_in_progress(), 15000);
	const QString staged_dir = finished.last().at(1).toString();
	QVERIFY2(QFileInfo(staged_dir).isDir(), "the staging was not where it said");
	QTRY_COMPARE(drag_tiles(), 1);
	QDir(here.path()).mkdir(QStringLiteral("whole"));
	finished.clear();
	write_direct_save(connection, source,
	                  QUrl::fromLocalFile(here.filePath(QStringLiteral("whole/small.txt"))).toEncoded());
	QCOMPARE(whole->data(QStringLiteral("XdndDirectSave0")), QByteArray("S"));
	QTRY_VERIFY_WITH_TIMEOUT(!finished.isEmpty(), 15000);
	QVERIFY(QFileInfo::exists(here.filePath(QStringLiteral("whole/small.txt"))));
	QVERIFY2(!QFileInfo::exists(staged_dir), "a whole staging the save went by was left on disk");
	QTRY_COMPARE(drag_tiles(), 0);
	delete whole;

	/* With nothing staging, the save begins at once. */
	panel.set_staging_enabled(false);
	select(QStringLiteral("small.txt"));
	QPointer<bssh_remote_drag> direct = panel.drag_data_for_selection();
	QVERIFY(direct && direct->direct_save() && !session->download_in_progress());
	finished.clear();
	write_direct_save(connection, source, QUrl::fromLocalFile(here.filePath(QStringLiteral("small.txt"))).toEncoded());
	QCOMPARE(direct->data(QStringLiteral("XdndDirectSave0")), QByteArray("S"));
	QTRY_VERIFY_WITH_TIMEOUT(!finished.isEmpty(), 15000);
	QVERIFY2(finished.last().at(0).toBool(), qPrintable(finished.last().at(3).toString()));
	QFile small_arrived(here.filePath(QStringLiteral("small.txt")));
	QVERIFY(small_arrived.open(QIODevice::ReadOnly));
	QCOMPARE(small_arrived.readAll(), QByteArray("small"));
	delete direct;

	/*
	 * A folder named alone, as pcmanfm-qt answers once it has read the
	 * proposal away: into that folder, not beside it.
	 */
	QDir(here.path()).mkdir(QStringLiteral("inner"));
	select(QStringLiteral("small.txt"));
	QPointer<bssh_remote_drag> folder_only = panel.drag_data_for_selection();
	QVERIFY(folder_only && folder_only->direct_save());
	finished.clear();
	write_direct_save(connection, source, QUrl::fromLocalFile(here.filePath(QStringLiteral("inner"))).toEncoded());
	QCOMPARE(folder_only->data(QStringLiteral("XdndDirectSave0")), QByteArray("S"));
	QTRY_VERIFY_WITH_TIMEOUT(!finished.isEmpty(), 15000);
	QVERIFY2(finished.last().at(0).toBool(), qPrintable(finished.last().at(3).toString()));
	QVERIFY2(QFileInfo::exists(here.filePath(QStringLiteral("inner/small.txt"))),
	         "a folder named alone was not saved into");
	delete folder_only;

	/* Somewhere this connection cannot write: refused. */
	write_direct_save(connection, source, QByteArray("file://elsewhere.example/tmp/saved.bin"));
	QCOMPARE(data->data(QStringLiteral("XdndDirectSave0")), QByteArray("E"));
	delete data;
	delete session;
#else
	QSKIP("built without X11");
#endif
}

void live_ssh_test::a_file_dragged_out_is_saved_where_dolphin_says()
{
	if (!QDBusConnection::sessionBus().isConnected())
		QSKIP("no session bus: check-ssh starts one with dbus-run-session where it is installed");
	if (!server_available()) return;
	if (!fresh_connection_expected()) {
		QSKIP("this phase has taken the link down or swapped the key before "
		       "here; a fresh connection cannot authenticate by design");
	}

	/*
	 * KDE's way (sec 6.4), Ark's drag-out: the drag names a service and
	 * an object on this process's session bus; Dolphin calls
	 * org.kde.ark.DndExtract.extractSelectedFilesTo on it with the folder
	 * it was dropped on, and the copy runs here into that folder. Played
	 * here as Dolphin plays it, over the bus.
	 */
	QTemporaryDir there;
	QTemporaryDir here;
	QVERIFY(there.isValid() && here.isValid());
	QByteArray bytes(512 * 1024, '\0');
	for (int i = 0; i < bytes.size(); ++i) bytes[i] = char(i * 17 + 3);
	{
		QFile file(there.filePath(QStringLiteral("dolphin.bin")));
		QVERIFY(file.open(QIODevice::WriteOnly));
		file.write(bytes);
	}

	bssh_session *session = connected_session(QStringLiteral("ark-test"));
	QVERIFY2(session, "the test server did not take the connection");
	bssh_file_panel panel(session);
	QSignalSpy listed(&panel, &bssh_file_panel::listed);
	panel.open_directory(there.path());
	QTRY_VERIFY_WITH_TIMEOUT(listed.size() == 1, 15000);
	QTreeWidget *list = panel.findChild<QTreeWidget *>(QStringLiteral("file-panel-list"));
	QVERIFY(list && list->topLevelItemCount() == 1);
	list->topLevelItem(0)->setSelected(true);
	panel.set_staging_enabled(false);   /* nothing staged: the call is the copy */

	QSignalSpy finished(session, &bssh_session::download_finished);
	QPointer<bssh_remote_drag> data = panel.drag_data_for_selection();
	QVERIFY(data && data->ark());
	const QString service = QString::fromUtf8(data->data(QStringLiteral("application/x-kde-ark-dndextract-service")));
	const QString object = QString::fromUtf8(data->data(QStringLiteral("application/x-kde-ark-dndextract-path")));
	QVERIFY(!service.isEmpty() && object.startsWith(QLatin1Char('/')));

	/* Dolphin's call, after the drop. */
	QDBusMessage call = QDBusMessage::createMethodCall(service, object, QStringLiteral("org.kde.ark.DndExtract"),
	                                                   QStringLiteral("extractSelectedFilesTo"));
	call << here.path();
	QDBusConnection::sessionBus().asyncCall(call);
	QTRY_VERIFY_WITH_TIMEOUT(!finished.isEmpty() && finished.last().at(1).toString() == here.path(), 20000);
	QVERIFY2(finished.last().at(0).toBool(), qPrintable(finished.last().at(3).toString()));
	QFile arrived(here.filePath(QStringLiteral("dolphin.bin")));
	QVERIFY(arrived.open(QIODevice::ReadOnly));
	QVERIFY2(arrived.readAll() == bytes, "the copy Dolphin asked for differs from the host's");
	delete data;
	delete session;
}

void live_ssh_test::a_file_dropped_on_a_plain_file_manager_is_read_as_it_arrives()
{
	if (!bssh_fuse_shelf::available()) QSKIP("no FUSE here: /dev/fuse or fusermount3 is missing");
	if (!server_available()) return;
	/* The plain phase's: the phases that break the link wait on a session of
	 * their own, and these copies ran first and outlasted that wait. */
	if (!ordinary_phase()) QSKIP("this belongs to the plain phase");
	if (!fresh_connection_expected()) {
		QSKIP("this phase has taken the link down or swapped the key before "
		       "here; a fresh connection cannot authenticate by design");
	}

	/*
	 * The fallback (sec 6.4) for a file manager that speaks neither XDS
	 * nor Ark: the drop gets a file:// path on this process's FUSE mount
	 * while the copy is still arriving, and reading it -- as the file
	 * manager's own copy would -- waits only for the bytes it reads, so
	 * the first come back while the copy still runs, and the whole equals
	 * the host's. An abandoned drag's mounted file can no longer be read.
	 */
	QTemporaryDir there;
	QVERIFY(there.isValid());
	QByteArray bytes(20 * 1024 * 1024, '\0');
	for (int i = 0; i < bytes.size(); ++i) bytes[i] = char(i * 29 + 11);
	{
		QFile file(there.filePath(QStringLiteral("mounted.bin")));
		QVERIFY(file.open(QIODevice::WriteOnly));
		file.write(bytes);
		QFile other(there.filePath(QStringLiteral("abandoned.bin")));
		QVERIFY(other.open(QIODevice::WriteOnly));
		other.write(bytes);
	}

	bssh_session *session = connected_session(QStringLiteral("fuse-test"));
	QVERIFY2(session, "the test server did not take the connection");
	bssh_file_panel panel(session);
	QSignalSpy listed(&panel, &bssh_file_panel::listed);
	panel.open_directory(there.path());
	QTRY_VERIFY_WITH_TIMEOUT(listed.size() == 1, 15000);
	QTreeWidget *list = panel.findChild<QTreeWidget *>(QStringLiteral("file-panel-list"));
	QVERIFY(list && list->topLevelItemCount() == 2);
	const auto select = [list](const QString &name) {
		list->clearSelection();
		for (int i = 0; i < list->topLevelItemCount(); ++i)
			if (list->topLevelItem(i)->text(0) == name) list->topLevelItem(i)->setSelected(true);
	};
	select(QStringLiteral("mounted.bin"));

	QSignalSpy finished(session, &bssh_session::download_finished);
	QPointer<bssh_remote_drag> data = panel.drag_data_for_selection();
	QVERIFY(data && session->download_in_progress());
	const QUrl dropped = data->urls_now().value(0);
	QVERIFY2(dropped.isLocalFile() && dropped.toLocalFile().startsWith(bssh_fuse_shelf::mount_point()),
	         qPrintable(QStringLiteral("the drop would get %1, not the mounted file").arg(dropped.toString())));

	/* A file manager's copy, on a thread of its own as it would be. */
	std::atomic<bool> first_bytes{ false };
	std::atomic<bool> done{ false };
	QByteArray read_back;
	QString read_error;
	std::thread reader([&] {
		QFile file(dropped.toLocalFile());
		if (!file.open(QIODevice::ReadOnly)) {
			read_error = file.errorString();
		} else {
			while (true) {
				const QByteArray chunk = file.read(128 * 1024);
				if (chunk.isEmpty()) break;
				read_back += chunk;
				first_bytes = true;
			}
		}
		done = true;
	});
	QTRY_VERIFY_WITH_TIMEOUT(first_bytes || done, 15000);
	const bool first_before_whole = finished.isEmpty();
	QTRY_VERIFY_WITH_TIMEOUT(done.load(), 60000);
	reader.join();
	QVERIFY2(read_error.isEmpty(), qPrintable(read_error));
	QVERIFY2(first_before_whole, "the mounted file gave nothing until the copy was whole");
	QCOMPARE(read_back.size(), bytes.size());
	QVERIFY2(read_back == bytes, "the mounted file differs from the host's");
	/*
	 * Writable as a downloaded file is, since a file manager copies the
	 * mode -- and still not writable here, the mount being read-only.
	 */
	QVERIFY2(QFileInfo(dropped.toLocalFile()).permissions() & QFileDevice::WriteOwner,
	         "the mounted file reads as read-only, and its copies would be");
	{
		QFile write_back(dropped.toLocalFile());
		QVERIFY2(!write_back.open(QIODevice::WriteOnly | QIODevice::Append),
		         "the mounted file took a write");
	}
	QTRY_VERIFY_WITH_TIMEOUT(!finished.isEmpty(), 15000);
	delete data;

	/* An abandoned drag: its mounted file is gone. */
	select(QStringLiteral("abandoned.bin"));
	QPointer<bssh_remote_drag> abandoned = panel.drag_data_for_selection();
	QVERIFY(abandoned);
	const QString gone = abandoned->urls_now().value(0).toLocalFile();
	QVERIFY(gone.startsWith(bssh_fuse_shelf::mount_point()));
	finished.clear();
	panel.drag_ended(Qt::IgnoreAction);
	QTRY_VERIFY_WITH_TIMEOUT(!finished.isEmpty(), 15000);
	QTRY_VERIFY_WITH_TIMEOUT(!QFileInfo::exists(gone), 5000);
	delete abandoned;
	delete session;
}

void live_ssh_test::copies_queue_as_tiles_and_pause_between_pieces()
{
	if (!server_available()) return;
	/* The plain phase's: the phases that break the link wait on a session of
	 * their own, and these copies ran first and outlasted that wait. */
	if (!ordinary_phase()) QSKIP("this belongs to the plain phase");
	if (!fresh_connection_expected()) {
		QSKIP("this phase has taken the link down or swapped the key before "
		       "here; a fresh connection cannot authenticate by design");
	}

	/*
	 * The transfer tiles (sec 6.4): copies either way queue, a tile each;
	 * the second waits its turn; Pause holds the running one between
	 * pieces -- no byte moves while held -- and letting go finishes it; a
	 * waiting one taken off the queue never runs; the rest arrive whole,
	 * and X puts a finished tile away.
	 */
	QTemporaryDir there;
	QTemporaryDir here;
	QVERIFY(there.isValid() && here.isValid());
	QByteArray big(30 * 1024 * 1024, '\0');
	for (int i = 0; i < big.size(); i += 4096) big[i] = char(i / 4096);
	const auto write = [](const QString &path, const QByteArray &bytes) {
		QFile file(path);
		QVERIFY(file.open(QIODevice::WriteOnly));
		file.write(bytes);
	};
	write(there.filePath(QStringLiteral("first.bin")), big);
	write(there.filePath(QStringLiteral("second.txt")), "second");
	write(there.filePath(QStringLiteral("never.txt")), "never");

	bssh_session *session = connected_session(QStringLiteral("tiles-test"));
	QVERIFY2(session, "the test server did not take the connection");
	bssh_file_panel panel(session);
	QSignalSpy progress(session, &bssh_session::transfer_progress);
	QSignalSpy finished(session, &bssh_session::transfer_finished);

	const int first = session->queue_transfer(bssh_session::TRANSFER_DOWN,
	                                          { there.filePath(QStringLiteral("first.bin")) }, here.path());
	const int second = session->queue_transfer(bssh_session::TRANSFER_DOWN,
	                                           { there.filePath(QStringLiteral("second.txt")) }, here.path());
	const int never = session->queue_transfer(bssh_session::TRANSFER_DOWN,
	                                          { there.filePath(QStringLiteral("never.txt")) }, here.path());
	QVERIFY(first && second && never);
	QTRY_COMPARE_WITH_TIMEOUT(panel.findChildren<QFrame *>(QStringLiteral("transfer-tile")).size(), 3, 5000);
	QCOMPARE(session->transfers().size(), 3);
	QCOMPARE(session->transfers().at(1).state, bssh_session::TRANSFER_QUEUED);

	/* Held from its first piece: nothing moves while it is. */
	QTRY_VERIFY_WITH_TIMEOUT(!progress.isEmpty(), 15000);
	session->pause_transfer(first, true);
	QTest::qWait(300);   /* a piece already asked for may land */
	const QFileInfo partial(here.filePath(QStringLiteral("first.bin")));
	const qint64 held_at = QFileInfo(partial.filePath()).size();
	QTest::qWait(500);
	QCOMPARE(QFileInfo(partial.filePath()).size(), held_at);
	QVERIFY2(held_at < big.size(), "the copy finished before it could be held; nothing was measured");
	QCOMPARE(session->transfers().at(0).state, bssh_session::TRANSFER_PAUSED);

	/* Taken off the queue before its turn. */
	session->cancel_transfer(never);
	QTRY_VERIFY_WITH_TIMEOUT(!finished.isEmpty(), 5000);
	QCOMPARE(finished.first().at(0).toInt(), never);
	QCOMPARE(finished.first().at(4).toString(), QString::fromLatin1(BSSH_COPY_STOPPED));

	session->pause_transfer(first, false);
	QTRY_VERIFY_WITH_TIMEOUT(finished.size() == 3, 60000);
	QFile arrived(here.filePath(QStringLiteral("first.bin")));
	QVERIFY(arrived.open(QIODevice::ReadOnly));
	QVERIFY2(arrived.readAll() == big, "the paused copy differs from the host's once let go");
	QFile second_arrived(here.filePath(QStringLiteral("second.txt")));
	QVERIFY(second_arrived.open(QIODevice::ReadOnly));
	QCOMPARE(second_arrived.readAll(), QByteArray("second"));
	QVERIFY2(!QFileInfo::exists(here.filePath(QStringLiteral("never.txt"))), "a copy taken off the queue ran");
	QVERIFY(session->transfers().isEmpty());

	/* Over, a tile is put away by its X. */
	QFrame *tile = panel.findChildren<QFrame *>(QStringLiteral("transfer-tile")).value(0);
	QVERIFY(tile);
	QToolButton *x = tile->findChild<QToolButton *>(QStringLiteral("transfer-close"));
	QVERIFY(x);
	x->click();
	QTRY_COMPARE_WITH_TIMEOUT(panel.findChildren<QFrame *>(QStringLiteral("transfer-tile")).size(), 2, 5000);
	delete session;
}

void live_ssh_test::a_restarted_shell_runs_its_command_on_the_same_connection()
{
	if (!server_available()) return;
	if (!fresh_connection_expected()) {
		QSKIP("this phase has taken the link down or swapped the key before "
		       "here; a fresh connection cannot authenticate by design");
	}

	/*
	 * How a tab switches to another tmux or screen session (sec 10.2a):
	 * the shell's channel closed and a new one opened on the same
	 * connection running the command, at the same size. The close must
	 * not be taken for the shell exiting -- that closes the tab -- and
	 * the new command's output must arrive where the shell's did.
	 */
	bssh_ssh_session *session = bssh_ssh_session::create();
	QEventLoop loop;
	QByteArray received;
	int exits = 0;
	bool restarted = false;

	QObject::connect(session, &bssh_ssh_session::host_key_unknown,
	                  [session](const QString &) { session->accept_host_key(); });
	QObject::connect(session, &bssh_ssh_session::failed, &loop, &QEventLoop::quit);
	QObject::connect(session, &bssh_ssh_session::shell_exited, [&exits](int) { ++exits; });
	QObject::connect(session, &bssh_ssh_session::bytes_received, [&](const QByteArray &bytes) {
		received += bytes;
		if (!restarted && received.contains("BSSH_FIRST_OK")) {
			restarted = true;
			received.clear();
			session->restart_shell({ QStringLiteral("echo BSSH_RESTARTED $(stty size); sleep 3") });
		}
		if (restarted && received.contains("BSSH_RESTARTED 33 77")) loop.quit();
	});
	QObject::connect(session, &bssh_ssh_session::state_changed,
	                  [session](bssh_ssh_session::state_t state) {
		if (state != bssh_ssh_session::CONNECTED) return;
		session->open_shell(77, 33);
		session->send(QByteArrayLiteral("echo BSSH_FIRST_\"OK\"\n"));
	});

	session->set_identity_file(test_key());
	session->connect_to_host(QStringLiteral("127.0.0.1"), test_port(),
	                          qEnvironmentVariable("USER"));
	QTimer guard;
	guard.setSingleShot(true);
	QObject::connect(&guard, &QTimer::timeout, &loop, &QEventLoop::quit);
	guard.start(15000);
	loop.exec();

	QVERIFY2(restarted, "the first shell never answered");
	QVERIFY2(received.contains("BSSH_RESTARTED 33 77"),
	         qPrintable(QStringLiteral("the restarted command did not run at the old size; saw: %1")
	                            .arg(QString::fromLocal8Bit(received.right(200)))));
	QCOMPARE(exits, 0);
	QCOMPARE(session->state(), bssh_ssh_session::CONNECTED);

	session->disconnect_from_host();
	delete session;
}

void live_ssh_test::the_remote_is_told_the_size_it_was_given()
{
	if (!server_available()) return;
	if (!ordinary_phase()) {
		QSKIP("this phase is waiting on a session of its own; see ordinary_phase()");
	}

	/*
	 * Deliberately not 80x24: those are the defaults a pty falls back to,
	 * so a size that never arrived would look exactly like a size that
	 * did. 97x37 can only be there because this app sent it.
	 */
	const QByteArray out = shell_output(97, 37, QByteArrayLiteral("stty size"));

	QVERIFY2(out.contains("37 97"),
	          qPrintable(QStringLiteral("the remote reported: %1")
	                             .arg(QString::fromUtf8(out.simplified()))));
}

void live_ssh_test::a_send_to_a_remote_that_is_not_reading_still_lets_go()
{
	if (!server_available()) return;
	if (!ordinary_phase()) {
		QSKIP("this phase is waiting on a session of its own; see ordinary_phase()");
	}

	/*
	 * The channel window closing is the one thing a fake session cannot
	 * model, which is why this lives here rather than in the suite.
	 *
	 * do_send used to call a BLOCKING ssh_channel_write. That is fine
	 * until the remote program stops reading its stdin: the window
	 * closes, the write does not return, and the worker thread stops
	 * going round its event loop. Everything the worker does is then
	 * stuck behind it -- drain(), so output ceases; and do_disconnect,
	 * which is what makes this testable at all.
	 *
	 * So the assertion is on DISCONNECT, not on send(). The facade's
	 * send() is a queued invoke and returns at once whatever the worker
	 * is doing, so timing it would prove nothing. Asking the session to
	 * go away and watching whether it can is the question.
	 *
	 * `sleep` is the remote that does not read: it holds the pty while
	 * reading nothing, so everything sent after it banks up in the
	 * window.
	 */
	bssh_ssh_session *session = bssh_ssh_session::create();
	QEventLoop loop;

	bool disconnected = false;
	QObject::connect(session, &bssh_ssh_session::host_key_unknown,
	                  [session](const QString &) { session->accept_host_key(); });
	QObject::connect(session, &bssh_ssh_session::failed,
	                  [&loop](const QString &) { loop.quit(); });

	QObject::connect(session, &bssh_ssh_session::state_changed,
	                  [&](bssh_ssh_session::state_t state) {
		if (state == bssh_ssh_session::DISCONNECTED) {
			disconnected = true;
			loop.quit();
			return;
		}
		if (state != bssh_ssh_session::CONNECTED) return;

		session->open_shell(80, 24);

		/*
		 * RAW, and that is the whole of it.
		 *
		 * A canonical tty DISCARDS input once its buffer fills rather
		 * than pushing back, so sshd goes on consuming the channel and
		 * re-advertising the window, and a blocking write never waits.
		 * Measured locally on a pty earlier: canonical writes a whole
		 * megabyte and finishes, raw stops after 15,360 bytes. The
		 * configuration that HIDES this is a bare shell and the one that
		 * shows it is what every full-screen program sets.
		 *
		 * `stty raw` then a sleep is therefore the remote that does not
		 * read: raw keeps the bytes, the buffer fills, sshd stops
		 * consuming, and the window shuts.
		 */
		QTimer::singleShot(1200, session, [session] {
			session->send(QByteArrayLiteral("stty raw -echo; sleep 20\n"));
		});

		/*
		 * Comfortably past any channel window, so the write cannot be
		 * satisfied in one go and the old code would sit in it.
		 */
		QTimer::singleShot(2400, session, [session] {
			session->send(QByteArray(4 * 1024 * 1024, 'x'));
		});

		/*
		 * And then ask it to go. With the worker stuck in a write this
		 * never runs at all.
		 */
		QTimer::singleShot(3600, session, [session] {
			session->disconnect_from_host();
		});
	});

	session->set_identity_file(test_key());
	session->connect_to_host(QStringLiteral("127.0.0.1"), test_port(),
	                          qEnvironmentVariable("USER"));

	/*
	 * Bounded, so a worker that cannot let go fails this rather than
	 * hanging the run -- which is the whole reason the assertion is
	 * reachable from a test at all.
	 */
	QTimer guard;
	guard.setSingleShot(true);
	QObject::connect(&guard, &QTimer::timeout, &loop, &QEventLoop::quit);
	guard.start(20000);
	loop.exec();

	QVERIFY2(disconnected,
	          "the session never reported DISCONNECTED: the worker was still "
	          "inside a blocking write and never reached do_disconnect");

	delete session;
}

void live_ssh_test::a_resize_reaches_the_remote()
{
	if (!server_available()) return;
	if (!ordinary_phase()) {
		QSKIP("this phase is waiting on a session of its own; see ordinary_phase()");
	}

	/*
	 * A window-change on a LIVE shell, which is the case that matters:
	 * the initial size rides along with the pty request and could work
	 * while the update that follows every rotation and every pane drag
	 * goes nowhere.
	 */
	const QByteArray out = shell_output(97, 37, QByteArrayLiteral("stty size"), 61, 19);

	QVERIFY2(out.contains("19 61"),
	          qPrintable(QStringLiteral("the remote reported: %1")
	                             .arg(QString::fromUtf8(out.simplified()))));
}

namespace {

/* How many descriptors this process is holding, straight from the kernel. */
int open_descriptors()
{
	return QDir(QStringLiteral("/proc/self/fd")).entryList(QDir::NoDotAndDotDot | QDir::AllEntries).size();
}

} /* namespace */

void live_ssh_test::a_tunnel_gives_back_every_descriptor_it_took()
{
	if (!server_available()) return;
	if (!ordinary_phase()) {
		QSKIP("this phase is waiting on a session of its own; see ordinary_phase()");
	}
	if (!QFile::exists(QStringLiteral("/proc/self/fd"))) {
		QSKIP("no /proc to count descriptors with");
	}

	const QString jump = QStringLiteral("%1@127.0.0.1:%2")
	                             .arg(qEnvironmentVariable("USER"))
	                             .arg(test_port());

	/* Trusted first, so the runs below are all the same shape. */
	QVERIFY(attempt(test_key()).connected);
	QVERIFY(attempt(test_key(), true, jump).connected);

	/*
	 * Measured after a warm-up rather than from a cold start: the first
	 * connection through a tunnel opens things that stay open on purpose
	 * -- resolver sockets, libssh's own state -- and counting those as a
	 * leak would make this fail for the wrong reason.
	 */
	const int before = open_descriptors();

	for (int i = 0; i < 4; ++i) {
		QVERIFY2(attempt(test_key(), true, jump).connected,
		          "every round must actually go through the tunnel");
	}

	const int after = open_descriptors();

	/*
	 * A few is tolerance for anything the runtime keeps; FOUR MORE, one
	 * per round, is the leak. That distinction is the whole test, which
	 * is why the round count and the slack are not the same number.
	 */
	QVERIFY2(after - before < 4,
	          qPrintable(QStringLiteral("4 tunnels leaked %1 descriptors (%2 -> %3)")
	                             .arg(after - before).arg(before).arg(after)));
}

void live_ssh_test::a_dead_jump_host_is_noticed_by_the_session()
{
	if (!server_available()) return;
	if (phase() != QStringLiteral("tunnel_drop")) {
		QSKIP("this phase needs the jump host killed from outside");
	}

	/*
	 * One server is both bastion and target here as everywhere else, so
	 * killing it kills both -- which is the point. What is being checked
	 * is not how the far end died but that its death CROSSES the tunnel:
	 * a session that cannot be told apart from a healthy one is worse
	 * than a session that failed.
	 */
	const QString jump = QStringLiteral("%1@127.0.0.1:%2")
	                             .arg(qEnvironmentVariable("USER"))
	                             .arg(test_port());

	bssh_ssh_session *session = bssh_ssh_session::create();
	QEventLoop loop;
	bool noticed = false;

	QObject::connect(session, &bssh_ssh_session::host_key_unknown,
	                  [session](const QString &) { session->accept_host_key(); });
	QObject::connect(session, &bssh_ssh_session::failed,
	                  [&](const QString &) { noticed = true; loop.quit(); });
	QObject::connect(session, &bssh_ssh_session::state_changed,
	                  [&](bssh_ssh_session::state_t state) {
		if (state == bssh_ssh_session::CONNECTED) {
			session->open_shell(80, 24);
			QTimer::singleShot(500, [] {
				QFile ready(qEnvironmentVariable("BSSH_TEST_SSH_READY"));
				if (ready.open(QIODevice::WriteOnly)) ready.close();
			});
			return;
		}
		if (state == bssh_ssh_session::DISCONNECTED ||
		     state == bssh_ssh_session::FAILED) {
			noticed = true;
			loop.quit();
		}
	});
	QObject::connect(session, &bssh_ssh_session::shell_exited,
	                  [&](int) { noticed = true; loop.quit(); });

	session->set_identity_file(test_key());
	session->set_proxy_jump(jump);
	session->connect_to_host(QStringLiteral("127.0.0.1"), test_port(),
	                          qEnvironmentVariable("USER"));

	/*
	 * Generous, and deliberately not tuned: the point is that the news
	 * arrives at all. Before the fix it never did -- the wait ran to the
	 * end of the guard every time, because nothing was ever going to
	 * happen.
	 */
	QTimer guard;
	guard.setSingleShot(true);
	QObject::connect(&guard, &QTimer::timeout, &loop, &QEventLoop::quit);
	guard.start(45000);
	loop.exec();

	QFile done(qEnvironmentVariable("BSSH_TEST_SSH_NOTICED"));
	if (done.open(QIODevice::WriteOnly)) done.close();

	session->disconnect_from_host();
	delete session;

	QVERIFY2(noticed,
	          "a session must not stay 'connected' after its jump host dies");
}

void live_ssh_test::a_black_holed_jump_host_is_noticed()
{
	if (!server_available()) return;
	if (phase() != QStringLiteral("tunnel_black_hole")) {
		QSKIP("this phase needs the link black-holed from outside");
	}

	/*
	 * The same budget as the direct case: sec 5.3 asks for about a
	 * minute, and this allows two and a half. What is being checked is
	 * that the budget applies to the socket the tunnel is built on at
	 * all -- with the defaults, that socket probes after two hours, and
	 * a session on a phone that walked into a lift would look connected
	 * for the rest of the afternoon.
	 */
	const QString jump = QStringLiteral("%1@127.0.0.1:%2")
	                             .arg(qEnvironmentVariable("USER"))
	                             .arg(test_port());

	bssh_ssh_session *session = bssh_ssh_session::create();
	QEventLoop loop;
	QElapsedTimer since_ready;
	bool noticed = false;

	QObject::connect(session, &bssh_ssh_session::host_key_unknown,
	                  [session](const QString &) { session->accept_host_key(); });
	QObject::connect(session, &bssh_ssh_session::failed,
	                  [&](const QString &) { noticed = true; loop.quit(); });
	QObject::connect(session, &bssh_ssh_session::state_changed,
	                  [&](bssh_ssh_session::state_t state) {
		if (state == bssh_ssh_session::CONNECTED) {
			session->open_shell(80, 24);
			QTimer::singleShot(500, [&] {
				QFile ready(qEnvironmentVariable("BSSH_TEST_SSH_READY"));
				if (ready.open(QIODevice::WriteOnly)) ready.close();
				since_ready.start();
			});
			return;
		}
		if (state == bssh_ssh_session::DISCONNECTED ||
		     state == bssh_ssh_session::FAILED) {
			noticed = true;
			loop.quit();
		}
	});

	session->set_identity_file(test_key());
	session->set_proxy_jump(jump);
	session->connect_to_host(QStringLiteral("127.0.0.1"), test_port(),
	                          qEnvironmentVariable("USER"));

	QTimer guard;
	guard.setSingleShot(true);
	QObject::connect(&guard, &QTimer::timeout, &loop, &QEventLoop::quit);
	guard.start(210000);
	loop.exec();

	QFile done(qEnvironmentVariable("BSSH_TEST_SSH_NOTICED"));
	if (done.open(QIODevice::WriteOnly)) done.close();

	const qint64 took = since_ready.isValid() ? since_ready.elapsed() : -1;
	session->disconnect_from_host();
	delete session;

	QVERIFY2(noticed,
	          qPrintable(QStringLiteral("a black-holed jump host must be noticed; "
	                                     "waited %1ms").arg(took)));
	QVERIFY2(took < 150000,
	          qPrintable(QStringLiteral("noticed after %1ms, which is past sec 5.3's budget")
	                             .arg(took)));
}

/*
 * A live SSH session moved to another session object the way it moves to
 * another process (project.md sec 8.4): stopped between packets, its
 * socket duplicated as SCM_RIGHTS would, imported, and released without a
 * word to the server. The proof is the server's: the moved session runs a
 * command and gets the answer, over the connection the first one made,
 * with sshd none the wiser -- and enough output to cross several packets.
 */
void live_ssh_test::a_live_ssh_session_moves_to_another_session() {
	if (!test_port()) QSKIP("no test server; run make check-ssh");
	if (!ordinary_phase()) QSKIP("the host key has been swapped; authentication is refused by design here");

	bssh_profile_t profile;
	profile.name = QStringLiteral("move-test");
	/* The descriptors' move (sec 8.4); a kept shell moves by name, tested apart. */
	profile.resume_choice = bssh_profile_t::RESUME_NEVER;
	profile.host = QStringLiteral("127.0.0.1");
	profile.port = test_port();
	profile.user = qEnvironmentVariable("USER");
	profile.identity_file = test_key();

	auto shows = [](bssh_session *session, const QString &wanted) {
		QElapsedTimer timer;
		timer.start();
		while (timer.elapsed() < 15000) {
			if (session->emulator()->screen().to_text().contains(wanted)) return true;
			QCoreApplication::processEvents(QEventLoop::WaitForMoreEvents, 50);
		}
		return false;
	};

	bssh_session *from = new bssh_session(profile);
	from->resize(80, 12);
	QObject::connect(from, &bssh_session::host_key_unknown, from, [from] { from->accept_host_key(); });
	from->connect_to_host();
	QTRY_COMPARE_WITH_TIMEOUT(from->state(), bssh_ssh_session::CONNECTED, 15000);
	from->input_router()->send_text(QStringLiteral("echo before-$((1+1))\n"));
	QVERIFY2(shows(from, QStringLiteral("before-2")), "the session never ran a command");

	QByteArray state;
	QList<int> fds;
	QString why;
	QVERIFY2(from->export_handoff(state, fds, &why), qPrintable(why));
	QCOMPARE(from->transport()->kind(), QStringLiteral("ssh"));
	QCOMPARE(fds.size(), 1);
	QList<int> received = { ::dup(fds.first()) };

	bssh_session *to = bssh_session::import_handoff(state, received, nullptr, &why);
	QVERIFY2(to, qPrintable(why));
	QCOMPARE(to->state(), bssh_ssh_session::CONNECTED);
	from->release_handoff();
	delete from;

	QVERIFY2(to->emulator()->screen().to_text().contains(QStringLiteral("before-2")),
	          "the screen from before the move did not come along");
	/* Several packets' worth, then a marker after it. */
	to->input_router()->send_text(QStringLiteral(
	        "seq 1 3000 | tr '\\n' ' ' | wc -c; echo after-$((6*7))\n"));
	QVERIFY2(shows(to, QStringLiteral("after-42")),
	          qPrintable(to->emulator()->screen().to_text()));

	to->disconnect_from_host();
	delete to;
}

/*
 * A server with nothing but what ten-year-old equipment has (sec 4): said
 * to be one, and what to turn on; spoken to once it is; and still spoken to
 * after a move to another process, where its keys are renewed.
 */
void live_ssh_test::old_equipment_is_spoken_to_where_its_host_says_so() {
	const int port = qEnvironmentVariableIntValue("BSSH_TEST_SSH_OLD_PORT");
	if (!port) QSKIP("no old server; run make check-ssh");
	if (!ordinary_phase()) QSKIP("this belongs to the plain phase");

	bssh_profile_t profile;
	profile.name = QStringLiteral("old switch");
	/* The descriptors' move (sec 8.4); a kept shell moves by name, tested apart. */
	profile.resume_choice = bssh_profile_t::RESUME_NEVER;
	profile.host = QStringLiteral("127.0.0.1");
	profile.port = quint16(port);
	profile.user = qEnvironmentVariable("USER");
	profile.identity_file = qEnvironmentVariable("BSSH_TEST_SSH_OLD_KEY");

	/* Its key is accepted, and OpenSSH's file is another test's to find as
	 * it was. */
	hide_openssh_known_hosts(true);
	const auto back = qScopeGuard([] { hide_openssh_known_hosts(false); });

	{
		bssh_session session(profile);
		QSignalSpy failed(&session, &bssh_session::failed);
		session.connect_to_host();
		QTRY_VERIFY_WITH_TIMEOUT(failed.count() > 0, 20000);
		const QString why = failed.first().first().toString();
		QVERIFY2(why.contains(QStringLiteral("Allow old algorithms"))
		         && why.contains(QStringLiteral("diffie-hellman-group14-sha1")), qPrintable(why));
		session.disconnect_from_host();
	}

	profile.old_algorithms = true;
	const auto shows = [](bssh_session *session, const QString &wanted) {
		return QTest::qWaitFor([&] { return session->emulator()->screen().to_text().contains(wanted); }, 20000);
	};
	bssh_session *from = new bssh_session(profile);
	from->resize(80, 12);
	QObject::connect(from, &bssh_session::host_key_unknown, from, [from] { from->accept_host_key(); });
	QSignalSpy refused(from, &bssh_session::failed);
	from->connect_to_host();
	QTRY_VERIFY_WITH_TIMEOUT(from->state() == bssh_ssh_session::CONNECTED || refused.count(), 20000);
	QVERIFY2(!refused.count(), qPrintable(refused.value(0).value(0).toString()));
	from->input_router()->send_text(QStringLiteral("echo before-$((1+1))\n"));
	QVERIFY2(shows(from, QStringLiteral("before-2")), "no shell behind the old algorithms");

	QByteArray state;
	QList<int> fds;
	QString why;
	QVERIFY2(from->export_handoff(state, fds, &why), qPrintable(why));
	QCOMPARE(fds.size(), 1);
	bssh_session *to = bssh_session::import_handoff(state, { ::dup(fds.first()) }, nullptr, &why);
	QVERIFY2(to, qPrintable(why));
	from->release_handoff();
	delete from;
	QVERIFY(to->profile().old_algorithms);

	/* Past the limit twice over, then a word after it. */
	to->input_router()->send_text(QStringLiteral("head -c 700000 /dev/zero | tr '\\0' 'x' | fold -w 79; "
	                                             "echo after-$((6*7))\n"));
	QVERIFY2(shows(to, QStringLiteral("after-42")), qPrintable(to->emulator()->screen().to_text()));
	QCOMPARE(to->state(), bssh_ssh_session::CONNECTED);
	to->disconnect_from_host();
	delete to;
}

/*
 * Agent forwarding (sec 11, *Agent forwarding*): with it, a shell on the
 * server lists the key of the agent here, and still does after a move to
 * another process, which the server's socket for it outlives; without it,
 * the shell has no agent at all.
 */
void live_ssh_test::the_agent_is_forwarded_where_its_host_says_so() {
	if (!test_port()) QSKIP("no test server; run make check-ssh");
	if (!ordinary_phase()) QSKIP("this belongs to the plain phase");
	const QString agent = qEnvironmentVariable("BSSH_TEST_SSH_AGENT");
	if (agent.isEmpty()) QSKIP("no ssh-agent here; make check-ssh starts one where it can");

	const QByteArray before = qgetenv("SSH_AUTH_SOCK");
	qputenv("SSH_AUTH_SOCK", agent.toLocal8Bit());
	const auto back = qScopeGuard([&before] {
		if (before.isNull()) qunsetenv("SSH_AUTH_SOCK");
		else qputenv("SSH_AUTH_SOCK", before);
	});

	const auto shows = [](bssh_session *session, const QString &wanted) {
		return QTest::qWaitFor([&] { return session->emulator()->screen().to_text().contains(wanted); }, 20000);
	};
	/* The key's comment is not in what is typed, so only the agent can put
	 * it on the screen. */
	const QString key = QStringLiteral("bssh-agent-key");
	const QString ask = QStringLiteral("ssh-add -l; echo agent-$?\n");

	for (const bool forward : { false, true }) {
		bssh_profile_t profile;
		profile.host = QStringLiteral("127.0.0.1");
		profile.port = test_port();
		profile.user = qEnvironmentVariable("USER");
		profile.identity_file = test_key();
		profile.resume_choice = bssh_profile_t::RESUME_NEVER;
		profile.forward_agent = forward;

		bssh_session *from = new bssh_session(profile);
		from->resize(100, 20);
		QObject::connect(from, &bssh_session::host_key_unknown, from, [from] { from->accept_host_key(); });
		QSignalSpy refused(from, &bssh_session::failed);
		from->connect_to_host();
		QTRY_VERIFY_WITH_TIMEOUT(from->state() == bssh_ssh_session::CONNECTED || refused.count(), 20000);
		QVERIFY2(!refused.count(), qPrintable(refused.value(0).value(0).toString()));
		from->input_router()->send_text(ask);

		if (!forward) {
			/* 2: no agent to ask, which is ssh-add's word for none. */
			QVERIFY2(shows(from, QStringLiteral("agent-2")), qPrintable(from->emulator()->screen().to_text()));
			QVERIFY(!from->emulator()->screen().to_text().contains(key));
			from->disconnect_from_host();
			delete from;
			continue;
		}
		QVERIFY2(shows(from, QStringLiteral("agent-0")) && shows(from, key),
		         qPrintable(from->emulator()->screen().to_text()));

		QByteArray state;
		QList<int> fds;
		QString why;
		QVERIFY2(from->export_handoff(state, fds, &why), qPrintable(why));
		bssh_session *to = bssh_session::import_handoff(state, { ::dup(fds.first()) }, nullptr, &why);
		QVERIFY2(to, qPrintable(why));
		from->release_handoff();
		delete from;
		QVERIFY(to->profile().forward_agent);

		/* Its own word, as the first answer came along with the screen. */
		to->input_router()->send_text(QStringLiteral("clear; ssh-add -l; echo moved-$?\n"));
		QVERIFY2(shows(to, QStringLiteral("moved-0")) && shows(to, key), qPrintable(to->emulator()->screen().to_text()));
		to->disconnect_from_host();
		delete to;
	}
}

/*
 * The media APC's own channel (ssh/media_forward.h) against a real sshd:
 * the server listens on a loopback port for this connection, a program
 * there connects, and only one that gives the token is heard.
 */
void live_ssh_test::a_programs_sound_arrives_on_its_own_channel() {
	if (!test_port()) QSKIP("no test server; run make check-ssh");
	if (!ordinary_phase()) QSKIP("this belongs to the plain phase");
	if (QStandardPaths::findExecutable(QStringLiteral("python3")).isEmpty()) QSKIP("no python3 to play the program");

	bssh_media_audio::pretend_available(true);
	const auto back = qScopeGuard([] { bssh_media_audio::pretend_available(false); });

	bssh_profile_t profile;
	profile.host = QStringLiteral("127.0.0.1");
	profile.port = test_port();
	profile.user = qEnvironmentVariable("USER");
	profile.identity_file = test_key();
	profile.resume_choice = bssh_profile_t::RESUME_NEVER;

	bssh_session *session = new bssh_session(profile);
	session->resize(100, 20);
	QObject::connect(session, &bssh_session::host_key_unknown, session, [session] { session->accept_host_key(); });
	QSignalSpy refused(session, &bssh_session::failed);
	session->connect_to_host();
	QSignalSpy ready(session->transport(), &bssh_ssh_session::media_socket_ready);
	QTRY_VERIFY_WITH_TIMEOUT(session->state() == bssh_ssh_session::CONNECTED || refused.count(), 20000);
	QVERIFY2(!refused.count(), qPrintable(refused.value(0).value(0).toString()));
	QTRY_VERIFY_WITH_TIMEOUT(ready.count() == 1, 10000);

	const QString address = ready.first().at(0).toString();
	const QByteArray token = ready.first().at(1).toByteArray();
	QVERIFY2(address.startsWith(QStringLiteral("tcp:127.0.0.1:")), qPrintable(address));
	const QString port = address.section(QLatin1Char(':'), 2);

	/*
	 * The program asks the terminal, as qtty would, and finds the port
	 * and the token in the answer -- then connects with a wrong token
	 * and the right one.
	 */
	QTemporaryDir dir;
	QFile script(dir.filePath(QStringLiteral("play.py")));
	QVERIFY(script.open(QIODevice::WriteOnly));
	script.write(R"PY(import os, re, socket, struct, sys, termios, time, tty
def frame(t, s, p): return struct.pack("<BBHII", t, s, 0, len(p), 0) + p
fd = sys.stdin.fileno()
old = termios.tcgetattr(fd)
tty.setraw(fd)
try:
    os.write(1, b"\x1b_media;a=q\x1b\\")
    answer = b""
    while not answer.endswith(b"\x1b\\"):
        answer += os.read(fd, 1)
finally:
    termios.tcsetattr(fd, termios.TCSADRAIN, old)
m = re.search(rb"socket=tcp:127\.0\.0\.1:(\d+),token=([0-9a-f]+)", answer)
if not m:
    print("no-socket " + answer[1:].decode(errors="replace")); sys.exit(1)
port, token = int(m.group(1)), m.group(2)
bad = socket.create_connection(("127.0.0.1", port))
bad.sendall(frame(0, 0, b"nottheone") + frame(1, 9, b"rate=8000,ch=1"))
good = socket.create_connection(("127.0.0.1", port))
good.sendall(frame(0, 0, token) + frame(1, 7, b"rate=8000,ch=1") + frame(2, 7, b"\x00\x10" * 4))
time.sleep(1)
good.close(); bad.close()
print("played-" + "ok " + str(port))
)PY");
	script.close();

	/* The stranger is turned away, and the log says why. */
	QTest::ignoreMessage(QtWarningMsg, QRegularExpression(QStringLiteral("did not begin with this terminal's token")));
	session->input_router()->send_text(QStringLiteral("python3 %1\n").arg(script.fileName()));
	QTRY_VERIFY2_WITH_TIMEOUT(session->emulator()->screen().to_text().contains(QStringLiteral("played-ok ") + port),
	                          qPrintable(session->emulator()->screen().to_text()), 15000);
	QTRY_VERIFY_WITH_TIMEOUT(session->media_audio()->mixer().queued(7) == 4, 15000);
	QCOMPARE(session->media_audio()->mixer().queued(9), qint64(-1));

	session->disconnect_from_host();
	delete session;
}

namespace {

/* A store in memory, for a test's key of BeerSSH's own. */
class open_store : public bssh_secret_store {
public:
	QMap<QString, QString> secrets;
	QString backend_name() const override { return QStringLiteral("memory"); }
	bool is_hardware_backed() const override { return false; }
	bool is_unlocked() const override { return true; }
	bool needs_passphrase() const override { return false; }
	bool unlock(const QString &) override { return true; }
	void lock() override {}
	bool store(const QString &id, const QString &secret) override {
		secrets.insert(id, secret);
		return true;
	}
	QString load(const QString &id) const override { return secrets.value(id); }
	bool erase(const QString &id) override { return secrets.remove(id) >= 0; }
};

} /* namespace */

/*
 * A phone has no agent, and a desktop may have none: a host that logs in
 * with a key of BeerSSH's own forwards that key, answered here (sec 11,
 * *Agent forwarding*). The shell there lists it under BeerSSH's name and
 * signs with it -- ssh-keygen's signature, checked there -- and still
 * does after a move to another process.
 */
void live_ssh_test::the_hosts_own_keys_are_forwarded_with_no_agent_here() {
	if (!test_port()) QSKIP("no test server; run make check-ssh");
	if (!ordinary_phase()) QSKIP("this belongs to the plain phase");
	if (QStandardPaths::findExecutable(QStringLiteral("ssh-keygen")).isEmpty()) QSKIP("no ssh-keygen here");

	const QByteArray before = qgetenv("SSH_AUTH_SOCK");
	qunsetenv("SSH_AUTH_SOCK");
	QTemporaryDir ring;
	QVERIFY(ring.isValid());
	open_store store;
	bssh_set_ring_directory(ring.path());
	bssh_secret_store::set_instance(&store);
	const auto back = qScopeGuard([&before] {
		bssh_secret_store::set_instance(nullptr);
		bssh_set_ring_directory(QString());
		if (!before.isNull()) qputenv("SSH_AUTH_SOCK", before);
	});

	/* The test server's key, as a key of BeerSSH's, so that it logs in. */
	QFile file(test_key());
	QVERIFY(file.open(QIODevice::ReadOnly));
	QByteArray key;
	QString why;
	QCOMPARE(bssh_read_private_key(file.readAll(), QString(), &key, &why), BSSH_KEY_READ);
	QVERIFY2(bssh_ring_add(QStringLiteral("forwarded"), key, &why), qPrintable(why));

	/* And an RSA one, which signs with the hash the request asks for:
	 * ssh-keygen asks for SHA-512 and refuses anything else back. */
	QTemporaryDir there;
	QVERIFY(there.isValid());
	const QString rsa = there.filePath(QStringLiteral("rsa"));
	QProcess made;
	made.start(QStringLiteral("ssh-keygen"), { QStringLiteral("-q"), QStringLiteral("-t"), QStringLiteral("rsa"),
	                                           QStringLiteral("-b"), QStringLiteral("2048"), QStringLiteral("-N"),
	                                           QString(), QStringLiteral("-f"), rsa });
	QVERIFY(made.waitForFinished(30000) && made.exitCode() == 0);
	QFile rsa_file(rsa);
	QVERIFY(rsa_file.open(QIODevice::ReadOnly));
	QCOMPARE(bssh_read_private_key(rsa_file.readAll(), QString(), &key, &why), BSSH_KEY_READ);
	QVERIFY2(bssh_ring_add(QStringLiteral("rsa"), key, &why), qPrintable(why));

	/* Naming no key: all of BeerSSH's are offered, and forwarded. */
	bssh_profile_t profile;
	profile.host = QStringLiteral("127.0.0.1");
	profile.port = test_port();
	profile.user = qEnvironmentVariable("USER");
	profile.identity_file = QString();
	profile.resume_choice = bssh_profile_t::RESUME_NEVER;
	profile.forward_agent = true;

	const auto shows = [](bssh_session *session, const QString &wanted) {
		return QTest::qWaitFor([&] { return session->emulator()->screen().to_text().contains(wanted); }, 20000);
	};
	const QString signs = QStringLiteral(
	        "cd %1 && echo forwarded > data && r=0; for k in %2.pub rsa.pub; do rm -f data.sig;"
	        " ssh-keygen -Y sign -f $k -n bssh data 2>/dev/null"
	        " && ssh-keygen -Y check-novalidate -n bssh -s data.sig < data >/dev/null 2>&1"
	        " || { r=1; break; }; done; echo signed-$r\n")
	                              .arg(there.path(), test_key());

	bssh_session *from = new bssh_session(profile);
	from->resize(100, 20);
	QObject::connect(from, &bssh_session::host_key_unknown, from, [from] { from->accept_host_key(); });
	QSignalSpy refused(from, &bssh_session::failed);
	from->connect_to_host();
	QTRY_VERIFY_WITH_TIMEOUT(from->state() == bssh_ssh_session::CONNECTED || refused.count(), 20000);
	QVERIFY2(!refused.count(), qPrintable(refused.value(0).value(0).toString()));
	from->input_router()->send_text(QStringLiteral("ssh-add -l; echo agent-$?\n"));
	QVERIFY2(shows(from, QStringLiteral("agent-0")) && shows(from, QStringLiteral("RSA"))
	         && shows(from, QStringLiteral("ED25519")),
	         qPrintable(from->emulator()->screen().to_text()));
	from->input_router()->send_text(signs);
	QVERIFY2(shows(from, QStringLiteral("signed-0")), qPrintable(from->emulator()->screen().to_text()));

	QByteArray state;
	QList<int> fds;
	QVERIFY2(from->export_handoff(state, fds, &why), qPrintable(why));
	bssh_session *to = bssh_session::import_handoff(state, { ::dup(fds.first()) }, nullptr, &why);
	QVERIFY2(to, qPrintable(why));
	from->release_handoff();
	delete from;

	to->input_router()->send_text(QStringLiteral("clear; ") + signs);
	QVERIFY2(shows(to, QStringLiteral("signed-0")), qPrintable(to->emulator()->screen().to_text()));
	to->disconnect_from_host();
	delete to;
}

/*
 * A kept shell (sec 5.6) outlives the connection that started it, and with
 * it the socket sshd made for that connection's agent. beerssh-session
 * keeps a link the shell is given instead, pointed at each new
 * connection's: after a drop the same shell still lists the key.
 */
void live_ssh_test::a_kept_shell_reaches_the_agent_after_a_drop() {
	if (!test_port()) QSKIP("no test server; run make check-ssh");
	if (!ordinary_phase()) QSKIP("this belongs to the plain phase");
	if (!QFile::exists(qEnvironmentVariable("BSSH_TEST_SESSION_BIN")))
		QSKIP("no beerssh-session: run this through make check-ssh");
	const QString agent = qEnvironmentVariable("BSSH_TEST_SSH_AGENT");
	if (agent.isEmpty()) QSKIP("no ssh-agent here; make check-ssh starts one where it can");

	const QByteArray before = qgetenv("SSH_AUTH_SOCK");
	qputenv("SSH_AUTH_SOCK", agent.toLocal8Bit());
	const auto back = qScopeGuard([&before] {
		if (before.isNull()) qunsetenv("SSH_AUTH_SOCK");
		else qputenv("SSH_AUTH_SOCK", before);
	});

	bssh_profile_t profile;
	profile.name = QStringLiteral("kept-agent");
	profile.host = QStringLiteral("127.0.0.1");
	profile.port = test_port();
	profile.user = qEnvironmentVariable("USER");
	profile.identity_file = test_key();
	profile.resume_choice = bssh_profile_t::RESUME_ALWAYS;
	profile.forward_agent = true;

	bssh_session session(profile);
	session.resize(100, 20);
	connect(&session, &bssh_session::host_key_unknown, &session, [&session] { session.accept_host_key(); });
	struct hang_up_t {
		bssh_session &session;
		~hang_up_t() {
			session.disconnect_from_host();
			QTest::qWait(300);
		}
	} hang_up{ session };

	const auto type = [&session](const QString &text) {
		session.emulator()->send_paste(text);
		session.emulator()->send_char(U'\r', 0);
	};
	const auto shows = [&session](const QString &wanted, int ms) {
		return QTest::qWaitFor([&] { return session.emulator()->screen().to_text().contains(wanted); }, ms);
	};

	session.connect_to_host();
	bool first = false;
	for (int tries = 0; tries < 10 && !first; ++tries) {
		type(QStringLiteral("ssh-add -l; echo \"be\"\"fore-$?.$$\""));
		first = shows(QStringLiteral("before-0."), 2000);
	}
	QVERIFY2(first, qPrintable(session.emulator()->screen().to_text()));
	const QRegularExpression pid(QStringLiteral("before-0\\.(\\d+)"));
	const QString shell = pid.match(session.emulator()->screen().to_text()).captured(1);

	session.reconnect();
	bool after = false;
	for (int tries = 0; tries < 10 && !after; ++tries) {
		type(QStringLiteral("clear; ssh-add -l; echo \"af\"\"ter-$?.$$\""));
		after = shows(QStringLiteral("after-"), 2000);
	}
	const QString screen = session.emulator()->screen().to_text();
	QVERIFY2(screen.contains(QStringLiteral("after-0.") + shell) && screen.contains(QStringLiteral("bssh-agent-key")),
	         qPrintable(screen));
}

/*
 * The same move through a jump host (sec 8.4): two libssh sessions and the
 * pump between them, the tunnel's session to the bastion carrying the
 * target's inside one of its channels, and a socket pair joining the two.
 * All of it moves -- both transports, three descriptors, and whatever the
 * pair held -- and the moved session answers through the tunnel, with
 * more than one packet's worth each way.
 */
void live_ssh_test::a_session_through_a_jump_host_moves_too() {
	if (!test_port()) QSKIP("no test server; run make check-ssh");
	if (!ordinary_phase()) QSKIP("the host key has been swapped; authentication is refused by design here");

	/* The bastion is verified, never prompted about: recorded first, by
	 * connecting to it directly, as a_host_is_reachable_through_a_jump_host
	 * does. */
	QVERIFY2(attempt(test_key()).connected, "the server has to be reachable directly first");

	bssh_profile_t profile;
	profile.name = QStringLiteral("jump-move-test");
	/* The descriptors' move (sec 8.4); a kept shell moves by name, tested apart. */
	profile.resume_choice = bssh_profile_t::RESUME_NEVER;
	profile.host = QStringLiteral("127.0.0.1");
	profile.port = test_port();
	profile.user = qEnvironmentVariable("USER");
	profile.identity_file = test_key();
	profile.proxy_jump = QStringLiteral("%1@127.0.0.1:%2").arg(qEnvironmentVariable("USER")).arg(test_port());

	auto shows = [](bssh_session *session, const QString &wanted) {
		QElapsedTimer timer;
		timer.start();
		while (timer.elapsed() < 15000) {
			if (session->emulator()->screen().to_text().contains(wanted)) return true;
			QCoreApplication::processEvents(QEventLoop::WaitForMoreEvents, 50);
		}
		return false;
	};

	bssh_session *from = new bssh_session(profile);
	from->resize(80, 12);
	QObject::connect(from, &bssh_session::host_key_unknown, from, [from] { from->accept_host_key(); });
	from->connect_to_host();
	QTRY_COMPARE_WITH_TIMEOUT(from->state(), bssh_ssh_session::CONNECTED, 15000);
	from->input_router()->send_text(QStringLiteral("echo tunnelled-$((2+3))\n"));
	QVERIFY2(shows(from, QStringLiteral("tunnelled-5")), "the tunnelled session never ran a command");

	QByteArray state;
	QList<int> fds;
	QString why;
	QVERIFY2(from->export_handoff(state, fds, &why), qPrintable(why));
	QCOMPARE(fds.size(), 3);
	QList<int> received;
	for (int fd : fds) received.append(::dup(fd));

	bssh_session *to = bssh_session::import_handoff(state, received, nullptr, &why);
	QVERIFY2(to, qPrintable(why));
	QCOMPARE(to->state(), bssh_ssh_session::CONNECTED);
	from->release_handoff();
	delete from;

	QVERIFY2(to->emulator()->screen().to_text().contains(QStringLiteral("tunnelled-5")),
	          "the screen from before the move did not come along");
	to->input_router()->send_text(QStringLiteral(
	        "seq 1 3000 | tr '\\n' ' ' | wc -c; echo through-$((6*7))\n"));
	QVERIFY2(shows(to, QStringLiteral("through-42")),
	          qPrintable(to->emulator()->screen().to_text()));

	to->disconnect_from_host();
	delete to;
}

void live_ssh_test::a_file_played_is_opened_as_it_arrives()
{
	if (!server_available()) return;
	/* The plain phase's: the phases that break the link wait on a session of
	 * their own, and these copies ran first and outlasted that wait. */
	if (!ordinary_phase()) QSKIP("this belongs to the plain phase");
	if (!fresh_connection_expected()) {
		QSKIP("this phase has taken the link down or swapped the key before "
		       "here; a fresh connection cannot authenticate by design");
	}

	/*
	 * Play (sec 6.4, *Playing a file*): offered for audio and video by
	 * name, never for anything else. In the desktop's player, opened at
	 * once on the FUSE mount while the copy runs -- or, with no mount,
	 * once it is whole -- and what is read there is the host's file. In
	 * BeerSSH's own player, where the build has one, the player is handed
	 * the bytes as they arrive, the desktop's is not asked, and the file
	 * played before goes when another is.
	 */
	QTemporaryDir there;
	QVERIFY(there.isValid());
	QByteArray bytes(20 * 1024 * 1024, '\0');
	for (int i = 0; i < bytes.size(); ++i) bytes[i] = char(i * 37 + 5);
	{
		QFile clip(there.filePath(QStringLiteral("clip.ogg")));
		QVERIFY(clip.open(QIODevice::WriteOnly));
		clip.write(bytes);
		QFile notes(there.filePath(QStringLiteral("notes.txt")));
		QVERIFY(notes.open(QIODevice::WriteOnly));
		notes.write("notes");
	}

	bssh_session *session = connected_session(QStringLiteral("play-test"));
	QVERIFY2(session, "the test server did not take the connection");
	bssh_file_panel panel(session);
	QSignalSpy listed(&panel, &bssh_file_panel::listed);
	panel.open_directory(there.path());
	QTRY_VERIFY_WITH_TIMEOUT(listed.size() == 1, 15000);
	QTreeWidget *list = panel.findChild<QTreeWidget *>(QStringLiteral("file-panel-list"));
	QVERIFY(list && list->topLevelItemCount() == 2);
	const auto select = [list](const QString &name) {
		list->clearSelection();
		for (int i = 0; i < list->topLevelItemCount(); ++i)
			if (list->topLevelItem(i)->text(0) == name) list->topLevelItem(i)->setSelected(true);
	};

	QList<QUrl> opened;
	panel.set_opener([&opened](const QUrl &url) {
		opened << url;
		return true;
	});
	/* The in-app player as the build has it, put back after. */
	const bssh_in_app_player_t built = bssh_in_app_player();
	struct restore_t {
		bssh_in_app_player_t was;
		~restore_t() { bssh_in_app_player() = was; }
	} restore{ built };
	bssh_in_app_player() = nullptr;

	select(QStringLiteral("notes.txt"));
	QVERIFY2(!panel.can_play_selected() && !panel.play_selected(), "Play was offered for a text file");

	select(QStringLiteral("clip.ogg"));
	QVERIFY(panel.can_play_selected());
	QSignalSpy finished(session, &bssh_session::download_finished);
	QVERIFY(panel.play_selected());
	const bool mounted = bssh_fuse_shelf::available();
	if (mounted) {
		QCOMPARE(opened.size(), 1);
		QVERIFY2(opened.first().toLocalFile().startsWith(bssh_fuse_shelf::mount_point()),
		         qPrintable(QStringLiteral("opened %1, not the mounted file").arg(opened.first().toString())));
		QVERIFY2(finished.isEmpty(), "the player was asked only once the copy was whole");
	} else {
		QVERIFY2(opened.isEmpty(), "a file still growing was opened with no mount to wait on");
	}
	QTRY_VERIFY_WITH_TIMEOUT(!finished.isEmpty(), 60000);
	QVERIFY2(finished.last().at(0).toBool(), qPrintable(finished.last().at(3).toString()));
	QTRY_COMPARE(opened.size(), 1);
	{
		QFile played(opened.first().toLocalFile());
		QVERIFY(played.open(QIODevice::ReadOnly));
		QVERIFY2(played.readAll() == bytes, "what the player opened differs from the host's");
	}
	const QString first_opened = opened.first().toLocalFile();

	/* BeerSSH's own player: handed the bytes, the desktop's not asked. */
	std::shared_ptr<bssh_media_bytes> handed;
	QString handed_name;
	bssh_in_app_player() = [&handed, &handed_name](const bssh_media_t &media, QWidget *area) {
		if (!area) return false;
		handed = media.bytes;
		handed_name = media.name;
		return true;
	};
	opened.clear();
	finished.clear();
	QVERIFY(panel.play_selected());
	QVERIFY2(handed && handed_name == QStringLiteral("clip.ogg"), "the in-app player was not handed the file");
	QVERIFY2(opened.isEmpty(), "the desktop's player was asked as well");
	QVERIFY(panel.media_area() && !panel.media_area()->isHidden());
	/* Gone once the kernel's look-up of it lapses, as an abandoned drag's is. */
	if (mounted) QTRY_VERIFY2_WITH_TIMEOUT(!QFileInfo::exists(first_opened), "the file played before is still on the mount", 5000);
	QByteArray read_back;
	std::atomic<bool> done{ false };
	std::thread reader([&] {
		std::vector<uint8_t> chunk(256 * 1024);
		for (int stalls = 0; stalls < 6000;) {
			const qint64 got = handed->read(read_back.size(), chunk.data(), qint64(chunk.size()));
			if (got < 0) break;
			if (got == 0) {
				handed->wait(10);
				++stalls;
				continue;
			}
			read_back.append(reinterpret_cast<const char *>(chunk.data()), int(got));
		}
		done = true;
	});
	QTRY_VERIFY_WITH_TIMEOUT(done.load(), 60000);
	reader.join();
	QCOMPARE(read_back.size(), bytes.size());
	QVERIFY2(read_back == bytes, "the in-app player read other bytes than the host's");
	QTRY_VERIFY_WITH_TIMEOUT(!finished.isEmpty(), 15000);

	/* Opened as a file manager opens a song -- a tap on a phone, a double
	 * click here -- it plays rather than being copied elsewhere. */
	handed.reset();
	handed_name.clear();
	select(QStringLiteral("clip.ogg"));
	QTreeWidgetItem *clip = list->selectedItems().value(0);
	QVERIFY(clip);
	emit list->itemActivated(clip, 0);
	QVERIFY2(handed && handed_name == QStringLiteral("clip.ogg"), "opening a playable file did not play it");
	delete session;
}

void live_ssh_test::a_seek_in_a_played_file_fetches_its_range_first()
{
	if (!server_available()) return;
	/* The plain phase's: the phases that break the link wait on a session of
	 * their own, and these copies ran first and outlasted that wait. */
	if (!ordinary_phase()) QSKIP("this belongs to the plain phase");
	if (!fresh_connection_expected()) {
		QSKIP("this phase has taken the link down or swapped the key before "
		       "here; a fresh connection cannot authenticate by design");
	}

	/*
	 * A seek ahead (sec 6.4, *Playing a file*): the played file's copy
	 * fetches the range its reader wants next, so bytes far into it come
	 * back while much before them has still not been copied -- through
	 * the mount, as a desktop player reads, and through the bytes BeerSSH's
	 * own player is handed. Each far read equals the host's file there.
	 */
	QTemporaryDir there;
	QVERIFY(there.isValid());
	QByteArray bytes(40 * 1024 * 1024, '\0');
	for (int i = 0; i < bytes.size(); ++i) bytes[i] = char(i * 41 + 3);
	{
		QFile clip(there.filePath(QStringLiteral("long.ogg")));
		QVERIFY(clip.open(QIODevice::WriteOnly));
		clip.write(bytes);
	}
	const qint64 far = 36 * 1024 * 1024 + 12345;
	const int span = 4096;

	bssh_session *session = connected_session(QStringLiteral("seek-test"));
	QVERIFY2(session, "the test server did not take the connection");
	bssh_file_panel panel(session);
	QSignalSpy listed(&panel, &bssh_file_panel::listed);
	panel.open_directory(there.path());
	QTRY_VERIFY_WITH_TIMEOUT(listed.size() == 1, 15000);
	QTreeWidget *list = panel.findChild<QTreeWidget *>(QStringLiteral("file-panel-list"));
	QVERIFY(list && list->topLevelItemCount() == 1);
	list->topLevelItem(0)->setSelected(true);

	const bssh_in_app_player_t built = bssh_in_app_player();
	struct restore_t {
		bssh_in_app_player_t was;
		~restore_t() { bssh_in_app_player() = was; }
	} restore{ built };
	QSignalSpy finished(session, &bssh_session::download_finished);

	/* Through the mount, as a desktop player seeks. */
	if (bssh_fuse_shelf::available()) {
		/*
		 * The in-app player declines, so the desktop's is asked; it keeps
		 * the bytes it was offered only to look at what has arrived, and
		 * never reads them -- the mounted read alone must ask for its range.
		 */
		std::shared_ptr<bssh_media_bytes> watched;
		bssh_in_app_player() = [&watched](const bssh_media_t &media, QWidget *) {
			watched = media.bytes;
			return false;
		};
		QList<QUrl> opened;
		panel.set_opener([&opened](const QUrl &url) {
			opened << url;
			return true;
		});
		QVERIFY(panel.play_selected());
		QCOMPARE(opened.size(), 1);
		QByteArray got;
		std::atomic<bool> done{ false };
		std::thread reader([&] {
			QFile file(opened.first().toLocalFile());
			if (file.open(QIODevice::ReadOnly) && file.seek(far)) got = file.read(span);
			done = true;
		});
		QTRY_VERIFY_WITH_TIMEOUT(done.load(), 30000);
		const bool gap_before = watched && !watched->has(far / 2, span);
		reader.join();
		QVERIFY2(got == bytes.mid(int(far), span), "the mounted file read at the seek differs from the host's");
		QVERIFY2(gap_before, "the mounted read's range came only after everything before it");
		QTRY_VERIFY_WITH_TIMEOUT(!finished.isEmpty(), 60000);
		QVERIFY2(finished.last().at(0).toBool(), qPrintable(finished.last().at(3).toString()));
		QFile whole(opened.first().toLocalFile());
		QVERIFY(whole.open(QIODevice::ReadOnly));
		QVERIFY2(whole.readAll() == bytes, "the file filled out of order is not the host's");
		finished.clear();
	}

	/* Through the bytes BeerSSH's own player reads. */
	std::shared_ptr<bssh_media_bytes> handed;
	bssh_in_app_player() = [&handed](const bssh_media_t &media, QWidget *) {
		handed = media.bytes;
		return true;
	};
	QVERIFY(panel.play_selected());
	QVERIFY(handed);
	QByteArray got(span, '\0');
	qint64 read = 0;
	bool gap_before = false;
	std::atomic<bool> done{ false };
	std::thread reader([&] {
		for (int tries = 0; tries < 3000 && read < span; ++tries) {
			const qint64 n = handed->read(far + read, reinterpret_cast<uint8_t *>(got.data()) + read, span - read);
			if (n < 0) break;
			if (n == 0) {
				handed->wait(10);
				continue;
			}
			if (read == 0) gap_before = !handed->has(far / 2, span);
			read += n;
		}
		done = true;
	});
	QTRY_VERIFY_WITH_TIMEOUT(done.load(), 40000);
	reader.join();
	QCOMPARE(read, qint64(span));
	QVERIFY2(got == bytes.mid(int(far), span), "the player's bytes at the seek differ from the host's");
	QVERIFY2(gap_before, "the seek's bytes came only after everything before them");
	QTRY_VERIFY_WITH_TIMEOUT(!finished.isEmpty(), 60000);
	QVERIFY2(finished.last().at(0).toBool(), qPrintable(finished.last().at(3).toString()));
	delete session;
}

void live_ssh_test::a_film_played_brings_the_subtitles_beside_it()
{
	if (!server_available()) return;
	if (!ordinary_phase()) QSKIP("this belongs to the plain phase");
	if (!fresh_connection_expected()) {
		QSKIP("this phase has taken the link down or swapped the key before "
		       "here; a fresh connection cannot authenticate by design");
	}

	/*
	 * A .srt beside a remote film (sec 6.4, *Playing a file*): copied over
	 * before the film's copy begins, and handed to BeerSSH's own player
	 * with it -- film.srt and film.en.srt for film.mkv, not another
	 * film's -- each the host's bytes.
	 */
	QTemporaryDir there;
	QVERIFY(there.isValid());
	const auto write = [&there](const QString &name, const QByteArray &bytes) {
		QFile file(there.filePath(name));
		return file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size();
	};
	QVERIFY(write(QStringLiteral("film.mkv"), QByteArray(256 * 1024, 'f')));
	const QByteArray plain("1\n00:00:01,000 --> 00:00:02,000\nHello\n");
	const QByteArray english("1\n00:00:01,000 --> 00:00:02,000\nHello, in English\n");
	QVERIFY(write(QStringLiteral("film.srt"), plain));
	QVERIFY(write(QStringLiteral("film.en.srt"), english));
	QVERIFY(write(QStringLiteral("other.srt"), QByteArray("1\n00:00:01,000 --> 00:00:02,000\nNo\n")));

	bssh_session *session = connected_session(QStringLiteral("subtitles-test"));
	QVERIFY2(session, "the test server did not take the connection");
	bssh_file_panel panel(session);
	QSignalSpy listed(&panel, &bssh_file_panel::listed);
	panel.open_directory(there.path());
	QTRY_VERIFY_WITH_TIMEOUT(listed.size() == 1, 15000);
	QTreeWidget *list = panel.findChild<QTreeWidget *>(QStringLiteral("file-panel-list"));
	QVERIFY(list && list->topLevelItemCount() == 4);
	for (int i = 0; i < list->topLevelItemCount(); ++i)
		list->topLevelItem(i)->setSelected(list->topLevelItem(i)->text(0) == QStringLiteral("film.mkv"));

	const bssh_in_app_player_t built = bssh_in_app_player();
	struct restore_t {
		bssh_in_app_player_t was;
		~restore_t() { bssh_in_app_player() = was; }
	} restore{ built };
	bool asked = false;
	QStringList subtitles;
	bssh_in_app_player() = [&asked, &subtitles](const bssh_media_t &media, QWidget *area) {
		if (!area) return false;
		asked = true;
		subtitles = media.subtitles;
		/* Read now: the player reads them when the film opens. */
		for (const QString &path : media.subtitles)
			if (!QFileInfo(path).isFile()) subtitles << QStringLiteral("missing:") + path;
		return true;
	};
	QSignalSpy finished(session, &bssh_session::download_finished);
	QVERIFY(panel.play_selected());
	QTRY_VERIFY_WITH_TIMEOUT(asked, 30000);
	QStringList names;
	for (const QString &path : subtitles) names << QFileInfo(path).fileName();
	names.sort();
	QCOMPARE(names, QStringList({ QStringLiteral("film.en.srt"), QStringLiteral("film.srt") }));
	for (const QString &path : subtitles) {
		QFile file(path);
		QVERIFY(file.open(QIODevice::ReadOnly));
		QCOMPARE(file.readAll(), QFileInfo(path).fileName() == QStringLiteral("film.srt") ? plain : english);
	}
	/* Their copy's tile does not stay as a second thing playing. */
	const auto subtitle_tiles = [&panel] {
		int n = 0;
		for (QLabel *label : panel.findChildren<QLabel *>())
			if (label->text().endsWith(QStringLiteral(", subtitles"))) ++n;
		return n;
	};
	QTRY_COMPARE(subtitle_tiles(), 0);
	/* And the film itself still comes: its copy ends whole. */
	QTRY_VERIFY_WITH_TIMEOUT(finished.size() >= 2, 30000);
	QVERIFY2(finished.last().at(0).toBool(), qPrintable(finished.last().at(3).toString()));
	delete session;
}

void live_ssh_test::a_local_film_played_brings_the_subtitles_beside_it()
{
	/*
	 * The same for a film on this device (sec 6.4): played where it is,
	 * with the .srt files beside it named to BeerSSH's own player -- which
	 * otherwise sees only the bytes and looks beside nothing. No server:
	 * a local session lists and plays without one.
	 */
	QTemporaryDir there;
	QVERIFY(there.isValid());
	const auto write = [&there](const QString &name, const QByteArray &bytes) {
		QFile file(there.filePath(name));
		return file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size();
	};
	QVERIFY(write(QStringLiteral("film.mkv"), QByteArray(64 * 1024, 'f')));
	QVERIFY(write(QStringLiteral("film.srt"), QByteArray("1\n00:00:01,000 --> 00:00:02,000\nHello\n")));
	QVERIFY(write(QStringLiteral("film.en.srt"), QByteArray("1\n00:00:01,000 --> 00:00:02,000\nHi\n")));
	QVERIFY(write(QStringLiteral("other.srt"), QByteArray("1\n00:00:01,000 --> 00:00:02,000\nNo\n")));

	bssh_profile_t profile;
	profile.name = QStringLiteral("local-subtitles");
	profile.local = true;
	bssh_session session(profile);
	QVERIFY(!session.is_remote());
	/* A local shell, whose transport is what lists this device's files. */
	session.connect_to_host();
	bssh_file_panel panel(&session);
	QSignalSpy listed(&panel, &bssh_file_panel::listed);
	panel.open_directory(there.path());
	QTRY_VERIFY_WITH_TIMEOUT(listed.size() == 1, 15000);
	QTreeWidget *list = panel.findChild<QTreeWidget *>(QStringLiteral("file-panel-list"));
	QVERIFY(list);
	QStringList shown;
	for (int i = 0; i < list->topLevelItemCount(); ++i) shown << list->topLevelItem(i)->text(0);
	QVERIFY2(shown.contains(QStringLiteral("film.mkv")) && shown.contains(QStringLiteral("other.srt")),
	         qPrintable(shown.join(QLatin1Char(','))));
	for (int i = 0; i < list->topLevelItemCount(); ++i)
		list->topLevelItem(i)->setSelected(list->topLevelItem(i)->text(0) == QStringLiteral("film.mkv"));

	const bssh_in_app_player_t built = bssh_in_app_player();
	struct restore_t {
		bssh_in_app_player_t was;
		~restore_t() { bssh_in_app_player() = was; }
	} restore{ built };
	bool asked = false;
	bssh_media_t played;
	bssh_in_app_player() = [&asked, &played](const bssh_media_t &media, QWidget *area) {
		if (!area) return false;
		asked = true;
		played = media;
		return true;
	};
	QVERIFY(panel.play_selected());
	QVERIFY(asked);
	QCOMPARE(QFileInfo(played.path).canonicalFilePath(), QFileInfo(there.filePath(QStringLiteral("film.mkv"))).canonicalFilePath());
	QStringList names;
	for (const QString &path : played.subtitles) {
		/* The files themselves, where they lie: nothing was copied. */
		QCOMPARE(QFileInfo(path).canonicalPath(), QFileInfo(there.path()).canonicalFilePath());
		names << QFileInfo(path).fileName();
	}
	names.sort();
	QCOMPARE(names, QStringList({ QStringLiteral("film.en.srt"), QStringLiteral("film.srt") }));
}

void live_ssh_test::play_goes_to_the_chosen_player()
{
	/*
	 * The media player setting (sec 6.4, the holder, 2026-11-13): BeerSSH's
	 * own player by default, and with another chosen, Play hands the file
	 * to that one instead. A local session, so no server is needed.
	 */
	struct player_left_as_found_t {
		QString was = bssh_app_settings().player();
		~player_left_as_found_t() { bssh_app_settings().set_player(was); }
	} left;
	QTemporaryDir there;
	QVERIFY(there.isValid());
	{
		QFile file(there.filePath(QStringLiteral("film.mkv")));
		QVERIFY(file.open(QIODevice::WriteOnly));
		file.write("mkv");
	}
	bssh_profile_t profile;
	profile.name = QStringLiteral("chosen-player");
	profile.local = true;
	bssh_session session(profile);
	session.connect_to_host();
	bssh_file_panel panel(&session);
	QSignalSpy listed(&panel, &bssh_file_panel::listed);
	panel.open_directory(there.path());
	QTRY_VERIFY_WITH_TIMEOUT(listed.size() == 1, 15000);
	QTreeWidget *list = panel.findChild<QTreeWidget *>(QStringLiteral("file-panel-list"));
	QVERIFY(list && list->topLevelItemCount() == 1);
	list->topLevelItem(0)->setSelected(true);

	const bssh_in_app_player_t built = bssh_in_app_player();
	struct restore_t {
		bssh_in_app_player_t was;
		~restore_t() { bssh_in_app_player() = was; }
	} restore{ built };
	int in_app = 0;
	bssh_in_app_player() = [&in_app](const bssh_media_t &, QWidget *area) {
		++in_app;
		return area != nullptr;
	};
	QList<QUrl> handed;
	panel.set_opener([&handed](const QUrl &url) {
		handed << url;
		return true;
	});

	bssh_app_settings().set_player(QString());
	QVERIFY(panel.play_selected());
	QCOMPARE(in_app, 1);
	QVERIFY(handed.isEmpty());

	bssh_app_settings().set_player(QStringLiteral("mpv"));
	QVERIFY(panel.play_selected());
	QCOMPARE(in_app, 1);
	QCOMPARE(handed.size(), 1);
	QCOMPARE(handed.first().toLocalFile(), QFileInfo(there.filePath(QStringLiteral("film.mkv"))).absoluteFilePath());
}

void live_ssh_test::a_second_file_played_closes_the_first()
{
	/*
	 * One file playing at a time (the holder, 2026-11-13, on Android and
	 * the desktop alike): a second Play closes what is playing before the
	 * next is handed over, and the area holds the one player. A local
	 * session, so no server is needed.
	 */
	QTemporaryDir there;
	QVERIFY(there.isValid());
	for (const QString &name : { QStringLiteral("a.ogg"), QStringLiteral("b.ogg") }) {
		QFile file(there.filePath(name));
		QVERIFY(file.open(QIODevice::WriteOnly));
		file.write("ogg");
	}
	bssh_profile_t profile;
	profile.name = QStringLiteral("one-at-a-time");
	profile.local = true;
	bssh_session session(profile);
	session.connect_to_host();
	bssh_file_panel panel(&session);
	QSignalSpy listed(&panel, &bssh_file_panel::listed);
	panel.open_directory(there.path());
	QTRY_VERIFY_WITH_TIMEOUT(listed.size() == 1, 15000);
	QTreeWidget *list = panel.findChild<QTreeWidget *>(QStringLiteral("file-panel-list"));
	QVERIFY(list);
	const auto select = [list](const QString &name) {
		list->clearSelection();
		for (int i = 0; i < list->topLevelItemCount(); ++i)
			if (list->topLevelItem(i)->text(0) == name) list->topLevelItem(i)->setSelected(true);
	};

	const bssh_in_app_player_t built = bssh_in_app_player();
	struct restore_t {
		bssh_in_app_player_t was;
		~restore_t() { bssh_in_app_player() = was; }
	} restore{ built };
	QList<QPointer<QLabel>> players;
	bssh_in_app_player() = [&players](const bssh_media_t &media, QWidget *area) {
		if (!area) return false;
		players << new QLabel(media.name, area);
		return true;
	};
	QWidget *area = panel.findChild<QWidget *>(QStringLiteral("media-area"));
	QVERIFY(area);

	select(QStringLiteral("a.ogg"));
	QVERIFY(panel.play_selected());
	select(QStringLiteral("b.ogg"));
	QVERIFY(panel.play_selected());
	QCOMPARE(players.size(), 2);
	QVERIFY2(!players.first(), "the first file is still playing beside the second");
	QVERIFY(players.last());
	QCOMPARE(area->findChildren<QWidget *>(QString(), Qt::FindDirectChildrenOnly).size(), 1);
}

void live_ssh_test::a_second_file_played_leaves_the_first_playing()
{
	if (!server_available()) return;
	/* The plain phase's: the phases that break the link wait on a session of
	 * their own, and these copies ran first and outlasted that wait. */
	if (!ordinary_phase()) QSKIP("this belongs to the plain phase");
	if (!fresh_connection_expected()) {
		QSKIP("this phase has taken the link down or swapped the key before "
		       "here; a fresh connection cannot authenticate by design");
	}

	/*
	 * A second Play leaves the first file's bytes whole and readable for
	 * as long as a player still holds them (sec 6.4), and the file goes
	 * once nothing does. BeerSSH closes the first tile itself now, one
	 * file at a time (a_second_file_played_closes_the_first); this is the
	 * guarantee that closing rests on, with a player that keeps them.
	 */
	QTemporaryDir there;
	QVERIFY(there.isValid());
	QByteArray first(3 * 1024 * 1024, '\0');
	for (int i = 0; i < first.size(); ++i) first[i] = char(i * 7 + 1);
	{
		QFile a(there.filePath(QStringLiteral("a.ogg")));
		QVERIFY(a.open(QIODevice::WriteOnly));
		a.write(first);
		QFile b(there.filePath(QStringLiteral("b.ogg")));
		QVERIFY(b.open(QIODevice::WriteOnly));
		b.write("b");
	}

	bssh_session *session = connected_session(QStringLiteral("two-plays"));
	QVERIFY2(session, "the test server did not take the connection");
	bssh_file_panel panel(session);
	QSignalSpy listed(&panel, &bssh_file_panel::listed);
	panel.open_directory(there.path());
	QTRY_VERIFY_WITH_TIMEOUT(listed.size() == 1, 15000);
	QTreeWidget *list = panel.findChild<QTreeWidget *>(QStringLiteral("file-panel-list"));
	QVERIFY(list && list->topLevelItemCount() == 2);
	const auto select = [list](const QString &name) {
		list->clearSelection();
		for (int i = 0; i < list->topLevelItemCount(); ++i)
			if (list->topLevelItem(i)->text(0) == name) list->topLevelItem(i)->setSelected(true);
	};

	const bssh_in_app_player_t built = bssh_in_app_player();
	struct restore_t {
		bssh_in_app_player_t was;
		~restore_t() { bssh_in_app_player() = was; }
	} restore{ built };
	QList<std::shared_ptr<bssh_media_bytes>> tiles;
	bssh_in_app_player() = [&tiles](const bssh_media_t &media, QWidget *) {
		tiles << media.bytes;
		return true;
	};
	QSignalSpy finished(session, &bssh_session::download_finished);

	select(QStringLiteral("a.ogg"));
	QVERIFY(panel.play_selected());
	QTRY_VERIFY_WITH_TIMEOUT(!finished.isEmpty(), 30000);
	QVERIFY(finished.last().at(0).toBool());
	const QString first_dir = finished.last().at(1).toString();
	finished.clear();

	select(QStringLiteral("b.ogg"));
	QVERIFY(panel.play_selected());
	QTRY_VERIFY_WITH_TIMEOUT(!finished.isEmpty(), 30000);
	QCOMPARE(tiles.size(), 2);

	/* The first tile reads its file whole, after the second Play. */
	QByteArray read_back;
	std::vector<uint8_t> chunk(256 * 1024);
	for (;;) {
		const qint64 n = tiles.first()->read(read_back.size(), chunk.data(), qint64(chunk.size()));
		if (n <= 0) break;
		read_back.append(reinterpret_cast<const char *>(chunk.data()), int(n));
	}
	QVERIFY2(read_back == first, "the first tile's file was cut off by the second Play");
	QVERIFY(QFileInfo::exists(first_dir));

	/* Its tile closed, nothing holds the bytes: the next Play sweeps it. */
	tiles.removeFirst();
	finished.clear();
	QVERIFY(panel.play_selected());
	QVERIFY2(!QFileInfo::exists(first_dir), "a file nothing plays any more was kept");
	QTRY_VERIFY_WITH_TIMEOUT(!finished.isEmpty(), 30000);
	delete session;
}
