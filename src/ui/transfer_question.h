#ifndef BSSH_TRANSFER_QUESTION_H
#define BSSH_TRANSFER_QUESTION_H

#include "model/tty_transfer.h"

class QDialog;
class QWidget;

/*
 * The question a program's file transfer asks (project.md sec 7.1, kitty's
 * extensions): what it would write or read, listed, with Refuse the default.
 * Deleted when closed; accepted is allowed. On a phone it takes the screen,
 * as every dialog here does: at a fixed 480 by 300 it was wider than the
 * API 36 emulator's, its path and its allowing button past the edge.
 */
QDialog *bssh_transfer_question(QWidget *parent, const QString &who, const bssh_tty_transfer::request_t &request);

#endif /* BSSH_TRANSFER_QUESTION_H */
