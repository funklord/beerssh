#include "ui/back_key.h"

#include <QApplication>
#include <QKeyEvent>
#include <QWidget>

bool bssh_back_key::eventFilter(QObject *watched, QEvent *event) {
	if (event->type() != QEvent::KeyPress && event->type() != QEvent::KeyRelease) return false;
	const auto *key = static_cast<QKeyEvent *>(event);

	/* At the window the system sends it to: the same event goes on to each
	 * widget in turn, and is one press. */
	if (key->key() != Qt::Key_Back || !watched->isWindowType()) return false;

	if (event->type() == QEvent::KeyPress) {
		QWidget *open = QApplication::activePopupWidget();
		/* Held down, it repeats; what it closed, it goes on having closed. */
		if (!open) {
			if (!key->isAutoRepeat()) m_spent = false;   /* a new press */
			if (m_spent) event->accept();
			return m_spent;
		}
		m_spent = true;
		open->close();
		event->accept();
		return true;
	}

	/* Until the next press, which is what ends this one. */
	if (m_spent) event->accept();
	return m_spent;
}
