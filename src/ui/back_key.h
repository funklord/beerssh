#ifndef BSSH_BACK_KEY_H
#define BSSH_BACK_KEY_H

#include <QObject>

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
 * Installed on the application.
 */
class bssh_back_key : public QObject {
	Q_OBJECT

public:
	explicit bssh_back_key(QObject *parent = nullptr);

protected:
	bool eventFilter(QObject *watched, QEvent *event) override;

private:
	void keep_focus(QWindow *window);

	bool m_spent = false;   /* the press under way has closed something */
};

#endif /* BSSH_BACK_KEY_H */
