#include "term/grapheme.h"

#include <QHash>
#include <QList>
#include <QMutex>

namespace {

const char32_t BSSH_GRAPHEME_FIRST = 0x110000;
const int BSSH_GRAPHEME_MAX = 65536;
const int BSSH_GRAPHEME_LONGEST = 12;  /* libvterm's VTERM_MAX_CHARS_PER_CELL */
const quint32 BSSH_GRAPHEME_WIRE = 0x80000000u;

struct table_t {
	QMutex lock;
	QList<std::u32string> sequences;
	/* Keyed by its text: Qt has no hash of a std::u32string. */
	QHash<QString, char32_t> index;
};

/* Once per process, and asked from the emulator's thread and the view's. */
table_t &table() {
	static table_t instance;
	return instance;
}

} /* namespace */

char32_t bssh_grapheme_intern(const char32_t *chars, int count) {
	if (count <= 0) return U'\0';
	if (count == 1) return chars[0];
	count = qMin(count, BSSH_GRAPHEME_LONGEST);

	const std::u32string sequence(chars, size_t(count));
	const QString key = QString::fromUcs4(chars, count);
	table_t &t = table();
	QMutexLocker locker(&t.lock);
	const auto found = t.index.constFind(key);
	if (found != t.index.constEnd()) return found.value();
	if (t.sequences.size() >= BSSH_GRAPHEME_MAX) return chars[0];

	const char32_t value = BSSH_GRAPHEME_FIRST + char32_t(t.sequences.size());
	t.sequences.append(sequence);
	t.index.insert(key, value);
	return value;
}

bool bssh_grapheme_is_sequence(char32_t ch) {
	return ch >= BSSH_GRAPHEME_FIRST && ch < BSSH_GRAPHEME_FIRST + char32_t(BSSH_GRAPHEME_MAX);
}

static std::u32string sequence_of(char32_t ch) {
	if (!bssh_grapheme_is_sequence(ch)) return std::u32string(1, ch);
	table_t &t = table();
	QMutexLocker locker(&t.lock);
	const qsizetype at = qsizetype(ch - BSSH_GRAPHEME_FIRST);
	/* A number from nowhere in this table is nothing at all, not a crash. */
	if (at >= t.sequences.size()) return std::u32string(1, U'�');
	return t.sequences.at(at);
}

char32_t bssh_grapheme_base(char32_t ch) {
	return bssh_grapheme_is_sequence(ch) ? sequence_of(ch).front() : ch;
}

QString bssh_grapheme_text(char32_t ch) {
	const std::u32string sequence = sequence_of(ch);
	/*
	 * Not the marks saying which cell of a sized block this is
	 * (term/text_size.h): the last two, a private-use character of each of
	 * their two ranges, after a base at least. Nothing else puts them
	 * there, since none joins a character; the text of a block may hold
	 * such characters of its own, before them.
	 */
	size_t length = sequence.size();
	if (length >= 3 && sequence[length - 1] >= 0x104000 && sequence[length - 1] < 0x108000
	    && sequence[length - 2] >= 0x100000 && sequence[length - 2] < 0x104000)
		length -= 2;
	return QString::fromUcs4(sequence.data(), qsizetype(length));
}

int bssh_grapheme_chars(char32_t ch, char32_t *out, int capacity) {
	const std::u32string sequence = sequence_of(ch);
	const int count = qMin(capacity, int(sequence.size()));
	for (int i = 0; i < count; ++i) out[i] = sequence[size_t(i)];
	return count;
}

bool bssh_grapheme_has_mark(char32_t ch, char32_t mark) {
	if (!bssh_grapheme_is_sequence(ch)) return false;
	const std::u32string sequence = sequence_of(ch);
	return sequence.find(mark, 1) != std::u32string::npos;
}

void bssh_grapheme_write(QDataStream &out, char32_t ch) {
	if (!bssh_grapheme_is_sequence(ch)) {
		out << quint32(ch);
		return;
	}
	const std::u32string sequence = sequence_of(ch);
	out << quint32(BSSH_GRAPHEME_WIRE | quint32(sequence.size()));
	for (char32_t c : sequence) out << quint32(c);
}

char32_t bssh_grapheme_read(QDataStream &in) {
	quint32 first = 0;
	in >> first;
	if (!(first & BSSH_GRAPHEME_WIRE)) return char32_t(first);

	const int count = int(first & ~BSSH_GRAPHEME_WIRE);
	if (count < 2 || count > BSSH_GRAPHEME_LONGEST) {
		in.setStatus(QDataStream::ReadCorruptData);
		return U' ';
	}
	char32_t chars[BSSH_GRAPHEME_LONGEST];
	for (int i = 0; i < count; ++i) {
		quint32 c = 0;
		in >> c;
		chars[i] = char32_t(c);
	}
	return bssh_grapheme_intern(chars, count);
}
