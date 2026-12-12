#include "login_test.h"

#include <QDir>
#include <QFileInfo>
#include <QScopeGuard>
#include <QElapsedTimer>
#include <QFile>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>

#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <libssh/libssh.h>
#include <libssh/server.h>

#include "model/session.h"
#include "ssh/agent_forward.h"
#include "ssh/key_material.h"
#include "ssh/ssh_session.h"
#include "ssh/ssh_session_libssh.h"

namespace {

struct round_t {
	std::vector<std::string> prompts;
	std::vector<std::string> answers;
	bool shown = false;
	std::string name;
	std::string instruction;
};

struct script_t {
	int methods = SSH_AUTH_METHOD_INTERACTIVE;
	std::vector<round_t> rounds;      /* empty: the method is refused unasked */
	std::string password;             /* the password method's */
	int methods_after_password = 0;   /* not 0: the password is only half */
	QByteArray key;                   /* a private key whose public half gets in */
	int methods_after_key = 0;        /* not 0: the key is only half */
	std::string banner;               /* sent before "none" is answered */
	std::string second_banner;        /* and once it is approved */
	int none_delay_ms = 0;
	bool open_to_all = false;
	int verdict_delay_ms = 0;
};

/*
 * One connection at a time, each served to its end: the script's answers
 * let it in. Right or wrong, every round is asked before the verdict, as
 * PAM does so as not to say which answer was wrong.
 */
class scripted_server {
public:
	explicit scripted_server(const script_t &script) : m_script(script) {
		m_bind = ssh_bind_new();
		/*
		 * One host key for every server of the run. Each had its own, and
		 * a port given out twice was then a host whose key had changed,
		 * which the client holds for a person to answer: one login in five
		 * hundred waited for ever (3 of 96 runs, eight at a time).
		 */
		ssh_key key = nullptr;
		if (ssh_pki_import_privkey_base64(host_key().constData(), nullptr, nullptr, nullptr, &key) != SSH_OK)
			return;
		int port = 0;
		ssh_bind_options_set(m_bind, SSH_BIND_OPTIONS_IMPORT_KEY, key);
		ssh_bind_options_set(m_bind, SSH_BIND_OPTIONS_BINDADDR, "127.0.0.1");
		ssh_bind_options_set(m_bind, SSH_BIND_OPTIONS_BINDPORT, &port);
		if (ssh_bind_listen(m_bind) != SSH_OK) return;

		struct sockaddr_in at;
		socklen_t size = sizeof(at);
		if (getsockname(ssh_bind_get_fd(m_bind), reinterpret_cast<struct sockaddr *>(&at), &size) != 0)
			return;
		m_port = ntohs(at.sin_port);
		m_thread = std::thread([this] { run(); });
	}

	~scripted_server() {
		m_stop = true;
		if (m_thread.joinable()) m_thread.join();
		ssh_bind_free(m_bind);
	}

	static const QByteArray &host_key() {
		static const QByteArray key = bssh_make_private_key();
		return key;
	}

	/* Who asked to log in, last. */
	QString user() {
		std::lock_guard<std::mutex> held(m_lock);
		return m_user;
	}

	/* The passwords this server was sent, by whichever method. */
	QStringList passwords() {
		std::lock_guard<std::mutex> held(m_lock);
		return m_passwords;
	}

	quint16 port() const { return m_port; }
	int connections() const { return m_connections; }
	int refused_keys() const { return m_refused_keys; }

private:
	void run() {
		while (!m_stop) {
			fd_set waiting;
			FD_ZERO(&waiting);
			FD_SET(ssh_bind_get_fd(m_bind), &waiting);
			struct timeval tick = { 0, 100 * 1000 };
			if (select(ssh_bind_get_fd(m_bind) + 1, &waiting, nullptr, nullptr, &tick) <= 0) continue;

			ssh_session session = ssh_new();
			if (ssh_bind_accept(m_bind, session) == SSH_OK) {
				++m_connections;
				serve(session);
			}
			ssh_disconnect(session);
			ssh_free(session);
		}
	}

	void serve(ssh_session session) {
		ssh_set_auth_methods(session, m_script.methods);
		if (ssh_handle_key_exchange(session) != SSH_OK) return;

		size_t round = 0;
		bool right = true;

		/* So that a client sitting on a question does not hold the join. */
		long seconds = 1;
		ssh_options_set(session, SSH_OPTIONS_TIMEOUT, &seconds);

		while (!m_stop) {
			ssh_message message = ssh_message_get(session);
			if (!message) {
				if (!ssh_is_connected(session)) return;
				continue;
			}
			if (ssh_message_type(message) == SSH_REQUEST_AUTH) {
				{
					std::lock_guard<std::mutex> held(m_lock);
					m_user = QString::fromUtf8(ssh_message_auth_user(message));
				}
				answer(session, message, round, right);
			} else if (ssh_message_type(message) == SSH_REQUEST_CHANNEL_OPEN
			           && ssh_message_subtype(message) == SSH_CHANNEL_DIRECT_TCPIP) {
				const int port = ssh_message_channel_request_open_destination_port(message);
				ssh_channel channel = ssh_message_channel_request_open_reply_accept(message);
				ssh_message_free(message);
				if (channel) forward(session, channel, port);
				return;
			} else {
				ssh_message_reply_default(message);
			}
			ssh_message_free(message);
		}
	}

	/* What a jump host is for: the channel and a socket, spliced. */
	void forward(ssh_session session, ssh_channel channel, int port) {
		const int target = ::socket(AF_INET, SOCK_STREAM, 0);
		struct sockaddr_in at;
		memset(&at, 0, sizeof(at));
		at.sin_family = AF_INET;
		at.sin_port = htons(uint16_t(port));
		at.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		if (::connect(target, reinterpret_cast<struct sockaddr *>(&at), sizeof(at)) == 0) {
			char buffer[8192];
			while (!m_stop) {
				struct pollfd fds[2] = { { target, POLLIN, 0 }, { ssh_get_fd(session), POLLIN, 0 } };
				::poll(fds, 2, 20);
				if (fds[0].revents & (POLLIN | POLLHUP)) {
					const ssize_t got = ::read(target, buffer, sizeof(buffer));
					if (got <= 0 || ssh_channel_write(channel, buffer, uint32_t(got)) == SSH_ERROR) break;
				}
				const int came = ssh_channel_read_nonblocking(channel, buffer, sizeof(buffer), 0);
				if (came == SSH_ERROR || ssh_channel_is_eof(channel)) break;
				if (came > 0 && ::write(target, buffer, size_t(came)) != came) break;
			}
		}
		::close(target);
		ssh_channel_free(channel);
	}

	void ask(ssh_message message, const round_t &round) {
		std::vector<const char *> prompts;
		std::vector<char> echo;
		for (const std::string &prompt : round.prompts) {
			prompts.push_back(prompt.c_str());
			echo.push_back(round.shown ? 1 : 0);
		}
		ssh_message_auth_interactive_request(message, round.name.c_str(), round.instruction.c_str(),
		                                     (unsigned int)prompts.size(), prompts.data(), echo.data());
	}

	void answer(ssh_session session, ssh_message message, size_t &round, bool &right) {
		switch (ssh_message_subtype(message)) {
		case SSH_AUTH_METHOD_NONE:
			say(session, m_script.banner);
			wait(m_script.none_delay_ms);
			say(session, m_script.second_banner);
			if (m_script.open_to_all) ssh_message_auth_reply_success(message, 0);
			else ssh_message_reply_default(message);
			return;

		case SSH_AUTH_METHOD_PASSWORD:
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
			{
				std::lock_guard<std::mutex> held(m_lock);
				m_passwords << QString::fromUtf8(ssh_message_auth_password(message));
			}
			/* The callback that replaces it answers for one connection; this
			 * script answers message by message. */
			if (m_script.password.empty() || m_script.password != ssh_message_auth_password(message)) {
#pragma GCC diagnostic pop
				ssh_message_reply_default(message);
				return;
			}
			if (m_script.methods_after_password) {
				ssh_set_auth_methods(session, m_script.methods_after_password);
				ssh_message_auth_set_methods(message, m_script.methods_after_password);
				ssh_message_auth_reply_success(message, 1);
				return;
			}
			ssh_message_auth_reply_success(message, 0);
			return;

		case SSH_AUTH_METHOD_PUBLICKEY:
			take_key(session, message);
			return;

		case SSH_AUTH_METHOD_INTERACTIVE:
			break;

		default:
			ssh_message_reply_default(message);
			return;
		}

		if (!ssh_message_auth_kbdint_is_response(message)) {
			round = 0;
			right = true;
			if (m_script.rounds.empty()) ssh_message_reply_default(message);
			else ask(message, m_script.rounds.front());
			return;
		}

		const round_t &asked = m_script.rounds.at(round);
		const int count = ssh_userauth_kbdint_getnanswers(session);
		if (count != int(asked.answers.size())) right = false;
		for (int i = 0; i < count && right; ++i) {
			const char *given = ssh_userauth_kbdint_getanswer(session, (unsigned int)i);
			if (!given || asked.answers.at(size_t(i)) != given) right = false;
		}
		if (++round < m_script.rounds.size()) {
			ask(message, m_script.rounds.at(round));
			return;
		}
		wait(m_script.verdict_delay_ms);
		if (right) ssh_message_auth_reply_success(message, 0);
		else ssh_message_reply_default(message);
	}

	void wait(int ms) {
		for (int waited = 0; waited < ms && !m_stop; waited += 20)
			std::this_thread::sleep_for(std::chrono::milliseconds(20));
	}

	void say(ssh_session session, const std::string &words) {
		if (words.empty()) return;
		ssh_string text = ssh_string_from_char(words.c_str());
		ssh_send_issue_banner(session, text);
		ssh_string_free(text);
	}

	/* Offered first and signed for only if wanted, as a client does. */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
	void take_key(ssh_session session, ssh_message message) {
		ssh_key mine = nullptr;
		if (!m_script.key.isEmpty())
			ssh_pki_import_privkey_base64(m_script.key.constData(), nullptr, nullptr, nullptr, &mine);
		const bool same = mine && ssh_key_cmp(mine, ssh_message_auth_pubkey(message), SSH_KEY_CMP_PUBLIC) == 0;
		ssh_key_free(mine);
		if (!same) {
			++m_refused_keys;
			ssh_message_reply_default(message);
			return;
		}
		if (ssh_message_auth_publickey_state(message) == SSH_PUBLICKEY_STATE_NONE) {
			ssh_message_auth_reply_pk_ok_simple(message);
			return;
		}
		if (ssh_message_auth_publickey_state(message) != SSH_PUBLICKEY_STATE_VALID) {
			ssh_message_reply_default(message);
			return;
		}
		if (m_script.methods_after_key) ssh_set_auth_methods(session, m_script.methods_after_key);
		ssh_message_auth_reply_success(message, m_script.methods_after_key ? 1 : 0);
	}
#pragma GCC diagnostic pop

	script_t m_script;
	ssh_bind m_bind = nullptr;
	quint16 m_port = 0;
	std::atomic<bool> m_stop{ false };
	std::atomic<int> m_connections{ 0 };
	std::atomic<int> m_refused_keys{ 0 };
	std::mutex m_lock;
	QStringList m_passwords;
	QString m_user;
	std::thread m_thread;
};

/* The client's end, and what it was asked. */
struct client_t {
	std::unique_ptr<bssh_ssh_session> session{ bssh_ssh_session::create() };
	QSignalSpy password{ session.get(), &bssh_ssh_session::password_required };
	QSignalSpy refused{ session.get(), &bssh_ssh_session::password_rejected };
	QSignalSpy questions{ session.get(), &bssh_ssh_session::questions_asked };
	QSignalSpy answers_refused{ session.get(), &bssh_ssh_session::answers_rejected };
	QSignalSpy login_refused{ session.get(), &bssh_ssh_session::login_refused };
	QSignalSpy failed{ session.get(), &bssh_ssh_session::failed };
	QSignalSpy banner{ session.get(), &bssh_ssh_session::banner_received };
	QSignalSpy changed{ session.get(), &bssh_ssh_session::host_key_changed };
	QSignalSpy jump{ session.get(), &bssh_ssh_session::jump_asks };
	QSignalSpy jump_refused{ session.get(), &bssh_ssh_session::jump_refused };
	QElapsedTimer age;

	/* A wait that ran out says where the login stood, since a slow runner
	 * is the only place some of them do. */
	~client_t() {
		if (!QTest::currentTestFailed() || !session) return;
		qInfo("login_test: after %lld ms: state %d, host key changed %d, failed %d (%s), passwords %d, "
		      "questions %d", (long long)age.elapsed(), int(session->state()), int(changed.count()),
		      int(failed.count()),
		      failed.isEmpty() ? "" : qPrintable(failed.last().first().toString()),
		      int(password.count()), int(questions.count()));
	}

	QSignalSpy passphrase{ session.get(), &bssh_ssh_session::key_passphrase_required };
	QSignalSpy wrong_passphrase{ session.get(), &bssh_ssh_session::key_passphrase_rejected };

	explicit client_t(const scripted_server &server, const QList<QByteArray> &keys = {},
	                  const QString &key_file = QString(), const QString &through = QString()) {
		session->set_proxy_jump(through);
		session->set_identity_file(key_file);
		age.start();
		session->set_offered_keys(keys);
		QObject::connect(session.get(), &bssh_ssh_session::host_key_unknown, session.get(),
		                 [this] { session->accept_host_key(); });
		session->connect_to_host(QStringLiteral("127.0.0.1"), server.port(), QStringLiteral("alice"));
	}

	bool in() const { return session->state() == bssh_ssh_session::CONNECTED; }
	QStringList last_prompts() const { return questions.last().at(1).toStringList(); }
};

const round_t the_password{ { "Password: " }, { "sesame" }, false, "", "" };
const round_t the_code{ { "Verification code: " }, { "123456" }, false, "", "" };

/* The bastion as its known-hosts line and as a ProxyJump names it. */
QString known_bastion(const scripted_server &bastion) {
	QDir().mkpath(QDir::homePath() + QStringLiteral("/.ssh"));
	QFile file(QDir::homePath() + QStringLiteral("/.ssh/known_hosts"));
	if (file.open(QIODevice::Append))
		file.write(QStringLiteral("[127.0.0.1]:%1 %2\n").arg(bastion.port())
		                   .arg(bssh_public_key_line(scripted_server::host_key(), QString())).toUtf8());
	return QStringLiteral("gatekeeper@127.0.0.1:%1").arg(bastion.port());
}

/* `key` as a file, locked with `passphrase` unless that is empty. */
QString key_file(const QTemporaryDir &dir, const QByteArray &key, const char *passphrase) {
	ssh_key read = nullptr;
	char *text = nullptr;
	if (ssh_pki_import_privkey_base64(key.constData(), nullptr, nullptr, nullptr, &read) != SSH_OK) return {};
	ssh_pki_export_privkey_base64_format(read, *passphrase ? passphrase : nullptr, nullptr, nullptr, &text,
	                                     SSH_FILE_FORMAT_OPENSSH);
	ssh_key_free(read);
	QFile file(dir.filePath(QStringLiteral("id_named")));
	if (!text || !file.open(QIODevice::WriteOnly)) return {};
	file.write(text);
	ssh_string_free_char(text);
	file.close();
	file.setPermissions(QFile::ReadOwner | QFile::WriteOwner);
	return file.fileName();
}

} /* namespace */

/*
 * No agent and no keys: either would be offered first, and the agent of
 * whoever runs the suite is theirs. The suite's own HOME has none.
 */
void login_test::initTestCase() {
	m_agent = qgetenv("SSH_AUTH_SOCK");
	qunsetenv("SSH_AUTH_SOCK");
}

void login_test::cleanupTestCase() {
	if (!m_agent.isEmpty()) qputenv("SSH_AUTH_SOCK", m_agent);
}

void login_test::only_a_plain_password_question_is_a_password() {
	const char *plain[] = { "Password:", "Password: ", "password", "Password for alice@box:",
	                        "(alice@box.example) Password: " };
	for (const char *prompt : plain)
		QVERIFY2(bssh_asks_for_password(QString::fromUtf8(prompt)), prompt);

	/* Each of these answered with a stored password would be a wrong
	 * answer given without anybody seeing the question. */
	const char *others[] = { "", "Verification code: ", "One-time password (OATH) for `alice': ",
	                         "New password: ", "Current password: ", "Retype new password: ",
	                         "Password or code:", "Passcode or option (1-3): ", "Password expired. New:",
	                         "(alice@box) One-time password:" };
	for (const char *prompt : others)
		QVERIFY2(!bssh_asks_for_password(QString::fromUtf8(prompt)), prompt);
}

void login_test::a_code_is_asked_for_after_the_password() {
	script_t script;
	script.methods = SSH_AUTH_METHOD_INTERACTIVE | SSH_AUTH_METHOD_PASSWORD;
	script.rounds = { the_password, the_code };
	scripted_server server(script);
	QVERIFY(server.port());

	client_t client(server);
	QTRY_COMPARE_WITH_TIMEOUT(client.password.count(), 1, 15000);
	client.session->authenticate_password(QStringLiteral("sesame"));
	QTRY_COMPARE_WITH_TIMEOUT(client.questions.count(), 1, 15000);
	QCOMPARE(client.last_prompts(), QStringList({ QStringLiteral("Verification code: ") }));
	QCOMPARE(client.questions.last().at(2).value<QList<bool>>(), QList<bool>({ false }));
	QVERIFY(!client.in());
	client.session->answer_questions({ QStringLiteral("123456") });
	QTRY_VERIFY_WITH_TIMEOUT(client.in(), 15000);
	QCOMPARE(client.password.count(), 1);
	QCOMPARE(client.refused.count(), 0);
}

/* FreeBSD's sshd as it ships: the password, and only as a question. */
void login_test::a_password_only_asked_as_a_question_gets_in() {
	script_t script;
	script.rounds = { the_password };
	scripted_server server(script);
	QVERIFY(server.port());

	client_t client(server);
	QTRY_COMPARE_WITH_TIMEOUT(client.password.count(), 1, 15000);
	client.session->authenticate_password(QStringLiteral("wrong"));
	QTRY_COMPARE_WITH_TIMEOUT(client.refused.count(), 1, 15000);

	/* The next one is tried on the same connection, without being asked
	 * for twice. */
	client.session->authenticate_password(QStringLiteral("sesame"));
	QTRY_VERIFY_WITH_TIMEOUT(client.in(), 15000);
	QCOMPARE(client.password.count(), 1);
	QCOMPARE(client.questions.count(), 0);
	QCOMPARE(server.connections(), 1);
}

void login_test::refused_answers_are_asked_for_again() {
	script_t script;
	script.rounds = { the_password, the_code };
	scripted_server server(script);
	QVERIFY(server.port());

	client_t client(server);
	QTRY_COMPARE_WITH_TIMEOUT(client.password.count(), 1, 15000);
	client.session->authenticate_password(QStringLiteral("sesame"));
	QTRY_COMPARE_WITH_TIMEOUT(client.questions.count(), 1, 15000);
	client.session->answer_questions({ QStringLiteral("000000") });

	/* Not the password refused: nobody knows which of the two it was. */
	QTRY_COMPARE_WITH_TIMEOUT(client.answers_refused.count(), 1, 15000);
	QCOMPARE(client.refused.count(), 0);
	QTRY_COMPARE_WITH_TIMEOUT(client.password.count(), 2, 15000);
	client.session->authenticate_password(QStringLiteral("sesame"));
	QTRY_COMPARE_WITH_TIMEOUT(client.questions.count(), 2, 15000);
	client.session->answer_questions({ QStringLiteral("123456") });
	QTRY_VERIFY_WITH_TIMEOUT(client.in(), 15000);
	QCOMPARE(server.connections(), 1);
}

void login_test::questions_the_server_has_none_of_fall_back_to_the_password() {
	script_t script;
	script.methods = SSH_AUTH_METHOD_INTERACTIVE | SSH_AUTH_METHOD_PASSWORD;
	script.password = "sesame";
	scripted_server server(script);
	QVERIFY(server.port());

	client_t client(server);
	QTRY_COMPARE_WITH_TIMEOUT(client.password.count(), 1, 15000);
	client.session->authenticate_password(QStringLiteral("sesame"));
	QTRY_VERIFY_WITH_TIMEOUT(client.in(), 15000);
	QCOMPARE(client.questions.count(), 0);
}

/* AuthenticationMethods password,keyboard-interactive. */
void login_test::a_password_can_be_half_of_it() {
	script_t script;
	script.methods = SSH_AUTH_METHOD_PASSWORD;
	script.password = "sesame";
	script.methods_after_password = SSH_AUTH_METHOD_INTERACTIVE;
	script.rounds = { the_code };
	scripted_server server(script);
	QVERIFY(server.port());

	client_t client(server);
	QTRY_COMPARE_WITH_TIMEOUT(client.password.count(), 1, 15000);
	client.session->authenticate_password(QStringLiteral("sesame"));
	QTRY_COMPARE_WITH_TIMEOUT(client.questions.count(), 1, 15000);
	client.session->answer_questions({ QStringLiteral("123456") });
	QTRY_VERIFY_WITH_TIMEOUT(client.in(), 15000);
	QCOMPARE(client.failed.count(), 0);
}

void login_test::a_server_that_takes_only_keys_says_so() {
	script_t script;
	script.methods = SSH_AUTH_METHOD_PUBLICKEY;
	scripted_server server(script);
	QVERIFY(server.port());

	client_t client(server);
	QTRY_COMPARE_WITH_TIMEOUT(client.failed.count(), 1, 15000);
	QCOMPARE(client.password.count(), 0);
	QCOMPARE(client.login_refused.count(), 1);
	const QString why = client.failed.last().at(0).toString();
	QVERIFY2(why.contains(QStringLiteral("with a key only")), qPrintable(why));
}

void login_test::a_server_that_wants_nothing_is_let_in() {
	script_t script;
	script.methods = SSH_AUTH_METHOD_PASSWORD;
	script.open_to_all = true;
	scripted_server server(script);
	QVERIFY(server.port());

	client_t client(server);
	QTRY_VERIFY_WITH_TIMEOUT(client.in(), 15000);
	QCOMPARE(client.password.count(), 0);
}

void login_test::what_the_server_says_comes_with_the_question() {
	script_t script;
	const round_t notice{ {}, {}, false, "", "Your password expires in 3 days." };
	const round_t choice{ { "Passcode or option (1-2): ", "Reason: " }, { "1", "work" }, true,
	                      "Two-factor login", "1. Push to phone\n2. Call" };
	script.rounds = { notice, choice };
	scripted_server server(script);
	QVERIFY(server.port());

	client_t client(server);
	QTRY_COMPARE_WITH_TIMEOUT(client.questions.count(), 1, 15000);
	QCOMPARE(client.questions.last().at(0).toString(),
	         QStringLiteral("Your password expires in 3 days.\nTwo-factor login\n"
	                        "1. Push to phone\n2. Call"));
	QCOMPARE(client.last_prompts().size(), 2);
	QCOMPARE(client.questions.last().at(2).value<QList<bool>>(), QList<bool>({ true, true }));
	client.session->answer_questions({ QStringLiteral("1"), QStringLiteral("work") });
	QTRY_VERIFY_WITH_TIMEOUT(client.in(), 15000);
}

/*
 * A push waits for a person with a phone, and the tab can be closed
 * meanwhile. Closing waits for the worker's thread, so a login that held
 * it held the window: the bound is far under the server's delay.
 */
void login_test::a_tab_closes_while_the_server_thinks() {
	script_t script;
	script.rounds = { the_code };
	script.verdict_delay_ms = 8000;
	scripted_server server(script);
	QVERIFY(server.port());

	client_t client(server);
	QTRY_COMPARE_WITH_TIMEOUT(client.questions.count(), 1, 15000);
	client.session->answer_questions({ QStringLiteral("123456") });
	QTest::qWait(300);
	QVERIFY(!client.in());

	QElapsedTimer closing;
	closing.start();
	client.session.reset();
	QVERIFY2(closing.elapsed() < 3000, qPrintable(QString::number(closing.elapsed())));
}

void login_test::a_key_of_beersshs_own_gets_in() {
	script_t script;
	script.methods = SSH_AUTH_METHOD_PUBLICKEY | SSH_AUTH_METHOD_PASSWORD;
	script.key = bssh_make_private_key();
	QVERIFY(!script.key.isEmpty());
	scripted_server server(script);
	QVERIFY(server.port());

	/* The second of two, after one the server does not know. */
	client_t client(server, { bssh_make_private_key(), script.key });
	QTRY_VERIFY_WITH_TIMEOUT(client.in(), 15000);
	QCOMPARE(server.refused_keys(), 1);
	QCOMPARE(client.password.count(), 0);

	/* And a wrong one is no way in: the password is asked for. */
	client_t stranger(server, { bssh_make_private_key() });
	client.session.reset();
	QTRY_COMPARE_WITH_TIMEOUT(stranger.password.count(), 1, 15000);
	QVERIFY(!stranger.in());
}

/* AuthenticationMethods publickey,keyboard-interactive. */
void login_test::a_key_can_be_half_of_it() {
	script_t script;
	script.methods = SSH_AUTH_METHOD_PUBLICKEY;
	script.key = bssh_make_private_key();
	script.methods_after_key = SSH_AUTH_METHOD_INTERACTIVE;
	script.rounds = { the_code };
	scripted_server server(script);
	QVERIFY(server.port());

	client_t client(server, { script.key });
	QTRY_COMPARE_WITH_TIMEOUT(client.questions.count(), 1, 15000);
	client.session->answer_questions({ QStringLiteral("123456") });
	QTRY_VERIFY_WITH_TIMEOUT(client.in(), 15000);
}

/*
 * Tailscale's SSH: "none" is answered by a banner with a page to approve
 * the login on, and by nothing else until somebody has. A client that
 * shows it afterwards has shown a hang.
 */
void login_test::a_banner_comes_while_the_server_waits() {
	script_t script;
	script.open_to_all = true;
	script.banner = "# To authenticate, visit: https://login.example.com/a/1\n";
	script.second_banner = "# Authentication checked.\n";
	script.none_delay_ms = 3000;
	scripted_server server(script);
	QVERIFY(server.port());

	client_t client(server);
	QTRY_COMPARE_WITH_TIMEOUT(client.banner.count(), 1, 15000);
	QVERIFY2(!client.in(), "the banner came only with the answer");
	QVERIFY(client.banner.first().first().toString().contains(QStringLiteral("login.example.com/a/1")));
	QTRY_VERIFY_WITH_TIMEOUT(client.in(), 15000);
	QCOMPARE(client.banner.count(), 2);
}

void login_test::a_banner_comes_before_the_login_is_refused() {
	script_t script;
	script.methods = SSH_AUTH_METHOD_PUBLICKEY;
	script.banner = "Authorised users only.\n";
	scripted_server server(script);
	QVERIFY(server.port());

	client_t client(server);
	int said_before = -1;
	QObject::connect(client.session.get(), &bssh_ssh_session::failed, client.session.get(),
	                 [&] { said_before = int(client.banner.count()); });
	QTRY_COMPARE_WITH_TIMEOUT(client.failed.count(), 1, 15000);
	QCOMPARE(said_before, 1);
}

/*
 * A key named for the host, and no default one beside it. It was never
 * asked about, since only the defaults were looked at, and a server that
 * takes keys alone then had nothing left to be offered.
 */
void login_test::a_locked_key_file_asks_for_its_passphrase() {
	script_t script;
	script.methods = SSH_AUTH_METHOD_PUBLICKEY;
	script.key = bssh_make_private_key();
	scripted_server server(script);
	QVERIFY(server.port());

	QTemporaryDir dir;
	const QString path = key_file(dir, script.key, "open sesame");
	QCOMPARE(bssh_key_file_opens(path, QString()), BSSH_KEY_NEEDS_PASSPHRASE);

	client_t client(server, {}, path);
	QTRY_COMPARE_WITH_TIMEOUT(client.passphrase.count(), 1, 15000);

	/* Mistyped: asked again, and the server has heard nothing of it -- nor
	 * of the key of whoever runs the suite, whose home this is not. */
	client.session->supply_key_passphrase(QStringLiteral("wrong"));
	QTRY_COMPARE_WITH_TIMEOUT(client.wrong_passphrase.count(), 1, 15000);
	QCOMPARE(server.refused_keys(), 0);
	client.session->supply_key_passphrase(QStringLiteral("open sesame"));
	QTRY_VERIFY_WITH_TIMEOUT(client.in(), 15000);
	QCOMPARE(client.password.count(), 0);
	QCOMPARE(client.failed.count(), 0);
}

void login_test::an_open_key_the_server_refuses_asks_for_none() {
	script_t script;
	script.methods = SSH_AUTH_METHOD_PUBLICKEY | SSH_AUTH_METHOD_PASSWORD;
	script.key = bssh_make_private_key();
	script.password = "sesame";
	scripted_server server(script);
	QVERIFY(server.port());

	QTemporaryDir dir;
	client_t client(server, {}, key_file(dir, bssh_make_private_key(), ""));
	QTRY_COMPARE_WITH_TIMEOUT(client.password.count(), 1, 15000);
	QCOMPARE(client.passphrase.count(), 0);
	QVERIFY(server.refused_keys() >= 1);
}

/*
 * Two machines in one connection, and a password for each. The target's
 * offered while the jump host is the one asking is the mistake that gives
 * it away, so it is made here on purpose.
 */
void login_test::a_jump_host_and_its_target_each_get_their_own_password() {
	script_t gate;
	gate.methods = SSH_AUTH_METHOD_PASSWORD;
	gate.password = "gate";
	scripted_server bastion(gate);
	script_t script;
	script.methods = SSH_AUTH_METHOD_PASSWORD;
	script.password = "sesame";
	scripted_server target(script);
	QVERIFY(bastion.port() && target.port());

	const QString through = known_bastion(bastion);
	client_t client(target, {}, QString(), through);
	QTRY_COMPARE_WITH_TIMEOUT(client.jump.count(), 1, 15000);
	QCOMPARE(client.jump.last().at(0).toString(), through);
	QVERIFY(client.jump.last().at(4).toBool());
	QCOMPARE(client.password.count(), 0);

	/* The target's password, too early; and a question's answer, which is
	 * the target's road too. Neither goes anywhere. */
	client.session->authenticate_password(QStringLiteral("sesame"));
	client.session->answer_questions({ QStringLiteral("sesame") });
	client.session->answer_jump({ QStringLiteral("wrong") });
	QTRY_COMPARE_WITH_TIMEOUT(client.jump_refused.count(), 1, 15000);
	QTRY_COMPARE_WITH_TIMEOUT(client.jump.count(), 2, 15000);
	client.session->answer_jump({ QStringLiteral("gate") });

	QTRY_COMPARE_WITH_TIMEOUT(client.password.count(), 1, 15000);
	QCOMPARE(target.passwords(), QStringList());

	/* And the jump host's, too late, does not reach the target. */
	client.session->answer_jump({ QStringLiteral("gate") });
	client.session->authenticate_password(QStringLiteral("sesame"));
	QTRY_VERIFY_WITH_TIMEOUT(client.in(), 15000);
	QCOMPARE(bastion.passwords(), QStringList({ QStringLiteral("wrong"), QStringLiteral("gate") }));
	QCOMPARE(target.passwords(), QStringList({ QStringLiteral("sesame") }));
	QCOMPARE(bastion.connections(), 1);
}

/* Where a company puts its one-time code, and then a plain target. */
void login_test::a_jump_host_asks_for_a_code() {
	script_t gate;
	gate.rounds = { the_password, the_code };
	scripted_server bastion(gate);
	script_t script;
	script.open_to_all = true;
	scripted_server target(script);
	QVERIFY(bastion.port() && target.port());

	client_t client(target, {}, QString(), known_bastion(bastion));
	QTRY_COMPARE_WITH_TIMEOUT(client.jump.count(), 1, 15000);
	client.session->answer_jump({ QStringLiteral("sesame") });
	QTRY_COMPARE_WITH_TIMEOUT(client.jump.count(), 2, 15000);
	QCOMPARE(client.jump.last().at(2).toStringList(), QStringList({ QStringLiteral("Verification code: ") }));
	QVERIFY2(!client.jump.last().at(4).toBool(), "a code was asked for as a password, which is kept");
	client.session->answer_jump({ QStringLiteral("123456") });
	QTRY_VERIFY_WITH_TIMEOUT(client.in(), 15000);
	QCOMPARE(client.questions.count(), 0);
}

void login_test::a_jump_host_asks_for_a_locked_keys_passphrase() {
	script_t gate;
	gate.methods = SSH_AUTH_METHOD_PUBLICKEY;
	gate.key = bssh_make_private_key();
	scripted_server bastion(gate);
	script_t script;
	script.open_to_all = true;
	scripted_server target(script);
	QVERIFY(bastion.port() && target.port());

	QTemporaryDir dir;
	client_t client(target, {}, key_file(dir, gate.key, "open sesame"), known_bastion(bastion));
	QTRY_COMPARE_WITH_TIMEOUT(client.jump.count(), 1, 15000);
	QVERIFY(!client.jump.last().at(4).toBool());
	client.session->answer_jump({ QStringLiteral("mistyped") });
	QTRY_COMPARE_WITH_TIMEOUT(client.jump.count(), 2, 15000);
	client.session->answer_jump({ QStringLiteral("open sesame") });
	QTRY_VERIFY_WITH_TIMEOUT(client.in(), 15000);
	QCOMPARE(client.passphrase.count(), 0);
}

/* Asking for a password changes nothing about whom it is given to. */
void login_test::a_jump_host_that_is_not_known_is_never_logged_in_to() {
	script_t gate;
	gate.methods = SSH_AUTH_METHOD_PASSWORD;
	gate.password = "gate";
	scripted_server bastion(gate);
	script_t script;
	script.open_to_all = true;
	scripted_server target(script);
	QVERIFY(bastion.port() && target.port());
	QFile::remove(QDir::homePath() + QStringLiteral("/.ssh/known_hosts"));

	client_t client(target, {}, QString(),
	                QStringLiteral("gatekeeper@127.0.0.1:%1").arg(bastion.port()));
	QTRY_COMPARE_WITH_TIMEOUT(client.failed.count(), 1, 15000);
	const QString why = client.failed.last().first().toString();
	QVERIFY2(why.contains(QStringLiteral("not a known host")), qPrintable(why));
	QCOMPARE(client.jump.count(), 0);
	QCOMPARE(target.connections(), 0);
}

namespace {

/* The sandbox's ~/.ssh/config for as long as this lives. */
struct ssh_config_t {
	const QString path = QDir::homePath() + QStringLiteral("/.ssh/config");
	explicit ssh_config_t(const QString &text) {
		QDir().mkpath(QFileInfo(path).path());
		QFile file(path);
		if (file.open(QIODevice::WriteOnly)) file.write(text.toUtf8());
	}
	~ssh_config_t() { QFile::remove(path); }
};

QString who_got_in(const bssh_profile_t &profile, scripted_server &server) {
	bssh_session session(profile);
	QObject::connect(&session, &bssh_session::host_key_unknown, &session, [&session] { session.accept_host_key(); });
	QSignalSpy failed(&session, &bssh_session::failed);
	session.connect_to_host();
	(void)QTest::qWaitFor([&] { return session.state() == bssh_ssh_session::CONNECTED || failed.count(); }, 15000);
	return session.state() == bssh_ssh_session::CONNECTED
	               ? server.user() : QStringLiteral("failed: ") + failed.value(0).value(0).toString();
}

} /* namespace */

void login_test::what_was_typed_or_saved_beats_the_ssh_config() {
	script_t script;
	script.open_to_all = true;
	scripted_server server(script);
	scripted_server bastion(script);
	QVERIFY(server.port() && bastion.port());
	const QString through = known_bastion(bastion);
	const ssh_config_t config(QStringLiteral("Host *\n\tUser somebody-else\n\tPort 1\n"));

	bssh_profile_t saved;
	saved.host = QStringLiteral("127.0.0.1");
	saved.port = server.port();
	saved.user = QStringLiteral("alice");
	QCOMPARE(who_got_in(saved, server), QStringLiteral("alice"));

	const bssh_profile_t typed = bssh_profile_t::from_target(QStringLiteral("bob@127.0.0.1:%1").arg(server.port()));
	QCOMPARE(who_got_in(typed, server), QStringLiteral("bob"));

	saved.proxy_jump = through;
	QCOMPARE(who_got_in(saved, server), QStringLiteral("alice"));
	QCOMPARE(bastion.user(), QStringLiteral("gatekeeper"));
}

void login_test::what_nobody_gave_is_the_ssh_configs_to_say() {
	script_t script;
	script.open_to_all = true;
	scripted_server server(script);
	QVERIFY(server.port());
	const ssh_config_t config(QStringLiteral("Host nickname\n\tHostName 127.0.0.1\n\tUser deploy\n\tPort %1\n")
	                                  .arg(server.port()));
	QCOMPARE(who_got_in(bssh_profile_t::from_target(QStringLiteral("nickname")), server), QStringLiteral("deploy"));
	QCOMPARE(who_got_in(bssh_profile_t::from_target(QStringLiteral("carol@nickname")), server),
	         QStringLiteral("carol"));

	/* Saved by its nickname: the form's 22 is nobody's word, and neither
	 * is a user left empty. */
	bssh_profile_t saved;
	saved.host = QStringLiteral("nickname");
	QCOMPARE(saved.port, quint16(22));
	QCOMPARE(who_got_in(saved, server), QStringLiteral("deploy"));
	saved.user = QStringLiteral("alice");
	QCOMPARE(who_got_in(saved, server), QStringLiteral("alice"));
}

/*
 * A name with two addresses, where the one tried first says nothing: a host
 * whose IPv6 is behind a firewall. localhost is both here, and ::1 is made
 * one that says nothing by filling the queue of a listener nobody accepts
 * from.
 */
void login_test::an_address_that_does_not_answer_does_not_cost_the_host() {
	struct addrinfo hints, *found = nullptr;
	memset(&hints, 0, sizeof(hints));
	hints.ai_socktype = SOCK_STREAM;
	if (::getaddrinfo("localhost", nullptr, &hints, &found) != 0) QSKIP("no localhost here");
	QList<int> families;
	for (const struct addrinfo *each = found; each; each = each->ai_next) families << each->ai_family;
	::freeaddrinfo(found);
	if (families.value(0) != AF_INET6 || !families.contains(AF_INET))
		QSKIP("localhost is not an IPv6 address and then an IPv4 one here");

	script_t script;
	script.open_to_all = true;
	scripted_server server(script);
	QVERIFY(server.port());

	struct sockaddr_in6 there;
	memset(&there, 0, sizeof(there));
	there.sin6_family = AF_INET6;
	there.sin6_addr = in6addr_loopback;
	there.sin6_port = htons(server.port());
	QList<int> held;
	const auto release = qScopeGuard([&held] { for (int fd : held) ::close(fd); });
	const int deaf = ::socket(AF_INET6, SOCK_STREAM, 0);
	held << deaf;
	const int on = 1;
	::setsockopt(deaf, IPPROTO_IPV6, IPV6_V6ONLY, &on, sizeof(on));
	if (::bind(deaf, reinterpret_cast<struct sockaddr *>(&there), sizeof(there)) != 0 || ::listen(deaf, 0) != 0)
		QSKIP("no IPv6 loopback here");
	bool silent = false;
	for (int i = 0; i < 64 && !silent; ++i) {
		const int fd = ::socket(AF_INET6, SOCK_STREAM, 0);
		held << fd;
		::fcntl(fd, F_SETFL, O_NONBLOCK);
		::connect(fd, reinterpret_cast<struct sockaddr *>(&there), sizeof(there));
		struct pollfd answer = { fd, POLLOUT, 0 };
		silent = ::poll(&answer, 1, 150) == 0;
	}
	if (!silent) QSKIP("a full queue answers here");

	bssh_profile_t host;
	host.host = QStringLiteral("localhost");
	host.port = server.port();
	host.user = QStringLiteral("alice");
	QElapsedTimer timer;
	timer.start();
	QCOMPARE(who_got_in(host, server), QStringLiteral("alice"));
	QVERIFY2(timer.elapsed() < 6000, qPrintable(QString::number(timer.elapsed())));
}

/*
 * The files are read, so a connection can go where nobody typed. Connection
 * Details has to say that they did it, and say nothing where they did not.
 */
void login_test::what_the_ssh_config_set_is_shown() {
	script_t script;
	script.open_to_all = true;
	scripted_server server(script);
	QVERIFY(server.port());
	const auto said_of = [&](const bssh_profile_t &profile) {
		bssh_session session(profile);
		QObject::connect(&session, &bssh_session::host_key_unknown, &session, [&session] { session.accept_host_key(); });
		QSignalSpy failed(&session, &bssh_session::failed);
		session.connect_to_host();
		(void)QTest::qWaitFor([&] { return session.state() == bssh_ssh_session::CONNECTED || failed.count(); }, 15000);
		for (const QString &line : session.details(QDateTime::currentDateTimeUtc()).split(QLatin1Char('\n')))
			if (line.startsWith(QStringLiteral("Set by your SSH config files: "))) return line.section(QStringLiteral(": "), 1);
		return QString();
	};
	/*
	 * The machine's own /etc/ssh/ssh_config is read too, and is not the
	 * test's: macOS's sets Ciphers and MACs (CI, 2026-12-11). What it says
	 * with no ~/.ssh/config is left out of both sides.
	 */
	const QStringList the_machines = said_of(bssh_profile_t::from_target(QStringLiteral("bob@127.0.0.1:%1").arg(server.port())))
	                                         .split(QStringLiteral(", "), Qt::SkipEmptyParts);
	const auto ours = [&](const QString &said) {
		QStringList kept;
		for (const QString &entry : said.split(QStringLiteral(", "), Qt::SkipEmptyParts))
			if (!the_machines.contains(entry)) kept << entry;
		return kept.join(QStringLiteral(", "));
	};
	{
		const ssh_config_t config(QStringLiteral("Host nickname\n\tHostName 127.0.0.1\n\tUser deploy\n\tPort %1\n"
		                                         "\tKexAlgorithms curve25519-sha256\n").arg(server.port()));
		QCOMPARE(ours(said_of(bssh_profile_t::from_target(QStringLiteral("nickname")))),
		         ours(QStringLiteral("HostName 127.0.0.1, User deploy, KexAlgorithms, Port %1").arg(server.port())));
	}
	{
		/* Nothing of this is used: the host says otherwise. */
		const ssh_config_t config(QStringLiteral("Host *\n\tUser somebody-else\n\tPort 1\n"));
		QCOMPARE(ours(said_of(bssh_profile_t::from_target(QStringLiteral("bob@127.0.0.1:%1").arg(server.port())))), QString());
	}
	{
		/* Through nobody who answers, so it fails, which is when it is asked. */
		const ssh_config_t config(QStringLiteral("Host *\n\tProxyJump gate@127.0.0.1:1\n"));
		QCOMPARE(ours(said_of(bssh_profile_t::from_target(QStringLiteral("bob@127.0.0.1:%1").arg(server.port())))),
		         ours(QStringLiteral("ProxyJump gate@127.0.0.1:1")));
	}
	{
		const ssh_config_t config(QStringLiteral("Host *\n\tProxyCommand false\n"));
		QCOMPARE(ours(said_of(bssh_profile_t::from_target(QStringLiteral("bob@127.0.0.1:%1").arg(server.port())))),
		         ours(QStringLiteral("ProxyCommand false")));
	}
}

/*
 * The agent of the host's own keys (sec 11, *Agent forwarding*): it lists
 * them, signs with the one a request names and no other, and refuses
 * what it does not do. That the signature is good is live_ssh_test's,
 * where ssh-keygen checks it.
 */
void login_test::the_agent_answers_for_the_hosts_keys_alone() {
	const auto u32 = [](const QByteArray &bytes, qsizetype at) {
		return quint32(quint8(bytes.at(at))) << 24 | quint32(quint8(bytes.at(at + 1))) << 16
		       | quint32(quint8(bytes.at(at + 2))) << 8 | quint32(quint8(bytes.at(at + 3)));
	};
	const auto string = [](const QByteArray &text) {
		QByteArray out(4, 0);
		out[0] = char(text.size() >> 24);
		out[1] = char(text.size() >> 16);
		out[2] = char(text.size() >> 8);
		out[3] = char(text.size());
		return out + text;
	};
	const QByteArray failure(1, 5);

	QCOMPARE(bssh_agent_forward::answer({}, QByteArray(1, 11)), QByteArray("\x0c\0\0\0\0", 5));

	const QByteArray key = bssh_make_private_key();
	const QByteArray listed = bssh_agent_forward::answer({ key }, QByteArray(1, 11));
	QCOMPARE(listed.at(0), char(12));
	QCOMPARE(u32(listed, 1), 1u);
	const QByteArray blob = listed.mid(9, qsizetype(u32(listed, 5)));
	QVERIFY(blob.contains("ssh-ed25519"));
	const QString line = bssh_public_key_line(key, QString());
	QCOMPARE(blob.toBase64(), line.section(QLatin1Char(' '), 1, 1).toLatin1());

	const QByteArray asked = QByteArray(1, 13) + string(blob) + string("data") + QByteArray(4, 0);
	const QByteArray signed_ = bssh_agent_forward::answer({ key }, asked);
	QCOMPARE(signed_.at(0), char(14));
	QVERIFY(signed_.mid(5).contains("ssh-ed25519"));

	/* Another key's, a request cut short, and what it does not do. */
	const QByteArray other = bssh_make_private_key();
	QCOMPARE(bssh_agent_forward::answer({ other }, asked), failure);
	QCOMPARE(bssh_agent_forward::answer({ key }, asked.left(asked.size() - 2)), failure);
	QCOMPARE(bssh_agent_forward::answer({ key }, QByteArray(1, 19)), failure);
	QCOMPARE(bssh_agent_forward::answer({ key }, QByteArray()), failure);
}
