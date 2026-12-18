#include "ui/back_key.h"
#include "ui/reader_menu.h"

#include <QApplication>
#include <QKeyEvent>
#include <QLoggingCategory>
#include <QScreen>
#include <QTimer>
#include <QTouchEvent>
#include <QWidget>
#include <QWindow>

Q_LOGGING_CATEGORY(bssh_back_log, "bssh.back", QtInfoMsg)

#ifdef Q_OS_ANDROID
#include <QGuiApplication>
#include <QInputMethod>
#include <QJniEnvironment>
#include <QJniObject>

#include <QtGui/private/qguiapplication_p.h>
#include <qpa/qwindowsysteminterface.h>
#include <qpa/qwindowsysteminterface_p.h>

struct bssh_back_key::dropped_keys : QWindowSystemEventHandler {
	explicit dropped_keys(bssh_back_key &to) : back(to) {
		QWindowSystemInterfacePrivate::installWindowSystemEventHandler(this);
		if (QWindowSystemInterfacePrivate::eventHandler != this)
			qWarning("back key: something else has Qt's events first, so a Back swiped beside a dialog may leave the app");
	}

	bool sendEvent(QWindowSystemInterfacePrivate::WindowSystemEvent *event) override {
		if (event->type == QWindowSystemInterfacePrivate::Key) {
			auto *key = static_cast<QWindowSystemInterfacePrivate::KeyEvent *>(event);
			const bool press = key->keyType == QEvent::KeyPress;
			QWindow *to = key->nullWindow() ? QGuiApplication::focusWindow() : key->window.data();
			if (key->key == Qt::Key_Back && (press || key->keyType == QEvent::KeyRelease) && drops(to)) {
				qCDebug(bssh_back_log) << "Back" << (press ? "pressed" : "let go of") << "where Qt would drop it: the keys are with"
				                       << to << "behind" << QApplication::activeModalWidget();
				key->eventAccepted = back.taken(press, key->repeat);
				return true;
			}
		}
		return QWindowSystemEventHandler::sendEvent(event);
	}

	/* As QGuiApplicationPrivate::processKeyEvent() does; an open menu hears
	 * of every key, whoever has them. */
	static bool drops(QWindow *window) {
		if (!window) return true;
		return !QGuiApplicationPrivate::activePopupWindow()
		       && QGuiApplicationPrivate::instance()->isWindowBlocked(window);
	}

	bssh_back_key &back;
};
#else
struct bssh_back_key::dropped_keys {};
#endif

bssh_back_key::bssh_back_key(QObject *parent) : QObject(parent) {
	connect(qApp, &QGuiApplication::focusWindowChanged, this, &bssh_back_key::keep_focus);
#ifdef Q_OS_ANDROID
	m_dropped = std::make_unique<dropped_keys>(*this);
#endif
}

bssh_back_key::~bssh_back_key() = default;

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
 * one time in seven on an emulator, that it ended like any tap. Then it is the
 * finger's way that tells: a swipe begins at a side of the screen, within
 * this, and goes somewhere. It was told by time first, 400 ms for the Back to
 * come, and on a busy phone the Back came later and left the page as well
 * (qtkit's finding, 2026-12-17).
 */
static const int BSSH_SWIPE_EDGE_DP = 48;

static QPointF finger_at(const QEvent *event) {
	const QList<QEventPoint> points = static_cast<const QTouchEvent *>(event)->points();
	return points.isEmpty() ? QPointF() : points.constFirst().globalPosition();
}

static bool is_a_swipe(const QWindow *window, const QPointF &from, const QPointF &to) {
	const QRect screen = window->screen()->geometry();
	return (from.x() < screen.left() + BSSH_SWIPE_EDGE_DP || from.x() > screen.right() - BSSH_SWIPE_EDGE_DP)
	       && qAbs(to.x() - from.x()) > 2 * QApplication::startDragDistance();
}

void bssh_back_key::watch_touch(const QObject *window, const QEvent *event) {
	const bool closed = !m_swiped.hasExpired();
	switch (event->type()) {
	case QEvent::TouchBegin:
		m_touching = true;
		m_from = finger_at(event);
		m_swiped = QDeadlineTimer();
		break;
	case QEvent::Hide:
		if (m_touching && static_cast<const QWindow *>(window)->type() == Qt::Popup)
			m_swiped = QDeadlineTimer(BSSH_SWIPE_MS);
		break;
	case QEvent::TouchEnd:
	case QEvent::TouchCancel:
		if (closed)
			m_swiped = event->type() == QEvent::TouchCancel
			                   || is_a_swipe(static_cast<const QWindow *>(window), m_from, finger_at(event))
			               ? QDeadlineTimer(BSSH_SWIPE_MS) : QDeadlineTimer();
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

	const bool ours = taken(event->type() == QEvent::KeyPress, key->isAutoRepeat());
	if (ours) event->accept();
	return ours;
}

bool bssh_back_key::taken(bool press, bool repeat) {
	/* Until the next press, which is what ends this one. */
	if (!press) return m_spent;

	/* The touch is over with it, or the next menu would be its doing. */
	const bool swiped = !m_swiped.hasExpired();
	if (!repeat) {
		m_touching = false;
		m_swiped = QDeadlineTimer();
	}

	QWidget *open = QApplication::activePopupWidget();
	if (!open) open = bssh_open_menu_listing();
	if (!open) open = QApplication::activeModalWidget();
	/* Held down, it repeats; what it closed, it goes on having closed. */
	if (!open) {
		if (!repeat) {
			m_spent = swiped;   /* a new press */
			qCDebug(bssh_back_log) << "Back with nothing open:" << (swiped ? "its swipe closed a menu, so it is used up" : "left to the app");
		}
		return m_spent;
	}
	m_spent = true;
	qCDebug(bssh_back_log) << "Back closes" << open;
	open->close();
	return true;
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
		qCDebug(bssh_back_log) << "Back puts the system's keyboard away";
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

/* Likewise: put among the events there are, as Qt puts every other key. */
static void menu_key(JNIEnv *, jclass, jboolean down, jboolean repeat) {
	QWindowSystemInterface::handleKeyEvent<QWindowSystemInterface::AsynchronousDelivery>(
	        nullptr, down ? QEvent::KeyPress : QEvent::KeyRelease, Qt::Key_Menu, Qt::NoModifier, QString(), repeat);
}

bool bssh_back_key::take_from_android() {
	const char *const class_name = "se/vibes/beerssh/BsshBackKey";
	const JNINativeMethod methods[] = {
		{ "nativePressed", "()V", reinterpret_cast<void *>(back_pressed) },
		{ "nativeMenu", "(ZZ)V", reinterpret_cast<void *>(menu_key) },
	};
	QJniEnvironment env;
	if (!env.registerNativeMethods(class_name, methods, int(std::size(methods)))) return false;
	QJniObject::callStaticMethod<void>(class_name, "take", "(Landroid/content/Context;)V",
	                                   QNativeInterface::QAndroidApplication::context().object());
	return !env.checkAndClearExceptions();
}

#endif
