#include "ui/session_lister.h"

#include <QJsonObject>
#include <QLoggingCategory>
#include <QTimer>

#include "model/profile.h"
#include "model/session.h"
#include "ssh/ssh_session.h"
#include "ui/main_window.h"

Q_LOGGING_CATEGORY(bssh_lister_log, "bssh.ordered.list", QtInfoMsg)

namespace {

/* How long a login made to list a host is kept, for the terminal added next. */
const int KEPT_MS = 60000;

/* A terminal may be asking its host something else just then. */
const int ASK_AGAIN_MS = 250;
const int ASK_TIMES = 24;

} /* namespace */

bssh_session_lister::bssh_session_lister(bssh_main_window *window, QObject *parent)
    : QObject(parent), m_window(window) {
}

bssh_session_lister::~bssh_session_lister() = default;

bssh_session *bssh_session_lister::login(const QString &host) const {
	bssh_session *session = m_logins.value(host).session;
	return session && session->state() == bssh_ssh_session::CONNECTED ? session : nullptr;
}

bool bssh_session_lister::owns(const bssh_session *session) const {
	for (const login_t &each : m_logins)
		if (each.session == session) return true;
	return false;
}

void bssh_session_lister::look(const QString &host, const bssh_profile_t &profile, bssh_session *through,
                               const then_t &then) {
	/* One look answers everybody who asks while it is out. */
	QList<then_t> &waiting = m_waiting[host];
	waiting.append(then);
	if (waiting.size() > 1) return;

	if (profile.local) {
		/* Never connected: only what runs a command beside a shell is used. */
		if (!m_here) {
			m_here = bssh_ssh_session::create_local(QString(), QString(), this);
			connect(m_here, &bssh_ssh_session::side_output_ready, this, [this, host](const QByteArray &output) {
				settle(host, { bssh_mux_answered(output), bssh_mux_parse(output), QString() });
			});
		}
		m_here->run_on_the_side(bssh_mux_here_command());
		return;
	}
	if (!through) through = login(host);
	if (through) ask(host, through, ASK_TIMES);
	else log_in(host, profile);
}

void bssh_session_lister::log_in(const QString &host, const bssh_profile_t &wanted) {
	bssh_profile_t profile = wanted;
	/* It has to run something, and must not be a shell nobody sees. */
	profile.command = QStringList{ QStringLiteral("sleep 600") };
	profile.hold = true;

	bssh_session *session = new bssh_session(profile, this);
	QJsonObject settings = m_window->resolved_settings(profile);
	settings.remove(QStringLiteral("on_connect_command"));
	session->set_settings(settings);

	login_t made;
	made.session = session;
	made.leaving = new QTimer(session);
	made.leaving->setSingleShot(true);
	made.leaving->setInterval(KEPT_MS);
	connect(made.leaving, &QTimer::timeout, this, [this, host] { let_go(host); });
	m_logins.insert(host, made);

	/* The window's questions first: a host key, a password, a code. */
	m_window->wire_session(session);
	connect(session, &bssh_session::failed, this, [this, host](const QString &why) {
		if (m_logins.contains(host)) m_logins[host].why = why;
	});
	/* Queued: a refusal is said from inside the question that was cancelled. */
	connect(session, &bssh_session::state_changed, this, [this, host, held = QPointer<bssh_session>(session)] {
		if (!held || m_logins.value(host).session != held) return;
		const bssh_ssh_session::state_t state = held->state();
		if (state == bssh_ssh_session::CONNECTED) {
			if (m_waiting.contains(host) && !m_logins.value(host).leaving->isActive()) ask(host, held, ASK_TIMES);
			return;
		}
		if (state != bssh_ssh_session::DISCONNECTED && state != bssh_ssh_session::FAILED) return;
		const QString why = m_logins.value(host).why;
		qCInfo(bssh_lister_log, "the login to %s to list its sessions ended: %s", qPrintable(held->profile().target()),
		       why.isEmpty() ? "closed" : qPrintable(why));
		let_go(host);
		settle(host, { false, {}, why });
	}, Qt::QueuedConnection);
	qCInfo(bssh_lister_log, "logging in to %s to list its screen and tmux sessions",
	       qPrintable(profile.target()));
	m_window->connect_session(session);
}

void bssh_session_lister::ask(const QString &host, bssh_session *session, int tries) {
	if (!m_waiting.contains(host)) return;
	if (QTimer *leaving = m_logins.value(host).leaving) leaving->start();
	if (session && session->state() == bssh_ssh_session::CONNECTED) {
		const QMetaObject::Connection answer = connect(session, &bssh_session::what_runs_listed, this,
		        [this, host](bool answered, const QList<bssh_mux_session_t> &found) {
			settle(host, { answered, found, QString() });
		}, Qt::SingleShotConnection);
		if (session->list_what_runs()) return;
		disconnect(answer);
		if (tries > 0) {
			QTimer::singleShot(ASK_AGAIN_MS, this, [this, host, held = QPointer<bssh_session>(session), tries] {
				ask(host, held, tries - 1);
			});
			return;
		}
	}
	qCWarning(bssh_lister_log, "the sessions of a host were not listed: %s",
	          tries > 0 ? "its connection went" : "it was busy with another question");
	settle(host, {});
}

void bssh_session_lister::settle(const QString &host, const answer_t &answer) {
	const QList<then_t> waiting = m_waiting.take(host);
	qCDebug(bssh_lister_log, "%lld sessions listed, %s", qint64(answer.sessions.size()),
	        answer.answered ? "answered" : "not answered");
	for (const then_t &then : waiting) then(answer);
}

void bssh_session_lister::let_go(const QString &host) {
	const login_t login = m_logins.take(host);
	if (!login.session) return;
	m_window->m_wired_sessions.remove(login.session);
	m_window->m_remember_once_in.remove(login.session);
	login.session->disconnect(this);
	if (login.session->is_live()) login.session->disconnect_from_host();
	login.session->deleteLater();
}

void bssh_session_lister::stop() {
	/* Not one still logging in: a question of its may be open, and uses it. */
	const QStringList hosts = m_logins.keys();
	for (const QString &host : hosts)
		if (login(host)) let_go(host);
}
