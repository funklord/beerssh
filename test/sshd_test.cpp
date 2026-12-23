#include "sshd_test.h"
#include "sshd/device_tools.h"

#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QMutex>
#include <QMutexLocker>
#include <QProcess>
#include <QRegularExpression>
#include <QStandardPaths>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTest>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cerrno>
#include <cstring>
#include <ctime>
#include <mutex>
#include <thread>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <pwd.h>
#include <signal.h>
#ifdef __linux__
#include <sys/prctl.h>
#endif
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include "model/session.h"
#include "sshd/root_path.h"
#include "sshd/reverse.h"
#include "sshd/sshd.h"
#ifdef BSSH_TEST_FUZZNET_USERS
#include "sshd/fuzznet_users.h"

#include <pwd.h>
#include <sys/wait.h>
#endif
#include "term/emulator.h"

namespace {

bool write_file(const QString &path, const QByteArray &bytes) {
	QFile file(path);
	return file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size();
}

QByteArray read_file(const QString &path) {
	QFile file(path);
	return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
}

bool have_openssh() {
	return !QStandardPaths::findExecutable(QStringLiteral("sftp")).isEmpty()
	       && !QStandardPaths::findExecutable(QStringLiteral("ssh-keygen")).isEmpty();
}

/*
 * The descriptor in this process listening on `port`, or -1. Found by
 * looking rather than by asking the server, which has no reason to hand
 * its socket out.
 */
int listener_on(int port) {
	/*
	 * Every descriptor number rather than a directory listing: /proc is
	 * Linux's, and macOS's /dev/fd lists nothing QDir will return.
	 */
	const int limit = int(::sysconf(_SC_OPEN_MAX));
	for (int fd = 0; fd < limit && fd < 65536; ++fd) {
		/*
		 * SO_ACCEPTCONN where it can be asked; macOS refuses it, and there
		 * a bound socket with no peer is the listener.
		 */
		int listening = 0;
		socklen_t size = sizeof listening;
		if (::getsockopt(fd, SOL_SOCKET, SO_ACCEPTCONN, &listening, &size) != 0) {
			struct sockaddr_storage peer;
			socklen_t peer_length = sizeof peer;
			listening = ::getpeername(fd, reinterpret_cast<sockaddr *>(&peer), &peer_length) != 0
			            && errno == ENOTCONN;
		}
		if (!listening) continue;
		struct sockaddr_in address;
		socklen_t length = sizeof address;
		if (::getsockname(fd, reinterpret_cast<sockaddr *>(&address), &length) != 0) continue;
		if (address.sin_family == AF_INET && ntohs(address.sin_port) == port) return fd;
	}
	return -1;
}

/* What the sockets of this process are, for a failure to show. */
QString describe_sockets() {
	QString text;
	const int limit = int(::sysconf(_SC_OPEN_MAX));
	for (int fd = 0; fd < limit && fd < 65536; ++fd) {
		struct sockaddr_storage address;
		socklen_t length = sizeof address;
		if (::getsockname(fd, reinterpret_cast<sockaddr *>(&address), &length) != 0) continue;
		int listening = -1;
		socklen_t size = sizeof listening;
		const int asked = ::getsockopt(fd, SOL_SOCKET, SO_ACCEPTCONN, &listening, &size);
		int port = -1;
		if (address.ss_family == AF_INET) port = ntohs(reinterpret_cast<sockaddr_in *>(&address)->sin_port);
		if (address.ss_family == AF_INET6) port = ntohs(reinterpret_cast<sockaddr_in6 *>(&address)->sin6_port);
		text += QStringLiteral(" fd %1 family %2 port %3 acceptconn %4/%5;")
		                .arg(fd).arg(address.ss_family).arg(port).arg(asked).arg(listening);
	}
	return text;
}

/* Process CPU time, user and system, in seconds. */
double cpu_seconds() {
	return double(std::clock()) / CLOCKS_PER_SEC;
}

} /* namespace */

void sshd_test::init() {
	m_dir = std::make_unique<QTemporaryDir>();
	QVERIFY(m_dir->isValid());

	m_root = m_dir->filePath(QStringLiteral("root"));
	m_outside = m_dir->filePath(QStringLiteral("outside"));
	m_config = m_dir->filePath(QStringLiteral("config"));
	QVERIFY(QDir().mkpath(m_root + QStringLiteral("/sub")));
	QVERIFY(QDir().mkpath(m_outside));
	QVERIFY(QDir().mkpath(m_config));

	QVERIFY(write_file(m_root + QStringLiteral("/hello.txt"), "hello\n"));
	QVERIFY(write_file(m_outside + QStringLiteral("/secret.txt"), "secret\n"));

	/*
	 * The case that matters more than "..": a link inside the root to a
	 * directory outside it. On a phone, outside is the app's own private
	 * storage, where the host key is.
	 */
	QVERIFY(QFile::link(m_outside, m_root + QStringLiteral("/escape")));
}

void sshd_test::cleanup() {
	stop_home();
	if (m_server) m_server->stop();
	m_server.reset();
	m_pair_device = nullptr;
	m_device_tools = false;
	m_install_package = nullptr;
	m_adb_port = nullptr;
	m_dir.reset();
}

#ifdef BSSH_TEST_FUZZNET_USERS
namespace {

const char *const key_a = "00112233445566778899aabbccddeeff00112233445566778899aabbccddeeff";
const char *const key_b = "ffeeddccbbaa99887766554433221100ffeeddccbbaa99887766554433221100";

int parse(const QByteArray &text, bssh_fuzznet_user_t *map, int capacity, QString *why_out = nullptr) {
	char why[256] = "";
	const int count = bssh_fuzznet_users_parse(text.constData(), size_t(text.size()), map, capacity, why,
	                                           sizeof(why));
	if (why_out) *why_out = QString::fromUtf8(why);
	return count;
}

QString this_user() {
	const struct passwd *entry = getpwuid(getuid());
	return entry ? QString::fromLocal8Bit(entry->pw_name) : QString();
}

}  // namespace

void sshd_test::the_user_map_refuses_the_whole_map_for_one_bad_line() {
	/*
	 * The root fuzznet daemon's map (project.md sec 5.6): a line per
	 * device, its key and a user. A bad line refuses the whole map, so a
	 * typo can neither quietly grant a device nor quietly drop one.
	 */
	bssh_fuzznet_user_t map[4];
	const QByteArray good = QByteArray("# the holder's phone\n\n") + key_a + "  alice\r\n\t" + key_b
	                        + "\tbob   # the tablet\n";
	QCOMPARE(parse(good, map, 4), 2);
	uint8_t key[BSSH_FUZZNET_KEY_LEN];
	for (int i = 0; i < BSSH_FUZZNET_KEY_LEN; ++i) key[i] = map[1].key[i];
	QCOMPARE(QString::fromUtf8(bssh_fuzznet_user_for(map, 2, key)), QStringLiteral("bob"));
	char hex[2 * BSSH_FUZZNET_KEY_LEN + 1];
	bssh_fuzznet_key_hex(map[0].key, hex);
	QCOMPARE(QByteArray(hex), QByteArray(key_a));
	key[0] ^= 1;
	QVERIFY2(!bssh_fuzznet_user_for(map, 2, key), "a key one bit off found a user");

	const struct {
		QByteArray text;
		const char *says;
	} bad[] = {
		{ QByteArray(key_a) + " alice\n" + QByteArray(key_b).left(62) + " bob\n", "line 2" },
		{ QByteArray(key_a).replace(5, 1, "g") + " alice\n", "hex" },
		{ QByteArray(key_a) + " alice\n" + key_a + " bob\n", "a line above" },
		{ QByteArray(key_a) + " alice extra\n", "more than" },
		{ QByteArray(key_a) + "\n", "no user" },
		{ QByteArray(key_a) + " -alice\n", "user name" },
		{ QByteArray(key_a) + " ../etc\n", "user name" },
		{ QByteArray(key_a) + QByteArray(" al\0ice\n", 8), "NUL" },
	};
	for (const auto &each : bad) {
		QString why;
		QCOMPARE(parse(each.text, map, 4, &why), -1);
		QVERIFY2(why.contains(QString::fromUtf8(each.says)), qPrintable(why));
	}
	QString why;
	QCOMPARE(parse(QByteArray(key_a) + " a\n" + key_b + " b\n", map, 1, &why), -1);
	QVERIFY2(why.contains(QStringLiteral("more than 1")), qPrintable(why));
}

void sshd_test::the_user_map_is_held_to_strict_modes() {
	QTemporaryDir dir;
	QVERIFY(dir.isValid());
	QFile::setPermissions(dir.path(), QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
	const QString path = dir.filePath(QStringLiteral("fuzznet-users"));
	QFile file(path);
	QVERIFY(file.open(QIODevice::WriteOnly));
	file.write(QByteArray(key_a) + " alice\n");
	file.close();
	QVERIFY(QFile::setPermissions(path, QFile::ReadOwner | QFile::WriteOwner));

	bssh_fuzznet_user_t map[4];
	char why[256];
	const auto load = [&](const QString &at, uid_t owner) {
		why[0] = '\0';
		return bssh_fuzznet_users_load(QFile::encodeName(at).constData(), owner, map, 4, why, sizeof(why));
	};
	QCOMPARE(load(path, getuid()), 1);

	QCOMPARE(load(path, getuid() + 1), -1);
	QVERIFY2(QByteArray(why).contains("only uid"), why);

	QVERIFY(QFile::setPermissions(path, QFile::ReadOwner | QFile::WriteOwner | QFile::WriteGroup));
	QCOMPARE(load(path, getuid()), -1);
	QVERIFY(QFile::setPermissions(path, QFile::ReadOwner | QFile::WriteOwner));

	QVERIFY(QFile::setPermissions(dir.path(), QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner
	                                                  | QFile::WriteOther | QFile::ExeOther));
	QCOMPARE(load(path, getuid()), -1);
	QVERIFY2(QByteArray(why).contains("not a directory only"), why);
	QFile::setPermissions(dir.path(), QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);

	/* Not through a link: what is checked must be what is read. */
	const QString link = dir.filePath(QStringLiteral("linked"));
	QVERIFY(QFile::link(path, link));
	QCOMPARE(load(link, getuid()), -1);

	QCOMPARE(load(QStringLiteral("relative/fuzznet-users"), getuid()), -1);
	QCOMPARE(load(dir.filePath(QStringLiteral("absent")), getuid()), -1);
	QCOMPARE(load(path, getuid()), 1);
}

void sshd_test::a_login_is_refused_for_root_strangers_and_nologin() {
	bssh_login_t login;
	char why[256];
	QCOMPARE(bssh_login_lookup("root", nullptr, &login, why, sizeof(why)), -1);
	QVERIFY2(QByteArray(why).contains("uid 0"), why);
	QCOMPARE(bssh_login_lookup("bssh-no-such-user", nullptr, &login, why, sizeof(why)), -1);
	QCOMPARE(bssh_login_lookup("-oops", nullptr, &login, why, sizeof(why)), -1);

	const QString me = this_user();
	if (me.isEmpty() || getuid() == 0) QSKIP("needs a user other than root in the password database");
	QTemporaryDir dir;
	const QByteArray nologin = QFile::encodeName(dir.filePath(QStringLiteral("nologin")));
	QCOMPARE(bssh_login_lookup(me.toLocal8Bit().constData(), nologin.constData(), &login, why, sizeof(why)), 0);
	QCOMPARE(login.uid, getuid());
	QVERIFY(login.group_count >= 1);
	QVERIFY(login.shell[0] == '/');

	QFile marker(QString::fromLocal8Bit(nologin));
	QVERIFY(marker.open(QIODevice::WriteOnly));
	marker.close();
	QCOMPARE(bssh_login_lookup(me.toLocal8Bit().constData(), nologin.constData(), &login, why, sizeof(why)), -1);
	QVERIFY2(QByteArray(why).contains("logins are off"), why);
}

void sshd_test::a_login_environment_is_built_not_inherited() {
	bssh_login_t login;
	memset(&login, 0, sizeof(login));
	login.uid = getuid();
	login.gid = getgid();
	strcpy(login.name, "someone");
	strcpy(login.home, "/home/someone");
	strcpy(login.shell, "/bin/sh");

	QTemporaryDir runtime;
	const QString own = runtime.filePath(QString::number(getuid()));
	QVERIFY(QDir().mkdir(own));
	QVERIFY(QFile::setPermissions(own, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));

	qputenv("BSSH_DAEMON_ONLY", "secret");
	qputenv("LANG", "sv_SE.UTF-8");
	const auto restore = qScopeGuard([] { qunsetenv("BSSH_DAEMON_ONLY"); });
	const auto made = [&] {
		char *envp[16];
		char storage[4096];
		const QByteArray root = QFile::encodeName(runtime.path());
		QStringList out;
		if (bssh_login_environment(&login, root.constData(), envp, 16, storage, sizeof(storage)) != 0)
			return QStringList{ QStringLiteral("FAILED") };
		for (char **at = envp; *at; ++at) out << QString::fromLocal8Bit(*at);
		return out;
	};
	QStringList env = made();
	QVERIFY2(env.contains(QStringLiteral("HOME=/home/someone")), qPrintable(env.join(' ')));
	QVERIFY(env.contains(QStringLiteral("USER=someone")));
	QVERIFY(env.contains(QStringLiteral("LOGNAME=someone")));
	QVERIFY(env.contains(QStringLiteral("SHELL=/bin/sh")));
	QVERIFY(env.contains(QStringLiteral("LANG=sv_SE.UTF-8")));
	QVERIFY(env.contains(QStringLiteral("XDG_RUNTIME_DIR=") + own));
	for (const QString &each : env)
		QVERIFY2(!each.startsWith(QStringLiteral("BSSH_DAEMON_ONLY")), "the daemon's environment leaked");

	/* A runtime directory open to others is no place for the helper's sockets. */
	QVERIFY(QFile::setPermissions(own, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner
	                                           | QFile::ReadOther | QFile::ExeOther));
	env = made();
	for (const QString &each : env)
		QVERIFY2(!each.startsWith(QStringLiteral("XDG_RUNTIME_DIR=")), qPrintable(each));

	char *few[3];
	char storage[4096];
	QCOMPARE(bssh_login_environment(&login, nullptr, few, 3, storage, sizeof(storage)), -1);
}

void sshd_test::becoming_a_user_needs_root_and_never_becomes_root() {
	bssh_login_t login;
	memset(&login, 0, sizeof(login));
	char why[256];
	login.uid = 0;
	QCOMPARE(bssh_login_become(&login, why, sizeof(why)), -1);
	QVERIFY2(QByteArray(why).contains("uid 0"), why);

	if (geteuid() == 0) QSKIP("as root the change would succeed; the hull vm test covers that");
	/* In a child, so that whatever it does is not this process's. */
	login.uid = getuid() + 1;
	login.gid = getgid() + 1;
	login.group_count = 0;
	int pipe_fds[2];
	QVERIFY(pipe(pipe_fds) == 0);
	const pid_t child = fork();
	QVERIFY(child >= 0);
	if (child == 0) {
		close(pipe_fds[0]);
		char said[256] = "";
		const int result = bssh_login_become(&login, said, sizeof(said));
		const ssize_t wrote = write(pipe_fds[1], result == 0 ? "BECAME" : said, strlen(result == 0 ? "BECAME" : said));
		(void)wrote;
		_exit(0);
	}
	close(pipe_fds[1]);
	QByteArray said;
	char buffer[256];
	ssize_t got;
	while ((got = read(pipe_fds[0], buffer, sizeof(buffer))) > 0) said.append(buffer, int(got));
	close(pipe_fds[0]);
	waitpid(child, nullptr, 0);
	QVERIFY2(said != "BECAME", "a user became another user");
	QVERIFY2(said.contains("setgroups"), said.constData());
}
#endif

void sshd_test::a_client_path_never_climbs_above_the_root() {
	QCOMPARE(bssh_root_path::normalise(""), QByteArray("/"));
	QCOMPARE(bssh_root_path::normalise("."), QByteArray("/"));
	QCOMPARE(bssh_root_path::normalise("a/b"), QByteArray("/a/b"));
	QCOMPARE(bssh_root_path::normalise("/a//b/./c/"), QByteArray("/a/b/c"));
	QCOMPARE(bssh_root_path::normalise("/a/../b"), QByteArray("/b"));
	QCOMPARE(bssh_root_path::normalise("../../etc/passwd"), QByteArray("/etc/passwd"));
	QCOMPARE(bssh_root_path::normalise("/.."), QByteArray("/"));

	/* And the clamped path lands inside the root, not at the system's /etc. */
	const bssh_root_path root(QFile::encodeName(m_root));
	QVERIFY(root.valid());
	QCOMPARE(root.existing("../../hello.txt").real, QFile::encodeName(QDir(m_root).canonicalPath())
	                                                  + "/hello.txt");
	QCOMPARE(root.existing("../../etc/passwd").error, ENOENT);
}

void sshd_test::a_symlink_out_of_the_root_is_not_followed() {
	const bssh_root_path root(QFile::encodeName(m_root));

	QVERIFY(root.existing("/escape/secret.txt").real.isEmpty());
	QCOMPARE(root.existing("/escape/secret.txt").error, EACCES);
	QCOMPARE(root.existing("/escape").error, EACCES);

	/* Creating THROUGH it is refused, and so is creating at a dangling link. */
	QCOMPARE(root.leaf("/escape/new.txt").error, EACCES);
	QVERIFY(QFile::link(m_outside + QStringLiteral("/not-yet"), m_root + QStringLiteral("/dangling")));
	QCOMPARE(root.leaf("/dangling").error, EACCES);

	/* A link that stays inside is fine; the root is not against links, only escapes. */
	QVERIFY(QFile::link(m_root + QStringLiteral("/sub"), m_root + QStringLiteral("/inside")));
	QVERIFY(!root.existing("/inside").real.isEmpty());
	QCOMPARE(root.client_view(root.existing("/inside").real), QByteArray("/sub"));
}

void sshd_test::the_root_itself_is_never_removed_or_replaced() {
	const bssh_root_path root(QFile::encodeName(m_root));
	QCOMPARE(root.leaf("/").error, EACCES);
	QCOMPARE(root.leaf("/..").error, EACCES);
	QCOMPARE(root.client_view(root.existing("/").real), QByteArray("/"));
}

bool sshd_test::start_server(long exchange_seconds, const QByteArray &session_helper) {
	if (!have_openssh()) return false;

	const QString key = m_config + QStringLiteral("/client");
	if (client(QStringLiteral("ssh-keygen"), {QStringLiteral("-q"), QStringLiteral("-t"),
	           QStringLiteral("ed25519"), QStringLiteral("-N"), QString(), QStringLiteral("-f"), key}) != 0)
		return false;
	if (!QFile::copy(key + QStringLiteral(".pub"), m_config + QStringLiteral("/authorized_keys")))
		return false;

	bssh_sshd_config_t config;
	config.root = QFile::encodeName(m_root);
	config.host_key_path = m_config + QStringLiteral("/host_key");
	config.authorized_keys_path = m_config + QStringLiteral("/authorized_keys");
	config.password_path = m_config + QStringLiteral("/password");
	config.bind_address = "127.0.0.1";
	config.port = 0;
	config.exchange_seconds = exchange_seconds;
	config.session_helper = session_helper;
	config.pair_device = m_pair_device;
	config.device_tools = m_device_tools;
	config.install_package = m_install_package;
	config.adb_port = m_adb_port;

	m_server = std::make_unique<bssh_sshd>();
	QString error;
	if (!m_server->start(config, &error)) {
		qWarning("%s", qPrintable(error));
		return false;
	}
	return m_server->port() > 0;
}

QStringList sshd_test::client_options(const QString &key) const {
	return {QStringLiteral("-i"), key,
	        QStringLiteral("-o"), QStringLiteral("IdentitiesOnly=yes"),
	        QStringLiteral("-o"), QStringLiteral("IdentityAgent=none"),
	        QStringLiteral("-o"), QStringLiteral("StrictHostKeyChecking=no"),
	        QStringLiteral("-o"), QStringLiteral("UserKnownHostsFile=/dev/null"),
	        QStringLiteral("-o"), QStringLiteral("BatchMode=yes"),
	        QStringLiteral("-o"), QStringLiteral("LogLevel=ERROR"),
	        QStringLiteral("-F"), QStringLiteral("/dev/null")};
}

/*
 * One client run, bounded: thirty seconds and then killed, so a server
 * that stops answering fails a test instead of holding the suite.
 */
int sshd_test::client(const QString &program, const QStringList &args, const QByteArray &input,
                      QByteArray *output, const QStringList &environment) {
	QProcess process;
	process.setProcessChannelMode(QProcess::MergedChannels);
	if (!environment.isEmpty()) {
		QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
		for (const QString &pair : environment) {
			const int eq = pair.indexOf(QLatin1Char('='));
			env.insert(pair.left(eq), pair.mid(eq + 1));
		}
		process.setProcessEnvironment(env);
	}
	process.start(program, args);
	if (!process.waitForStarted(5000)) return -1;
	if (!input.isEmpty()) process.write(input);
	process.closeWriteChannel();

	if (!process.waitForFinished(30000)) {
		process.kill();
		process.waitForFinished(5000);
		return -2;
	}
	if (output) *output = process.readAll();
	return process.exitStatus() == QProcess::NormalExit ? process.exitCode() : -3;
}

void sshd_test::files_go_up_and_down_inside_the_root() {
	if (!start_server()) QSKIP("the OpenSSH client is not installed");

	const QString local = m_dir->filePath(QStringLiteral("local.bin"));
	QByteArray payload;
	for (int i = 0; i < 300000; ++i) payload.append(char(i * 7 + i / 255));
	QVERIFY(write_file(local, payload));
	const QString back = m_dir->filePath(QStringLiteral("back.bin"));

	/* Big enough to take many READ and WRITE requests, and the READ limit's short replies. */
	const QByteArray batch = "put " + QFile::encodeName(local) + " up.bin\n"
	                         "rename up.bin moved.bin\n"
	                         "mkdir made\n"
	                         "get moved.bin " + QFile::encodeName(back) + "\n"
	                         "rm hello.txt\n";

	QStringList args = client_options(m_config + QStringLiteral("/client"));
	args << QStringLiteral("-b") << QStringLiteral("-") << QStringLiteral("-P")
	     << QString::number(m_server->port()) << QStringLiteral("127.0.0.1");
	QByteArray output;
	QCOMPARE(client(QStringLiteral("sftp"), args, batch, &output), 0);

	QCOMPARE(read_file(m_root + QStringLiteral("/moved.bin")), payload);
	QCOMPARE(read_file(back), payload);
	QVERIFY(!QFile::exists(m_root + QStringLiteral("/up.bin")));
	QVERIFY(QFileInfo(m_root + QStringLiteral("/made")).isDir());
	QVERIFY(!QFile::exists(m_root + QStringLiteral("/hello.txt")));
}

/*
 * What Android's MediaStore is told about (sec 19.6): a file written and
 * closed, both names of a rename, a removal -- and nothing for a read or a
 * directory. From the connection's thread, so collected under a lock.
 */
void sshd_test::each_file_a_client_changes_is_announced() {
	if (!start_server()) QSKIP("the OpenSSH client is not installed");

	QMutex lock;
	QStringList changed;
	connect(m_server.get(), &bssh_sshd::file_changed, this, [&](const QString &path) {
		QMutexLocker held(&lock);
		changed << QFileInfo(path).fileName();
	}, Qt::DirectConnection);

	const QString local = m_dir->filePath(QStringLiteral("local.txt"));
	QVERIFY(write_file(local, "uploaded\n"));
	const QByteArray batch = "put " + QFile::encodeName(local) + " up.txt\n"
	                         "rename up.txt moved.txt\n"
	                         "mkdir made\n"
	                         "get moved.txt " + QFile::encodeName(m_dir->filePath(QStringLiteral("back.txt"))) + "\n"
	                         "rm hello.txt\n";
	QStringList args = client_options(m_config + QStringLiteral("/client"));
	args << QStringLiteral("-b") << QStringLiteral("-") << QStringLiteral("-P")
	     << QString::number(m_server->port()) << QStringLiteral("127.0.0.1");
	QByteArray output;
	QCOMPARE(client(QStringLiteral("sftp"), args, batch, &output), 0);

	QMutexLocker held(&lock);
	QCOMPARE(changed, (QStringList{ QStringLiteral("up.txt"), QStringLiteral("up.txt"),
	                                QStringLiteral("moved.txt"), QStringLiteral("hello.txt") }));
}

void sshd_test::nothing_outside_the_root_is_reachable_over_the_wire() {
	if (!start_server()) QSKIP("the OpenSSH client is not installed");

	const QString got = m_dir->filePath(QStringLiteral("got.txt"));

	/*
	 * Each on its own run, because sftp -b stops at the first failure and
	 * every one of these is meant to fail. Reads, writes and removes, by
	 * climbing and by the link.
	 */
	const QList<QByteArray> attempts = {
		"get ../outside/secret.txt " + QFile::encodeName(got),
		"get escape/secret.txt " + QFile::encodeName(got),
		"put " + QFile::encodeName(m_root + QStringLiteral("/hello.txt")) + " escape/planted.txt",
		"rm escape/secret.txt",
		"rename hello.txt escape/moved.txt",
		"symlink /escape/secret.txt link",
	};

	for (const QByteArray &attempt : attempts) {
		QStringList args = client_options(m_config + QStringLiteral("/client"));
		args << QStringLiteral("-b") << QStringLiteral("-") << QStringLiteral("-P")
		     << QString::number(m_server->port()) << QStringLiteral("127.0.0.1");
		QByteArray output;
		QVERIFY2(client(QStringLiteral("sftp"), args, attempt + '\n', &output) != 0, attempt.constData());
	}

	QVERIFY(!QFile::exists(got));
	QCOMPARE(read_file(m_outside + QStringLiteral("/secret.txt")), QByteArray("secret\n"));
	QVERIFY(!QFile::exists(m_outside + QStringLiteral("/planted.txt")));
	QVERIFY(!QFile::exists(m_outside + QStringLiteral("/moved.txt")));
	QVERIFY(QFile::exists(m_root + QStringLiteral("/hello.txt")));
	QVERIFY(!QFileInfo::exists(m_root + QStringLiteral("/link")));
}

void sshd_test::only_a_listed_key_logs_in() {
	if (!start_server()) QSKIP("the OpenSSH client is not installed");

	const QString other = m_config + QStringLiteral("/other");
	QCOMPARE(client(QStringLiteral("ssh-keygen"), {QStringLiteral("-q"), QStringLiteral("-t"),
	         QStringLiteral("ed25519"), QStringLiteral("-N"), QString(), QStringLiteral("-f"), other}), 0);

	QStringList args = client_options(other);
	args << QStringLiteral("-b") << QStringLiteral("-") << QStringLiteral("-P")
	     << QString::number(m_server->port()) << QStringLiteral("127.0.0.1");
	QByteArray output;
	QVERIFY(client(QStringLiteral("sftp"), args, "ls\n", &output) != 0);
	QVERIFY2(output.contains("Permission denied"), output.constData());

	/* Re-read at the next login: listing it lets it in without a restart. */
	QFile keys(m_config + QStringLiteral("/authorized_keys"));
	QVERIFY(keys.open(QIODevice::Append));
	keys.write(read_file(other + QStringLiteral(".pub")));
	keys.close();
	QCOMPARE(client(QStringLiteral("sftp"), args, "ls\n", &output), 0);
}

void sshd_test::a_password_is_stored_as_a_salted_hash() {
	const QString path = m_config + QStringLiteral("/password");
	QVERIFY(!bssh_sshd::has_password(path));

	QString error;
	QVERIFY2(bssh_sshd::set_password(path, QStringLiteral("correct horse"), &error), qPrintable(error));
	QVERIFY(bssh_sshd::has_password(path));

	/* The hash and never the password, readable by the owner alone. */
	const QByteArray stored = read_file(path);
	QVERIFY(!stored.contains("correct horse"));
	QVERIFY2(stored.startsWith("pbkdf2-sha256:"), stored.constData());
	QCOMPARE(QFile::permissions(path) & (QFileDevice::ReadGroup | QFileDevice::ReadOther
	                                      | QFileDevice::WriteGroup | QFileDevice::WriteOther),
	         QFileDevice::Permissions());

	QVERIFY(bssh_sshd::password_matches(path, "correct horse"));
	QVERIFY(!bssh_sshd::password_matches(path, "correct hors"));
	QVERIFY(!bssh_sshd::password_matches(path, ""));

	/* Salted: the same password twice is two different lines. */
	QVERIFY(bssh_sshd::set_password(path, QStringLiteral("correct horse"), &error));
	QVERIFY(read_file(path) != stored);
	QVERIFY(bssh_sshd::password_matches(path, "correct horse"));

	/* And an empty one takes it away: keys only again. */
	QVERIFY(bssh_sshd::set_password(path, QString(), &error));
	QVERIFY(!bssh_sshd::has_password(path));
	QVERIFY(!QFile::exists(path));
}

void sshd_test::a_password_logs_in_once_it_is_set() {
	if (!start_server()) QSKIP("the OpenSSH client is not installed");

	/*
	 * OpenSSH asks for a password through SSH_ASKPASS when told to, which is
	 * how a test can type one. No key is offered at all.
	 */
	const QString askpass = m_config + QStringLiteral("/askpass");
	const QString typed = m_config + QStringLiteral("/typed");
	QVERIFY(write_file(askpass, "#!/bin/sh\ncat \"$(dirname \"$0\")/typed\"\n"));
	QVERIFY(QFile::setPermissions(askpass, QFileDevice::ReadOwner | QFileDevice::WriteOwner
	                                       | QFileDevice::ExeOwner));
	const QStringList environment = {QStringLiteral("SSH_ASKPASS=") + askpass,
	                                  QStringLiteral("SSH_ASKPASS_REQUIRE=force"),
	                                  QStringLiteral("DISPLAY=:0")};
	const QStringList args = {
		QStringLiteral("-o"), QStringLiteral("PubkeyAuthentication=no"),
		QStringLiteral("-o"), QStringLiteral("PreferredAuthentications=password"),
		QStringLiteral("-o"), QStringLiteral("NumberOfPasswordPrompts=1"),
		QStringLiteral("-o"), QStringLiteral("IdentityAgent=none"),
		QStringLiteral("-o"), QStringLiteral("StrictHostKeyChecking=no"),
		QStringLiteral("-o"), QStringLiteral("UserKnownHostsFile=/dev/null"),
		QStringLiteral("-o"), QStringLiteral("LogLevel=ERROR"),
		QStringLiteral("-F"), QStringLiteral("/dev/null"),
		QStringLiteral("-P"), QString::number(m_server->port()), QStringLiteral("anyone@127.0.0.1")};
	/*
	 * Commands from standard input rather than `-b -`: sftp's batch mode
	 * turns on ssh's BatchMode, which refuses every password prompt --
	 * askpass included -- so with -b no password was ever sent, and the
	 * two refusals below passed without testing anything.
	 */

	/* None set: the server does not even offer passwords. */
	QVERIFY(write_file(typed, "correct horse\n"));
	QByteArray output;
	QVERIFY(client(QStringLiteral("sftp"), args, "ls\n", &output, environment) != 0);

	/* Set, and read at the next login without a restart. */
	QString error;
	QVERIFY(bssh_sshd::set_password(m_config + QStringLiteral("/password"),
	                                QStringLiteral("correct horse"), &error));

	QVERIFY(write_file(typed, "wrong horse\n"));
	QVERIFY(client(QStringLiteral("sftp"), args, "ls\n", &output, environment) != 0);
	QVERIFY2(output.contains("Permission denied"), output.constData());

	QVERIFY(write_file(typed, "correct horse\n"));
	const int rc = client(QStringLiteral("sftp"), args, "ls\n", &output, environment);
	QVERIFY2(rc == 0, output.constData());
	QVERIFY2(output.contains("hello.txt"), output.constData());
}

/*
 * Twelve guesses a second, for as long as the server is up, is what a
 * connection's own limits left (sec 19). Six are free, then each wrong one
 * doubles the wait to an hour; an address is its own, and a success or a
 * quiet day forgives.
 */
void sshd_test::wrong_passwords_wait_longer_and_longer() {
	using std::chrono::hours;
	using std::chrono::seconds;
	bssh_login_throttle throttle;
	const QString guesser = QStringLiteral("192.0.2.1");
	auto now = bssh_login_throttle::clock::now();

	for (int i = 0; i < bssh_login_throttle::free_failures; ++i) {
		QVERIFY(throttle.allowed(guesser, now));
		throttle.failed(guesser, now);
	}
	QVERIFY2(throttle.allowed(guesser, now), "a person mistyping was made to wait");

	throttle.failed(guesser, now);
	QVERIFY(!throttle.allowed(guesser, now));
	QVERIFY(!throttle.allowed(guesser, now + seconds(1)));
	QVERIFY(throttle.allowed(guesser, now + seconds(2)));
	QVERIFY2(throttle.allowed(QStringLiteral("192.0.2.2"), now), "one address made another wait");

	for (int i = 0; i < 40; ++i) throttle.failed(guesser, now);
	QVERIFY(!throttle.allowed(guesser, now + hours(1) - seconds(1)));
	QVERIFY2(throttle.allowed(guesser, now + hours(1)), "the wait went past its hour");

	throttle.succeeded(guesser);
	QVERIFY(throttle.allowed(guesser, now));

	/* The table holds a bounded number of addresses, however many knock. */
	for (int i = 0; i < bssh_login_throttle::max_addresses + 50; ++i) {
		throttle.failed(QString::number(i), now);
	}
	QVERIFY(throttle.addresses() <= bssh_login_throttle::max_addresses);
}

/* Over the wire: the wait refuses the right password as well, and a key never waits. */
void sshd_test::guessing_across_connections_stops_a_right_password_too() {
	if (!start_server()) QSKIP("the OpenSSH client is not installed");

	const QString askpass = m_config + QStringLiteral("/askpass");
	QVERIFY(write_file(askpass, "#!/bin/sh\necho 'correct horse'\n"));
	QVERIFY(QFile::setPermissions(askpass, QFileDevice::ReadOwner | QFileDevice::WriteOwner
	                                       | QFileDevice::ExeOwner));
	const QStringList environment = {QStringLiteral("SSH_ASKPASS=") + askpass,
	                                  QStringLiteral("SSH_ASKPASS_REQUIRE=force"),
	                                  QStringLiteral("DISPLAY=:0")};
	const QStringList args = {
		QStringLiteral("-o"), QStringLiteral("PubkeyAuthentication=no"),
		QStringLiteral("-o"), QStringLiteral("PreferredAuthentications=password"),
		QStringLiteral("-o"), QStringLiteral("NumberOfPasswordPrompts=1"),
		QStringLiteral("-o"), QStringLiteral("IdentityAgent=none"),
		QStringLiteral("-o"), QStringLiteral("StrictHostKeyChecking=no"),
		QStringLiteral("-o"), QStringLiteral("UserKnownHostsFile=/dev/null"),
		QStringLiteral("-o"), QStringLiteral("LogLevel=ERROR"),
		QStringLiteral("-F"), QStringLiteral("/dev/null"),
		QStringLiteral("-P"), QString::number(m_server->port()), QStringLiteral("anyone@127.0.0.1")};

	QString error;
	QVERIFY(bssh_sshd::set_password(m_config + QStringLiteral("/password"),
	                                QStringLiteral("correct horse"), &error));

	/* As seven earlier connections would have left it, without their seven seconds. */
	const QString address = QStringLiteral("127.0.0.1");
	const auto now = bssh_login_throttle::clock::now() + std::chrono::minutes(1);
	for (int i = 0; i <= bssh_login_throttle::free_failures; ++i) m_server->throttle().failed(address, now);

	QByteArray output;
	QVERIFY2(client(QStringLiteral("sftp"), args, "ls\n", &output, environment) != 0,
	         "the right password got through a wait");
	QVERIFY2(output.contains("Permission denied"), output.constData());

	/* The key beside it logs in as if nothing had happened. */
	QStringList keyed = client_options(m_config + QStringLiteral("/client"));
	keyed << QStringLiteral("-b") << QStringLiteral("-") << QStringLiteral("-P")
	      << QString::number(m_server->port()) << QStringLiteral("127.0.0.1");
	const int rc = client(QStringLiteral("sftp"), keyed, "ls\n", &output);
	QVERIFY2(rc == 0, output.constData());

	m_server->throttle().succeeded(address);
	QVERIFY2(client(QStringLiteral("sftp"), args, "ls\n", &output, environment) == 0, output.constData());
}

/*
 * A pipe in the root waited in open() for a writer, on a thread that
 * neither the client hanging up nor Stop could reach, and Stop joins it.
 * So the proof that nothing is held is every connection ending.
 */
void sshd_test::a_named_pipe_is_refused_and_holds_nothing_up() {
	if (!start_server()) QSKIP("the OpenSSH client is not installed");

	QVERIFY(::mkfifo(QFile::encodeName(m_root + QStringLiteral("/pipe")).constData(), 0600) == 0);

	QStringList args = client_options(m_config + QStringLiteral("/client"));
	args << QStringLiteral("-b") << QStringLiteral("-") << QStringLiteral("-P")
	     << QString::number(m_server->port()) << QStringLiteral("127.0.0.1");

	/*
	 * put and not get: OpenSSH's client asks first and will not download
	 * what is not a file, so the open never came and this passed with the
	 * guard taken out. An upload opens without asking.
	 */
	const QByteArray upload = "put " + QFile::encodeName(m_root + QStringLiteral("/hello.txt")) + " pipe\n";
	QByteArray output;
	QVERIFY(client(QStringLiteral("sftp"), args, upload, &output) != 0);
	QVERIFY(client(QStringLiteral("sftp"), args, "ls\n", &output) == 0);

	/*
	 * Every connection over once its client has gone. A thread in open()
	 * shows as one that never ends; a reader lets it go, whichever way
	 * this came out, or cleanup() would hang in the same join Stop does
	 * instead of this failing.
	 */
	QElapsedTimer waited;
	waited.start();
	while (m_server->connections() != 0 && waited.elapsed() < 5000) QTest::qWait(50);
	const int connections = m_server->connections();

	const int reader = ::open(QFile::encodeName(m_root + QStringLiteral("/pipe")).constData(),
	                          O_RDONLY | O_NONBLOCK);
	QTest::qWait(200);
	if (reader >= 0) ::close(reader);

	QCOMPARE(connections, 0);
}

/*
 * A connection that says nothing waited in the key exchange for ever,
 * before any deadline applied, and four of them were every slot there is:
 * a server meant to be reachable all the time, shut out by four idle
 * sockets from anywhere on the network until somebody pressed Stop.
 */
void sshd_test::silent_connections_do_not_hold_the_server() {
	if (!start_server(1)) QSKIP("the OpenSSH client is not installed");

	QList<QTcpSocket *> silent;
	for (int i = 0; i < 4; ++i) {
		auto *socket = new QTcpSocket(this);
		socket->connectToHost(QHostAddress::LocalHost, quint16(m_server->port()));
		QVERIFY(socket->waitForConnected(2000));
		silent.append(socket);
	}
	QTest::qWait(300);

	/* One address cannot take the last slot. */
	QVERIFY2(m_server->connections() < 4, "one address took every slot");

	/* Past the exchange's limit, the slots are free again. */
	QElapsedTimer waited;
	waited.start();
	while (m_server->connections() != 0 && waited.elapsed() < 4000) QTest::qWait(50);
	const int held = m_server->connections();
	qDeleteAll(silent);
	QCOMPARE(held, 0);
}

void sshd_test::a_key_with_options_is_not_honoured_without_them() {
	if (!start_server()) QSKIP("the OpenSSH client is not installed");

	/* The same key, restricted. Nothing here enforces from=, so the line is not used at all. */
	const QByteArray key = read_file(m_config + QStringLiteral("/client.pub"));
	QVERIFY(write_file(m_config + QStringLiteral("/authorized_keys"), "from=\"10.9.9.9\" " + key));

	QStringList args = client_options(m_config + QStringLiteral("/client"));
	args << QStringLiteral("-b") << QStringLiteral("-") << QStringLiteral("-P")
	     << QString::number(m_server->port()) << QStringLiteral("127.0.0.1");
	QVERIFY(client(QStringLiteral("sftp"), args, "ls\n") != 0);
}

void sshd_test::sftp_is_all_it_serves() {
	if (!start_server()) QSKIP("the OpenSSH client is not installed");
	if (QStandardPaths::findExecutable(QStringLiteral("ssh")).isEmpty()) QSKIP("no ssh client");

	QStringList args = client_options(m_config + QStringLiteral("/client"));
	args << QStringLiteral("-p") << QString::number(m_server->port()) << QStringLiteral("127.0.0.1")
	     << QStringLiteral("touch ran-a-command");
	QByteArray output;
	QVERIFY(client(QStringLiteral("ssh"), args, QByteArray(), &output) != 0);
	QVERIFY2(output.contains("request failed"), output.constData());
	QVERIFY(!QFile::exists(m_root + QStringLiteral("/ran-a-command")));

	/* The helper's own words too, while sessions are off, as they are by default. */
	args.replace(args.size() - 1, QStringLiteral("beerssh-session version"));
	QVERIFY(client(QStringLiteral("ssh"), args, QByteArray(), &output) != 0);
	QVERIFY2(!output.contains("beerssh-session 1"), output.constData());
}

void sshd_test::scp_finishes_with_a_clean_exit() {
	if (!start_server()) QSKIP("the OpenSSH client is not installed");
	if (QStandardPaths::findExecutable(QStringLiteral("scp")).isEmpty()) QSKIP("no scp");

	/*
	 * The exit status is the assertion. A server that disconnected as the
	 * channel ended, before the client could, delivered the file and still
	 * made scp exit 1 -- a failure for a transfer that had succeeded.
	 */
	QStringList args = client_options(m_config + QStringLiteral("/client"));
	args << QStringLiteral("-P") << QString::number(m_server->port())
	     << m_root + QStringLiteral("/hello.txt") << QStringLiteral("127.0.0.1:copied.txt");
	QByteArray output;
	QCOMPARE(client(QStringLiteral("scp"), args, QByteArray(), &output), 0);
	QCOMPARE(read_file(m_root + QStringLiteral("/copied.txt")), QByteArray("hello\n"));

	/*
	 * And the client hung up, not the server: dropping the connection the
	 * moment the channel closed made every client report "closed by
	 * remote host" for a session that had ended normally. INFO, because
	 * that is the level ssh reports it at and the options above silence it.
	 */
	args.replace(args.indexOf(QStringLiteral("LogLevel=ERROR")), QStringLiteral("LogLevel=INFO"));
	QCOMPARE(client(QStringLiteral("scp"), args, QByteArray(), &output), 0);
	QVERIFY2(!output.contains("closed by remote host"), output.constData());
}

/*
 * Android destroys a socket bound to an address when the network that
 * owned the address goes (project.md sec 19.6). Seen on an API 36
 * emulator before this was handled: the accepting thread spun at ~90% of
 * a core on the dead socket while Wi-Fi was off, and nothing listened
 * once it was back. Here the socket is shut down from outside, which
 * Linux reports to poll() the same way, and the port is then held so
 * that listening again fails for a while -- the window in which a loop
 * that kept the dead socket would spin.
 */
void sshd_test::a_listener_the_system_takes_away_comes_back_without_spinning() {
	bssh_sshd_config_t config;
	config.root = QFile::encodeName(m_root);
	config.host_key_path = m_config + QStringLiteral("/host_key");
	config.authorized_keys_path = m_config + QStringLiteral("/authorized_keys");
	config.bind_address = "127.0.0.1";
	config.port = 0;

	m_server = std::make_unique<bssh_sshd>();
	QString error;
	QVERIFY2(m_server->start(config, &error), qPrintable(error));
	const int port = m_server->port();
	QVERIFY(m_server->listening());

	const int fd = listener_on(port);
	QVERIFY2(fd >= 0, qPrintable(QStringLiteral("nothing listening on %1 among:%2").arg(port).arg(describe_sockets())));
	/*
	 * Linux reports a listener shut down from outside to poll() as the
	 * network going; macOS refuses to shut down a listening socket at all
	 * (ENOTCONN), so there is nothing here to stand in for it with.
	 */
	if (::shutdown(fd, SHUT_RDWR) != 0 && errno == ENOTCONN)
		QSKIP("this system cannot shut a listening socket down, which is how the network going is played");
	QTRY_VERIFY(!m_server->listening());
	QVERIFY(m_server->running());

	/* The port taken while it is free, so listening again fails. */
	QTcpServer blocker;
	QVERIFY(blocker.listen(QHostAddress(QStringLiteral("127.0.0.1")), quint16(port)));

	const double before = cpu_seconds();
	QTest::qWait(3000);
	const double spent = cpu_seconds() - before;
	QVERIFY2(spent < 0.3, qPrintable(QStringLiteral("%1 s of CPU in 3 s without a listener").arg(spent)));
	QVERIFY(!m_server->listening());

	blocker.close();
	QTRY_VERIFY_WITH_TIMEOUT(m_server->listening(), 5000);

	QTcpSocket probe;
	probe.connectToHost(QHostAddress(QStringLiteral("127.0.0.1")), quint16(port));
	QVERIFY(probe.waitForConnected(3000));
	QTRY_VERIFY(probe.bytesAvailable() >= 8 || probe.waitForReadyRead(100));
	QVERIFY(probe.readAll().startsWith("SSH-2.0-"));
}

/*
 * --sessions (project.md sec 5.6, holder 2026-11-18): the helper's two
 * commands run, word for word, and every other exec is refused as before.
 * The helper here is a stand-in script, so what is shown is beersshd's
 * half: the words it passes, both directions of bytes, the client's EOF
 * reaching the helper, and the helper's exit status reaching the client.
 */
void sshd_test::with_sessions_on_it_runs_the_helper_and_nothing_else() {
	if (QStandardPaths::findExecutable(QStringLiteral("ssh")).isEmpty()) QSKIP("no ssh client");
	const QString helper = m_config + QStringLiteral("/beerssh-session");
	QVERIFY(write_file(helper, "#!/bin/sh\n"
	                           "case \"$1 $2\" in\n"
	                           "'version ') echo 'beerssh-session 1' ;;\n"
	                           "'attach fail') echo 'it went wrong' >&2; exit 7 ;;\n"
	                           "attach*) echo \"attached $2\"; cat; echo 'stdin ended' ;;\n"
	                           "*) exit 99 ;;\n"
	                           "esac\n"));
	QVERIFY(QFile::setPermissions(helper, QFileDevice::ReadOwner | QFileDevice::WriteOwner
	                                      | QFileDevice::ExeOwner));
	if (!start_server(30, QFile::encodeName(helper))) QSKIP("the OpenSSH client is not installed");

	QStringList args = client_options(m_config + QStringLiteral("/client"));
	args << QStringLiteral("-p") << QString::number(m_server->port()) << QStringLiteral("127.0.0.1");
	const auto run = [&](const QString &command, const QByteArray &input, QByteArray *output) {
		return client(QStringLiteral("ssh"), QStringList(args) << command, input, output);
	};

	QByteArray output;
	QCOMPARE(run(QStringLiteral("beerssh-session version"), QByteArray(), &output), 0);
	QCOMPARE(output, QByteArray("beerssh-session 1\n"));

	/* Through, and back, and the EOF arrives: cat ends only on it. */
	QCOMPARE(run(QStringLiteral("beerssh-session attach t1"), "hello\n", &output), 0);
	QCOMPARE(output, QByteArray("attached t1\nhello\nstdin ended\n"));

	/* Larger than any one buffer on the way, in both directions. */
	QByteArray big;
	for (int i = 0; i < 40000; ++i) big += QByteArray::number(i) + '\n';
	QCOMPARE(run(QStringLiteral("beerssh-session attach t2"), big, &output), 0);
	QCOMPARE(output, QByteArray("attached t2\n") + big + "stdin ended\n");

	/* Its status and its stderr, as ssh(1) reports a command's. */
	QCOMPARE(run(QStringLiteral("beerssh-session attach fail"), QByteArray(), &output), 7);
	QVERIFY2(output.contains("it went wrong"), output.constData());

	/* Anything else: another program, a shell's syntax, a name with a path in it. */
	const QStringList refused = {
		QStringLiteral("touch ran-a-command"),
		QStringLiteral("beerssh-session version; touch ran-a-command"),
		QStringLiteral("beerssh-session attach ../x"),
		QStringLiteral("beerssh-session attach"),
		QStringLiteral("beerssh-session  version"),
		QStringLiteral("/bin/sh -c beerssh-session"),
	};
	for (const QString &command : refused) {
		QVERIFY2(run(command, QByteArray(), &output) != 0, qPrintable(command));
		QVERIFY2(output.contains("request failed"), qPrintable(command + QStringLiteral(": ") + output));
	}
	QVERIFY(!QFile::exists(m_root + QStringLiteral("/ran-a-command")));

	/* And SFTP as before, with sessions on. */
	QCOMPARE(client(QStringLiteral("sftp"), client_options(m_config + QStringLiteral("/client"))
	                        << QStringLiteral("-b") << QStringLiteral("-") << QStringLiteral("-P")
	                        << QString::number(m_server->port()) << QStringLiteral("127.0.0.1"),
	                "get hello.txt " + QFile::encodeName(m_outside) + "/fetched.txt\n", &output),
	         0);
	QCOMPARE(read_file(m_outside + QStringLiteral("/fetched.txt")), QByteArray("hello\n"));

	/*
	 * Two channels of one login at once, as BeerSSH's probe, attach and file
	 * panel are: an attach held open while a second command runs beside it,
	 * over one connection that OpenSSH's ControlMaster shares between them.
	 */
	const QString control = m_dir->filePath(QStringLiteral("m"));
	if (control.size() > 90) QSKIP("the temporary directory is too deep for a control socket");
	QStringList shared = client_options(m_config + QStringLiteral("/client"));
	shared << QStringLiteral("-S") << control << QStringLiteral("-p") << QString::number(m_server->port());
	QProcess master;
	master.start(QStringLiteral("ssh"), QStringList(shared) << QStringLiteral("-M") << QStringLiteral("-N")
	                                                        << QStringLiteral("127.0.0.1"));
	QVERIFY(master.waitForStarted(5000));
	struct stop_t {
		QProcess &process;
		~stop_t() {
			process.kill();
			process.waitForFinished(5000);
		}
	} stop_master{ master };
	QTRY_VERIFY_WITH_TIMEOUT(QFile::exists(control), 10000);

	QProcess attach;
	attach.setProcessChannelMode(QProcess::MergedChannels);
	attach.start(QStringLiteral("ssh"), QStringList(shared) << QStringLiteral("127.0.0.1")
	                                                        << QStringLiteral("beerssh-session attach m"));
	QVERIFY(attach.waitForStarted(5000));
	struct stop_attach_t {
		QProcess &process;
		~stop_attach_t() {
			process.kill();
			process.waitForFinished(5000);
		}
	} stop_attach{ attach };
	attach.write("one\n");
	QByteArray seen;
	QTRY_VERIFY_WITH_TIMEOUT((seen += attach.readAll()).contains("one\n"), 10000);

	QCOMPARE(client(QStringLiteral("ssh"), QStringList(shared) << QStringLiteral("127.0.0.1")
	                                                           << QStringLiteral("beerssh-session version"),
	                QByteArray(), &output),
	         0);
	QCOMPARE(output, QByteArray("beerssh-session 1\n"));

	attach.write("two\n");
	attach.closeWriteChannel();
	QVERIFY(attach.waitForFinished(10000));
	seen += attach.readAll();
	QCOMPARE(seen, QByteArray("attached m\none\ntwo\nstdin ended\n"));
	QCOMPARE(attach.exitCode(), 0);
}

/*
 * The whole of it: BeerSSH's own client, a session kept by the real
 * helper behind beersshd, a dropped connection, and the same shell found
 * on the next. The probe and the attach are two channels of one login,
 * which beersshd without sessions never allowed.
 */
/*
 * BeerSSH's Pair Over Fuzznet asked of a phone's beersshd (sec 5.6): the
 * one command, answered by whoever keeps the host -- here a thread of the
 * test's, as the keeper answers from its own -- with the image as the
 * desktop's beersshd prints it, or why and a failing status.
 */
void sshd_test::a_login_pairs_a_device_where_the_host_can() {
	if (QStandardPaths::findExecutable(QStringLiteral("ssh")).isEmpty()) QSKIP("no ssh client");
	const QString helper = m_config + QStringLiteral("/beerssh-session");
	QVERIFY(write_file(helper, "#!/bin/sh\nexit 99\n"));
	QVERIFY(QFile::setPermissions(helper, QFileDevice::ReadOwner | QFileDevice::WriteOwner
	                                      | QFileDevice::ExeOwner));
	std::atomic<int> asked{ 0 };
	m_pair_device = [&asked](bssh_sshd_config_t::pair_done_t done) {
		const int which = ++asked;
		std::thread([which, done] {
			std::this_thread::sleep_for(std::chrono::milliseconds(300));
			if (which == 1) done("FZD1:test-image", QString());
			else done(QByteArray(), QStringLiteral("no fuzznet store here"));
		}).detach();
	};
	if (!start_server(30, QFile::encodeName(helper))) QSKIP("the OpenSSH client is not installed");

	QStringList args = client_options(m_config + QStringLiteral("/client"));
	args << QStringLiteral("-p") << QString::number(m_server->port()) << QStringLiteral("127.0.0.1");
	QByteArray output;
	QCOMPARE(client(QStringLiteral("ssh"), QStringList(args) << QStringLiteral("beersshd --fuzznet-pair"),
	                QByteArray(), &output), 0);
	QCOMPARE(output, QByteArray("FZD1:test-image\n"));

	QCOMPARE(client(QStringLiteral("ssh"), QStringList(args) << QStringLiteral("beersshd --fuzznet-pair"),
	                QByteArray(), &output), 1);
	QVERIFY2(output.contains("no fuzznet store here"), output.constData());

	/* The command exactly, and nothing else of beersshd's. */
	QVERIFY(client(QStringLiteral("ssh"), QStringList(args) << QStringLiteral("beersshd --fuzznet-pair --x"),
	               QByteArray(), &output) != 0);
	QVERIFY2(output.contains("request failed"), output.constData());
	QCOMPARE(asked.load(), 2);
}

/*
 * adb's install, asked of a phone's beersshd (sec 19.8): an APK in the
 * folder, handed to whatever installs -- here a thread of the test's, as
 * Android's installer answers from its own -- and the answer printed, or
 * why with a failing status. Nothing outside the folder, and nothing
 * with the reading tools switched off.
 */
void sshd_test::a_login_installs_an_apk_from_the_folder() {
	if (QStandardPaths::findExecutable(QStringLiteral("ssh")).isEmpty()) QSKIP("no ssh client");
	QVERIFY(QDir().mkpath(m_root + QStringLiteral("/Download")));
	QVERIFY(write_file(m_root + QStringLiteral("/Download/app.apk"), "PK\x03\x04"));
	QVERIFY(write_file(m_root + QStringLiteral("/Download/app.txt"), "PK\x03\x04"));
	QVERIFY(write_file(m_outside + QStringLiteral("/other.apk"), "PK\x03\x04"));
	QVERIFY(QFile::link(m_outside + QStringLiteral("/other.apk"), m_root + QStringLiteral("/Download/link.apk")));

	QString apk;
	QVERIFY(bssh_install_request("install Download/app.apk", m_root, &apk));
	QCOMPARE(apk, QFileInfo(m_root + QStringLiteral("/Download/app.apk")).canonicalFilePath());
	QVERIFY(bssh_install_request("install /Download/app.apk", m_root, &apk));
	for (const char *refused : { "install Download/missing.apk", "install ../outside/other.apk",
	                             "install escape/other.apk", "install Download/link.apk",
	                             "install Download/app.txt", "install Download", "install /.apk",
	                             "install Download/app.apk x", "install  Download/app.apk",
	                             "install Download/a;b.apk", "pm install Download/app.apk", "install" }) {
		apk.clear();
		QVERIFY2(!bssh_install_request(QByteArray(refused), m_root, &apk), refused);
		QVERIFY(apk.isEmpty());
	}

	QStringList asked;
	std::mutex asked_lock;
	m_device_tools = true;
	m_install_package = [&asked, &asked_lock](const QString &path, bssh_sshd_config_t::install_done_t done) {
		int which = 0;
		{
			std::lock_guard<std::mutex> held(asked_lock);
			asked.append(path);
			which = int(asked.size());
		}
		std::thread([which, done] {
			std::this_thread::sleep_for(std::chrono::milliseconds(300));
			if (which == 1) done(true, QStringLiteral("installed se.example.app"));
			else done(false, QStringLiteral("INSTALL_FAILED_UPDATE_INCOMPATIBLE"));
		}).detach();
	};
	if (!start_server()) QSKIP("the OpenSSH client is not installed");

	QStringList args = client_options(m_config + QStringLiteral("/client"));
	args << QStringLiteral("-p") << QString::number(m_server->port()) << QStringLiteral("127.0.0.1");
	QByteArray output;
	QCOMPARE(client(QStringLiteral("ssh"), QStringList(args) << QStringLiteral("install Download/app.apk"),
	                QByteArray(), &output), 0);
	QCOMPARE(output, QByteArray("installed se.example.app\n"));
	QCOMPARE(client(QStringLiteral("ssh"), QStringList(args) << QStringLiteral("install /Download/app.apk"),
	                QByteArray(), &output), 1);
	QVERIFY2(output.contains("INSTALL_FAILED_UPDATE_INCOMPATIBLE"), output.constData());
	QVERIFY(client(QStringLiteral("ssh"), QStringList(args) << QStringLiteral("install Download/link.apk"),
	               QByteArray(), &output) != 0);
	{
		std::lock_guard<std::mutex> held(asked_lock);
		const QString app = QFileInfo(m_root + QStringLiteral("/Download/app.apk")).canonicalFilePath();
		QCOMPARE(asked, QStringList({ app, app }));
	}

	/*
	 * Switched off, as the reading tools are -- with kept sessions on, so
	 * that commands are answered at all and the switch is what refuses.
	 */
	m_server->stop();
	m_device_tools = false;
	for (const char *name : { "/client", "/client.pub", "/authorized_keys" })
		QVERIFY(QFile::remove(m_config + QLatin1String(name)));
	const QString helper = m_config + QStringLiteral("/beerssh-session");
	QVERIFY(write_file(helper, "#!/bin/sh\nexit 99\n"));
	QVERIFY(QFile::setPermissions(helper, QFileDevice::ReadOwner | QFileDevice::WriteOwner
	                                      | QFileDevice::ExeOwner));
	QVERIFY(start_server(30, QFile::encodeName(helper)));
	args = client_options(m_config + QStringLiteral("/client"));
	args << QStringLiteral("-p") << QString::number(m_server->port()) << QStringLiteral("127.0.0.1");
	QVERIFY(client(QStringLiteral("ssh"), QStringList(args) << QStringLiteral("install Download/app.apk"),
	               QByteArray(), &output) != 0);
	std::lock_guard<std::mutex> held(asked_lock);
	QCOMPARE(asked.size(), 2);
}

namespace {

/*
 * A stand-in for adbd on the loopback: each connection's bytes sent back,
 * until the stop flag; a poll with a timeout bounds every wait.
 */
struct echo_server_t {
	int fd = -1;
	int port = 0;
	std::atomic<bool> stop{false};
	std::atomic<int> accepted{0};
	std::thread thread;

	bool start() {
		fd = ::socket(AF_INET, SOCK_STREAM, 0);   /* macOS has no SOCK_CLOEXEC */
		if (fd < 0) return false;
		struct sockaddr_in at;
		std::memset(&at, 0, sizeof at);
		at.sin_family = AF_INET;
		at.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		socklen_t length = sizeof at;
		if (::bind(fd, reinterpret_cast<struct sockaddr *>(&at), sizeof at) != 0 || ::listen(fd, 4) != 0
		    || ::getsockname(fd, reinterpret_cast<struct sockaddr *>(&at), &length) != 0)
			return false;
		port = ntohs(at.sin_port);
		thread = std::thread([this] {
			while (!stop) {
				struct pollfd ready = { fd, POLLIN, 0 };
				if (::poll(&ready, 1, 100) <= 0) continue;
				const int peer = ::accept(fd, nullptr, nullptr);
				if (peer < 0) continue;
				++accepted;
				char buffer[4096];
				for (int idle = 0; !stop && idle < 100;) {
					struct pollfd in = { peer, POLLIN, 0 };
					if (::poll(&in, 1, 100) <= 0) {
						++idle;
						continue;
					}
					const ssize_t got = ::read(peer, buffer, sizeof buffer);
					if (got <= 0) break;
					if (::write(peer, buffer, size_t(got)) != got) break;
				}
				::close(peer);
			}
		});
		return true;
	}
	~echo_server_t() {
		stop = true;
		if (thread.joinable()) thread.join();
		if (fd >= 0) ::close(fd);
	}
};

}

void sshd_test::a_login_tunnels_to_adb_and_nowhere_else() {
	/*
	 * A computer's adb through beersshd (sec 19.8): `ssh -W adb:5555`, as
	 * `ssh -L 5555:adb:5555` opens it, reaches the port adbd listens on --
	 * here an echo server standing in -- and so does its pairing name and
	 * the loopback at those ports. Any other place is refused: the login
	 * reaches adb and nothing else on the phone or beyond it. Off with
	 * the device tools, as everything of adb's is.
	 */
	echo_server_t adbd;
	QVERIFY(adbd.start());
	echo_server_t elsewhere;
	QVERIFY(elsewhere.start());
	const int connect_port = adbd.port;
	m_device_tools = true;
	m_adb_port = [connect_port](bool pairing) { return pairing ? -1 : connect_port; };
	if (!start_server()) QSKIP("the OpenSSH client is not installed");

	/* The log names the port, which tells discovery from the fallback. */
	QMutex log_lock;
	QStringList log;
	const QMetaObject::Connection logging = connect(m_server.get(), &bssh_sshd::logged, this, [&log_lock, &log](const QString &line) {
		QMutexLocker locked(&log_lock);
		log << line;
	}, Qt::DirectConnection);

	QStringList args = client_options(m_config + QStringLiteral("/client"));
	args << QStringLiteral("-p") << QString::number(m_server->port());
	const auto through = [this, &args](const QString &to, QByteArray *output) {
		return client(QStringLiteral("ssh"), QStringList(args) << QStringLiteral("-W") << to
		                                                       << QStringLiteral("127.0.0.1"),
		              QByteArray("hello adbd\n"), output);
	};
	QByteArray output;
	QCOMPARE(through(QStringLiteral("adb:5555"), &output), 0);
	QCOMPARE(output, QByteArray("hello adbd\n"));
	QCOMPARE(through(QStringLiteral("127.0.0.1:%1").arg(connect_port), &output), 0);
	QCOMPARE(output, QByteArray("hello adbd\n"));
	QCOMPARE(adbd.accepted.load(), 2);
	{
		QMutexLocker locked(&log_lock);
		/* Opened at the port, and closed with what it carried: "hello adbd\n" each way. */
		const QString opened = QStringLiteral(": a tunnel to adb opened at port %1").arg(connect_port);
		const QString closed = QStringLiteral(": the tunnel to adb closed, 11 bytes sent and 11 received");
		for (const QString &wanted : { opened, closed })
			QVERIFY2(std::any_of(log.cbegin(), log.cend(),
			                     [&wanted](const QString &line) { return line.endsWith(wanted); }),
			         qPrintable(log.join(QLatin1Char('\n'))));
	}
	disconnect(logging);

	for (const QString &refused : { QStringLiteral("adb-pair:5555"),
	                                QStringLiteral("127.0.0.1:%1").arg(elsewhere.port),
	                                QStringLiteral("localhost:%1").arg(elsewhere.port),
	                                QStringLiteral("example.com:22"),
	                                QStringLiteral("10.0.0.1:%1").arg(connect_port) }) {
		output.clear();
		QVERIFY2(through(refused, &output) != 0, qPrintable(refused));
		QVERIFY2(!output.contains("hello adbd"), qPrintable(refused));
	}
	QCOMPARE(elsewhere.accepted.load(), 0);
	QCOMPARE(adbd.accepted.load(), 2);

	/* Switched off, nothing at all. */
	m_server->stop();
	m_device_tools = false;
	for (const char *name : { "/client", "/client.pub", "/authorized_keys" })
		QVERIFY(QFile::remove(m_config + QLatin1String(name)));
	QVERIFY(start_server());
	args = client_options(m_config + QStringLiteral("/client"));
	args << QStringLiteral("-p") << QString::number(m_server->port());
	QVERIFY(through(QStringLiteral("adb:5555"), &output) != 0);
	QCOMPARE(adbd.accepted.load(), 2);
}

void sshd_test::a_kept_session_comes_back_through_beersshd() {
	const QByteArray helper = qgetenv("BSSH_TEST_SESSION_BIN");
	if (helper.isEmpty() || !QFileInfo(QFile::decodeName(helper)).isExecutable())
		QSKIP("no beerssh-session: make test builds it on Linux");

	/* Its sessions, and the shell they run, kept to this test. */
	const QString runtime = m_dir->filePath(QStringLiteral("runtime"));
	QVERIFY(QDir().mkpath(runtime));
	QVERIFY(QFile::setPermissions(runtime, QFileDevice::ReadOwner | QFileDevice::WriteOwner
	                                       | QFileDevice::ExeOwner));
	struct environment_t {
		QByteArray runtime = qgetenv("XDG_RUNTIME_DIR");
		QByteArray shell = qgetenv("SHELL");
		~environment_t() {
			qputenv("XDG_RUNTIME_DIR", runtime);
			qputenv("SHELL", shell);
		}
	} restore;
	qputenv("XDG_RUNTIME_DIR", QFile::encodeName(runtime));
	qputenv("SHELL", "/bin/sh");

	if (!start_server(30, QFile::encodeName(QFileInfo(QFile::decodeName(helper)).absoluteFilePath())))
		QSKIP("the OpenSSH client is not installed");

	bssh_profile_t profile;
	profile.name = QStringLiteral("kept");
	profile.host = QStringLiteral("127.0.0.1");
	profile.port = m_server->port();
	profile.user = QStringLiteral("anyone");
	profile.identity_file = m_config + QStringLiteral("/client");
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
	const auto type = [&session](const QString &text) {
		session.emulator()->send_paste(text);
		session.emulator()->send_char(U'\r', 0);
	};
	struct hang_up_t {
		bssh_session &session;
		~hang_up_t() {
			session.disconnect_from_host();
			QTest::qWait(300);
		}
	} hang_up{ session };

	session.connect_to_host();

	QRegularExpressionMatch first;
	for (int tries = 0; tries < 10 && !first.hasMatch(); ++tries) {
		type(QStringLiteral("KEPT=$$; echo \"kept\"\"=$KEPT.\""));
		first = shows(QRegularExpression(QStringLiteral("kept=(\\d+)\\.")), 2000);
	}
	QVERIFY2(first.hasMatch(), qPrintable(session.emulator()->screen().to_text()));
	const QString shell = first.captured(1);

	type(QStringLiteral("(sleep 2; echo \"while\"\"-away:$KEPT.\") &"));
	QTest::qWait(300);
	session.reconnect();

	QVERIFY2(shows(QRegularExpression(QStringLiteral("while-away:") + shell + QStringLiteral("\\.")), 10000)
	                 .hasMatch(),
	         qPrintable(session.emulator()->screen().to_text()));
	type(QStringLiteral("echo \"sa\"\"me:$$.\""));
	QVERIFY2(shows(QRegularExpression(QStringLiteral("same:") + shell + QStringLiteral("\\.")), 8000)
	                 .hasMatch(),
	         qPrintable(session.emulator()->screen().to_text()));

	/* Closed by the user: the session ends, and nothing stays behind. */
	session.disconnect_from_host();
	const QDir sockets(runtime + QStringLiteral("/beerssh-session"));
	QTRY_VERIFY_WITH_TIMEOUT(sockets.entryList(QDir::AllEntries | QDir::NoDotAndDotDot | QDir::System).isEmpty(),
	                         5000);
}

/*
 * sec 19.8: logcat, dumpsys and getprop for a login, and nothing else --
 * no shell, no other program, nothing of theirs that writes.
 */
void sshd_test::only_androids_reading_tools_are_run() {
	QByteArray program;
	QList<QByteArray> arguments;
	const auto takes = [&](const char *command) {
		program.clear();
		arguments.clear();
		return bssh_device_tool(QByteArray(command), &program, &arguments);
	};

	QVERIFY(takes("logcat -d"));
	QCOMPARE(program, QByteArray("/system/bin/logcat"));
	QCOMPARE(arguments, QList<QByteArray>({ "logcat", "-d" }));
	QVERIFY(takes("logcat -d -b all -v threadtime -t 200 BsshService:V *:S"));
	QVERIFY(takes("logcat -T 50 -b events"));
	QVERIFY(takes("dumpsys activity processes"));
	QCOMPARE(program, QByteArray("/system/bin/dumpsys"));
	QVERIFY(takes("dumpsys package se.vibes.beerssh"));
	QVERIFY(takes("getprop"));
	QVERIFY(takes("getprop ro.build.version.sdk"));

	/* What writes, or reaches anything else. */
	for (const char *refused : { "logcat -c", "logcat -f /sdcard/x", "logcat -G 16M", "logcat -P 1000",
	                             "logcat -b nonsense", "logcat -t lots", "logcat -d;sh", "logcat -d `id`",
	                             "logcat  -d", "dumpsys $(id)", "dumpsys a;b", "dumpsys 'x'",
	                             "getprop a b", "getprop a;b", "sh -c id", "/system/bin/logcat -d",
	                             "beerssh-session version", "", "logcat -b" }) {
		QVERIFY2(!takes(refused), refused);
		QVERIFY(program.isEmpty() && arguments.isEmpty());
	}
}

namespace {

/* A port nothing listens on just now, for a server that cannot be given 0. */
int free_port() {
	const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
	struct sockaddr_in address;
	std::memset(&address, 0, sizeof address);
	address.sin_family = AF_INET;
	address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	socklen_t length = sizeof address;
	int port = 0;
	if (::bind(fd, reinterpret_cast<sockaddr *>(&address), sizeof address) == 0
	    && ::getsockname(fd, reinterpret_cast<sockaddr *>(&address), &length) == 0)
		port = ntohs(address.sin_port);
	::close(fd);
	return port;
}

/*
 * OpenSSH's sshd, to stand in for home; empty where there is none, and off
 * Linux. Home is stopped through its process tree and dies with this one by
 * PR_SET_PDEATHSIG, and on macOS (GitHub's runner, 2026-12-23) neither held:
 * a stopped home's session went on holding the forwarded port, and a
 * connection straight after the start was refused.
 */
QString openssh_server() {
#ifdef __linux__
	return QStandardPaths::findExecutable(QStringLiteral("sshd"),
	                                      {QStringLiteral("/usr/sbin"), QStringLiteral("/usr/bin")});
#else
	return QString();
#endif
}

QString user_name() {
	const struct passwd *entry = ::getpwuid(::getuid());
	return entry ? QString::fromLocal8Bit(entry->pw_name) : QString();
}

} /* namespace */

/*
 * OpenSSH's sshd as this user, standing in for the server at home: it can
 * log in only this user, which is all the link needs. It dies with this
 * process on Linux, so a test that crashes leaves no server behind.
 */
bool sshd_test::start_home(int port, const QString &host_key) {
	const QString config = m_config + QStringLiteral("/home_config");
	const QByteArray text = "Port " + QByteArray::number(port) + "\n"
	        "ListenAddress 127.0.0.1\n"
	        "HostKey " + QFile::encodeName(host_key) + "\n"
	        "AuthorizedKeysFile " + QFile::encodeName(m_config + QStringLiteral("/home_authorized_keys")) + "\n"
	        "PidFile none\n"
	        "StrictModes no\n"
	        "UsePAM no\n"
	        "PasswordAuthentication no\n"
	        "KbdInteractiveAuthentication no\n";
	if (!write_file(config, text)) return false;

	m_home = std::make_unique<QProcess>();
	m_home->setProcessChannelMode(QProcess::MergedChannels);
#ifdef __linux__
	m_home->setChildProcessModifier([] { ::prctl(PR_SET_PDEATHSIG, SIGTERM); });
#endif
	m_home->start(openssh_server(), {QStringLiteral("-D"), QStringLiteral("-e"),
	                                 QStringLiteral("-f"), config});
	if (!m_home->waitForStarted(5000)) return false;
	/* Up once it takes a connection; gone at once where it cannot run as this user. */
	for (int i = 0; i < 50; ++i) {
		if (m_home->state() != QProcess::Running) {
			qWarning("home's sshd ended: %s", m_home->readAll().constData());
			return false;
		}
		QTcpSocket probe;
		probe.connectToHost(QStringLiteral("127.0.0.1"), quint16(port));
		if (probe.waitForConnected(100)) return true;
		QTest::qWait(100);
	}
	return false;
}

/* Home goes: its listener and every login it holds, as a restart would. */
void sshd_test::stop_home() {
	if (!m_home) return;
	const QString pid = QString::number(m_home->processId());
	QProcess::execute(QStringLiteral("pkill"), {QStringLiteral("-TERM"), QStringLiteral("-P"), pid});
	m_home->terminate();
	if (!m_home->waitForFinished(5000)) {
		m_home->kill();
		m_home->waitForFinished(5000);
	}
	m_home.reset();
}

/* hello.txt fetched through home's port, as a client at home would. */
bool sshd_test::reverse_get(int port, QByteArray *got) {
	const QString back = m_dir->filePath(QStringLiteral("back.txt"));
	QFile::remove(back);
	QStringList args = client_options(m_config + QStringLiteral("/client"));
	args << QStringLiteral("-b") << QStringLiteral("-") << QStringLiteral("-P")
	     << QString::number(port) << QStringLiteral("127.0.0.1");
	if (client(QStringLiteral("sftp"), args, "get hello.txt " + QFile::encodeName(back) + "\n") != 0)
		return false;
	*got = read_file(back);
	return true;
}

void sshd_test::a_reverse_link_serves_home_and_dials_again() {
	if (openssh_server().isEmpty()) QSKIP("no OpenSSH sshd to be home, or not Linux, where home is driven");
	if (!start_server()) QSKIP("the OpenSSH client is not installed");
	const QString home_key = m_config + QStringLiteral("/home_host");
	QCOMPARE(client(QStringLiteral("ssh-keygen"), {QStringLiteral("-q"), QStringLiteral("-t"),
	         QStringLiteral("ed25519"), QStringLiteral("-N"), QString(), QStringLiteral("-f"), home_key}), 0);

	bssh_sshd_reverse_config_t config;
	config.host = "127.0.0.1";
	config.port = free_port();
	config.user = user_name().toUtf8();
	config.key_path = m_config + QStringLiteral("/reverse_key");
	config.known_hosts_path = m_config + QStringLiteral("/reverse_known");
	config.listen_port = free_port();
	QVERIFY(config.port > 0 && config.listen_port > 0 && config.port != config.listen_port);

	/* Home takes this end's key only as the line says: listening on one port, nothing else. */
	QString error;
	const QString line = bssh_sshd_reverse::authorized_line_for(config.key_path, config.listen_port, &error);
	QVERIFY2(!line.isEmpty(), qPrintable(error));
	QVERIFY(line.startsWith(QStringLiteral("restrict,port-forwarding,permitlisten=\"localhost:%1\","
	                                       "permitopen=\"127.0.0.1:1\",command=\"/bin/false\" ssh-ed25519 ")
	                                .arg(config.listen_port)));
	QVERIFY(write_file(m_config + QStringLiteral("/home_authorized_keys"), line.toUtf8() + "\n"));
	if (!start_home(config.port, home_key)) QSKIP("OpenSSH's sshd would not run as this user here");

	/*
	 * And home says so: with this end's key, a connection opened from home
	 * to home's own sshd is refused. Without permitopen it answered, since
	 * port-forwarding after restrict allows both directions.
	 */
	QByteArray opened;
	QStringList open_args = client_options(config.key_path);
	open_args << QStringLiteral("-p") << QString::number(config.port) << QStringLiteral("-W")
	          << QStringLiteral("127.0.0.1:%1").arg(config.port)
	          << QStringLiteral("%1@127.0.0.1").arg(user_name());
	client(QStringLiteral("ssh"), open_args, QByteArray(), &opened);
	QVERIFY2(!opened.contains("SSH-2.0-"), opened.constData());
	QVERIFY2(opened.contains("prohibited") || opened.contains("forwarding failed"), opened.constData());

	bssh_sshd_reverse link;
	QStringList log;
	QMutex log_mutex;
	connect(&link, &bssh_sshd_reverse::logged, &link, [&](const QString &text) {
		QMutexLocker lock(&log_mutex);
		log << text;
	}, Qt::DirectConnection);
	QVERIFY2(link.start(config, m_server.get(), &error), qPrintable(error));
	QTRY_VERIFY_WITH_TIMEOUT(link.up(), 15000);
	QVERIFY(read_file(config.known_hosts_path).contains("ssh-ed25519"));

	QByteArray got;
	QVERIFY(reverse_get(config.listen_port, &got));
	QCOMPARE(got, QByteArray("hello\n"));

	/* Home restarts: the link notices, dials again, and serves again. */
	stop_home();
	QTRY_VERIFY_WITH_TIMEOUT(!link.up(), 10000);
	QVERIFY(start_home(config.port, home_key));
	QTRY_VERIFY_WITH_TIMEOUT(link.up(), 20000);
	QVERIFY(reverse_get(config.listen_port, &got));
	QCOMPARE(got, QByteArray("hello\n"));

	/*
	 * The network changed under a link that is up: dropped and dialled
	 * again at once, with no wait, and home serves through it again.
	 */
	const auto ups = [&] {
		QMutexLocker lock(&log_mutex);
		return log.filter(QStringLiteral("Reverse link up")).size();
	};
	QCOMPARE(ups(), 2);
	QElapsedTimer redialled;
	redialled.start();
	link.redial();
	QTRY_VERIFY_WITH_TIMEOUT(ups() == 3 && link.up(), 10000);
	QVERIFY2(redialled.elapsed() < 2000, qPrintable(QString::number(redialled.elapsed())));
	QVERIFY(reverse_get(config.listen_port, &got));
	QCOMPARE(got, QByteArray("hello\n"));

	link.stop();
	QVERIFY(!link.up());
	QMutexLocker lock(&log_mutex);
	QVERIFY2(log.filter(QStringLiteral("again now, over the new network")).size() == 1, qPrintable(log.join(u'\n')));
}

/* Descriptors this process holds now; -1 where that cannot be counted. */
static int open_descriptors() {
	const QDir fds(QStringLiteral("/proc/self/fd"));
	return fds.exists() ? int(fds.entryList(QDir::NoDotAndDotDot | QDir::AllEntries | QDir::System).size()) : -1;
}

/*
 * A link home refuses, dialling again and again as it does before the key
 * line is put there, leaves no descriptor behind: libssh does not close a
 * socket handed to it, and each refusal lost one.
 */
void sshd_test::a_refused_link_leaves_no_descriptor_behind() {
	if (openssh_server().isEmpty()) QSKIP("no OpenSSH sshd to be home, or not Linux, where home is driven");
	if (open_descriptors() < 0) QSKIP("no /proc/self/fd to count descriptors in");
	if (!start_server()) QSKIP("the OpenSSH client is not installed");
	const QString home_key = m_config + QStringLiteral("/home_host");
	QCOMPARE(client(QStringLiteral("ssh-keygen"), {QStringLiteral("-q"), QStringLiteral("-t"),
	         QStringLiteral("ed25519"), QStringLiteral("-N"), QString(), QStringLiteral("-f"), home_key}), 0);
	bssh_sshd_reverse_config_t config;
	config.host = "127.0.0.1";
	config.port = free_port();
	config.user = user_name().toUtf8();
	config.key_path = m_config + QStringLiteral("/reverse_key");
	config.known_hosts_path = m_config + QStringLiteral("/reverse_known");
	config.listen_port = free_port();
	/* Home knows no key of this end's. */
	QVERIFY(write_file(m_config + QStringLiteral("/home_authorized_keys"), QByteArray()));
	if (!start_home(config.port, home_key)) QSKIP("OpenSSH's sshd would not run as this user here");

	const int before = open_descriptors();
	bssh_sshd_reverse link;
	std::atomic<int> refused{0};
	connect(&link, &bssh_sshd_reverse::logged, &link, [&](const QString &text) {
		if (text.contains(QStringLiteral("refused this key"))) ++refused;
	}, Qt::DirectConnection);
	QString error;
	QVERIFY2(link.start(config, m_server.get(), &error), qPrintable(error));
	/* The first refusal, then one after 2 s and one after 4 more. */
	QTRY_VERIFY_WITH_TIMEOUT(refused.load() >= 3, 20000);
	link.stop();
	QCOMPARE(open_descriptors(), before);
}

void sshd_test::a_reverse_link_refuses_home_with_another_key() {
	if (openssh_server().isEmpty()) QSKIP("no OpenSSH sshd to be home, or not Linux, where home is driven");
	if (!start_server()) QSKIP("the OpenSSH client is not installed");
	const QString first = m_config + QStringLiteral("/home_host");
	const QString other = m_config + QStringLiteral("/home_other");
	for (const QString &key : {first, other}) {
		QCOMPARE(client(QStringLiteral("ssh-keygen"), {QStringLiteral("-q"), QStringLiteral("-t"),
		         QStringLiteral("ed25519"), QStringLiteral("-N"), QString(), QStringLiteral("-f"), key}), 0);
	}

	bssh_sshd_reverse_config_t config;
	config.host = "127.0.0.1";
	config.port = free_port();
	config.user = user_name().toUtf8();
	config.key_path = m_config + QStringLiteral("/reverse_key");
	config.known_hosts_path = m_config + QStringLiteral("/reverse_known");
	config.listen_port = free_port();
	QString error;
	const QString line = bssh_sshd_reverse::authorized_line_for(config.key_path, config.listen_port, &error);
	QVERIFY(write_file(m_config + QStringLiteral("/home_authorized_keys"), line.toUtf8() + "\n"));
	if (!start_home(config.port, first)) QSKIP("OpenSSH's sshd would not run as this user here");

	bssh_sshd_reverse link;
	std::atomic<int> refused{0};
	connect(&link, &bssh_sshd_reverse::logged, &link, [&](const QString &text) {
		if (text.contains(QStringLiteral("not the one kept"))) ++refused;
	}, Qt::DirectConnection);
	QVERIFY2(link.start(config, m_server.get(), &error), qPrintable(error));
	QTRY_VERIFY_WITH_TIMEOUT(link.up(), 15000);

	/* Somebody else answers at home's address: no login is tried, and no port opened. */
	stop_home();
	QTRY_VERIFY_WITH_TIMEOUT(!link.up(), 10000);
	QVERIFY(start_home(config.port, other));
	QTRY_VERIFY_WITH_TIMEOUT(refused.load() >= 1, 15000);
	QVERIFY(!link.up());
	QTcpSocket probe;
	probe.connectToHost(QStringLiteral("127.0.0.1"), quint16(config.listen_port));
	QVERIFY(!probe.waitForConnected(500));
	link.stop();
}
