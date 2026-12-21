#include "ui/pointer_focus.h"

#include "ui/terminal_view.h"

#include <QApplication>
#include <QCursor>
#include <QLoggingCategory>

Q_LOGGING_CATEGORY(bssh_pointer_log, "bssh.pointer", QtInfoMsg)

namespace {

const int LOOK_EVERY_MS = 250;

/* The terminal a widget is, or lies in: a pane has its corner and lists. */
bssh_terminal_view *terminal_of(QWidget *widget) {
	for (; widget; widget = widget->parentWidget()) {
		if (auto *view = qobject_cast<bssh_terminal_view *>(widget)) return view;
	}
	return nullptr;
}

} // namespace

bssh_pointer_focus::bssh_pointer_focus(QWidget *window) : QObject(window), m_window(window) {
	m_timer.setInterval(LOOK_EVERY_MS);
	connect(&m_timer, &QTimer::timeout, this, &bssh_pointer_focus::look);
	connect(qApp, &QApplication::focusChanged, this, [this](QWidget *, QWidget *now) { focus_moved(now); });
}

void bssh_pointer_focus::set_on(bool on) {
	if (on == m_on) return;
	m_on = on;
	focus_moved(QApplication::focusWidget());
}

/*
 * Only a terminal's own keyboard is moved on from: a text field, a list or a
 * dialog keeps it. Focus is nobody's here while another window is active, so
 * the timer stands still then too.
 */
void bssh_pointer_focus::focus_moved(QWidget *now) {
	if (!m_on || !qobject_cast<bssh_terminal_view *>(now) || now->window() != m_window) {
		m_timer.stop();
		return;
	}
	m_at = QCursor::pos();
	m_timer.start();
}

void bssh_pointer_focus::look() {
	const QPoint at = QCursor::pos();
	if ((at - m_at).manhattanLength() < QApplication::startDragDistance()) return;

	/* A button held is a selection or a drag, which may cross panes; a menu
	 * has the pointer to itself. */
	if (QApplication::mouseButtons() != Qt::NoButton || QApplication::activePopupWidget()) return;

	bssh_terminal_view *under = terminal_of(QApplication::widgetAt(at));
	if (!under || under->window() != m_window || under == QApplication::focusWidget()) return;

	qCDebug(bssh_pointer_log) << "the pointer is over another terminal at" << at
	                          << "with no enter event acted on; giving it the keyboard";
	under->setFocus(Qt::MouseFocusReason);
}
