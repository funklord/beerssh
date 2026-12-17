#ifndef BSSH_ANDROID_SURFACE_GUARD_H
#define BSSH_ANDROID_SURFACE_GUARD_H

#include <QObject>
#include <QPointer>
#include <QSet>

class QWindow;

/*
 * A second window while a screen reader is on, without Qt ending the program
 * (project.md, the EGL entry in sec 1).
 *
 * Qt 6.12 on Android makes a window's surface at its first drawing, and
 * aborts if an accessibility query is under way at that moment: both want the
 * one lock that keeps its thread and Android's from waiting for each other.
 * TalkBack asks about a window just as it comes up, so a menu, a list that
 * drops down or a question ended the app for those who have it read to them.
 *
 * So the surface is made here first, at a moment chosen for it: the queries
 * under way answered, Android's thread held for an instant so that no other
 * begins, and the surface asked for then. Nothing is done, and nothing
 * costs, while no accessibility service runs.
 */
class bssh_android_surface_guard : public QObject {
	Q_OBJECT

public:
	explicit bssh_android_surface_guard(QObject *application);

protected:
	bool eventFilter(QObject *watched, QEvent *event) override;

private:
	void make_surface(QWindow *window);

	QSet<QObject *> m_shown;   /* windows whose surface was made, until hidden */
	bool m_making = false;
};

#endif /* BSSH_ANDROID_SURFACE_GUARD_H */
