#include "ui/ordered_window.h"

#include <algorithm>
#include <climits>

#include <QAbstractItemView>
#include <QComboBox>
#include <QCompleter>
#include <QFocusEvent>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QLoggingCategory>
#include <QStandardItemModel>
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
#include "ui/session_lister.h"
#include "ui/terminal_view.h"

Q_LOGGING_CATEGORY(bssh_ordered_log, "bssh.ordered", QtInfoMsg)

namespace {

QList<bssh_ordered_window *> &open_windows() {
	static QList<bssh_ordered_window *> windows;
	return windows;
}

/* A new version that never ended this one: the terminals it left are ours. */
const int TAKE_UP_AGAIN_MS = 30000;

/* What goes in the field for a row of the picker, which reads otherwise. */
const int NAME_ROLE = Qt::UserRole + 1;

/* The host the bar is on, as an entry with no name. */
bssh_ordered_entry_t read_host(const QComboBox *host) {
	bssh_ordered_entry_t entry;
	const QString where = host->currentText().trimmed();
	const int at = where.isEmpty() ? 0 : host->findText(where);
	entry.profile_id = at >= 0 ? host->itemData(at).toInt() : 0;
	entry.target = at >= 0 ? QString() : where;
	return entry;
}

/* What the bar says: an entry, or false with why not. */
bool read_bar(const QString &name, const QComboBox *host, bssh_ordered_entry_t &entry, QString *why) {
	entry = read_host(host);
	return bssh_ordered_entry_t::read_name(name, entry, why);
}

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
      m_pick(new QToolButton(this)),
      m_add(new QToolButton(this)),
      m_start(new QToolButton(this)),
      m_remove(new QToolButton(this)),
      m_note(new QLabel(this)),
      m_changed(new QTimer(this)),
      m_lister(new bssh_session_lister(window, this)),
      m_running(new QStandardItemModel(this)),
      m_offer(new QCompleter(m_running, this)) {
	setObjectName(QStringLiteral("ordered_bar"));
	open_windows().append(this);
	m_clock.start();

	m_name->setObjectName(QStringLiteral("ordered_name"));
	m_name->setPlaceholderText(tr("Choose or type a screen or tmux session"));
	m_name->setToolTip(tr("Choose one that is running, or type its name. "
	                      "Write tmux:name or screen:name to say which it is."));
	m_name->setClearButtonEnabled(true);
	m_offer->setCompletionRole(NAME_ROLE);
	m_offer->setFilterMode(Qt::MatchContains);
	m_offer->setCaseSensitivity(Qt::CaseInsensitive);
	m_offer->setMaxVisibleItems(16);
	m_name->setCompleter(m_offer);
	m_name->installEventFilter(this);
	/* After the completer's own, and so before it. */
	m_offer->popup()->installEventFilter(this);
	m_pick->setObjectName(QStringLiteral("ordered_pick"));
	m_pick->setArrowType(Qt::DownArrow);
	m_pick->setAccessibleName(tr("Sessions running there"));
	m_pick->setToolTip(tr("The screen and tmux sessions running there, logging in first if need be"));
	m_host->setObjectName(QStringLiteral("ordered_host"));
	m_host->setAccessibleName(tr("Where the session is"));
	m_host->setToolTip(tr("This computer, a saved host, or user@host typed here"));
	m_host->setEditable(true);
	m_host->setInsertPolicy(QComboBox::NoInsert);
	m_add->setObjectName(QStringLiteral("ordered_add"));
	m_add->setText(tr("Add"));
	m_add->setToolTip(tr("The running session of this name, at the end, or show it if it is here already"));
	m_start->setObjectName(QStringLiteral("ordered_start"));
	m_start->setText(tr("Start New"));
	m_start->setToolTip(tr("A new session of this name, in screen, or in tmux where there is no screen. "
	                       "One running already is joined."));
	m_remove->setObjectName(QStringLiteral("ordered_remove"));
	m_remove->setText(tr("Remove"));
	m_remove->setToolTip(tr("Its session goes on running, and the terminals after it move up"));
	m_note->setObjectName(QStringLiteral("ordered_note"));

	QHBoxLayout *row = new QHBoxLayout(this);
	row->setContentsMargins(4, 2, 4, 2);
	row->addWidget(m_name, 2);
	row->addWidget(m_pick);
	row->addWidget(m_host, 1);
	row->addWidget(m_add);
	row->addWidget(m_start);
	row->addWidget(m_remove);
	row->addWidget(m_note, 2);

	connect(m_name, &QLineEdit::returnPressed, this, &bssh_ordered_window::add_typed);
	connect(m_host->lineEdit(), &QLineEdit::returnPressed, this, &bssh_ordered_window::add_typed);
	connect(m_name, &QLineEdit::textChanged, this, [this] {
		say(QString());
		refresh_bar();
	});
	connect(m_host, &QComboBox::editTextChanged, this, [this] {
		/* Another host's sessions are no offer for this one. */
		m_running->clear();
		m_offer_waits = false;
		say(QString());
		refresh_bar();
	});
	connect(m_pick, &QToolButton::clicked, this, [this] { offer_running(true); });
	connect(m_add, &QToolButton::clicked, this, &bssh_ordered_window::add_typed);
	connect(m_start, &QToolButton::clicked, this, &bssh_ordered_window::start_typed);
	/* Queued: the field takes the name on the same signal, after this. */
	connect(m_offer, qOverload<const QString &>(&QCompleter::activated), this, [this](const QString &name) {
		if (name.isEmpty()) return;
		m_name->setText(name);
		add_typed();
	}, Qt::QueuedConnection);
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
	bssh_session *session = m_window->prepare_profile(profile);
	/* Listed just now over a login of its own: the same one lets this in. */
	if (const bssh_session *login = session ? m_lister->login(entry.host_key()) : nullptr)
		session->take_login_from(*login);
	return session;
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
	offer_running(false);
}

void bssh_ordered_window::add_typed() {
	bssh_ordered_entry_t entry;
	QString why;
	if (!read_bar(m_name->text(), m_host, entry, &why)) {
		say(why);
		return;
	}
	/* Here already: shown, whatever its host says. */
	if (m_list.state().index_of(entry.key()) >= 0) {
		add_entry(entry);
		return;
	}
	const QString typed = m_name->text();
	const QString where = m_host->currentText();
	say(tr("Looking for %1 on %2...").arg(entry.name, host_named(entry)));
	look(entry, [this, entry, typed, where](const QList<bssh_mux_session_t> &running) {
		/* Something else has been typed since: that is not asked for yet. */
		if (m_name->text() != typed || m_host->currentText() != where) return;
		const bool there = std::any_of(running.cbegin(), running.cend(), [&entry](const bssh_mux_session_t &each) {
			const bool tmux = each.kind == bssh_mux_session_t::TMUX;
			if (entry.kind == (tmux ? bssh_ordered_entry_t::SCREEN : bssh_ordered_entry_t::TMUX)) return false;
			return bssh_mux_plain_name(each) == entry.name;
		});
		if (there) {
			add_entry(entry);
			return;
		}
		qCInfo(bssh_ordered_log, "\"%s\" is not added: no session of that name among the %lld running there",
		       said(entry.key()).constData(), qint64(running.size()));
		say(tr("There is no session %1 on %2. Start New makes one.").arg(entry.written_name(), host_named(entry)));
	});
}

void bssh_ordered_window::start_typed() {
	bssh_ordered_entry_t entry;
	QString why;
	if (read_bar(m_name->text(), m_host, entry, &why)) add_entry(entry);
	else say(why);
}

/* The host asked, or what the login or the asking failed on said in the bar. */
void bssh_ordered_window::look(const bssh_ordered_entry_t &where,
                               const std::function<void(const QList<bssh_mux_session_t> &)> &then) {
	bssh_ordered_entry_t any = where;
	if (any.name.isEmpty()) any.name = tr("sessions");
	const bssh_profile_t profile = profile_for(any);
	if (!profile.is_valid()) {
		say(tr("%1 is not a host that can be reached.").arg(host_named(where)));
		return;
	}
	bssh_session *through = nullptr;
	for (auto it = m_sessions.cbegin(); it != m_sessions.cend(); ++it)
		if (it.key().section(QLatin1Char('\n'), 1) == where.host_key() && it.value()
		    && it.value()->state() == bssh_ssh_session::CONNECTED) through = it.value();
	m_lister->look(where.host_key(), profile, through, [this, where, then](const bssh_session_lister::answer_t &answer) {
		if (answer.answered) {
			then(answer.sessions);
			return;
		}
		if (read_host(m_host).host_key() != where.host_key()) return;
		say(answer.why.isEmpty() ? tr("The sessions on %1 could not be listed.").arg(host_named(where))
		                         : tr("The sessions on %1 could not be listed: %2").arg(host_named(where), answer.why));
	});
}

QString bssh_ordered_window::host_named(const bssh_ordered_entry_t &where) const {
	if (where.is_local()) return tr("this computer");
	const int at = m_host->findData(where.profile_id);
	return where.profile_id > 0 && at >= 0 ? m_host->itemText(at) : where.target;
}

void bssh_ordered_window::offer_running(bool asked) {
	const bssh_ordered_entry_t where = read_host(m_host);
	const QString host = where.host_key();
	if (!asked && !where.is_local() && !m_lister->login(host)) {
		/* Nobody is asked for a password for having clicked in a field. */
		const bool there = std::any_of(m_sessions.cbegin(), m_sessions.cend(), [this, &host](const QPointer<bssh_session> &each) {
			return each && each->state() == bssh_ssh_session::CONNECTED
			       && key_of(each).section(QLatin1Char('\n'), 1) == host;
		});
		if (!there) {
			say(tr("Not logged in to %1: the arrow does, and lists its sessions.").arg(host_named(where)));
			return;
		}
	}
	if (asked) say(tr("Asking %1 what is running...").arg(host_named(where)));
	look(where, [this, where, asked](const QList<bssh_mux_session_t> &running) {
		if (read_host(m_host).host_key() != where.host_key()) return;
		const bssh_ordered_state_t state = m_list.state();
		m_running->clear();
		QSet<QString> named;
		for (const bssh_mux_session_t &each : running) {
			const bool tmux = each.kind == bssh_mux_session_t::TMUX;
			const QString name = bssh_mux_plain_name(each);
			bssh_ordered_entry_t entry = where;
			const QString written = tmux ? QStringLiteral("tmux:") + name : name;
			const bool usable = bssh_ordered_entry_t::read_name(written, entry, nullptr);
			/* Two of one name are one here: only the first can be joined by it. */
			if (named.contains(written)) continue;
			named.insert(written);
			QString label = tr("%1   (%2, %3)").arg(name, tmux ? QStringLiteral("tmux") : QStringLiteral("screen"),
			                                        tmux && each.attached ? tr("%1, attached").arg(each.detail)
			                                                              : each.detail);
			if (usable && state.index_of(entry.key()) >= 0) label = tr("%1   in this window").arg(label);
			QStandardItem *item = new QStandardItem(label);
			item->setData(written, NAME_ROLE);
			item->setEditable(false);
			if (!usable) {
				item->setEnabled(false);
				item->setToolTip(tr("A name of more than one word cannot be kept in this window"));
			}
			m_running->appendRow(item);
		}
		if (asked) {
			say(running.isEmpty() ? tr("No screen or tmux session is running on %1. Start New makes one.")
			                                .arg(host_named(where))
			                      : QString());
			m_name->setFocus();
		}
		pop_up_running(asked);
	});
}

void bssh_ordered_window::pop_up_running(bool all) {
	m_offer_waits = false;
	if (m_running->rowCount() == 0) return;
	if (!all && !(m_name->hasFocus() && m_name->isVisible())) {
		m_offer_waits = true;
		return;
	}
	/* Asked for with a name in the field that fits none: all of them. */
	m_offer->setCompletionPrefix(m_name->text());
	if (all && m_offer->completionCount() == 0) m_offer->setCompletionPrefix(QString());
	if (m_offer->completionCount() > 0) m_offer->complete();
}

bool bssh_ordered_window::eventFilter(QObject *watched, QEvent *event) {
	if (watched == m_name) {
		if (event->type() == QEvent::MouseButtonRelease && !m_offer->popup()->isVisible()) {
			offer_running(false);
		} else if (event->type() == QEvent::KeyPress && !m_offer->popup()->isVisible()
		           && static_cast<QKeyEvent *>(event)->key() == Qt::Key_Down) {
			offer_running(true);
			return true;
		} else if (event->type() == QEvent::FocusIn && m_offer_waits) {
			QTimer::singleShot(0, this, [this] { pop_up_running(false); });
		}
	}
	/*
	 * Enter with nothing chosen in the list is for the name typed: the list
	 * only closes on it, and a whole name typed would need it twice.
	 */
	if (watched == m_offer->popup() && event->type() == QEvent::KeyPress) {
		const int key = static_cast<QKeyEvent *>(event)->key();
		if ((key == Qt::Key_Return || key == Qt::Key_Enter) && !m_offer->popup()->currentIndex().isValid()) {
			m_offer->popup()->hide();
			if (!m_name->text().trimmed().isEmpty()) add_typed();
			return true;
		}
	}
	return QWidget::eventFilter(watched, event);
}

/* At the end of the list, or shown where it is: joined, or else started. */
void bssh_ordered_window::add_entry(const bssh_ordered_entry_t &entry) {
	QString why;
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
	m_start->setEnabled(named);
	m_remove->setEnabled(named && !m_sessions.isEmpty());
}

void bssh_ordered_window::say(const QString &what) {
	m_note->setText(what);
	/* Whole where the bar is too narrow for it. */
	m_note->setToolTip(what);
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
		each->m_lister->stop();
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
