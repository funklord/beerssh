#ifndef BSSH_BACK_KEY_H
#define BSSH_BACK_KEY_H

#include <QObject>

/*
 * Android's Back over an open menu closes the menu and does nothing else
 * (project.md sec 6.4).
 *
 * A menu closes itself on the press. The release then finds the window
 * behind it, which has heard no press and takes no interest, and a Back
 * nobody accepted is how Qt decides to leave the app: one press closed the
 * menu and went to the home screen (API 36 emulator, 2026-12-10). So the
 * press that closes something is taken whole, release and all.
 *
 * Installed on the application. Menus and lists that drop down alone: a
 * dialog is a window, takes its own Back, and was measured to.
 */
class bssh_back_key : public QObject {
	Q_OBJECT

public:
	explicit bssh_back_key(QObject *parent = nullptr) : QObject(parent) {}

protected:
	bool eventFilter(QObject *watched, QEvent *event) override;

private:
	bool m_spent = false;   /* the press under way has closed something */
};

#endif /* BSSH_BACK_KEY_H */
