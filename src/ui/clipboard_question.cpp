#include "ui/clipboard_question.h"

#include <QCoreApplication>
#include <QDialog>
#include <QDialogButtonBox>
#include <QLabel>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QVBoxLayout>

#include "platform/platform.h"
#include "qtkit/qtkit_wrapping_label.h"
#include "ui/touch_metrics.h"

namespace {

/* The most of the text shown; what goes is all of it, and the count says so. */
const int SHOWN_CHARACTERS = 4000;

/* Qt's shape, in a context of this question's own. */
QString tr(const char *text, const char *disambiguation = nullptr, int n = -1) {
	return QCoreApplication::translate("bssh_clipboard_question", text, disambiguation, n);
}

}  // namespace

QDialog *bssh_clipboard_question(QWidget *parent, const QString &who, const QString &text) {
	QDialog *dialog = new QDialog(parent);
	dialog->setAttribute(Qt::WA_DeleteOnClose);
	dialog->setObjectName(QStringLiteral("clipboard_question"));
	dialog->setWindowTitle(tr("Clipboard Wanted"));
	QVBoxLayout *column = new QVBoxLayout(dialog);

	QLabel *what = qtkit_note(text.isEmpty()
	        ? tr("%1 asks to be sent your clipboard, which is empty.").arg(who)
	        : tr("%1 asks to be sent your clipboard, %n character(s):", nullptr, int(text.size())).arg(who),
	        dialog);
	what->setTextFormat(Qt::PlainText);
	column->addWidget(what);

	/* Shown as it is, so that a password copied a while ago is seen before it goes. */
	QPlainTextEdit *shown = new QPlainTextEdit(dialog);
	shown->setObjectName(QStringLiteral("clipboard_text"));
	shown->setAccessibleName(tr("What would be sent"));
	shown->setReadOnly(true);
	shown->setPlainText(text.size() > SHOWN_CHARACTERS
	        ? text.left(SHOWN_CHARACTERS) + QLatin1Char('\n')
	          + tr("... and %n more character(s)", nullptr, int(text.size() - SHOWN_CHARACTERS))
	        : text);
	column->addWidget(shown, 1);

	QDialogButtonBox *buttons = new QDialogButtonBox(dialog);
	QPushButton *send = buttons->addButton(tr("Send It"), QDialogButtonBox::AcceptRole);
	send->setObjectName(QStringLiteral("clipboard_send"));
	QPushButton *refuse = buttons->addButton(tr("Don't Send"), QDialogButtonBox::RejectRole);
	refuse->setObjectName(QStringLiteral("clipboard_refuse"));
	/* Enter was on its way to the shell when this came up, perhaps. */
	refuse->setDefault(true);
	column->addWidget(buttons);
	QObject::connect(buttons, &QDialogButtonBox::accepted, dialog, &QDialog::accept);
	QObject::connect(buttons, &QDialogButtonBox::rejected, dialog, &QDialog::reject);

	const bssh_platform *platform = bssh_platform::instance();
	if (!platform || !platform->is_touch_primary()) dialog->resize(480, 300);
	bssh_fit_dialog_to_input(dialog);
	return dialog;
}
