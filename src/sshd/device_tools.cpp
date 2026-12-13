#include "sshd/device_tools.h"

#include <QFileInfo>

namespace {

const int MAX_WORDS = 32;

bool plain(const QByteArray &word, const char *also) {
	if (word.isEmpty() || word.size() > 128) return false;
	for (const char c : word) {
		if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) continue;
		if (c == '_' || c == '.' || c == '-') continue;
		bool allowed = false;
		for (const char *each = also; *each; ++each) allowed = allowed || c == *each;
		if (!allowed) return false;
	}
	return true;
}

bool digits(const QByteArray &word) {
	if (word.isEmpty() || word.size() > 7) return false;
	for (const char c : word)
		if (c < '0' || c > '9') return false;
	return true;
}

bool one_of(const QByteArray &word, std::initializer_list<const char *> choices) {
	for (const char *choice : choices)
		if (word == choice) return true;
	return false;
}

/* TAG:LEVEL, as logcat filters: a tag or *, a priority letter. */
bool filter_spec(const QByteArray &word) {
	const int colon = word.lastIndexOf(':');
	if (colon <= 0 || colon != word.size() - 2) return false;
	const QByteArray tag = word.left(colon);
	return (tag == "*" || plain(tag, "")) && QByteArray("VDIWEFS").contains(word.at(colon + 1));
}

bool logcat_arguments(const QList<QByteArray> &words) {
	for (int i = 1; i < words.size(); ++i) {
		const QByteArray &word = words.at(i);
		if (word == "-d") continue;
		if (word == "-b" || word == "-v" || word == "-t" || word == "-T") {
			if (++i >= words.size()) return false;
			const QByteArray &value = words.at(i);
			if (word == "-b" && !one_of(value, { "main", "system", "crash", "events", "radio", "all", "default" }))
				return false;
			if (word == "-v" && !one_of(value, { "brief", "time", "threadtime", "long", "raw", "tag",
			                                      "process", "epoch", "uid", "color" }))
				return false;
			if ((word == "-t" || word == "-T") && !digits(value)) return false;
			continue;
		}
		if (!filter_spec(word)) return false;
	}
	return true;
}

} /* namespace */

bool bssh_device_tool(const QByteArray &command, QByteArray *program, QList<QByteArray> *arguments) {
	const QList<QByteArray> words = command.split(' ');
	if (words.isEmpty() || words.size() > MAX_WORDS) return false;
	for (const QByteArray &word : words)
		if (word.isEmpty()) return false;  /* doubled spaces: not as a client joins words */

	const QByteArray &tool = words.first();
	bool usable = false;
	if (tool == "logcat") {
		usable = logcat_arguments(words);
	} else if (tool == "dumpsys") {
		usable = true;
		for (int i = 1; i < words.size(); ++i) usable = usable && plain(words.at(i), ":/=,");
	} else if (tool == "getprop") {
		usable = words.size() == 1 || (words.size() == 2 && plain(words.at(1), ""));
	}
	if (!usable) return false;

	*program = QByteArrayLiteral("/system/bin/") + tool;
	*arguments = words;
	return true;
}

bool bssh_install_request(const QByteArray &command, const QString &root, QString *apk) {
	const QList<QByteArray> words = command.split(' ');
	if (words.size() != 2 || words.first() != "install") return false;
	QByteArray name = words.at(1);
	if (name.size() > 1024 || !name.endsWith(".apk")) return false;
	for (const QByteArray &part : name.split('/'))
		if (!part.isEmpty() && !plain(part, "+")) return false;
	while (name.startsWith('/')) name.remove(0, 1);
	if (name.isEmpty()) return false;

	const QString top = QFileInfo(root).canonicalFilePath();
	if (top.isEmpty()) return false;
	const QString inside = top.endsWith(QLatin1Char('/')) ? top : top + QLatin1Char('/');
	const QString found = QFileInfo(inside + QString::fromUtf8(name)).canonicalFilePath();
	if (found.isEmpty() || !QFileInfo(found).isFile() || !found.startsWith(inside)) return false;
	*apk = found;
	return true;
}
