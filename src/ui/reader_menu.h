#ifndef BSSH_READER_MENU_H
#define BSSH_READER_MENU_H

#include <QPoint>

class QAction;
class QMenu;
class QWidget;

/*
 * A menu a screen reader can choose from (project.md sec 6.4, *Menus under
 * TalkBack*).
 *
 * Under TalkBack on Android an entry of Qt's menu cannot be found by touch:
 * the finger is given the whole window, and the double tap that should choose
 * closes the menu with nothing chosen. While a screen reader runs there, the
 * menu is listed in the window instead, by qtkit's sheet, whose rows it reads
 * and chooses. Anywhere else, and for everybody else, it is Qt's own.
 */

/* As QMenu::exec(): the entry chosen, which has been triggered, or null.
 * `context` says which window a listing goes in. */
QAction *bssh_exec_menu(QMenu *menu, QWidget *context, const QPoint &global);

/* Whether a menu is listed in the window now; and, for a test, forced on (1),
 * off (0) or back to asking (-1). */
bool bssh_menus_in_window();
void bssh_force_menus_in_window(int in_window);

/* The listing open over a window, for Back to close first; or null. */
QWidget *bssh_open_menu_listing();

#endif /* BSSH_READER_MENU_H */
