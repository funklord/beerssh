#ifndef BSSH_ANDROID_SURFACE_GUARD_H
#define BSSH_ANDROID_SURFACE_GUARD_H

#include <QObject>
#include <QPointer>
#include <QSet>
#include <QTimer>

class QMenu;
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
 *
 * And the controls are kept within a reader's reach afterwards. Qt answers it
 * only while it counts a surface, and counts one too few: clearSurface() takes
 * one off whether or not there was any, and is called before each is made, so
 * the count never passes 1 and the first menu closed leaves 0, with the window
 * behind it in plain sight and every control in it gone for TalkBack. Making a
 * surface always ends at 1, so once windows have settled a dot of a child
 * window has its own made anew.
 *
 * The same for what is in a menu or a dialog. Qt's view for a reader lies over
 * the windows there were when it was made, and each later one lies over it, so
 * a finger on a dialog's button found one nameless window. It is lifted to the
 * top again. And an entry of a menu belongs, for Qt, to the first menu it was
 * asked about in: one shown in a second menu, or in the same one made anew, was
 * called invisible. Such an entry is forgotten as the menu opens.
 */
class bssh_android_surface_guard : public QObject {
	Q_OBJECT

public:
	explicit bssh_android_surface_guard(QObject *application);

protected:
	bool eventFilter(QObject *watched, QEvent *event) override;

private:
	void make_surface(QWindow *window);
	void answer_queries();
	void count_a_surface();
	void lift_the_reader();
	void own_the_entries(QMenu *menu);

	QSet<QObject *> m_shown;   /* windows whose surface was made, until hidden */
	bool m_making = false;
	bool m_away = false;       /* put behind, which is not the state it starts in */
	QTimer m_settled;
	QPointer<QWindow> m_dot;
};

#endif /* BSSH_ANDROID_SURFACE_GUARD_H */
