#ifndef BSSH_SIZED_TEXT_H
#define BSSH_SIZED_TEXT_H

#include <stddef.h>
#include <vterm.h>

/*
 * kitty's text sizing, OSC 66 (project.md sec 7.0f), from its payload --
 * "metadata;text" -- into libvterm's cells.
 *
 * Plain C, and one piece of code for both ends: the client's emulator and
 * the copy of the screen a session host keeps (src/session/screen_model.c)
 * must make the same cells of the same bytes, or a client coming back is
 * sent another screen than the one it left.
 */

#ifdef __cplusplus
extern "C" {
#endif

/* The longest text taken from one OSC 66, as kitty has it. */
#define BSSH_MAX_SIZED_TEXT_BYTES 4096

/* `run` is the caller's, zeroed to begin with and kept between calls.
 * Returns whether the payload was one. */
int bssh_sized_text_write(VTermState *state, const char *payload, size_t length, VTermSizedRun *run);

#ifdef __cplusplus
}
#endif

#endif /* BSSH_SIZED_TEXT_H */
