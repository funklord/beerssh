#include "ui/long_press.h"

#include <QMouseEvent>
#include <QWidget>

namespace {

/* Android's own long-press threshold; see the header. */
const int BSSH_HOLD_MS = 500;

/*
 * How far a finger may wander and still count as holding still. A thumb
 * never holds perfectly still, and cancelling on one pixel would make the
 * gesture impossible to perform; letting it wander further would swallow
 * the start of a drag-select.
 */
const int BSSH_HOLD_SLOP_PX = 12;

} /* namespace */

bssh_long_press::bssh_long_press(QWidget *target, QObject *parent)
    : QObject(parent),
      m_target(target) {
	if (m_target) m_target->installEventFilter(this);
}

void bssh_long_press::set_enabled(bool enabled) {
	m_enabled = enabled;
	if (!enabled) m_down = false;
}

bool bssh_long_press::eventFilter(QObject *watched, QEvent *event) {
	if (watched != m_target || !m_enabled) return QObject::eventFilter(watched, event);

	switch (event->type()) {
	case QEvent::MouseButtonPress: {
		const QMouseEvent *mouse = static_cast<QMouseEvent *>(event);
		if (mouse->button() == Qt::LeftButton) {
			m_pressed_at = mouse->pos();
			m_since = mouse->timestamp();
			m_heard.start();
			m_down = true;
		}
		break;
	}

	case QEvent::MouseMove: {
		/*
		 * Movement means a drag, not a hold -- a selection in the
		 * terminal, a flick-scroll in a list.
		 */
		const QMouseEvent *mouse = static_cast<QMouseEvent *>(event);
		if ((mouse->pos() - m_pressed_at).manhattanLength() > BSSH_HOLD_SLOP_PX) m_down = false;
		break;
	}

	case QEvent::MouseButtonRelease: {
		const quint64 lifted = static_cast<QMouseEvent *>(event)->timestamp();
		const qint64 held = m_since && lifted ? qint64(lifted - m_since) : m_heard.isValid() ? m_heard.elapsed() : 0;
		const bool hold = m_down && held >= BSSH_HOLD_MS;
		m_down = false;
		if (!hold) break;

		/*
		 * The finger has lifted after a hold, so the menu opens now, with no
		 * pending press to dismiss it. Opened while the finger was still
		 * down, which was the first version, it was dismissed by the release
		 * that followed: every screenshot showed nothing.
		 *
		 * And the release is CONSUMED, which is the other half. Without
		 * it the widget behind this filter also treats the gesture as a
		 * click -- which is how holding a row in the host list opened
		 * that host, and how holding in the terminal left a selection
		 * behind the menu.
		 */
		emit triggered(m_target->mapToGlobal(m_pressed_at));
		return true;
	}

	case QEvent::Leave:
		m_down = false;
		break;

	default:
		break;
	}

	return QObject::eventFilter(watched, event);
}
