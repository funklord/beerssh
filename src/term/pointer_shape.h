#ifndef BSSH_POINTER_SHAPE_H
#define BSSH_POINTER_SHAPE_H

#include <QString>

/*
 * The pointer names OSC 22 may ask for: CSS's cursor names, which kitty
 * and foot use, and the X11 cursor-font names xterm takes. Each known one
 * has a Qt shape; an unknown one is refused rather than guessed.
 */
bool bssh_known_pointer(const QString &name);

/* Qt::CursorShape for a known name; Qt::ArrowCursor for anything else. */
int bssh_pointer_qt_shape(const QString &name);

#endif /* BSSH_POINTER_SHAPE_H */
