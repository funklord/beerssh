#include "ui/list_keys.h"

#include <QCoreApplication>
#include <QKeyEvent>
#include <QListWidget>
#include <QSignalBlocker>

bssh_list_keys::bssh_list_keys(QListWidget *list, std::function<void()> open,
                               std::function<void(const QPoint &)> menu)
    : QObject(list), m_list(list), m_open(std::move(open)), m_menu(std::move(menu)) {
	m_list->installEventFilter(this);
}

bool bssh_list_keys::eventFilter(QObject *watched, QEvent *event) {
	if (watched != m_list || m_passing) return false;

	if (event->type() == QEvent::FocusIn && m_list->currentRow() < 0) {
		const QSignalBlocker quiet(m_list);
		m_passing = true;
		QCoreApplication::sendEvent(m_list, event);
		m_passing = false;
		m_list->setCurrentRow(-1);
		return true;
	}
	if (event->type() != QEvent::KeyPress) return false;

	const auto *key = static_cast<QKeyEvent *>(event);
	const QListWidgetItem *item = m_list->currentItem();
	if (!item || item->isHidden()) return false;
	switch (key->key()) {
	case Qt::Key_Return:
	case Qt::Key_Enter:
	case Qt::Key_Space:
	case Qt::Key_Select:
		/* Held down it repeats, and would open one after another. */
		if (!key->isAutoRepeat()) m_open();
		return true;
	case Qt::Key_F10:
		if (!(key->modifiers() & Qt::ShiftModifier)) return false;
		Q_FALLTHROUGH();
	case Qt::Key_Menu:
		if (!m_menu) return false;
		m_menu(m_list->visualItemRect(item).center());
		return true;
	default:
		return false;
	}
}
