#include "model/session_helper.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QRegularExpression>
#include <QStandardPaths>
#include <QStringList>
#include <QSysInfo>

namespace {

const char BSSH_HELPER_NAME[] = "beerssh-session";
const char BSSH_HELPER_MARK[] = "bssh-helper";

QString &test_directory() {
	static QString directory;
	return directory;
}

/* One name for each, where uname and Qt have two. */
QString machine_name(const QString &machine) {
	if (machine == QLatin1String("amd64") || machine == QLatin1String("x86_64")) return QStringLiteral("x86_64");
	if (machine == QLatin1String("arm64") || machine == QLatin1String("aarch64")) return QStringLiteral("aarch64");
	/* A 32-bit system on a newer ARM; an ARMv6 tries it and says it cannot. */
	if (machine == QLatin1String("armv8l") || machine == QLatin1String("armv6l")) return QStringLiteral("armv7l");
	return machine;
}

/* Through sh, since the account's own shell may be tcsh or fish; so no
 * single quote may be in it. */
QString through_sh(const QString &script) {
	return QStringLiteral("sh -c '") + script + QLatin1Char('\'');
}

/* Letters, digits and what a home directory's path is made of: no quote, no
 * dollar, no backquote, no newline. The path came from the far end. */
bool is_plain_path(const QString &path) {
	static const QRegularExpression plain(QStringLiteral("\\A/[A-Za-z0-9_./@+ -]+\\z"));
	return plain.match(path).hasMatch() && !path.contains(QLatin1String(".."));
}

}  // namespace

void bssh_session_helper_set_directory(const QString &directory) {
	test_directory() = directory;
}

QString bssh_session_helper_for(const QString &system, const QString &machine) {
	if (system != QLatin1String("Linux")) return QString();
	const QString name = machine_name(machine);
	if (!is_plain_path(QLatin1Char('/') + name)) return QString();

	QStringList places;
	if (!test_directory().isEmpty()) {
		places << test_directory() + QLatin1Char('/') + name;
	} else {
#ifdef Q_OS_ANDROID
		/* In the APK, which no SFTP upload can read from: out of it first. */
		const QString packed = QStringLiteral("assets:/session/") + name;
		const QString kept = QStandardPaths::writableLocation(QStandardPaths::CacheLocation)
		                     + QStringLiteral("/session/") + name;
		if (!QFile::exists(packed) || !QDir().mkpath(kept)) return QString();
		const QString out = kept + QLatin1Char('/') + QLatin1String(BSSH_HELPER_NAME);
		QFile::remove(out);
		return QFile::copy(packed, out) ? out : QString();
#else
		const QString beside = QCoreApplication::applicationDirPath();
		places << beside + QStringLiteral("/../lib/beerssh/session/") + name;
		/* This machine's own, as installed and as built. */
		if (machine_name(QSysInfo::buildCpuArchitecture()) == name)
			places << beside << beside + QStringLiteral("/build");
		places << beside + QStringLiteral("/build/helpers/") + name;
#endif
	}
	for (const QString &place : std::as_const(places)) {
		const QFileInfo found(place + QLatin1Char('/') + QLatin1String(BSSH_HELPER_NAME));
		if (found.isFile() && found.isReadable()) return QDir::cleanPath(found.absoluteFilePath());
	}
	return QString();
}

QString bssh_session_helper_ask_command() {
	return through_sh(QStringLiteral("umask 077; d=\"$HOME/.local/share/beerssh\"; mkdir -p \"$d\" && "
	                                 "t=$(mktemp -d \"$d/new.XXXXXX\") && "
	                                 "echo \"%1 $(uname -s) $(uname -m)\" && echo \"$t\"")
	                          .arg(QLatin1String(BSSH_HELPER_MARK)));
}

bssh_helper_host_t bssh_session_helper_ask_answer(const QByteArray &output) {
	bssh_helper_host_t host;
	const QStringList lines = QString::fromUtf8(output).split(QLatin1Char('\n'));
	/* Past anything a login file prints before it. */
	for (int i = 0; i + 1 < lines.size(); ++i) {
		const QStringList words = lines.at(i).split(QLatin1Char(' '));
		if (words.size() != 3 || words.first() != QLatin1String(BSSH_HELPER_MARK)) continue;
		if (!is_plain_path(lines.at(i + 1))) return host;
		host.system = words.at(1);
		host.machine = words.at(2);
		host.incoming = lines.at(i + 1);
		return host;
	}
	return host;
}

QString bssh_session_helper_place_command(const QString &incoming) {
	if (!is_plain_path(incoming)) return QString();
	return through_sh(QStringLiteral("t=\"%1\"; f=\"$t/%2\"; to=\"$HOME/.local/share/beerssh/%2\"; "
	                                 "if chmod 700 \"$f\" && v=$(\"$f\" version 2>&1) && mv -f \"$f\" \"$to\"; "
	                                 "then echo \"%3 at $to\"; else echo \"%3 not $v\"; fi; rm -f \"$f\"; rmdir \"$t\"")
	                          .arg(incoming, QLatin1String(BSSH_HELPER_NAME), QLatin1String(BSSH_HELPER_MARK)));
}

bssh_helper_placed_t bssh_session_helper_place_answer(const QByteArray &output) {
	bssh_helper_placed_t placed;
	const QString at = QLatin1String(BSSH_HELPER_MARK) + QStringLiteral(" at ");
	const QString no = QLatin1String(BSSH_HELPER_MARK) + QStringLiteral(" not ");
	const QStringList lines = QString::fromUtf8(output).split(QLatin1Char('\n'));
	for (const QString &line : lines) {
		if (line.startsWith(at) && is_plain_path(line.mid(at.size()))) placed.path = line.mid(at.size());
		else if (line.startsWith(no)) placed.why = line.mid(no.size()).left(300);
	}
	return placed;
}

QString bssh_session_helper_drop_command(const QString &incoming) {
	if (!is_plain_path(incoming)) return QString();
	return through_sh(QStringLiteral("rm -f \"%1/%2\"; rmdir \"%1\"").arg(incoming, QLatin1String(BSSH_HELPER_NAME)));
}

QString bssh_session_helper_quoted(const QString &path) {
	return is_plain_path(path) ? QLatin1Char('\'') + path + QLatin1Char('\'') : QString();
}

bool bssh_session_helper_outdated(const QByteArray &version_output, const QString &ours) {
	const auto numbers = [](const QString &version) {
		QList<int> out;
		static const QRegularExpression digits(QStringLiteral("\\d+"));
		QRegularExpressionMatchIterator each = digits.globalMatch(version);
		while (each.hasNext()) out << each.next().captured().toInt();
		return out;
	};
	/* One from before it said its build is older than any that does. */
	QString theirs;
	const QStringList lines = QString::fromLatin1(version_output).split(QLatin1Char('\n'));
	for (const QString &line : lines)
		if (line.startsWith(QLatin1String("build "))) theirs = line.mid(6);
	const QList<int> mine = numbers(ours), its = numbers(theirs);
	return !mine.isEmpty() && std::lexicographical_compare(its.begin(), its.end(), mine.begin(), mine.end());
}
