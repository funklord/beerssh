#ifndef BSSH_ORDERED_WINDOW_H
#define BSSH_ORDERED_WINDOW_H

#include <QElapsedTimer>
#include <QHash>
#include <QPointer>
#include <QSet>
#include <QStringList>
#include <QWidget>

#include "model/ordered_list.h"

class QComboBox;
class QLabel;
class QLineEdit;
class QTimer;
class QToolButton;
class bssh_main_window;
class bssh_session;
struct bssh_profile_t;

/*
 * What makes a window an ordered window (project.md sec 8.1a): it keeps the
 * window's terminals the same as a bssh_ordered_list, whoever changes it.
 *
 * The list leads. Adding and removing, in the window or from a shell, is a
 * change to the file; this then opens what the window lacks, closes what
 * the list no longer has -- which detaches, the session living on -- and
 * lays the rest out in the list's order. The window's own changes go the
 * same way round: a terminal dragged to another place, or ended, or closed
 * by its menu, is written to the list.
 *
 * Ended means its session or shell is over. A connection lost is not: the
 * terminal keeps its place and reconnects, or a network drop would empty
 * the window. Nor is it when several on one host end in the same moment,
 * which is that host going down and not somebody typing exit.
 *
 * Also the bar over the panes, with a field for the name.
 */
class bssh_ordered_window : public QWidget {
	Q_OBJECT

public:
	bssh_ordered_window(const QString &name, bssh_main_window *window, QWidget *parent);
	~bssh_ordered_window() override;

	QString name() const { return m_list.name(); }
	bssh_ordered_list *list() { return &m_list; }

	/*
	 * Takes the list and shows it, `places` in place of its own if valid,
	 * and with `last_asked` the terminal last added or asked for.
	 * `taken` are terminals already running, by their entries' keys: a new
	 * version's, from the old one (sec 8.4). False when another window has
	 * it, which is then asked to come to the front.
	 */
	bool start(const QSize &places, bool last_asked = false, const QHash<QString, bssh_session *> &taken = {});

	bool holds(bssh_session *session) const { return !key_of(session).isEmpty(); }
	QString key_of(bssh_session *session) const;

	/* The name field, ready to be typed in; on that host if one is given. */
	void ask_for_name(int profile_id = 0);

	/* A terminal's own "Remove": out of the list, its session left running. */
	void remove_session(bssh_session *session);

	/* The window closing: an empty list goes, and nothing more is written. */
	void window_closing();
	void keep_geometry();

	/*
	 * A new version is taking every terminal over: the lists are let go of
	 * at once, or each one leaving would be taken off its list. Taken up
	 * again if it has not ended this program in half a minute.
	 */
	static void let_go_all();

	/* As long as two endings on one host are one event: see above. */
	static constexpr int TOGETHER_MS = 1000;

private:
	void add_typed();
	void remove_typed();
	void refresh_bar();
	void sync();
	void note_window_changed();
	void note_ended(bssh_session *session, int status);
	void settle_ended(const QString &key);
	void connect_waiting();
	void say(const QString &what);
	bssh_session *open(const bssh_ordered_entry_t &entry);
	bssh_profile_t profile_for(const bssh_ordered_entry_t &entry) const;

	struct ending_t {
		QString key;
		QString host;
		qint64 at;
	};

	bssh_ordered_list m_list;
	bssh_main_window *m_window;
	QLineEdit *m_name;
	QComboBox *m_host;
	QToolButton *m_add;
	QToolButton *m_remove;
	QLabel *m_note;
	QTimer *m_changed;

	QHash<QString, QPointer<bssh_session>> m_sessions;
	/* The list as last laid out, to tell a drag in the window from it. */
	QStringList m_order;
	QList<ending_t> m_endings;
	QElapsedTimer m_clock;

	/*
	 * Not connected yet. A host is sent one connection first and the rest
	 * once that is in: a wall of twenty-seven to one server at once is
	 * refused by its sshd (MaxStartups), and asks for a password as many
	 * times.
	 */
	QList<QPointer<bssh_session>> m_waiting;
	QSet<QString> m_hosts_in;
	static constexpr int AT_ONCE = 4;

	int m_shows_seen = 0;
	bool m_started = false;
	bool m_laid_out = false;
	bool m_syncing = false;
	bool m_let_go = false;
};

#endif /* BSSH_ORDERED_WINDOW_H */
