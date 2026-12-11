#ifndef BSSH_PASSWORD_PROMPT_H
#define BSSH_PASSWORD_PROMPT_H

#include <functional>

#include <QDialog>

#include "softkeys/focus_target.h"

class QTimer;
class QBoxLayout;
class QCheckBox;
class QDialogButtonBox;
class QHBoxLayout;
class QLabel;
class QLineEdit;
class QKeyEvent;
class QShowEvent;
class sk_keyboard;
class sk_keyboard_switch;

/*
 * The password prompt (project.md sec 11).
 *
 * Its own class rather than a dialog assembled inline, for one reason:
 * it was assembled inline, and it was too wide for a phone. The whole
 * string "Password for nabbe@10.0.2.2:2299:" sat in a form layout's LABEL
 * column, so the dialog's width grew with the length of the destination --
 * and on a 360dp screen the checkbox and the buttons ran off the right-hand
 * edge. A password prompt whose OK button is off-screen is not a cosmetic
 * problem, and nothing could have caught it: there was nothing to
 * construct.
 *
 * So the destination goes on its own wrapped line and the field below it,
 * and a test can now ask this to fit.
 */
class bssh_password_prompt : public QDialog {
	Q_OBJECT

public:
	/*
	 * allow_remember is false for a host that is not saved: the secret is
	 * keyed by profile id, so there is nowhere to hang it, and offering a
	 * checkbox that cannot work is worse than not offering one.
	 */
	bssh_password_prompt(const QString &target, bool allow_remember,
	                      QWidget *parent = nullptr);
	~bssh_password_prompt() override;

	QString password() const;
	bool remember() const;

	/* A line above the field saying why it is asked again; empty hides it. */
	void set_note(const QString &note);

	/*
	 * Another question instead of the password (sec 11): the server's
	 * own, a one-time code say, or a key's name or passphrase. Plain text,
	 * since the words may be the server's; `field` is what a screen reader
	 * calls the answer, and `shown` whether it may be seen as it is typed.
	 * Never remembered, so the checkbox goes.
	 */
	void ask_instead(const QString &words, const QString &field, bool shown);

	/* What the field starts with, selected, so typing replaces it. */
	void set_answer(const QString &answer);

	/*
	 * Softkeys instead of the system keyboard (sec 6.2), on a touch
	 * screen. A dialog is a window of its own, so the main window's
	 * forms keyboard cannot reach it: it carries its own, and the same
	 * switch over the system keyboard. The window passes its choice in
	 * and reads it back, so a switch made here holds for the forms too.
	 */
	void use_softkeys(bool use);
	bool uses_softkeys() const { return m_softkeys; }

protected:
	void showEvent(QShowEvent *event) override;
	bool event(QEvent *event) override;
	void keyPressEvent(QKeyEvent *event) override;
	void done(int result) override;

private:
	void update_keyboard();
	void fit_to_screen();
	void place_remember(int wide);

	QLabel *m_prompt;
	QLineEdit *m_field;
	QCheckBox *m_remember;
	QDialogButtonBox *m_buttons = nullptr;
	QBoxLayout *m_outer = nullptr;
	QHBoxLayout *m_button_row = nullptr;
	QLabel *m_note;
	sk_keyboard *m_keyboard = nullptr;
	sk_keyboard_switch *m_switch = nullptr;
	sk_focus_target m_target;
	bool m_softkeys = false;
	QTimer *m_turned = nullptr;   /* running while the screen is being turned */
};

/*
 * How a window shows one: over its own keyboard, with its choice of
 * keyboard in it. Without one the prompt is simply run.
 */
using bssh_prompt_runner = std::function<bool(bssh_password_prompt &)>;

/*
 * Any other line of text, asked for in the same prompt. QInputDialog was
 * what a new folder's name came from, and on a phone it had no keyboard
 * that could reach it and buttons half a finger high. Null when declined,
 * and empty when nothing was typed.
 */
QString bssh_ask_for_text(QWidget *parent, const bssh_prompt_runner &run, const QString &question,
                          const QString &field, const QString &answer = QString(),
                          bool shown = true, const QString &note = QString());

/*
 * Opens the credential store, asking for its passphrase where it has one
 * and is locked (sec 11). Whether it is open.
 */
bool bssh_unlock_secret_store(QWidget *parent, const bssh_prompt_runner &run = {});

#endif /* BSSH_PASSWORD_PROMPT_H */
