#ifndef BSSH_SESSION_LISTER_H
#define BSSH_SESSION_LISTER_H

#include <QHash>
#include <QList>
#include <QObject>
#include <QPointer>

#include <functional>

#include "model/multiplexer.h"

class QTimer;
class bssh_main_window;
class bssh_session;
class bssh_ssh_session;
struct bssh_profile_t;

/*
 * What screen and tmux have running on a host, for an ordered window to
 * pick from (project.md sec 8.1a) before it has a terminal there.
 *
 * Asked through a terminal the window has on that host when there is one.
 * This computer needs none. Any other host is logged in to for it, on a
 * connection nothing shows, which asks for what a login asks for as any
 * other does; it is kept a minute, so that adding what was picked does not
 * ask for the password again (bssh_session::take_login_from).
 */
class bssh_session_lister : public QObject {
	Q_OBJECT

public:
	struct answer_t {
		/* False when the host was not reached or could not say: not "none". */
		bool answered = false;
		QList<bssh_mux_session_t> sessions;
		QString why;
	};
	using then_t = std::function<void(const answer_t &)>;

	bssh_session_lister(bssh_main_window *window, QObject *parent);
	~bssh_session_lister() override;

	/* `host` is the entry's host_key(); `through` a terminal there, or null. */
	void look(const QString &host, const bssh_profile_t &profile, bssh_session *through, const then_t &then);

	/* The login kept for that host, or null. */
	bssh_session *login(const QString &host) const;

	/* One of ours: the window asks its questions though it does not show it. */
	bool owns(const bssh_session *session) const;

	/* The logins no longer needed are let go of. */
	void stop();

private:
	void log_in(const QString &host, const bssh_profile_t &profile);
	void ask(const QString &host, bssh_session *session, int tries);
	void settle(const QString &host, const answer_t &answer);
	void let_go(const QString &host);

	struct login_t {
		QPointer<bssh_session> session;
		QTimer *leaving = nullptr;
		QString why;
	};

	bssh_main_window *m_window;
	bssh_ssh_session *m_here = nullptr;
	QHash<QString, QList<then_t>> m_waiting;
	QHash<QString, login_t> m_logins;
};

#endif /* BSSH_SESSION_LISTER_H */
