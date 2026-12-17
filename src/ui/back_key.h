#ifndef BSSH_BACK_KEY_H
#define BSSH_BACK_KEY_H

#include <QDeadlineTimer>
#include <QObject>
#include <QPointF>

#include <memory>

class QWindow;

/*
 * Android's Back over an open menu or dialog closes it and nothing else
 * (project.md sec 6.4).
 *
 * A menu closes itself on the press. The release then finds the window
 * behind it, which has heard no press and takes no interest, and a Back
 * nobody accepted is how Qt decides to leave the app: one press closed the
 * menu and went to the home screen (API 36 emulator, 2026-12-10). So the
 * press that closes something is taken whole, release and all.
 *
 * A dialog ignores the key altogether, which Qt answers by leaving the app
 * with the dialog still up. A message box is Android's own and not asked
 * about here: with buttons, Qt makes Back do nothing to it.
 *
 * Nor can it hear Back with the focus elsewhere: a tap on the page beside a
 * dialog gave that page the focus, though it is blocked, so the dialog's
 * keyboard went and Back left the app before anything here was asked. The
 * focus is given back to the dialog.
 *
 * A Back that is swiped is a finger first: put down beside a menu it
 * closes the menu, Android then takes the touch for its gesture, and the
 * Back comes after that with nothing open, and left the page as well. So a
 * touch that closed a menu and was taken away has used up the Back that
 * follows it (found by bbq-predictor, its src/ui/back_key.cpp).
 *
 * And beside a dialog that finger gives the keys to the page behind, with the
 * Back so close after it that the focus is seldom given back in time. Qt
 * drops a key to a window behind a dialog before any filter hears of it, and
 * the app was left with the password prompt up, 7 swipes of 12. So on Android
 * each event is looked at ahead of Qt, and a Back it would drop is taken
 * there (qtkit's finding and remedy, its src/qtkit_back_key.cpp).
 *
 * Installed on the application.
 */
class bssh_back_key : public QObject {
	Q_OBJECT

public:
	explicit bssh_back_key(QObject *parent = nullptr);
	~bssh_back_key() override;

#ifdef Q_OS_ANDROID
	/*
	 * Has Android give Back to BsshBackKey.java and not to Qt, which keeps
	 * Android's thread waiting for the answer and froze the app with a
	 * menu opening (project.md sec 6.4, *Back while a menu opens*). False
	 * where it could not, and Qt has Back as before.
	 */
	static bool take_from_android();
#endif

protected:
	bool eventFilter(QObject *watched, QEvent *event) override;

private:
	/* A Back pressed or let go of: whether it was used here. */
	bool taken(bool press, bool repeat);

	void keep_focus(QWindow *window);
	void watch_touch(const QObject *window, const QEvent *event);

	bool m_spent = false;   /* the press under way has closed something */

	bool m_touching = false;
	QPointF m_from;                 /* where the finger came down, on screen */
	QDeadlineTimer m_swiped;        /* until when a Back is the one that closed a menu */

	struct dropped_keys;            /* Android's alone, and empty elsewhere */
	std::unique_ptr<dropped_keys> m_dropped;
};

#endif /* BSSH_BACK_KEY_H */
