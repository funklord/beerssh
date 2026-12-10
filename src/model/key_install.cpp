#include "model/key_install.h"

#include <QList>

namespace {

const char *const BSSH_ADDED_MARK = "BSSH-KEY-ADDED";
const char *const BSSH_THERE_MARK = "BSSH-KEY-THERE";

/*
 * An apostrophe as '"'"' and not '\'': quoted twice, the second puts a
 * backslash inside single quotes, which fish alone reads as an escape
 * there, and a key called "Alice's phone" ended in "Missing end to
 * balance this if statement" (2026-12-10).
 */
QString quoted(const QString &text) {
	QString inside = text;
	return QLatin1Char('\'') + inside.replace(QLatin1Char('\''), QLatin1String("'\"'\"'"))
	       + QLatin1Char('\'');
}

} /* namespace */

/*
 * ssh-copy-id's script, with what it found out kept: the file's last line
 * given its end before anything is added after it, the context SELinux
 * wants put back, and root on OpenWrt, whose Dropbear reads a file of its
 * own. And the key looked for first, by its type and body without the
 * comment, so that doing this twice adds nothing.
 */
QString bssh_key_install_command(const QString &public_line) {
	const QString key = public_line.section(QLatin1Char(' '), 0, 1);
	const QString script = QStringLiteral(
	        "cd || exit 1; umask 077; f=.ssh/authorized_keys; "
	        "[ -f /etc/openwrt_release ] && [ \"$(id -u)\" = 0 ] && f=/etc/dropbear/authorized_keys; "
	        "d=$(dirname \"$f\"); mkdir -p \"$d\" || exit 1; "
	        "if grep -qF %1 \"$f\" 2>/dev/null; then echo %3; exit 0; fi; "
	        "if [ -n \"$(tail -c 1 \"$f\" 2>/dev/null)\" ]; then echo >> \"$f\" || exit 1; fi; "
	        "printf \"%s\\n\" %2 >> \"$f\" || exit 1; "
	        "if type restorecon >/dev/null 2>&1; then restorecon -F \"$d\" \"$f\" >/dev/null 2>&1; fi; "
	        "echo %4")
	                               .arg(quoted(key), quoted(public_line), QLatin1String(BSSH_THERE_MARK),
	                                    QLatin1String(BSSH_ADDED_MARK));
	return QStringLiteral("sh -c ") + quoted(script);
}

bssh_key_install_t bssh_key_install_answer(const QByteArray &output) {
	/* By line: a login script may print before it. */
	for (const QByteArray &line : output.split('\n')) {
		if (line.trimmed() == BSSH_ADDED_MARK) return BSSH_KEY_ADDED;
		if (line.trimmed() == BSSH_THERE_MARK) return BSSH_KEY_THERE;
	}
	return BSSH_KEY_NOT_ADDED;
}
