#ifndef BSSH_CLIPBOARD_QUESTION_H
#define BSSH_CLIPBOARD_QUESTION_H

#include <QString>

class QDialog;
class QWidget;

/*
 * The question a program's clipboard read asks (OSC 52's query, project.md
 * sec 7.1): who asks, and the text that would be sent, with Don't Send the
 * default. Deleted when closed; accepted is send. Takes the screen on a
 * phone, as the transfer question does.
 */
QDialog *bssh_clipboard_question(QWidget *parent, const QString &who, const QString &text);

#endif /* BSSH_CLIPBOARD_QUESTION_H */
