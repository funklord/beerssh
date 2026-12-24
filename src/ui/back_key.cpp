#include "ui/back_key.h"
#include "ui/main_window.h"

#include <QApplication>
#include <QLoggingCategory>

Q_LOGGING_CATEGORY(bssh_back_log, "bssh.back", QtInfoMsg)

bool bssh_back_step() {
	QWidget *front = QApplication::activeWindow();
	auto *window = qobject_cast<bssh_main_window *>(front);
	if (!window) {
		qCDebug(bssh_back_log) << "Back with nothing open, over" << front << "which has no pages to step back through";
		return false;
	}
	const bool stepped = window->back_step();
	qCDebug(bssh_back_log) << "Back with nothing open:" << (stepped ? "the window stepped back" : "nothing to step back from, so the app is left");
	return stepped;
}
