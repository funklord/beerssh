#ifndef BSSH_TTY_DRAG_H
#define BSSH_TTY_DRAG_H

#include <QByteArray>
#include <QHash>
#include <QImage>
#include <QList>
#include <QObject>
#include <QPoint>
#include <QString>
#include <QStringList>

#include <functional>
#include <memory>
#include <vector>

class QTemporaryDir;
class QTimer;

/*
 * kitty's drag and drop, OSC 72, the terminal's end (project.md sec 7.1c): a
 * program takes what is dropped on the terminal, and offers what can be
 * dragged out of it. What the two say to each other, and nothing of a window
 * here: the view tells this of the pointer, and asks it for data.
 *
 * WHAT A PROGRAM MAY READ IS WHAT SOMEBODY LET GO OVER IT. Data is asked for
 * by its number among the kinds dropped, and a file by its number among the
 * addresses dropped: there is no way to name one. Before a drop, and after it
 * is over, every such question is refused; so is a file dragged from this
 * same terminal, or a program could drag out /etc/passwd and drop it on
 * itself.
 *
 * A program on another machine -- it says which it is on, as a hash of the
 * machine's id -- is sent the files themselves, and sends those that are
 * dragged out of it, which are kept in a directory of their own here.
 */
class bssh_tty_drag : public QObject {
	Q_OBJECT

public:
	explicit bssh_tty_drag(QObject *parent = nullptr);
	~bssh_tty_drag() override;

	/* What may be done with it, as the protocol numbers them, and as bits. */
	enum action_t { NONE = 0, COPY = 1, MOVE = 2 };

	/* One command, the payload of an OSC 72. */
	void take(const QByteArray &payload);

	/* Nobody at the other end any more: the program's, or the shell's end. */
	void reset();

	/* --- a drag over the terminal ----------------------------------- */

	bool takes_drops() const { return m_takes_drops; }
	struct place_t {
		QPoint cell;
		QPoint pixel;
	};
	void drag_moved(const place_t &at, int actions, const QStringList &kinds);
	void drag_left();
	/* What the program said it would do with it, NONE until it has. */
	action_t wanted_action() const { return m_wanted; }

	/* Let go here: each kind's data, in the order of `kinds`. */
	void dropped(const place_t &at, int actions, const QStringList &kinds, const QHash<QString, QByteArray> &data,
	             bool from_here);

	/* --- a drag out of it --------------------------------------------- */

	bool offers_drags() const { return m_offers; }
	/* The pointer pressed and moved off: the program may answer with
	 * drag_ready(), while the button is still down. */
	void drag_begun(const place_t &at);
	/* The button came up before that, or the drag was not begun after all. */
	void drag_abandoned();
	/* It was ready, and the desktop will not have it: the button is up. */
	void drag_refused();

	QStringList offered_kinds() const { return m_kinds; }
	int offered_actions() const { return m_actions; }
	QImage offered_image() const { return m_images.value(0).image; }
	QString offered_label() const { return m_images.value(0).text; }

	/*
	 * The data of a kind, waited for where the program has not sent it yet,
	 * which runs the event loop: for at most ten seconds with nothing coming.
	 * The addresses of files on another machine are those of the copies made
	 * here. Empty where it does not come.
	 */
	QByteArray offered_data(const QString &kind);

	void drag_started();
	void drag_action_changed(action_t action);
	void drag_target_accepted(const QString &kind);
	void drag_dropped();
	/* Over: NONE for a drag given up. */
	void drag_finished(action_t action);

	/* This machine's id as the protocol writes it, or empty. */
	static QByteArray machine_id();

	void set_unsent(std::function<qint64()> unsent) { m_unsent = std::move(unsent); }
	void set_own_machine(const QByteArray &id) { m_own_machine = id; }
	void set_patience(int ms) { m_patience = ms; }

	static const qint64 max_offered = 64 * 1024 * 1024;
	static const qint64 max_fetched = qint64(1024) * 1024 * 1024;
	static const int max_requests = 256;
	static const int max_entries = 20000;
	static const int max_folders = 64;

signals:
	void reply(const QByteArray &bytes);
	/* The program has what it offers ready: the drag may start. */
	void drag_ready();
	/* It takes the drag back, or asks for another picture. */
	void drag_withdrawn();
	void drag_image_changed(const QImage &image);

private:
	using fields_t = QHash<char, qint32>;
	struct command_t {
		char type = 'a';
		fields_t fields;
		QByteArray text;        /* a list or an id, as written */
		bool more = false;
		qint32 number(char key, qint32 otherwise = 0) const { return fields.value(key, otherwise); }
	};

	void say(const QByteArray &fields, const QByteArray &payload = QByteArray());
	void say_data(const QByteArray &fields, const QByteArray &data);
	void refuse(const QByteArray &fields, const QByteArray &why);
	void refuse_offer(const QByteArray &why);
	bool elsewhere(const QByteArray &machine) const;

	void act(const command_t &command, const QByteArray &payload);
	void take_drop_request(const command_t &command);
	void answer_next();
	bool answer_file(const QByteArray &fields, const QString &path, bool top);
	void end_drop();
	void clear_offer();

	void take_offer(const command_t &command, const QByteArray &text);
	void take_offer_data(const command_t &command, const QByteArray &payload);
	void take_file(const command_t &command, const QByteArray &payload);
	bool wait_for(const std::function<bool()> &come);
	QByteArray fetched_addresses();

	QByteArray m_multiplexer;       /* "i=7", sent back on everything */

	/* Commands in pieces: the first's keys stand for the rest. */
	bool m_open = false;
	command_t m_first;
	QByteArray m_undecoded;         /* base64 short of four characters */

	/* Drops. */
	bool m_takes_drops = false;
	QByteArray m_program_machine;
	action_t m_wanted = NONE;
	bool m_over = false;
	bool m_dropped = false;
	bool m_from_here = false;
	bool m_addresses_read = false;
	QStringList m_drop_kinds;
	QStringList m_told_kinds;
	QHash<QString, QByteArray> m_drop_data;
	QList<QByteArray> m_addresses;
	QHash<qint32, QStringList> m_folders;   /* by handle: the paths in it */
	qint32 m_next_handle = 2;
	struct request_t {
		QByteArray fields;
		QByteArray data;
		QString path;
		bool top = false;
	};
	QList<request_t> m_requests;
	QTimer *m_answering;
	std::shared_ptr<class QFile> m_reading;
	std::function<qint64()> m_unsent;

	/* Drags out. */
	struct image_t {
		QImage image;
		QString text;
	};
	bool m_offers = false;
	bool m_begun = false;
	bool m_started = false;
	bool m_failed = false;
	QByteArray m_offer_machine;
	QStringList m_kinds;
	int m_actions = 0;
	QHash<int, QByteArray> m_data;
	QHash<int, QByteArray> m_coming;
	qint64 m_offered_bytes = 0;
	QList<image_t> m_images;
	int m_arrivals = 0;

	/* Files fetched from the program's machine. */
	struct folder_t {
		QString path;
		QStringList names;
		int left = 0;
	};
	std::unique_ptr<QTemporaryDir> m_fetched;
	std::vector<std::unique_ptr<QTemporaryDir>> m_fetched_before;
	QList<QByteArray> m_fetched_addresses;
	QHash<qint32, folder_t> m_fetched_folders;
	QHash<QString, QByteArray> m_file_coming;
	int m_entries_left = 0;
	int m_entries = 0;
	qint64 m_fetched_bytes = 0;

	QByteArray m_own_machine;
	int m_patience = 10000;
};

#endif /* BSSH_TTY_DRAG_H */
