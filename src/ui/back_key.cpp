#include "ui/back_key.h"

#include <QApplication>
#include <QKeyEvent>
#include <QTimer>
#include <QWidget>
#include <QWindow>

#ifdef Q_OS_ANDROID
#include <QGuiApplication>
#include <QInputMethod>
#include <QJniEnvironment>
#include <QJniObject>

#include <qpa/qwindowsysteminterface.h>
#endif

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

/*
 * How long the Back of a swipe may take after its touch closed a menu:
 * 130 ms for a quick one, and a slow one is held at the edge while looking.
 * It has to run out: picking an entry closes the menu as well, and the next
 * Back, over the prompt the entry opened, was swallowed.
 */
static const int BSSH_SWIPE_MS = 1500;

/*
 * Android says it took the touch, or over the terminal nothing at all, or,
 * one time in seven on an emulator, that it ended like any tap, with the
 * Back 0 to 150 ms behind. Nobody taps beside a menu and goes Back as
 * fast as this.
 */
static const int BSSH_SWIPE_ENDED_MS = 400;

void bssh_back_key::watch_touch(const QObject *window, const QEvent *event) {
	const bool closed = !m_swiped.hasExpired();
	switch (event->type()) {
	case QEvent::TouchBegin:
		m_touching = true;
		m_swiped = QDeadlineTimer();
		break;
	case QEvent::Hide:
		if (m_touching && static_cast<const QWindow *>(window)->type() == Qt::Popup)
			m_swiped = QDeadlineTimer(BSSH_SWIPE_MS);
		break;
	case QEvent::TouchEnd:
	case QEvent::TouchCancel:
		if (closed)
			m_swiped = QDeadlineTimer(event->type() == QEvent::TouchEnd ? BSSH_SWIPE_ENDED_MS : BSSH_SWIPE_MS);
		m_touching = false;
		break;
	default:
		break;
	}
}

bool bssh_back_key::eventFilter(QObject *watched, QEvent *event) {
	if (event->type() != QEvent::KeyPress && event->type() != QEvent::KeyRelease) {
		if (watched->isWindowType()) watch_touch(watched, event);
		return false;
	}
	const auto *key = static_cast<QKeyEvent *>(event);

	/* At the window the system sends it to: the same event goes on to each
	 * widget in turn, and is one press. */
	if (key->key() != Qt::Key_Back || !watched->isWindowType()) return false;

	if (event->type() == QEvent::KeyPress) {
		/* The touch is over with it, or the next menu would be its doing. */
		const bool swiped = !m_swiped.hasExpired();
		if (!key->isAutoRepeat()) {
			m_touching = false;
			m_swiped = QDeadlineTimer();
		}

		QWidget *open = QApplication::activePopupWidget();
		if (!open) open = QApplication::activeModalWidget();
		/* Held down, it repeats; what it closed, it goes on having closed. */
		if (!open) {
			if (!key->isAutoRepeat()) m_spent = swiped;   /* a new press */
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

#ifdef Q_OS_ANDROID

/*
 * On Qt's thread, the Back Android has already been answered for. What Qt
 * did on Android's thread, done here instead, where waiting is safe: the
 * keyboard put away if it is up, else the press and the release delivered,
 * and the app sent away when nothing took either.
 */
static void deliver_back() {
	/* The touches before it first, in the order Android sent them: a swipe's
	 * finger has to be seen to have closed a menu before its Back comes. */
	QWindowSystemInterface::flushWindowSystemEvents();

	QInputMethod *keyboard = QGuiApplication::inputMethod();
	if (keyboard && keyboard->isVisible()) {
		keyboard->hide();
		return;
	}

	bool taken = false;
	for (const QEvent::Type type : { QEvent::KeyPress, QEvent::KeyRelease }) {
		taken = QWindowSystemInterface::handleKeyEvent<QWindowSystemInterface::SynchronousDelivery>(
		                nullptr, type, Qt::Key_Back, Qt::NoModifier)
		        || taken;
	}
	if (taken) return;
	QNativeInterface::QAndroidApplication::runOnAndroidMainThread([] {
		QJniObject(QNativeInterface::QAndroidApplication::context())
		        .callMethod<jboolean>("moveTaskToBack", "(Z)Z", jboolean(true));
	});
}

/* On Android's thread, which must not wait for Qt's. */
static void back_pressed(JNIEnv *, jclass) {
	QMetaObject::invokeMethod(qApp, deliver_back, Qt::QueuedConnection);
}

bool bssh_back_key::take_from_android() {
	const char *const class_name = "se/vibes/beerssh/BsshBackKey";
	const JNINativeMethod methods[] = {
		{ "nativePressed", "()V", reinterpret_cast<void *>(back_pressed) },
	};
	QJniEnvironment env;
	if (!env.registerNativeMethods(class_name, methods, 1)) return false;
	QJniObject::callStaticMethod<void>(class_name, "take", "(Landroid/content/Context;)V",
	                                   QNativeInterface::QAndroidApplication::context().object());
	return !env.checkAndClearExceptions();
}

#endif
