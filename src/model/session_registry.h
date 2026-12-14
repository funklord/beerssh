#ifndef BSSH_SESSION_REGISTRY_H
#define BSSH_SESSION_REGISTRY_H

#include <QHash>
#include <QList>
#include <QObject>

#include "model/profile.h"

class bssh_conn_manager;
class bssh_session;

/*
 * bssh_session_registry -- where sessions live (project.md sec 3, core
 * principle 2).
 *
 * The registry owns every session; views borrow them. That single
 * arrangement is what makes four otherwise-painful things fall out:
 * switching tabs, collapsing split panes back to tabs on a small screen
 * (sec 8.2), surviving Android activity recreation, and staying connected
 * in the background with no window at all (sec 5).
 *
 * It is also what the notification and tray tooltip count (sec 5.2): "2
 * sessions connected" is a fact about the registry, never about how many
 * panes happen to be on screen.
 *
 * Process-wide and single, even when the desktop grows more than one
 * window (sec 8.4): a second window is another view onto these sessions,
 * not another set of them.
 */
class bssh_session_registry : public QObject {
	Q_OBJECT

public:
	explicit bssh_session_registry(QObject *parent = nullptr);

	/*
	 * Whether a notification a remote asked for (sec 7.0d) is shown: only
	 * to somebody not looking at the session, which is a session off
	 * screen or BeerSSH not the application in front. Its own function so
	 * the rule can be tested without a desktop to put an app in front.
	 */
	static bool shows_notification(bool on_screen, Qt::ApplicationState state) {
		return !on_screen || state != Qt::ApplicationActive;
	}

	/*
	 * The one registry this process has (sec 3, core principle 2; sec
	 * 8.4).
	 *
	 * A window is a VIEW onto it, never an owner of one. That was
	 * already the design and the window owned one anyway, which made a
	 * second top-level window impossible to add correctly: it would have
	 * brought a second registry with it, and sec 8.4 says in as many
	 * words not to let it.
	 *
	 * It is also the seam a client/server split would cut along. The
	 * intention is that windows behave as though they were separate
	 * processes talking to a session server -- so a window asks this
	 * object for sessions and never reaches into another window. Today
	 * the call is a pointer dereference; later it can be a message,
	 * without every caller changing.
	 *
	 * Tests construct their own instead of using this, which is why it
	 * is a shared default rather than the only way to get one.
	 */
	static bssh_session_registry *shared();

	bssh_session *create(const bssh_profile_t &profile);

	/* Destroys the session and its connection. */
	void close(bssh_session *session);

	/* Moving sessions between processes (sec 8.4): an imported session
	 * joins, a given one leaves without being disconnected. */
	void adopt(bssh_session *session);
	void release(bssh_session *session);

	/*
	 * Released because another BeerSSH took it (sec 8.4): the same as
	 * release(), and says so first, so a window left with nothing can go
	 * -- which a window emptied any other way must not, if it is the last.
	 */
	void give_away(bssh_session *session);

	const QList<bssh_session *> &sessions() const { return m_sessions; }
	int count() const { return m_sessions.size(); }
	int live_count() const;

	/*
	 * What the notification and the tray say (sec 5.2). Connected means
	 * the state itself: live_count() also holds the sessions dialling,
	 * so a session retrying a dead host read "1 session connected" for
	 * each attempt and "0" between them -- seen on the Fold, 2026-11-05.
	 * Connecting is everything still on its way there, a reconnect waiting
	 * out its backoff included. Waiting is a session out of attempts: nothing
	 * dials until the network changes, which may be never, so a server that
	 * went away read "1 session connecting" for six hours on the Fold,
	 * 2026-11-06. Asking is a session stopped on a question for a person,
	 * bssh_session::asking(), and is not counted as connecting.
	 */
	int connected_count() const;
	int connecting_count() const;
	int waiting_count() const;
	int asking_count() const;

	/*
	 * Any of those four: a session that ending the process would lose.
	 * live_count() is not this, being 0 between two reconnect attempts,
	 * so an upgrade's old program quit with the session it could not give.
	 */
	bool has_unfinished_sessions() const;

	bssh_conn_manager *conn_manager_for(bssh_session *session) const;

	/*
	 * Writes down the scrollback of every session whose host keeps it
	 * (bssh_kept_scrollback) -- for the moments a session may be lost
	 * without being closed: the app quitting, and on a phone the app
	 * going to the background, after which Android may end it unasked.
	 * A session closed through close() is written down there.
	 */
	void save_kept_scrollback();

	/*
	 * Whether any session's host asks for the computer to be kept awake
	 * while connected (bssh_profile_t::keep_awake). Connecting and
	 * reconnecting count, the wait between two attempts included, when
	 * is_live() is false: a build waiting on a dropped link to come back
	 * is still a build a sleep would lose. One that is disconnected and
	 * not coming back asks for nothing, and nor does one out of attempts:
	 * its wait has no end, so one server gone would hold a laptop awake
	 * until the battery ran out. A session stopped on a question asks for
	 * nothing either, for the same reason.
	 */
	bool keeps_awake() const;

	bssh_session *at(int index) const;
	int index_of(bssh_session *session) const;

	/*
	 * Reorders a session, for sec 8.3's drag-to-reorder.
	 *
	 * The ORDER lives here rather than in the tab bar, and that is the
	 * whole point of the method. Everything that acts on a tab -- close,
	 * the context menu, switching -- turns a tab index into a session
	 * with at(), so tab order and registry order are one thing. Let a
	 * dragged tab change only the bar and the two disagree until the next
	 * rebuild, which reads the registry and silently puts the tabs back;
	 * in between, closing a tab closes whichever session used to be
	 * there. Out of range or a no-op move does nothing and says nothing.
	 */
	void move(int from, int to);

signals:
	void session_added(bssh_session *session);

	/* Emitted before the session is destroyed, so views can detach. */
	void session_closing(bssh_session *session);

	/*
	 * A view has taken this session over, and any other view showing it
	 * must let go (sec 8.4: shown in exactly one place).
	 *
	 * Broadcast through the registry rather than passed between windows,
	 * because windows are meant to behave as though they were separate
	 * processes -- no window holds a pointer to another. The adopter
	 * emits this and then takes the session, so it is unaffected by its
	 * own announcement; everyone else drops it.
	 *
	 * The session is NOT closing and nothing about it changes. Only which
	 * view shows it does, which is why this is separate from
	 * session_closing: a view that treated a move as a close would tear
	 * down the very session being handed to somebody else.
	 */
	void session_taken(bssh_session *session);

	/* Another process has taken this session; see give_away(). */
	void session_given_away(bssh_session *session);

	/* Any add, close, title or state change -- for the tab bar and the
	 * platform's session count. */
	void changed();

private:
	/* Live, or due to dial again when a backoff ends. */
	bool on_its_way(bssh_session *session) const;

	/* What create() and adopt() share: registered, and wired. */
	void attach(bssh_session *session);

	QList<bssh_session *> m_sessions;
	QHash<bssh_session *, bssh_conn_manager *> m_managers;
};

#endif /* BSSH_SESSION_REGISTRY_H */
