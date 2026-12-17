#include "platform/android_surface_guard.h"

#include <QAccessible>
#include <QCoreApplication>
#include <QElapsedTimer>
#include <QEvent>
#include <QGuiApplication>
#include <QJniEnvironment>
#include <QJniObject>
#include <QLoggingCategory>
#include <QMenu>
#include <QOpenGLContext>
#include <QOpenGLFunctions>
#include <QSemaphore>
#include <QThread>
#include <QWindow>

#include <QtCore/private/qjnihelpers_p.h>
#include <QtGui/private/qguiapplication_p.h>
#include <qpa/qplatforminputcontext.h>
#include <qpa/qplatformintegration.h>

#include <memory>

Q_LOGGING_CATEGORY(bssh_surface_log, "bssh.android.surface")

namespace {

/* Past these the surface is left to Qt, as it was before this. */
const int BSSH_QUERIES_MS = 2000;   /* for queries under way to be answered */
const int BSSH_ARRIVE_MS = 1000;    /* for Android's thread to come */
const int BSSH_HOLD_MS = 50;        /* it is held after being told to go on: the
                                     * lock is taken by the surface meanwhile */
const int BSSH_SETTLED_MS = 300;    /* after a window came or went */
const int BSSH_ANDROID_CONTENT = 0x01020002;   /* android.R.id.content */

struct meeting_t {
	QSemaphore arrived;
	QSemaphore go;
};

} /* namespace */

bssh_android_surface_guard::bssh_android_surface_guard(QObject *application) : QObject(application) {
	application->installEventFilter(this);
	/*
	 * Qt destroys every window's surface as the app is put behind, without a
	 * word to the window, and makes each anew as it comes back, by the lock
	 * that ends the app under a reader. Remembered as made, they went by
	 * this unguarded (qtkit's finding, its 92eb874); it would be the abort
	 * seen once on the Fold.
	 */
	connect(qGuiApp, &QGuiApplication::applicationStateChanged, this, [this](Qt::ApplicationState state) {
		m_away = state <= Qt::ApplicationHidden;
		if (m_away) m_shown.clear();
	});
	m_settled.setSingleShot(true);
	m_settled.setInterval(BSSH_SETTLED_MS);
	connect(&m_settled, &QTimer::timeout, this, &bssh_android_surface_guard::count_a_surface);
}

bool bssh_android_surface_guard::eventFilter(QObject *watched, QEvent *event) {
	if (event->type() == QEvent::Show && QAccessible::isActive()) {
		if (QMenu *menu = qobject_cast<QMenu *>(watched)) own_the_entries(menu);
	}
	if (!watched->isWindowType()) return false;
	QWindow *window = static_cast<QWindow *>(watched);
	if (window == m_dot) return false;

	if (event->type() == QEvent::Hide || event->type() == QEvent::PlatformSurface) {
		/* Its surface goes with it; shown again, it is made again. */
		if (m_shown.remove(watched) && QAccessible::isActive()) m_settled.start();
	} else if (event->type() == QEvent::Expose && !m_making && !m_away && QAccessible::isActive()
	           && window->isTopLevel() && window->isVisible() && !m_shown.contains(watched)) {
		make_surface(window);
		lift_the_reader();
		m_settled.start();
	}
	return false;
}

void bssh_android_surface_guard::make_surface(QWindow *window) {
	const QPointer<QWindow> still(window);
	m_making = true;
	m_shown.insert(window);

	/*
	 * The lock, which a query holds while Android's thread waits for this one
	 * to answer it. It is answered by a call queued to this thread, so those
	 * are run until the lock is free. Those alone: another queued call may open
	 * a dialog and wait in it, as the password prompt of an ssh:// link did,
	 * whose window then came up in here, unguarded, and ended the app.
	 */
	QElapsedTimer waited;
	waited.start();
	bool held = QtAndroidPrivate::acquireAndroidDeadlockProtector();
	while (!held && waited.elapsed() < BSSH_QUERIES_MS) {
		answer_queries();
		QThread::usleep(200);
		held = QtAndroidPrivate::acquireAndroidDeadlockProtector();
	}
	if (!held || !still) {
		if (held) QtAndroidPrivate::releaseAndroidDeadlockProtector();
		else qCWarning(bssh_surface_log) << "surface left to Qt: the lock stayed taken for" << waited.elapsed() << "ms";
		m_making = false;
		return;
	}

	/*
	 * Android's thread brought here and held. Queries begun while the lock is
	 * ours are refused at once rather than waiting, so it does come. Shared,
	 * since it may arrive after this has given up on it.
	 */
	const auto meeting = std::make_shared<meeting_t>();
	QNativeInterface::QAndroidApplication::runOnAndroidMainThread([meeting] {
		meeting->arrived.release();
		if (meeting->go.tryAcquire(1, BSSH_ARRIVE_MS)) QThread::msleep(BSSH_HOLD_MS);
	});
	const qint64 locked = waited.elapsed();
	const bool here = meeting->arrived.tryAcquire(1, BSSH_ARRIVE_MS);
	const qint64 met = waited.elapsed();

	/* As the window's own drawing will ask for it (QRhiGles2's format), since
	 * the surface is kept and has to fit. */
	QSurfaceFormat format = window->requestedFormat();
	if (format.depthBufferSize() < 0) format.setDepthBufferSize(24);
	if (format.stencilBufferSize() < 0) format.setStencilBufferSize(8);
	QOpenGLContext context;
	context.setFormat(format);
	const bool created = context.create();

	QtAndroidPrivate::releaseAndroidDeadlockProtector();
	meeting->go.release();
	const bool made = created && window->supportsOpenGL() && context.makeCurrent(window);
	if (made) {
		if (window == m_dot) {
			/* Nothing to see of it. */
			context.functions()->glClearColor(0, 0, 0, 0);
			context.functions()->glClear(GL_COLOR_BUFFER_BIT);
			context.swapBuffers(window);
		}
		context.doneCurrent();
	}
	qCDebug(bssh_surface_log) << "surface of" << window << (made ? "made" : "left to Qt") << "after"
	                          << waited.elapsed() << "ms, of them" << locked << "for the lock and" << met - locked
	                          << "for Android's thread," << (here ? "held" : "elsewhere");
	m_making = false;
}

/*
 * The two things Qt has Android's thread wait for with the lock held: what a
 * reader asks, which goes to a bare QObject under the application, and what the
 * keyboard asks.
 */
void bssh_android_surface_guard::answer_queries() {
	for (QObject *child : QCoreApplication::instance()->children())
		if (child->metaObject() == &QObject::staticMetaObject)
			QCoreApplication::sendPostedEvents(child, QEvent::MetaCall);
	const QPlatformIntegration *platform = QGuiApplicationPrivate::platformIntegration();
	if (QPlatformInputContext *keyboard = platform ? platform->inputContext() : nullptr)
		QCoreApplication::sendPostedEvents(keyboard, QEvent::MetaCall);
}

void bssh_android_surface_guard::own_the_entries(QMenu *menu) {
	for (QAction *entry : menu->actions()) {
		QAccessibleInterface *known = QAccessible::queryAccessibleInterface(entry);
		if (!known) continue;
		QAccessibleInterface *owner = known->parent();
		if (!owner || owner->object() != menu) QAccessible::deleteAccessibleInterface(QAccessible::uniqueId(known));
	}
}

void bssh_android_surface_guard::lift_the_reader() {
	QNativeInterface::QAndroidApplication::runOnAndroidMainThread([] {
		QJniEnvironment env;
		const jclass group_class = env.findClass("android/view/ViewGroup");
		const QJniObject activity = QNativeInterface::QAndroidApplication::context();
		const QJniObject host = activity.callObjectMethod("getWindow", "()Landroid/view/Window;");
		if (!host.isValid() || !group_class) return;

		/*
		 * The one plain View among Qt's windows, which are groups of views;
		 * theirs is the only layout under the activity's content.
		 */
		QJniObject group = host.callObjectMethod("getDecorView", "()Landroid/view/View;")
		                           .callObjectMethod("findViewById", "(I)Landroid/view/View;",
		                                             jint(BSSH_ANDROID_CONTENT));
		for (int depth = 0; depth < 3 && group.isValid(); ++depth) {
			const jint count = group.callMethod<jint>("getChildCount");
			QJniObject within;
			for (jint i = 0; i < count; ++i) {
				const QJniObject view = group.callObjectMethod("getChildAt", "(I)Landroid/view/View;", i);
				if (env->IsInstanceOf(view.object(), group_class)) {
					if (!within.isValid()) within = view;
					continue;
				}
				const QString name = view.callObjectMethod("getClass", "()Ljava/lang/Class;")
				                             .callObjectMethod<jstring>("getName").toString();
				if (name != QLatin1String("android.view.View")) continue;
				if (i != count - 1) view.callMethod<void>("bringToFront");
				qCDebug(bssh_surface_log) << "Qt's view for a screen reader was" << i << "of" << count;
				return;
			}
			group = within;
		}
		qCWarning(bssh_surface_log) << "Qt's view for a screen reader was not found";
	});
}

void bssh_android_surface_guard::count_a_surface() {
	if (!QAccessible::isActive() || QGuiApplication::applicationState() != Qt::ApplicationActive) return;
	if (m_making) {
		m_settled.start();
		return;
	}

	QWindow *home = nullptr;
	for (QWindow *window : QGuiApplication::topLevelWindows())
		if (window->isVisible() && window->type() == Qt::Window && m_shown.contains(window)) home = window;
	if (!home) return;

	/*
	 * A child, since it takes neither the focus nor a place among the windows,
	 * and Qt tells a reader of the focused window's controls alone.
	 */
	delete m_dot;
	m_dot = new QWindow(home);
	m_dot->setSurfaceType(QSurface::OpenGLSurface);
	m_dot->setFlags(Qt::WindowTransparentForInput | Qt::WindowDoesNotAcceptFocus);
	QSurfaceFormat format = m_dot->requestedFormat();
	format.setAlphaBufferSize(8);
	m_dot->setFormat(format);
	m_dot->setGeometry(0, 0, 1, 1);
	m_dot->show();
	make_surface(m_dot);
	m_shown.remove(m_dot);
}
