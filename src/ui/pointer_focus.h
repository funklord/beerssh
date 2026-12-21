#ifndef BSSH_POINTER_FOCUS_H
#define BSSH_POINTER_FOCUS_H

#include <QObject>
#include <QPoint>
#include <QTimer>

class QWidget;

/*
 * Focus-follows-mouse where the event was missed (project.md sec 8.3).
 *
 * A pane takes the keyboard at its enter event, and one can be lost: a menu
 * or another window was over it, or it was refused while a text field had the
 * keyboard. Nothing asked again, and typing went to the wrong terminal until
 * the pointer left the pane and came back (the holder, 2026-12-21). So while a
 * terminal of this window has the keyboard, where the pointer really is is
 * looked at four times a second.
 *
 * ONLY A POINTER THAT MOVED SINCE THE FOCUS DID COUNTS, and by more than a
 * nudged desk: one resting over another pane must not undo a pane chosen from
 * the keyboard.
 */
class bssh_pointer_focus : public QObject {
	Q_OBJECT

public:
	explicit bssh_pointer_focus(QWidget *window);

	/* Whether hover focuses at all, the setting and the platform both. */
	void set_on(bool on);

private:
	void focus_moved(QWidget *now);
	void look();

	QWidget *m_window;
	QTimer m_timer;
	QPoint m_at; /* the pointer's place when the focus last moved */
	bool m_on = false;
};

#endif /* BSSH_POINTER_FOCUS_H */
