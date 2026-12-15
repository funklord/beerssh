#include "term/pointer_shape.h"

#include <QHash>

namespace {

const QHash<QString, int> &shapes() {
	static const QHash<QString, int> table = [] {
		QHash<QString, int> t;
		const auto add = [&t](Qt::CursorShape shape, std::initializer_list<const char *> names) {
			for (const char *name : names) t.insert(QString::fromLatin1(name), int(shape));
		};
		add(Qt::ArrowCursor, { "default", "left_ptr", "arrow", "top_left_arrow", "context-menu" });
		add(Qt::IBeamCursor, { "text", "xterm", "ibeam", "vertical-text" });
		add(Qt::PointingHandCursor, { "pointer", "hand", "hand1", "hand2", "pointing_hand" });
		add(Qt::CrossCursor, { "crosshair", "cross", "tcross", "cell", "plus" });
		add(Qt::WaitCursor, { "wait", "watch", "clock" });
		add(Qt::BusyCursor, { "progress", "left_ptr_watch" });
		add(Qt::WhatsThisCursor, { "help", "question_arrow" });
		add(Qt::SizeAllCursor, { "move", "fleur", "all-scroll" });
		add(Qt::ForbiddenCursor, { "not-allowed", "no-drop", "crossed_circle", "forbidden" });
		add(Qt::OpenHandCursor, { "grab", "openhand" });
		add(Qt::ClosedHandCursor, { "grabbing", "closedhand" });
		add(Qt::DragCopyCursor, { "copy" });
		add(Qt::DragLinkCursor, { "alias" });
		add(Qt::SizeHorCursor, { "ew-resize", "e-resize", "w-resize", "sb_h_double_arrow", "left_side", "right_side" });
		add(Qt::SizeVerCursor, { "ns-resize", "n-resize", "s-resize", "sb_v_double_arrow", "top_side", "bottom_side" });
		add(Qt::SizeBDiagCursor, { "nesw-resize", "ne-resize", "sw-resize", "top_right_corner", "bottom_left_corner" });
		add(Qt::SizeFDiagCursor, { "nwse-resize", "nw-resize", "se-resize", "top_left_corner", "bottom_right_corner" });
		add(Qt::SplitHCursor, { "col-resize" });
		add(Qt::SplitVCursor, { "row-resize" });
		add(Qt::BlankCursor, { "none" });
		return t;
	}();
	return table;
}

} /* namespace */

bool bssh_known_pointer(const QString &name) {
	return shapes().contains(name);
}

int bssh_pointer_qt_shape(const QString &name) {
	return shapes().value(name, int(Qt::ArrowCursor));
}
