#include "ui/spoken_output.h"

#include <QCoreApplication>

namespace {

/* Output is said once it has paused this long, ... */
const int PAUSE_MS = 250;

/* ... or has gone on this long without a pause. */
const int LONGEST_WAIT_MS = 4000;

/* A row that is only written over, a progress bar's, is said this often. */
const int REWRITTEN_MS = 5000;

/* More rows than this at once are counted, and only the last few said. */
const int MOST_ROWS = 12;
const int LAST_ROWS = 4;

/*
 * As it is said: the lines a program draws its boxes with are named one by
 * one by a reader, and a run of blanks is a column's padding.
 */
QString for_speech(const QString &row) {
	QString said;
	said.reserve(row.size());
	bool word = false;
	for (const QChar c : row) {
		const bool drawn = c.unicode() >= 0x2500 && c.unicode() <= 0x259F;
		if (!drawn) word = word || !c.isSpace();
		said.append(drawn ? QLatin1Char(' ') : c);
	}
	if (!word) return QString();

	said = said.simplified();

	/* A rule of dashes or equals signs divides for the eye. */
	if (said.size() > 3 && said.count(said.at(0)) == said.size() && !said.at(0).isLetterOrNumber())
		return QString();
	return said;
}

/* Where the two differ, taken back to the start of the word it falls in. */
qsizetype changed_from(const QString &was, const QString &is) {
	qsizetype same = 0;
	while (same < was.size() && same < is.size() && was.at(same) == is.at(same)) ++same;
	while (same > 0 && !is.at(same - 1).isSpace()) --same;
	return same;
}

/*
 * How far a full screen's rows moved up, or 0. tmux scrolls a shell inside
 * the alternate screen, where nothing goes to the history and so the rows
 * keep their numbers while their text moves.
 */
qsizetype scrolled_up(const QStringList &was, const QStringList &is) {
	qsizetype best = 0;
	qsizetype best_same = 0;
	qsizetype filled = 0;
	for (const QString &row : is) filled += row.isEmpty() ? 0 : 1;

	for (qsizetype up = 0; up < was.size(); ++up) {
		qsizetype same = 0;
		for (qsizetype i = 0; i < is.size() && i + up < was.size(); ++i)
			same += !is.at(i).isEmpty() && is.at(i) == was.at(i + up) ? 1 : 0;
		if (same > best_same) {
			best_same = same;
			best = up;
		}
	}
	return best_same * 2 >= filled ? best : 0;
}

} /* namespace */

bssh_spoken_t bssh_spoken_change(const bssh_spoken_rows_t &before, const bssh_spoken_rows_t &after,
                                 bool typed) {
	bssh_spoken_t spoken;

	/*
	 * A program taking the whole screen, or giving it back, is a new page.
	 * Coming back, the shell's is the one the person left: only what is
	 * around the cursor is news, and the prompt says it.
	 */
	const bool turned = before.alternate != after.alternate;
	if (turned && !after.alternate) {
		const qsizetype at = after.cursor_row - after.first;
		if (at >= 0 && at < after.rows.size()) spoken.text = for_speech(after.rows.at(at));
		return spoken;
	}

	const bool full_screen = after.alternate && !turned;
	const qsizetype up = full_screen ? scrolled_up(before.rows, after.rows) : 0;

	QStringList said;
	bool added = false;
	for (qsizetype i = 0; i < after.rows.size(); ++i) {
		const qint64 row = after.first + i;
		const QString &is = after.rows.at(i);
		const qint64 at = row - before.first;
		const bool known = !turned && at >= 0 && at < before.rows.size();
		const QString was = known ? before.rows.at(at) : QString();
		if (is == was) continue;

		if (up > 0) {
			/* What moved is not news, nor is a status line that stayed. */
			if (at + up < before.rows.size() && is == before.rows.at(at + up)) continue;
			const QString came = for_speech(is);
			if (came.isEmpty()) continue;
			said.append(came);
			added = true;
			continue;
		}

		/*
		 * A program redrawing itself is heard when it answers somebody. A
		 * shell inside tmux is told from it by the cursor, which goes down
		 * over the rows it has filled.
		 */
		if (full_screen && !typed
		    && !(after.cursor_row > before.cursor_row && row >= before.cursor_row
		         && row <= after.cursor_row))
			continue;

		if (is.startsWith(was)) {
			const QString more = for_speech(is.mid(was.size()));
			if (more.isEmpty()) continue;
			said.append(more);
			added = true;
			continue;
		}

		if (was.startsWith(is) && row == after.cursor_row && typed) {
			const QString gone = for_speech(was.mid(is.size()));
			if (!gone.isEmpty())
				said.append(QCoreApplication::translate("bssh_spoken_output", "%1 deleted").arg(gone));
			continue;
		}

		/*
		 * Written over. On the cursor's row the prompt stays and the command
		 * behind it changes, which is what stepping through a shell's history
		 * does; elsewhere a row is said whole.
		 */
		const qsizetype from = row == after.cursor_row ? changed_from(was, is) : 0;
		const QString now = for_speech(is.mid(from));
		if (!now.isEmpty()) said.append(now);
	}

	spoken.only_rewritten = !added && !turned;
	if (said.size() > MOST_ROWS) {
		const QStringList last = said.mid(said.size() - LAST_ROWS);
		spoken.text = QCoreApplication::translate("bssh_spoken_output", "%n line(s), ending:", nullptr,
		                                          int(said.size()))
		              + QLatin1Char('\n') + last.join(QLatin1Char('\n'));
		return spoken;
	}
	spoken.text = said.join(QLatin1Char('\n'));
	return spoken;
}

bssh_spoken_output::bssh_spoken_output(std::function<bssh_spoken_rows_t(qint64)> rows,
                                       std::function<void(const QString &)> say, QObject *parent)
    : QObject(parent), m_rows(std::move(rows)), m_say(std::move(say)) {
	m_pause.setSingleShot(true);
	connect(&m_pause, &QTimer::timeout, this, &bssh_spoken_output::speak);
}

void bssh_spoken_output::start() {
	stop();
	m_said = m_rows(-1);
	m_listening = true;
}

void bssh_spoken_output::changed() {
	/* A reader switched on since. */
	if (!m_listening) {
		start();
		return;
	}
	if (!m_waiting.isValid()) m_waiting.start();
	const qint64 left = LONGEST_WAIT_MS - m_waiting.elapsed();
	m_pause.start(int(qBound(qint64(0), left, qint64(PAUSE_MS))));
}

void bssh_spoken_output::stop() {
	m_pause.stop();
	m_waiting.invalidate();
	m_rewritten.invalidate();
	m_listening = false;
	m_typed = false;
	m_said = bssh_spoken_rows_t();
}

void bssh_spoken_output::speak() {
	const bssh_spoken_rows_t now = m_rows(m_said.first);
	const bssh_spoken_t spoken = bssh_spoken_change(m_said, now, m_typed);

	if (spoken.only_rewritten && !m_typed && !spoken.text.isEmpty()) {
		const qint64 left = m_rewritten.isValid() ? REWRITTEN_MS - m_rewritten.elapsed() : 0;
		if (left > 0) {
			/* Its newest state, once it is due; not each one on the way. */
			m_waiting.start();
			m_pause.start(int(left));
			return;
		}
		m_rewritten.start();
	}

	m_waiting.invalidate();
	m_said = m_rows(-1);
	if (!spoken.text.isEmpty()) m_typed = false;
	m_say(spoken.text);
}
