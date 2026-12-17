#ifndef BSSH_SPOKEN_OUTPUT_H
#define BSSH_SPOKEN_OUTPUT_H

#include <QElapsedTimer>
#include <QObject>
#include <QStringList>
#include <QTimer>

#include <functional>

/*
 * bssh_spoken_output -- what a screen reader is told as the terminal changes
 * (project.md sec 14, M11).
 *
 * A reader can ask a terminal for its text, but it does not know when to:
 * somebody who types `ls` hears nothing until they go looking. ConnectBot
 * and xterm.js both answer this by announcing what was printed, held back
 * until the output pauses, and cut short when there is too much of it. So
 * does this.
 */

/* The rows on screen and those since `first`, numbered from the top of the history. */
struct bssh_spoken_rows_t {
	qint64 first = 0;
	QStringList rows;
	qint64 cursor_row = 0;
	bool alternate = false;
};

struct bssh_spoken_t {
	QString text;
	/*
	 * Nothing was added, only written over: a progress bar, a clock. Such a
	 * row is never finished, so it is not to be said at each change.
	 */
	bool only_rewritten = false;
};

/*
 * What to say of the change from one to the other. `typed` is whether the
 * person has typed since the last time: a program that fills the screen
 * redraws itself all day, and is worth hearing when it answers somebody.
 */
bssh_spoken_t bssh_spoken_change(const bssh_spoken_rows_t &before, const bssh_spoken_rows_t &after,
                                 bool typed);

class bssh_spoken_output : public QObject {
	Q_OBJECT

public:
	/* `rows` is asked for the rows from a given one on; `say` gets the text,
	 * empty where the screen changed and there is nothing to say of it. */
	bssh_spoken_output(std::function<bssh_spoken_rows_t(qint64)> rows,
	                   std::function<void(const QString &)> say, QObject *parent = nullptr);

	/*
	 * Listening starts here, and from what is on the screen now: that is
	 * read by reading it. Again after a resize, which moves every row.
	 */
	void start();

	/* The screen changed. */
	void changed();

	/* The person typed something into it. */
	void typed() { m_typed = true; }

	/* Nobody is listening here now: what comes meanwhile is not said later. */
	void stop();

private:
	void speak();

	std::function<bssh_spoken_rows_t(qint64)> m_rows;
	std::function<void(const QString &)> m_say;
	QTimer m_pause;
	QElapsedTimer m_waiting;
	QElapsedTimer m_rewritten;
	bssh_spoken_rows_t m_said;
	bool m_listening = false;
	bool m_typed = false;
};

#endif /* BSSH_SPOKEN_OUTPUT_H */
