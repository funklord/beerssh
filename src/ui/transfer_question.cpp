#include "ui/transfer_question.h"

#include <QDialog>
#include <QDialogButtonBox>
#include <QLabel>
#include <QListWidget>
#include <QPushButton>
#include <QVBoxLayout>

#include "platform/platform.h"
#include "qtkit/qtkit_wrapping_label.h"
#include "ui/touch_metrics.h"

#include <QCoreApplication>

namespace {

/* Qt's shape, in a context of this question's own. */
QString tr(const char *text, const char *disambiguation = nullptr, int n = -1) {
	return QCoreApplication::translate("bssh_transfer_question", text, disambiguation, n);
}

}  // namespace

QDialog *bssh_transfer_question(QWidget *parent, const QString &who, const bssh_tty_transfer::request_t &request) {
	QDialog *dialog = new QDialog(parent);
	dialog->setAttribute(Qt::WA_DeleteOnClose);
	dialog->setObjectName(QStringLiteral("transfer_question"));
	dialog->setWindowTitle(request.fetching ? tr("Files Wanted") : tr("Files Offered"));
	QVBoxLayout *column = new QVBoxLayout(dialog);

	const int files = int(request.paths.size()) + request.more;
	QLabel *what = qtkit_note(request.fetching
	        ? tr("%1 wants to read %n file(s) or folder(s) on this device, with all that is in them:", nullptr, files).arg(who)
	        : tr("%1 wants to put %n file(s) or folder(s) on this device:", nullptr, files).arg(who), dialog);
	what->setTextFormat(Qt::PlainText);
	column->addWidget(what);

	/*
	 * A path has nowhere to wrap, so it is cut in the middle to the width
	 * there is, keeping where it starts and the file's own name; the whole
	 * of it is the row's tooltip and accessible text.
	 */
	QListWidget *list = new QListWidget(dialog);
	list->setObjectName(QStringLiteral("transfer_files"));
	list->setAccessibleName(tr("Files"));
	list->setSelectionMode(QAbstractItemView::NoSelection);
	list->setTextElideMode(Qt::ElideMiddle);
	list->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
	for (const QString &path : request.paths) {
		const QString row = request.replaced.contains(path) ? tr("%1 (replaces the one there)").arg(path) : path;
		QListWidgetItem *item = new QListWidgetItem(row, list);
		item->setToolTip(row);
	}
	if (request.more > 0) list->addItem(tr("and %n more", nullptr, request.more));
	column->addWidget(list, 1);

	QDialogButtonBox *buttons = new QDialogButtonBox(dialog);
	QPushButton *allow = buttons->addButton(request.fetching ? tr("Let It Read Them") : tr("Put Them Here"),
	                                        QDialogButtonBox::AcceptRole);
	allow->setObjectName(QStringLiteral("transfer_allow"));
	QPushButton *refuse = buttons->addButton(tr("Refuse"), QDialogButtonBox::RejectRole);
	refuse->setObjectName(QStringLiteral("transfer_refuse"));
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
