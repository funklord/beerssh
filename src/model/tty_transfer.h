#ifndef BSSH_TTY_TRANSFER_H
#define BSSH_TTY_TRANSFER_H

#include <QByteArray>
#include <QHash>
#include <QList>
#include <QObject>
#include <QSet>
#include <QString>
#include <QStringList>

#include <functional>
#include <memory>

class QFile;
class QSaveFile;
class QTimer;
struct z_stream_s;

/*
 * kitty's file transfer, OSC 5113, this computer's end (project.md sec 7.1b):
 * a program in the terminal puts files here or fetches some from here,
 * through whatever the terminal is reached by -- `kitten transfer` does.
 *
 * NOTHING IS TOUCHED BEFORE IT IS ALLOWED, and what is allowed is a list of
 * paths. A program that fetches names them before it is answered. One that
 * puts files names them only once the session is, so the session is answered
 * at once -- which promises nothing -- and the files are held until somebody
 * has seen where each would go and which would be replaced. The password the
 * protocol lets a program bring instead of asking is not honoured: whoever
 * can print in the terminal can bring it.
 *
 * Paths are this account's, absolute or from "~/", ".." taken out first. A
 * link is made last, after every file, so none of them is written through
 * one that came with it. Setuid, setgid and sticky bits are dropped.
 *
 * Binary deltas are not spoken: a file asked for with them is put whole, and
 * a fetch by them is refused, which kitten answers by saying so.
 */
class bssh_tty_transfer : public QObject {
	Q_OBJECT

public:
	explicit bssh_tty_transfer(QObject *parent = nullptr);
	~bssh_tty_transfer() override;

	/* What is asked of whoever sits here. */
	struct request_t {
		QString id;
		bool fetching = false;   /* files from here, rather than to here */
		QStringList paths;
		QStringList replaced;    /* of those, the files there already */
		int more = 0;            /* past what `paths` holds */
	};

	/* One command, the payload of an OSC 5113. */
	void take(const QByteArray &payload);

	/* The answer to wanted(). */
	void answer(const QString &id, bool allowed);

	/* The shell gone, or a new one: every session ends, nothing kept half. */
	void stop();

	bool is_busy() const { return !m_sessions.isEmpty(); }

	/* Where "~" is, and how much is waiting to be sent on the connection, so
	 * that a large file is read as fast as it goes out and no faster. */
	void set_home(const QString &home) { m_home = home; }
	void set_unsent(std::function<qint64()> unsent) { m_unsent = std::move(unsent); }

	static const int max_sessions = 4;
	static const int max_files = 20000;
	static const int shown_paths = 200;
	/* Data sent before it was asked for, held for the answer. */
	static const qint64 max_held = 16 * 1024 * 1024;

signals:
	/* An OSC 5113 for the program, whole. */
	void reply(const QByteArray &bytes);
	void wanted(const bssh_tty_transfer::request_t &request);
	/* A question taken back: the program gave up, or the connection went. */
	void no_longer_wanted(const QString &id);
	/* Done: how many files, and where the first went or came from. */
	void finished(bool fetched, int files, const QString &where);

private:
	enum kind_t { REGULAR, DIRECTORY, SYMLINK, LINK };

	struct file_t {
		QString path;
		kind_t kind = REGULAR;
		bool zipped = false;
		qint64 mtime = -1;
		int permissions = -1;
		bool shown = false;              /* in a list somebody was asked about */
		bool refused = false;
		bool started = false;
		bool done = false;
		qint64 written = 0;
		QByteArray link;                 /* a link's target, as it arrives */
		std::shared_ptr<QSaveFile> out;
		std::shared_ptr<z_stream_s> unzip;
	};
	using fields_t = QHash<QByteArray, QByteArray>;

	struct session_t {
		bool fetching = false;
		int quiet = 0;
		enum { GATHERING, ASKED, ALLOWED } state = GATHERING;
		int expected = 0;                /* files a fetch will name */
		QList<QByteArray> order;
		QHash<QByteArray, file_t> files;
		QList<fields_t> held;
		qint64 held_bytes = 0;
		QTimer *gathering = nullptr;
		int moved = 0;
		QString first;

		/* A fetch being sent: the files asked for, and the one under way. */
		struct wanted_file_t {
			QByteArray id;
			QString path;
			bool zipped = false;
		};
		QList<wanted_file_t> queue;
		std::shared_ptr<QFile> in;
		std::shared_ptr<z_stream_s> zip;
		QSet<QString> listed;            /* all that may be asked for */
	};

	void say(const QByteArray &id, const QList<QPair<QByteArray, QByteArray>> &fields);
	void status(const QByteArray &id, const QByteArray &file, const QByteArray &what, qint64 size = -1,
	            const QString &name = QString());
	QString local_path(const QByteArray &encoded, QString *why) const;

	void begin(const QByteArray &id, const fields_t &fields);
	void ask(const QByteArray &id);
	void name_file(const QByteArray &id, session_t &session, const fields_t &fields);
	void ask_soon(const QByteArray &id, session_t &session);
	void start_files(const QByteArray &id, session_t &session);
	void put_data(const QByteArray &id, session_t &session, const fields_t &fields, bool last);
	bool write(file_t &file, const QByteArray &data, bool last, QString *why);
	void finish_put(const QByteArray &id, session_t &session);
	void list(const QByteArray &id, session_t &session);
	void list_one(const QByteArray &id, session_t &session, const QByteArray &asked, const QString &path,
	              const QByteArray &parent, int *number, QHash<QString, QByteArray> *ids);
	void send_wanted(const QByteArray &id, session_t &session, const fields_t &fields);
	void pump();
	void end(const QByteArray &id);

	QHash<QByteArray, session_t> m_sessions;
	QString m_home;
	std::function<qint64()> m_unsent;
	QTimer *m_pump;
};

Q_DECLARE_METATYPE(bssh_tty_transfer::request_t)

#endif /* BSSH_TTY_TRANSFER_H */
