#include "model/server_words.h"

QString bssh_server_words(const QString &text, int limit) {
	QString words;
	for (const QChar c : text) {
		if (words.size() >= limit) {
			words += QStringLiteral("...");
			break;
		}
		if (c == QLatin1Char('\n')) words += c;
		else if (c == QLatin1Char('\t')) words += QLatin1Char(' ');
		else if (c.category() == QChar::Other_Control || c.category() == QChar::Other_Format) continue;
		else words += c;
	}
	return words.trimmed();
}
