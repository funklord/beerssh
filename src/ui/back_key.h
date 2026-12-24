#ifndef BSSH_BACK_KEY_H
#define BSSH_BACK_KEY_H

/*
 * Android's Back (project.md sec 6.4) is qtkit's: qtkit_back_key, made in
 * main(), closes the first thing open -- a menu or drop-down, a menu listed
 * in the window, a dialog -- and takes the press that did so whole, uses up
 * the Back of a swipe whose finger closed a menu, keeps the focus in a
 * dialog, and on Android takes Back and the Menu key ahead of Qt, which
 * froze the app waiting for a menu's surface.
 *
 * What it asks of the app is this: the page's own way back, in the window in
 * front (bssh_main_window::back_step()). False where there is nothing to go
 * back from, and Back then leaves the app.
 */
bool bssh_back_step();

#endif /* BSSH_BACK_KEY_H */
