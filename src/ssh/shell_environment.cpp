#include "ssh/shell_environment.h"

#include <QRegularExpression>

const char *const BSSH_OTHER_TERMINALS[] = {
	"TERM_PROGRAM", "TERM_PROGRAM_VERSION", "TERM_SESSION_ID", "VTE_VERSION", "KONSOLE_VERSION",
	"KONSOLE_DBUS_SERVICE", "KONSOLE_DBUS_SESSION", "KONSOLE_DBUS_WINDOW", "KITTY_WINDOW_ID",
	"KITTY_PID", "KITTY_PUBLIC_KEY", "KITTY_LISTEN_ON", "WEZTERM_PANE", "WEZTERM_UNIX_SOCKET",
	"ALACRITTY_WINDOW_ID", "ALACRITTY_SOCKET", "GHOSTTY_RESOURCES_DIR", "ITERM_SESSION_ID",
	"GNOME_TERMINAL_SCREEN", "GNOME_TERMINAL_SERVICE", "XTERM_VERSION", "COLORFGBG", nullptr
};

QByteArray bssh_colorterm(const QString &term) {
	/* By its name, which is what a person who wants less changes. */
	return term.contains(QLatin1String("color")) || term.contains(QLatin1String("direct"))
	                       || term.contains(QLatin1String("kitty"))
	               ? QByteArrayLiteral("truecolor") : QByteArray();
}

QList<QPair<QByteArray, QByteArray>> bssh_environment_for_server(const QString &term,
                                                                  const QProcessEnvironment &own) {
	QList<QPair<QByteArray, QByteArray>> sent;
	const QByteArray colour = bssh_colorterm(term);
	if (!colour.isEmpty()) sent.append({ QByteArrayLiteral("COLORTERM"), colour });

	/* A locale's name and nothing else, and for what decides the encoding,
	 * one that says UTF-8. A Mac's bare "UTF-8" names no locale anywhere
	 * else, and a server that takes it complains at every login. */
	static const QRegularExpression name(QStringLiteral("^[A-Za-z0-9_.@:=-]{1,64}$"));
	static const QRegularExpression utf8(QStringLiteral("^[A-Za-z_]+\\.utf-?8(@|$)"),
	                                     QRegularExpression::CaseInsensitiveOption);
	const QStringList encoding = { QStringLiteral("LANG"), QStringLiteral("LC_ALL"), QStringLiteral("LC_CTYPE") };
	QStringList keys = own.keys();
	keys.sort();
	for (const QString &key : keys) {
		if (key != QLatin1String("LANG") && !key.startsWith(QLatin1String("LC_"))) continue;
		const QString value = own.value(key);
		if (!name.match(key).hasMatch() || !name.match(value).hasMatch()) continue;
		if (encoding.contains(key) && !utf8.match(value).hasMatch()) continue;
		sent.append({ key.toLatin1(), value.toLatin1() });
		if (sent.size() >= 20) break;
	}
	return sent;
}
