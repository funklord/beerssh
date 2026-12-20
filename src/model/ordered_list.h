#ifndef BSSH_ORDERED_LIST_H
#define BSSH_ORDERED_LIST_H

#include <QList>
#include <QObject>
#include <QRect>
#include <QSize>
#include <QString>
#include <QStringList>

#include <functional>
#include <memory>

class QFileSystemWatcher;
class QLockFile;
class QTimer;

/*
 * An ordered window's terminals (project.md sec 8.1a; the holder,
 * 2026-12-19): named screen or tmux sessions, each on a host of its own, in
 * one list. The list is a file, and the file is what the window shows: the
 * command line changes it -- `beerssh --ordered NAME --add X` from a shell
 * -- and an open window follows, so neither has to find the other.
 */
struct bssh_ordered_entry_t {
	/* What holds the session; ANY is whichever has one of that name, and
	 * screen, or else tmux, for one that has to be started. */
	enum kind_t { ANY, SCREEN, TMUX };

	kind_t kind = ANY;
	QString name;

	/* Where: a saved host by its id, else [user@]host[:port], else here. */
	int profile_id = 0;
	QString target;

	/* Which one it is, in a list: the same name on the same host is one. */
	QString key() const;
	QString host_key() const;
	bool is_local() const { return profile_id == 0 && target.isEmpty(); }

	/*
	 * "work", "tmux:work" or "screen:work" as the window's field and
	 * --add read it. False, with why, for a name no session can have.
	 */
	static bool read_name(const QString &text, bssh_ordered_entry_t &entry, QString *why);
	QString written_name() const;

	bool operator==(const bssh_ordered_entry_t &other) const {
		return kind == other.kind && key() == other.key();
	}
};

struct bssh_ordered_state_t {
	/* Columns by rows, on every workspace. */
	QSize places = QSize(3, 3);
	QList<bssh_ordered_entry_t> entries;
	QRect geometry;

	/* The entry an open window is asked to show, and how many times one
	 * has been asked for: a higher number than last seen is a new ask. */
	QString show_key;
	int shows = 0;

	int index_of(const QString &key) const;

	/* At the end; one already there stays where it is. Either is shown. */
	void add(const bssh_ordered_entry_t &entry);
	bool remove(const QString &key);
	/* Entries of that name on any host, for removing one by its name. */
	QList<bssh_ordered_entry_t> named(const QString &name) const;
};

class bssh_ordered_list : public QObject {
	Q_OBJECT

public:
	static constexpr int BSSH_MAX_PLACES = 8;   /* each way, as --grid */

	/* The list `name` among those kept in `directory`, the store's. */
	bssh_ordered_list(const QString &directory, const QString &name, QObject *parent = nullptr);
	~bssh_ordered_list() override;

	/* Every list kept there, by name. */
	static QStringList names(const QString &directory);

	QString name() const { return m_name; }
	bool exists() const;
	bssh_ordered_state_t state() const;

	/*
	 * The list read, changed and written back as one step, across every
	 * BeerSSH of this account. `what` answers whether it changed anything;
	 * nothing is written otherwise. False when it could not be written.
	 */
	bool change(const std::function<bool(bssh_ordered_state_t &)> &what, QString *why = nullptr);

	/* The file taken away: a window closed with nothing in it. */
	void forget();

	/*
	 * Being the window that shows it: one at a time, and for as long as
	 * this lives. False when another holds it after `wait_ms`.
	 */
	bool claim(int wait_ms = 0);
	void release();
	bool is_claimed_elsewhere() const;

	/* Says changed() when anybody writes it, this one included. */
	void watch();

signals:
	void changed();

private:
	QString path() const;

	QString m_directory;
	QString m_name;
	std::unique_ptr<QLockFile> m_held;
	QFileSystemWatcher *m_watcher = nullptr;
	QTimer *m_settle = nullptr;
};

#endif /* BSSH_ORDERED_LIST_H */
