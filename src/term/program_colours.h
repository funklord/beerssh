#ifndef BSSH_PROGRAM_COLOURS_H
#define BSSH_PROGRAM_COLOURS_H

#include <stddef.h>
#include <stdint.h>

/*
 * The colours a program has set for its terminal (project.md sec 7.1): the
 * palette (OSC 4), the text, background and cursor (OSC 10 to 12), the
 * selection (17 and 19), kitty's OSC 21, the resets of each, and the two
 * stacks of them, kitty's and xterm's.
 *
 * Kept apart from the host's scheme and over it, so that taking them back is
 * forgetting them, and the scheme changed meanwhile shows where nothing was
 * set. Nothing here is drawn or stored: a reset, a new connection and the end
 * of the session each end them.
 *
 * Plain C, and one piece of code for both ends, as sized_text.h is: the
 * client's emulator and the copy of the screen a session host keeps must
 * take the same colours from the same bytes, or a client coming back is
 * painted otherwise than the one that left.
 */

#ifdef __cplusplus
extern "C" {
#endif

enum {
	/* 0 to 255 are the palette's. */
	BSSH_COLOUR_FOREGROUND = 256,
	BSSH_COLOUR_BACKGROUND,
	BSSH_COLOUR_CURSOR,
	BSSH_COLOUR_CURSOR_TEXT,
	BSSH_COLOUR_SELECTION_BACKGROUND,
	BSSH_COLOUR_SELECTION_FOREGROUND,
	BSSH_COLOUR_COUNT
};

typedef enum {
	BSSH_COLOUR_DEFAULT = 0,   /* nothing said: the scheme's */
	BSSH_COLOUR_SET,
	BSSH_COLOUR_DYNAMIC        /* kitty's "key=": whatever suits what is there */
} bssh_colour_state_t;

typedef struct {
	uint32_t rgb;              /* 0xRRGGBB */
	uint8_t state;             /* a bssh_colour_state_t */
} bssh_program_colour_t;

/* As xterm's stack, and kitty's. */
#define BSSH_COLOUR_STACK 10

typedef struct {
	bssh_program_colour_t now[BSSH_COLOUR_COUNT];
	bssh_program_colour_t saved[BSSH_COLOUR_STACK][BSSH_COLOUR_COUNT];
	int depth;
} bssh_program_colours_t;

/*
 * A question among the settings, in the order it came: `command` is the OSC
 * it came in, `which` a colour above or -1 for a key not known, whose name
 * `key` is. The answer is the terminal's, which knows its scheme.
 */
typedef void (*bssh_colour_question_fn)(void *user, int command, int which, const char *key, size_t key_length);

void bssh_program_colours_reset(bssh_program_colours_t *colours);

/* Whether an OSC of that number is one of these. */
int bssh_program_colours_takes(int command);

/* Whether any colour changed. `question` may be null: then none is answered. */
int bssh_program_colours_osc(bssh_program_colours_t *colours, int command, const char *payload, size_t length,
                             bssh_colour_question_fn question, void *user);

/* XTPUSHCOLORS and XTPOPCOLORS, CSI Ps # P and # Q, at `slot` or 0 for the
 * top. Whether any colour changed. */
int bssh_program_colours_push(bssh_program_colours_t *colours, int slot);
int bssh_program_colours_pop(bssh_program_colours_t *colours, int slot);

/* "#rgb", "rgb:r/g/b", "rgbi:r/g/b" or a name, as X reads them. 0 for none. */
int bssh_parse_colour(const char *text, size_t length, uint32_t *rgb);

/* The colours said again as a program would set them, from none set. */
typedef void (*bssh_colour_sink_fn)(void *user, const char *bytes, size_t length);
void bssh_program_colours_say(const bssh_program_colours_t *colours, bssh_colour_sink_fn sink, void *user);

#ifdef __cplusplus
}
#endif

#endif /* BSSH_PROGRAM_COLOURS_H */
