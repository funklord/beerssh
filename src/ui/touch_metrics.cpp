#include "ui/touch_metrics.h"

#include "platform/platform.h"
#include "softkeys/focus_target.h"
#include "softkeys/keyboard.h"

#include <QApplication>
#include <QDialog>
#include <QFont>
#include <QMenu>

#include <QAbstractButton>
#include <QAbstractItemView>
#include <QAbstractSpinBox>
#include <QComboBox>
#include <QEvent>
#include <QSlider>
#include <QKeySequenceEdit>
#include <QInputMethod>
#include <QLayout>
#include <QLineEdit>
#include <QPointer>
#include <QStyledItemDelegate>
#include <QWidget>

namespace {

/*
 * Gives every row of a list the floor.
 *
 * A delegate rather than a `QListView::item { min-height }` stylesheet,
 * because a list may already carry a stylesheet of its own -- the host
 * list draws its row separators with one -- and setting a second would
 * take the first away.
 *
 * QStyledItemDelegate::sizeHint returns the item's own Qt::SizeHintRole
 * where it has one, so this raises the rows that never asked for a height
 * and leaves sec 8.5's deliberately taller 64dp host rows alone.
 */
class touch_row_delegate : public QStyledItemDelegate {
public:
	explicit touch_row_delegate(QObject *parent) : QStyledItemDelegate(parent) {}

	QSize sizeHint(const QStyleOptionViewItem &o, const QModelIndex &i) const override {
		QSize size = QStyledItemDelegate::sizeHint(o, i);
		size.setHeight(qMax(size.height(), BSSH_TOUCH_TARGET_DP));

		return size;
	}
};

/*
 * The list a combo box drops down, kept from closing under the tap that
 * opened it.
 *
 * The box opens on the press and ignores the release for a moment, but it
 * starts counting only once the list is up. Android puts a window up by
 * letting queued events through, and the first time takes long enough that
 * a quick tap's release is among them: the list opened and closed at once,
 * so the first tap on every box did nothing (API 36 emulator, 2026-12-10;
 * 60 ms of touch failed, 120 did not).
 *
 * A finger's release goes to what it pressed. So one that comes to a list
 * which saw no press is that one, and is dropped.
 */
class opening_tap : public QObject {
public:
	using QObject::QObject;

protected:
	bool eventFilter(QObject *watched, QEvent *event) override {
		if (event->type() == QEvent::Show) m_pressed = false;
		if (event->type() == QEvent::MouseButtonPress) m_pressed = true;
		if (event->type() == QEvent::MouseButtonRelease && !m_pressed) return true;
		return QObject::eventFilter(watched, event);
	}

private:
	bool m_pressed = false;
};

} /* namespace */

bool bssh_is_touch_target(const QWidget *widget) {
	if (qobject_cast<const QAbstractButton *>(widget)) return true;
	if (qobject_cast<const QLineEdit *>(widget)) return true;
	if (qobject_cast<const QComboBox *>(widget)) return true;
	if (qobject_cast<const QAbstractSpinBox *>(widget)) return true;
	if (qobject_cast<const QKeySequenceEdit *>(widget)) return true;

	/*
	 * A slider is DRAGGED, which is a harder thing to do than a tap and
	 * therefore not a smaller target. It was missing, and the brightness
	 * slider that exposed it stood 33dp on a phone -- the same "a widget
	 * left off the list is short" this walk was written to end, arriving
	 * through the list of TYPES rather than the list of widgets.
	 */
	return qobject_cast<const QSlider *>(widget) != nullptr;
}

void bssh_apply_touch_height(QWidget *widget, bool touch) {
	if (!widget || !touch) return;

	widget->setMinimumHeight(BSSH_TOUCH_TARGET_DP);
}

void bssh_apply_touch_menu(QMenu *menu, bool touch) {
	if (!menu || !touch) return;

	/*
	 * A stylesheet rather than a walk, because a menu's items are
	 * QActions and not widgets -- there is nothing for findChildren to
	 * find.
	 *
	 * The ROW is the 48dp target: min-height plus the padding above and
	 * below. It was min-height 48 with the padding on top, 64dp rows
	 * around ordinary text, which the holder saw as tiny text in a lot of
	 * empty space and a menu likely to run off the screen (2026-10-22).
	 * The text is made a little larger with the same change, so the row
	 * reads as full rather than as padding.
	 */
	/* Once per menu: applied again, it would grow the text again. */
	if (!menu->property("bssh_touch_font").toBool()) {
		QFont larger = menu->font();
		larger.setPointSizeF(larger.pointSizeF() * 1.15);
		menu->setFont(larger);
		menu->setProperty("bssh_touch_font", true);
	}
	menu->setStyleSheet(QStringLiteral("QMenu::item { min-height: %1px; padding: 8px 24px; }")
	                            .arg(BSSH_TOUCH_TARGET_DP - 16));
}

namespace {

/*
 * The forms' keyboard, for a dialog (sec 6.2). Theirs is in the main window
 * and a dialog is another, and Android's is held down while theirs is the one
 * in use -- so a field in a dialog had none at all.
 */
class dialog_keyboard : public QObject {
public:
	explicit dialog_keyboard(QDialog *dialog) : QObject(dialog), m_dialog(dialog) {
		m_keyboard = new sk_keyboard(&m_target, dialog);
		m_keyboard->setObjectName(QStringLiteral("dialog-keyboard"));
		m_keyboard->set_pages({ QStringLiteral("letters"), QStringLiteral("editing"),
		                        QStringLiteral("numbers") });
		m_keyboard->set_system_key_shown(true);
		m_keyboard->hide();
		dialog->layout()->addWidget(m_keyboard);

		connect(m_keyboard, &sk_keyboard::hide_requested, this, [] {
			if (QWidget *focus = QApplication::focusWidget()) focus->clearFocus();
		});
		/* Android's for the rest of this dialog; the main window says again
		 * which it is when the focus comes back to it. */
		connect(m_keyboard, &sk_keyboard::system_keyboard_requested, this, [this] {
			m_system = true;
			m_keyboard->hide();
			qApp->setAutoSipEnabled(true);
			QGuiApplication::inputMethod()->show();
		});
		connect(qApp, &QApplication::focusChanged, this, [this](QWidget *, QWidget *now) {
			if (!m_keyboard || !m_dialog->isVisible()) return;
			m_keyboard->setVisible(!m_system && now && m_dialog->isAncestorOf(now)
			                       && now->inputMethodQuery(Qt::ImEnabled).toBool());
		});
	}

	/* Before the target it types into. */
	~dialog_keyboard() override { delete m_keyboard; }

private:
	QDialog *m_dialog;
	sk_focus_target m_target;
	QPointer<sk_keyboard> m_keyboard;
	bool m_system = false;
};

} /* namespace */

void bssh_apply_touch_heights(QWidget *root, bool touch) {
	if (!root || !touch) return;

	/*
	 * The lists first, including the root itself when it IS one: their
	 * rows are tapped and are not widgets, so the walk below cannot see
	 * them.
	 */
	QList<QAbstractItemView *> views = root->findChildren<QAbstractItemView *>();
	if (QAbstractItemView *self = qobject_cast<QAbstractItemView *>(root)) {
		views.append(self);
	}

	/*
	 * And the popup a combo box drops down, which is a list whose rows
	 * are tapped exactly like any other -- they stood 25dp.
	 *
	 * Asked for by name rather than found by the walk, because
	 * QComboBox builds its view lazily: at the moment a form is
	 * constructed the popup does not exist yet, so findChildren returns
	 * nothing and the rows keep the style's default. view() creates it.
	 */
	for (QComboBox *combo : root->findChildren<QComboBox *>()) {
		if (!combo->view()) continue;
		views.append(combo->view());

		/* The list, and the frame around it, which closes on one too. */
		opening_tap *tap = new opening_tap(combo->view());
		combo->view()->viewport()->installEventFilter(tap);
		combo->view()->parentWidget()->installEventFilter(tap);
	}

	for (QAbstractItemView *view : views) {
		view->setItemDelegate(new touch_row_delegate(view));
	}

	for (QWidget *control : root->findChildren<QWidget *>()) {
		if (!bssh_is_touch_target(control)) continue;

		/*
		 * Skip what lives inside another target. Growing a spin box's
		 * own line edit to the floor would grow the spin box past it,
		 * and the reader would be left wondering why one row on the
		 * form is taller than the rest.
		 */
		bool nested = false;
		for (QWidget *up = control->parentWidget(); up && up != root;
		      up = up->parentWidget()) {
			if (bssh_is_touch_target(up)) {
				nested = true;
				break;
			}
		}

		if (!nested) control->setMinimumHeight(BSSH_TOUCH_TARGET_DP);
	}
}

void bssh_fit_dialog_to_input(QDialog *dialog) {
	const bssh_platform *platform = bssh_platform::instance();
	if (!dialog || !platform || !platform->is_touch_primary()) return;
	bssh_apply_touch_heights(dialog, true);
	dialog->setWindowState(dialog->windowState() | Qt::WindowMaximized);
	if (!qApp->autoSipEnabled() && !dialog->findChildren<QLineEdit *>().isEmpty()) new dialog_keyboard(dialog);
}

void bssh_fit_menu_to_input(QMenu *menu) {
	const bssh_platform *platform = bssh_platform::instance();
	bssh_apply_touch_menu(menu, platform && platform->is_touch_primary());
}

sk_catalog::style_t bssh_keyboard_style_for(sk_catalog::style_t wanted, int width_dp, int height_dp) {
	if (wanted == sk_catalog::STYLE_SPLIT && width_dp < BSSH_SPLIT_KEYBOARD_MIN_WIDTH_DP)
		wanted = sk_catalog::STYLE_COMPACT;
	return sk_keyboard_style_for(wanted, width_dp, height_dp);
}

void bssh_plain_text_field(QLineEdit *field) {
	if (!field) return;
	field->setInputMethodHints(field->inputMethodHints() | Qt::ImhNoAutoUppercase | Qt::ImhNoPredictiveText);
}
