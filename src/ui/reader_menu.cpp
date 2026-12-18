#include "ui/reader_menu.h"

#include <QAccessible>
#include <QCoreApplication>
#include <QLoggingCategory>
#include <QMenu>

#include "qtkit/qtkit_sheet.h"

Q_LOGGING_CATEGORY(bssh_reader_menu_log, "bssh.reader_menu", QtInfoMsg)

static int forced = -1;

bool bssh_menus_in_window() {
	if (forced >= 0) return forced;
#ifdef Q_OS_ANDROID
	return QAccessible::isActive();
#else
	return false;
#endif
}

void bssh_force_menus_in_window(int in_window) {
	forced = in_window;
}

QAction *bssh_exec_menu(QMenu *menu, QWidget *context, const QPoint &global) {
	if (!menu) return nullptr;
	if (!bssh_menus_in_window()) {
		qtkit_set_in_window(false);
		return menu->exec(global);
	}
	qCDebug(bssh_reader_menu_log) << "a screen reader is on: the menu" << menu->title() << "is listed in the window";
	/* Named, or a submenu's way back is read as its arrow alone. */
	if (menu->title().isEmpty()) menu->setTitle(QCoreApplication::translate("bssh_reader_menu", "Menu"));
	qtkit_set_in_window(true);
	QAction *chosen = qtkit_exec_menu(menu, context, global);
	qtkit_set_in_window(false);
	qCDebug(bssh_reader_menu_log) << "chosen from the listing:" << (chosen ? chosen->text() : QStringLiteral("nothing"));
	return chosen;
}

QWidget *bssh_open_menu_listing() {
	return qtkit_open_sheet();
}
