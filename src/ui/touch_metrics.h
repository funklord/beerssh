#ifndef BSSH_TOUCH_METRICS_H
#define BSSH_TOUCH_METRICS_H

#include "softkeys/keyboard_layout.h"

class QDialog;
class QMenu;
class QWidget;

/*
 * The sizes a finger needs (project.md sec 6.2, sec 8.5).
 *
 * One number, one rule -- which it had not been. sec 6.2's touch floor was
 * a static in SEVEN files under FOUR names: BSSH_TOUCH_HEIGHT_DP in the
 * font picker, the password prompt and the preset editor;
 * BSSH_TOUCH_TARGET_DP in the window, the key row and the pane container;
 * BSSH_FIELD_HEIGHT_DP in the host editor; and a bare 48 fifteen times over
 * in the settings page and the licences view. Every one of them was the
 * same 48, and the danger is not the duplication -- it is that a rule
 * written in seven places is one that can be changed in six.
 */

/*
 * The smallest thing a thumb can reliably hit, in device-independent
 * pixels. 48 is the floor Android's own guidance and Apple's agree on
 * within a pixel or two, and sec 6.2 has cited it since the key row.
 */
const int BSSH_TOUCH_TARGET_DP = 48;

/*
 * A row in a LIST is taller than the floor (sec 8.5): the host list's
 * rows carry two lines -- a name and its user@host -- and a row you read
 * before tapping is not the same thing as a button you aim at.
 */
const int BSSH_TOUCH_ROW_DP = 64;

/*
 * Gives a control the floor where touch is the input, and leaves it alone
 * where it is not.
 *
 * A function rather than the constant at fifteen call sites, because the
 * call sites were `if (touch) widget->setMinimumHeight(48);` written out
 * every time -- and the one that forgot the `if` would silently make a
 * desktop form taller, while the one that forgot the line entirely made a
 * control nobody can hit. Null is accepted: several of these widgets exist
 * only on one platform and the callers already check.
 */
/*
 * Whether a thumb aims at this widget, and therefore whether sec 6.2's
 * floor applies to it.
 *
 * Exported so there is ONE list. The walk below used it privately while
 * the layout test kept two hand-written copies -- and they had already
 * drifted: the test's omitted QAbstractSpinBox, so a spin box was sized
 * by the code and checked by nobody. Three lists of the same idea is
 * three chances to add a control to two of them.
 */
bool bssh_is_touch_target(const QWidget *widget);

void bssh_apply_touch_height(QWidget *widget, bool touch);

/*
 * Gives the floor to everything on a form that a finger aims at.
 *
 * A walk rather than a list, because the list is what keeps going wrong:
 * the preset editor named fourteen controls by hand and left out the
 * clipboard checkbox, which stayed 23dp -- half the floor -- on the one
 * layout built for a thumb. The comment above that list already records
 * Import and Export having been left out of it before. A form that grows
 * a control must not also have to remember a second place.
 *
 * What a finger aims at: a button, a text field, a box you pick from, a
 * switch, a number you step. Labels are read rather than hit. Anything
 * INSIDE one of those is that control's own business -- a spin box holds
 * a line edit, and the thing being aimed at is the outer one.
 *
 * A LIST is walked too, and it has to be: its rows are tapped and they
 * are not widgets, so nothing that looks for child widgets can see them.
 * The licences list came out with 17dp rows on a phone for exactly that
 * reason -- every check passed, and the picture showed a column nobody
 * could hit. Rows get the floor through an item delegate rather than a
 * stylesheet, so it composes with the stylesheet a list may already have
 * (the host list draws its own separators with one), and a row that
 * carries its own size hint still wins -- sec 8.5's 64dp host rows are
 * taller than the floor on purpose.
 */
void bssh_apply_touch_heights(QWidget *root, bool touch);

/*
 * The same floor for a MENU's rows, which no widget walk can reach: a
 * QMenu's items are actions rather than widgets, so bssh_apply_touch_
 * heights above cannot see them and a menu has to be handed over by name.
 *
 * Here rather than on the main window, which is where this logic first
 * lived. The touch front door has two menus of its own -- the host
 * list's overflow and its per-host context menu -- and neither could
 * reach a helper that belonged to the desktop window without the front
 * door depending on it backwards. Measured on a Galaxy Note 9 at 420dpi
 * before this moved: the licences list's rows were 48dp, exactly the
 * floor its delegate sets, and the overflow menu's were 23dp.
 *
 * sec 6.2 already gives the reason this must be shared rather than
 * repeated: the metrics are the only thing touch changes, and every
 * context menu has to change the same way. The tab menu had
 * pointer-height rows until it was pulled out once already.
 */
void bssh_apply_touch_menu(QMenu *menu, bool touch);

/* The same, asked of the platform: for a menu about to be opened. */
void bssh_fit_menu_to_input(QMenu *menu);

/*
 * For a dialog, at the end of its constructor: on a phone it is the whole
 * screen and its controls are a finger's. Left to the size it asks for, the
 * import of an SSH config was wider than the phone, with Import past the edge.
 * With a field to type in it gets the forms' keyboard, where that is in use.
 */
void bssh_fit_dialog_to_input(QDialog *dialog);

/*
 * A field for a host, a user, a path or a command: no capital put first
 * and no word guessed by the phone's keyboard. Gboard capitalised a user
 * typed into the host editor (API 36 emulator, 2026-12-13), and "Root" is
 * not "root". A password field has these from Qt already.
 */
class QLineEdit;
void bssh_plain_text_field(QLineEdit *field);

/*
 * The narrowest window a chosen split keyboard is drawn in (project.md sec
 * 6.2, *The split keyboard*): two halves at their 120dp floor and a terminal
 * as wide as both. Narrower, the halves left the terminal about seven
 * columns -- the Fold's cover screen held upright, 2026-12-11.
 */
const int BSSH_SPLIT_KEYBOARD_MIN_WIDTH_DP = 480;

/*
 * The keyboard drawn for `wanted` in a window this size: softkeys' rule
 * (sk_keyboard_style_for), and a chosen split drawn whole beneath the
 * terminal where it would not leave the terminal its width. The choice is
 * kept; turned or unfolded, the split comes back.
 */
sk_catalog::style_t bssh_keyboard_style_for(sk_catalog::style_t wanted, int width_dp, int height_dp);

#endif /* BSSH_TOUCH_METRICS_H */
