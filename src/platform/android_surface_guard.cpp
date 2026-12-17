#include "platform/android_surface_guard.h"

#include <QAccessible>
#include <QCoreApplication>
#include <QElapsedTimer>
#include <QEvent>
#include <QLoggingCategory>
#include <QOpenGLContext>
#include <QSemaphore>
#include <QThread>
#include <QWindow>

#include <QtCore/private/qjnihelpers_p.h>

#include <memory>

Q_LOGGING_CATEGORY(bssh_surface_log, "bssh.android.surface")

namespace {

/* Past these the surface is left to Qt, as it was before this. */
const int BSSH_QUERIES_MS = 2000;   /* for queries under way to be answered */
const int BSSH_ARRIVE_MS = 1000;    /* for Android's thread to come */
const int BSSH_HOLD_MS = 50;        /* it is held after being told to go on: the
                                     * lock is taken by the surface meanwhile */

struct meeting_t {
	QSemaphore arrived;
	QSemaphore go;
};

} /* namespace */

bssh_android_surface_guard::bssh_android_surface_guard(QObject *application) : QObject(application) {
	application->installEventFilter(this);
}

bool bssh_android_surface_guard::eventFilter(QObject *watched, QEvent *event) {
	if (!watched->isWindowType()) return false;
	QWindow *window = static_cast<QWindow *>(watched);

	if (event->type() == QEvent::Hide || event->type() == QEvent::PlatformSurface) {
		/* Its surface goes with it; shown again, it is made again. */
		m_shown.remove(watched);
	} else if (event->type() == QEvent::Expose && !m_making && QAccessible::isActive()
	           && window->isTopLevel() && window->isVisible() && !m_shown.contains(watched)) {
		make_surface(window);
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
	 * are run until the lock is free; this is called from the event loop, which
	 * would have run them next.
	 */
	QElapsedTimer waited;
	waited.start();
	bool held = QtAndroidPrivate::acquireAndroidDeadlockProtector();
	while (!held && waited.elapsed() < BSSH_QUERIES_MS) {
		QCoreApplication::sendPostedEvents(nullptr, QEvent::MetaCall);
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
	const bool here = meeting->arrived.tryAcquire(1, BSSH_ARRIVE_MS);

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
	if (made) context.doneCurrent();
	qCDebug(bssh_surface_log) << "surface of" << window << (made ? "made" : "left to Qt") << "after"
	                          << waited.elapsed() << "ms, Android's thread" << (here ? "held" : "elsewhere");
	m_making = false;
}
