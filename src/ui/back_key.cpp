#include "ui/back_key.h"

#include <QApplication>
#include <QKeyEvent>
#include <QTimer>
#include <QWidget>
#include <QWindow>

bssh_back_key::bssh_back_key(QObject *parent) : QObject(parent) {
	connect(qApp, &QGuiApplication::focusWindowChanged, this, &bssh_back_key::keep_focus);
}

void bssh_back_key::keep_focus(QWindow *window) {
	QWidget *dialog = QApplication::activeModalWidget();

	/* One that Android draws is not a window of ours to raise. */
	if (!window || !dialog || dialog->testAttribute(Qt::WA_DontShowOnScreen)) return;
	const QWindow *handle = dialog->windowHandle();
	if (!handle || window == handle || handle->isAncestorOf(window, QWindow::IncludeTransients)) return;
	if (window->type() == Qt::Popup || window->type() == Qt::ToolTip) return;

	/* Later: this is heard in the middle of the change. */
	QTimer::singleShot(0, dialog, [dialog] {
		if (dialog->isVisible() && dialog == QApplication::activeModalWidget()) dialog->activateWindow();
	});
}

bool bssh_back_key::eventFilter(QObject *watched, QEvent *event) {
	if (event->type() != QEvent::KeyPress && event->type() != QEvent::KeyRelease) return false;
	const auto *key = static_cast<QKeyEvent *>(event);

	/* At the window the system sends it to: the same event goes on to each
	 * widget in turn, and is one press. */
	if (key->key() != Qt::Key_Back || !watched->isWindowType()) return false;

	if (event->type() == QEvent::KeyPress) {
		QWidget *open = QApplication::activePopupWidget();
		if (!open) open = QApplication::activeModalWidget();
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
