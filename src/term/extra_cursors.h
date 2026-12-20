#ifndef BSSH_EXTRA_CURSORS_H
#define BSSH_EXTRA_CURSORS_H

#include <stddef.h>
#include <stdint.h>

/*
 * kitty's multiple cursors (project.md sec 7.1): cursors a program puts on
 * the screen beside the terminal's own, for an editor with several, CSI >
 * SHAPE ; ... SP q. A shape to a cell of the screen; they stay where they
 * are as text moves under them, and their colours are one pair for all.
 *
 * Plain C, and one piece of code for both ends, for sized_text.h's reason.
 */

#ifdef __cplusplus
extern "C" {
#endif

enum {
	BSSH_EXTRA_CURSOR_NONE = 0,
	BSSH_EXTRA_CURSOR_BLOCK = 1,
	BSSH_EXTRA_CURSOR_BEAM = 2,
	BSSH_EXTRA_CURSOR_UNDERLINE = 3,
	BSSH_EXTRA_CURSOR_AS_MAIN = 29
};

typedef enum {
	BSSH_EXTRA_COLOUR_AS_MAIN = 0,
	BSSH_EXTRA_COLOUR_REVERSE = 1,
	BSSH_EXTRA_COLOUR_RGB = 2,
	BSSH_EXTRA_COLOUR_INDEXED = 5
} bssh_extra_colour_space_t;

typedef struct {
	uint8_t space;        /* a bssh_extra_colour_space_t */
	uint8_t value[3];     /* red, green, blue; or the palette's number */
} bssh_extra_colour_t;

typedef struct {
	uint8_t *shape;       /* rows * columns of them, or null while there are none */
	int rows;
	int columns;
	int count;            /* cells with one */
	bssh_extra_colour_t text;
	bssh_extra_colour_t cursor;
} bssh_extra_cursors_t;

typedef void (*bssh_cursor_sink_fn)(void *user, const char *bytes, size_t length);

/* None, and the colours the terminal's own cursor has. Frees. */
void bssh_extra_cursors_reset(bssh_extra_cursors_t *cursors);

/* None left on the screen, the colours kept: the screen cleared, or the
 * other one shown. Whether there were any. */
int bssh_extra_cursors_clear(bssh_extra_cursors_t *cursors);

/* The screen's size, before anything else and at each change. */
void bssh_extra_cursors_resize(bssh_extra_cursors_t *cursors, int rows, int columns);

/* The shape in a cell, or BSSH_EXTRA_CURSOR_NONE. */
int bssh_extra_cursor_at(const bssh_extra_cursors_t *cursors, int row, int column);

/*
 * The parameters of CSI > ... SP q, as libvterm hands them over, with where
 * the terminal's own cursor is. What it asks is answered to `reply`, which
 * may be null. Whether anything drawn has changed.
 */
int bssh_extra_cursors_csi(bssh_extra_cursors_t *cursors, const long args[], int count, int main_row,
                           int main_column, bssh_cursor_sink_fn reply, void *user);

/* The cursors and colours said again as a program would. */
void bssh_extra_cursors_say(const bssh_extra_cursors_t *cursors, bssh_cursor_sink_fn sink, void *user);

#ifdef __cplusplus
}
#endif

#endif /* BSSH_EXTRA_CURSORS_H */
