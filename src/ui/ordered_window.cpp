#include "ui/ordered_window.h"

#include <algorithm>
#include <climits>

#include <QComboBox>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QLoggingCategory>
#include <QTimer>
#include <QToolButton>

#include "model/multiplexer.h"
#include "model/profile_store.h"
#include "model/session.h"
#include "model/session_registry.h"
#include "model/size_hold.h"
#include "ui/layout_manager.h"
#include "ui/main_window.h"
#include "ui/pane_container.h"
#include "ui/terminal_view.h"

Q_LOGGING_CATEGORY(bssh_ordered_log, "bssh.ordered", QtInfoMsg)

namespace {

QList<bssh_ordered_window *> &open_windows() {
	static QList<bssh_ordered_window *> windows;
	return windows;
}

/* A new version that never ended this one: the terminals it left are ours. */
const int TAKE_UP_AGAIN_MS = 30000;

/* An entry as a log names it. */
QByteArray said(const QString &key) {
	return QString(key).replace(QLatin1Char('\n'), QLatin1String(" on ")).toUtf8();
}

} /* namespace */

bssh_ordered_window::bssh_ordered_window(const QString &name, bssh_main_window *window, QWidget *parent)
    : QWidget(parent),
      m_list(window->profile_store()->directory(), name),
      m_window(window),
      m_name(new QLineEdit(this)),
      m_host(new QComboBox(this)),
      m_add(new QToolButton(this)),
      m_remove(new QToolButton(this)),
      m_note(new QLabel(this)),
      m_changed(new QTimer(this)) {
	setObjectName(QStringLiteral("ordered_bar"));
	open_windows().append(this);
	m_clock.start();

	m_name->setObjectName(QStringLiteral("ordered_name"));
	m_name->setPlaceholderText(tr("Name of a screen or tmux session"));
	m_name->setToolTip(tr("The session of this name is joined, or started if there is none. "
	                      "Write tmux:name or screen:name to say which it is."));
	m_name->setClearButtonEnabled(true);
	m_host->setObjectName(QStringLiteral("ordered_host"));
	m_host->setAccessibleName(tr("Where the session is"));
	m_host->setToolTip(tr("This computer, a saved host, or user@host typed here"));
	m_host->setEditable(true);
	m_host->setInsertPolicy(QComboBox::NoInsert);
	m_add->setObjectName(QStringLiteral("ordered_add"));
	m_add->setText(tr("Add"));
	m_add->setToolTip(tr("At the end, or show it if it is here already"));
	m_remove->setObjectName(QStringLiteral("ordered_remove"));
	m_remove->setText(tr("Remove"));
	m_remove->setToolTip(tr("Its session goes on running, and the terminals after it move up"));
	m_note->setObjectName(QStringLiteral("ordered_note"));

	QHBoxLayout *row = new QHBoxLayout(this);
	row->setContentsMargins(4, 2, 4, 2);
	row->addWidget(m_name, 2);
	row->addWidget(m_host, 1);
	row->addWidget(m_add);
	row->addWidget(m_remove);
	row->addWidget(m_note, 2);

	connect(m_name, &QLineEdit::returnPressed, this, &bssh_ordered_window::add_typed);
	connect(m_host->lineEdit(), &QLineEdit::returnPressed, this, &bssh_ordered_window::add_typed);
	connect(m_name, &QLineEdit::textChanged, this, [this] {
		say(QString());
		refresh_bar();
	});
	connect(m_host, &QComboBox::editTextChanged, this, &bssh_ordered_window::refresh_bar);
	connect(m_add, &QToolButton::clicked, this, &bssh_ordered_window::add_typed);
	connect(m_remove, &QToolButton::clicked, this, &bssh_ordered_window::remove_typed);

	/* The hosts there are, kept as they change. */
	const auto fill = [this] {
		const QString typed = m_host->currentText();
		const QSignalBlocker quiet(m_host);
		m_host->clear();
		m_host->addItem(tr("This computer"), 0);
		for (const bssh_profile_t &profile : m_window->profile_store()->profiles())
			m_host->addItem(profile.name.isEmpty() ? profile.target() : profile.name, profile.id);
		const int at = m_host->findText(typed);
		if (at >= 0) m_host->setCurrentIndex(at);
		else if (!typed.isEmpty()) m_host->setEditText(typed);
	};
	fill();
	connect(m_window->profile_store(), &bssh_profile_store::changed, this, fill);

	/*
	 * Once for each turn of the loop, and from outside whatever changed the
	 * window: closing one terminal is several signals, one of them from
	 * inside the registry.
	 */
	m_changed->setSingleShot(true);
	m_changed->setInterval(0);
	connect(m_changed, &QTimer::timeout, this, &bssh_ordered_window::note_window_changed);
	connect(m_window->layout_manager(), &bssh_layout_manager::layout_changed, m_changed, qOverload<>(&QTimer::start));
	connect(m_window->registry(), &bssh_session_registry::changed, m_changed, qOverload<>(&QTimer::start));
	connect(&m_list, &bssh_ordered_list::changed, this, &bssh_ordered_window::sync);
	refresh_bar();
}

bssh_ordered_window::~bssh_ordered_window() {
	open_windows().removeAll(this);
}

bool bssh_ordered_window::start(const QSize &places, bool last_asked, const QHash<QString, bssh_session *> &taken) {
	/* A new version waits a little for the old one to let go of it. */
	if (!m_list.claim(taken.isEmpty() ? 0 : 3000)) {
		qCInfo(bssh_ordered_log, "the ordered window \"%s\" is open already, so it is asked to come forward",
		       qPrintable(m_list.name()));
		m_list.change([](bssh_ordered_state_t &state) {
			state.show_key.clear();
			++state.shows;
			return true;
		});
		return false;
	}
	for (auto it = taken.cbegin(); it != taken.cend(); ++it) m_sessions.insert(it.key(), it.value());
	const bool made = m_list.change([&places, this](bssh_ordered_state_t &state) {
		if (!places.isValid() && m_list.exists()) return false;
		if (places.isValid()) state.places = places;
		return true;
	});
	if (!made) say(tr("This window cannot be kept: its list could not be written."));
	m_shows_seen = m_list.state().shows - (last_asked ? 1 : 0);
	m_list.watch();
	m_started = true;
	sync();
	return true;
}

QString bssh_ordered_window::key_of(bssh_session *session) const {
	if (!session) return QString();
	for (auto it = m_sessions.cbegin(); it != m_sessions.cend(); ++it)
		if (it.value() == session) return it.key();
	return QString();
}

bssh_profile_t bssh_ordered_window::profile_for(const bssh_ordered_entry_t &entry) const {
	bssh_profile_t profile;
	if (entry.profile_id > 0) profile = m_window->profile_store()->profile(entry.profile_id);
	else if (!entry.target.isEmpty()) profile = bssh_profile_t::from_target(entry.target);
	else profile = bssh_profile_t::local_shell();
	if (!profile.is_valid()) return profile;

	profile.name = entry.name;
	profile.name_given = true;
	profile.command = bssh_mux_named_command(entry.name, entry.kind != bssh_ordered_entry_t::TMUX,
	                                         entry.kind != bssh_ordered_entry_t::SCREEN, profile.local);
	/* This closes it, or keeps it: see note_ended. */
	profile.hold = true;
	return profile;
}

bssh_session *bssh_ordered_window::open(const bssh_ordered_entry_t &entry) {
	const bssh_profile_t profile = profile_for(entry);
	if (!profile.is_valid()) {
		qCWarning(bssh_ordered_log, "\"%s\" is on a saved host that is there no more, so it is not opened",
		          said(entry.key()).constData());
		return nullptr;
	}
	return m_window->prepare_profile(profile);
}

/*
 * The window made the same as the list. Everything here happens under one
 * hold of the sizes and one build of the panes, so that a terminal keeps the
 * size it had and one that moves up is told nothing.
 */
void bssh_ordered_window::sync() {
	if (!m_started || m_syncing || m_let_go || m_window->m_closing) return;
	/* What the window has changed goes into the list before it is read. */
	if (m_changed->isActive()) {
		m_changed->stop();
		note_window_changed();
	}
	m_syncing = true;
	const bssh_ordered_state_t state = m_list.state();
	bssh_layout_manager *layout = m_window->layout_manager();
	{
		const bssh_size_hold_t hold;
		m_window->panes()->defer_refresh(true);
		layout->set_places(state.places);

		const QStringList known = m_sessions.keys();
		for (const QString &key : known) {
			if (state.index_of(key) >= 0) continue;
			const QPointer<bssh_session> gone = m_sessions.take(key);
			qCInfo(bssh_ordered_log, "\"%s\" left the ordered window \"%s\", its session left running",
			       said(key).constData(), qPrintable(m_list.name()));
			if (gone) m_window->registry()->close(gone);
		}

		QList<bssh_session *> order;
		m_order.clear();
		for (const bssh_ordered_entry_t &entry : state.entries) {
			bssh_session *session = m_sessions.value(entry.key());
			if (!session) {
				session = open(entry);
				if (!session) continue;
				qCInfo(bssh_ordered_log, "\"%s\" opened in the ordered window \"%s\"",
				       said(entry.key()).constData(), qPrintable(m_list.name()));
				m_sessions.insert(entry.key(), session);
				m_waiting.append(session);
				connect(session, &bssh_session::state_changed, this, &bssh_ordered_window::connect_waiting);
			} else if (!m_window->m_shown.contains(session)) {
				m_window->adopt_session(session);
			}
			/* A taken one too, which is why it is not with the opening. */
			disconnect(session, &bssh_session::shell_exited, this, nullptr);
			connect(session, &bssh_session::shell_exited, this,
			        [this, session](int status) { note_ended(session, status); });
			order.append(session);
			m_order.append(entry.key());
		}
		/* Opened on the first workspace, and afterwards left on its own. */
		layout->set_order(order, m_laid_out ? nullptr : order.value(0));
		m_laid_out = true;
		m_window->panes()->defer_refresh(false);
	}

	bssh_session *shown = m_sessions.value(state.show_key);
	if (state.shows != m_shows_seen) {
		m_shows_seen = state.shows;
		if (shown) m_window->show_session(shown);
		m_window->come_back();
		m_window->raise();
		m_window->activateWindow();
	} else if (!m_window->layout_manager()->intent().contains(m_window->m_current)) {
		m_window->show_session(layout->intent().value(0));
	}
	m_syncing = false;
	m_window->on_registry_changed();
	m_changed->stop();
	refresh_bar();
	connect_waiting();
}

/*
 * The window against the list it was last laid out from: what it shows no
 * more goes from the list, and another order is the list's new one.
 */
void bssh_ordered_window::note_window_changed() {
	if (!m_started || m_syncing || m_let_go || m_window->m_closing) return;

	QStringList gone;
	for (auto it = m_sessions.cbegin(); it != m_sessions.cend(); ++it)
		if (!it.value() || !m_window->m_shown.contains(it.value())) gone.append(it.key());
	QStringList order;
	for (bssh_session *each : m_window->layout_manager()->order()) {
		const QString key = key_of(each);
		if (!key.isEmpty() && !gone.contains(key)) order.append(key);
	}
	QStringList was = m_order;
	for (const QString &key : gone) was.removeAll(key);
	const bool moved = order != was && order.size() == was.size();
	if (gone.isEmpty() && !moved) return;

	m_list.change([&](bssh_ordered_state_t &state) {
		bool changed = false;
		for (const QString &key : gone) changed = state.remove(key) || changed;
		if (!moved) return changed;
		/* Ours in our order; one a shell has just added keeps its place last. */
		QList<bssh_ordered_entry_t> entries;
		for (const QString &key : order) {
			const int at = state.index_of(key);
			if (at >= 0) entries.append(state.entries.takeAt(at));
		}
		state.entries = entries + state.entries;
		return true;
	});
	for (const QString &key : gone) m_sessions.remove(key);
	m_order = order;
	refresh_bar();
}

void bssh_ordered_window::note_ended(bssh_session *session, int status) {
	const QString key = key_of(session);
	if (key.isEmpty() || m_let_go || m_window->m_closing) return;
	if (status == BSSH_MUX_NONE_HERE) {
		qCWarning(bssh_ordered_log, "\"%s\" stays to be read: its host has no screen or tmux to run",
		          said(key).constData());
		return;
	}
	const QString host = key.section(QLatin1Char('\n'), 1);
	m_endings.append({ key, host, m_clock.elapsed() });
	QTimer::singleShot(TOGETHER_MS, this, [this, key] { settle_ended(key); });
}

void bssh_ordered_window::settle_ended(const QString &key) {
	int at = -1;
	for (int i = 0; i < m_endings.size(); ++i)
		if (m_endings.at(i).key == key) at = i;
	if (at < 0) return;
	const ending_t mine = m_endings.at(at);
	int together = 0;
	for (const ending_t &each : m_endings)
		if (each.host == mine.host && qAbs(each.at - mine.at) < TOGETHER_MS) ++together;
	/* Looked at by the others for as long as they could be one event. */
	const qint64 now = m_clock.elapsed();
	m_endings.erase(std::remove_if(m_endings.begin(), m_endings.end(), [now](const ending_t &each) {
		return now - each.at > 3 * TOGETHER_MS;
	}), m_endings.end());

	bssh_session *session = m_sessions.value(key);
	if (!session || session->is_live()) return;
	if (together > 1) {
		qCInfo(bssh_ordered_log, "\"%s\" keeps its place: %d terminals ended on its host at once, "
		       "which is the host going down", said(key).constData(), together);
		return;
	}
	remove_session(session);
}

void bssh_ordered_window::remove_session(bssh_session *session) {
	const QString key = key_of(session);
	if (key.isEmpty()) return;
	m_list.change([&key](bssh_ordered_state_t &state) { return state.remove(key); });
	sync();
}

void bssh_ordered_window::connect_waiting() {
	QHash<QString, int> under_way;
	for (auto it = m_sessions.cbegin(); it != m_sessions.cend(); ++it) {
		if (!it.value() || m_waiting.contains(it.value())) continue;
		const QString host = it.key().section(QLatin1Char('\n'), 1);
		const bssh_ssh_session::state_t state = it.value()->state();
		if (state == bssh_ssh_session::CONNECTED) m_hosts_in.insert(host);
		else if (it.value()->is_live()) ++under_way[host];
	}
	QList<QPointer<bssh_session>> now;
	for (const QPointer<bssh_session> &session : std::as_const(m_waiting)) {
		const QString key = key_of(session);
		if (key.isEmpty()) continue;
		const QString host = key.section(QLatin1Char('\n'), 1);
		const int most = session->profile().local ? INT_MAX : m_hosts_in.contains(host) ? AT_ONCE : 1;
		if (under_way.value(host) >= most) continue;
		++under_way[host];
		now.append(session);
	}
	for (const QPointer<bssh_session> &session : std::as_const(now)) m_waiting.removeAll(session);
	m_waiting.removeAll(QPointer<bssh_session>());
	/* Out of the list first: connecting says its state, which comes here. */
	for (const QPointer<bssh_session> &session : std::as_const(now))
		if (session) m_window->connect_session(session);
}

void bssh_ordered_window::ask_for_name(int profile_id) {
	const int at = m_host->findData(profile_id);
	if (at >= 0) m_host->setCurrentIndex(at);
	show();
	m_name->setFocus();
	m_name->selectAll();
}

namespace {

/* What the bar says: an entry, or false with why not. */
bool read_bar(const QString &name, const QComboBox *host, bssh_ordered_entry_t &entry, QString *why) {
	if (!bssh_ordered_entry_t::read_name(name, entry, why)) return false;
	const QString where = host->currentText().trimmed();
	const int at = where.isEmpty() ? 0 : host->findText(where);
	entry.profile_id = at >= 0 ? host->itemData(at).toInt() : 0;
	entry.target = at >= 0 ? QString() : where;
	return true;
}

} /* namespace */

void bssh_ordered_window::add_typed() {
	bssh_ordered_entry_t entry;
	QString why;
	if (!read_bar(m_name->text(), m_host, entry, &why)) {
		say(why);
		return;
	}
	if (!m_list.change([&entry](bssh_ordered_state_t &state) {
		state.add(entry);
		return true;
	}, &why)) {
		say(tr("Not added: %1").arg(why));
		return;
	}
	m_name->clear();
	sync();
	if (bssh_terminal_view *view = m_window->panes()->focused_view()) view->setFocus();
}

void bssh_ordered_window::remove_typed() {
	bssh_ordered_entry_t entry;
	QString why;
	if (!read_bar(m_name->text(), m_host, entry, &why)) {
		say(why);
		return;
	}
	/* By its name alone where only one host has it. */
	const bssh_ordered_state_t state = m_list.state();
	const QList<bssh_ordered_entry_t> named = state.named(entry.name);
	QString key = entry.key();
	if (state.index_of(key) < 0 && named.size() == 1) key = named.first().key();
	if (state.index_of(key) < 0) {
		say(named.isEmpty() ? tr("There is no %1 here.").arg(entry.name)
		                    : tr("%1 is here on several hosts: choose which.").arg(entry.name));
		return;
	}
	m_list.change([&key](bssh_ordered_state_t &now) { return now.remove(key); });
	m_name->clear();
	sync();
	if (bssh_terminal_view *view = m_window->panes()->focused_view()) view->setFocus();
}

void bssh_ordered_window::refresh_bar() {
	const bool named = !m_name->text().trimmed().isEmpty();
	m_add->setEnabled(named);
	m_remove->setEnabled(named && !m_sessions.isEmpty());
}

void bssh_ordered_window::say(const QString &what) {
	m_note->setText(what);
}

void bssh_ordered_window::window_closing() {
	if (m_let_go || !m_started) return;
	if (m_list.state().entries.isEmpty()) m_list.forget();
	else keep_geometry();
	m_let_go = true;
	m_list.release();
}

void bssh_ordered_window::keep_geometry() {
	if (m_let_go || !m_started) return;
	const QRect at(m_window->pos(), m_window->size());
	m_list.change([&at](bssh_ordered_state_t &state) {
		if (state.geometry == at) return false;
		state.geometry = at;
		return true;
	});
}

void bssh_ordered_window::let_go_all() {
	for (bssh_ordered_window *each : open_windows()) {
		if (each->m_let_go || !each->m_started) continue;
		qCInfo(bssh_ordered_log, "the ordered window \"%s\" is let go of for a new version to take",
		       qPrintable(each->name()));
		each->m_let_go = true;
		each->m_list.release();
		QTimer::singleShot(TAKE_UP_AGAIN_MS, each, [each] {
			if (each->m_window->m_closing) return;
			each->m_let_go = false;
			if (each->m_list.claim()) {
				each->sync();
				return;
			}
			/* The new version has it: what is left here is there already. */
			each->m_let_go = true;
			each->m_window->close();
		});
	}
}
