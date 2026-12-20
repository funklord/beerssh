#include "session/screen_model.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <vterm.h>

#include "term/extra_cursors.h"
#include "term/program_colours.h"
#include "term/sized_text.h"
/*
 * The state's modes are kept where libvterm keeps them, in a structure no
 * API reads; the same vendored, patched library as this file's, built with
 * it, so the two cannot disagree about its layout.
 */
#include "../../vterm/src/vterm_internal.h"

/* A line gone off the top, trailing blanks left off. */
typedef struct history_line {
	bssh_screen_cell_t *cells;
	int width;
	int continuation;
	/* Fed no later than this offset: what a client at it already has. */
	uint64_t at;
} history_line_t;

/*
 * A string a program set, said again in the repaint: a client that was
 * elsewhere has the title of whatever it showed before, and none at all
 * after Android ended it. Built from fragments, as libvterm hands a long
 * one over; `kept` changes only when one is whole.
 */
#define SAID_BYTES 4096
/* BSSH_MAX_KITTY_STACK and BSSH_KITTY_SUPPORTED_FLAGS, in src/term/emulator.h. */
#define BSSH_SCREEN_KITTY_STACK 64
#define BSSH_SCREEN_KITTY_FLAGS 31
typedef struct {
	char building[SAID_BYTES];
	size_t building_length;
	int too_long;
	char kept[SAID_BYTES];
	size_t kept_length;
	int set;
} said_t;

struct bssh_screen_model {
	VTerm *vt;
	VTermScreen *screen;
	/* A ring of `limit` slots; `kept` of them used, the oldest at `oldest`. */
	history_line_t *history;
	size_t limit;
	size_t oldest;
	size_t kept;
	uint64_t gone;   /* lines dropped off the front: the oldest kept's number */
	uint64_t gone_at;   /* `at` of the newest line dropped */
	uint64_t fed;       /* bytes given to feed, held ones included */
	uint64_t pushing_at;   /* `at` for a line pushed now */
	int cursor_visible;
	int alternate;
	/* What a program named the window, and where it said its shell is. */
	said_t title;
	said_t directory;
	/* An OSC 66 as it arrives, its metadata included, and where the last ended. */
	char sized[BSSH_MAX_SIZED_TEXT_BYTES + 64];
	size_t sized_length;
	VTermSizedRun sized_run;
	/*
	 * The keyboard modes a program asked for, which libvterm does not
	 * model: the kitty flags, a stack per screen with the base at [0],
	 * and xterm's modifyOtherKeys. Kept as the client's emulator keeps
	 * them (on_unrecognised_csi in src/term/emulator_vterm.cpp), so a
	 * client coming back sends keys as the program expects.
	 */
	int kitty[2][BSSH_SCREEN_KITTY_STACK];
	int kitty_depth[2];
	int modify_other_keys;
	/* The colours a program set and the cursors it added, as the client has
	 * them, and whether it asked to be told of dark and light (DEC 2031). */
	bssh_program_colours_t colours;
	bssh_extra_cursors_t extra;
	int scheme_reports;
	/* An OSC of those colours as it arrives; a longer one is dropped whole. */
	char colour_text[8192];
	size_t colour_length;
	int colour_too_long;
	/* The end of the last read, held until the next completes it. */
	uint8_t held[4];
	size_t held_length;
	/* What the terminal said back while answering was on. */
	int answering;
	uint8_t answers[512];
	size_t answers_used;
};

static int utf8_sequence_length(uint8_t byte) {
	if ((byte & 0xE0) == 0xC0) return 2;
	if ((byte & 0xF0) == 0xE0) return 3;
	if ((byte & 0xF8) == 0xF0) return 4;
	return 0;
}

/*
 * How much of the end of `bytes` to hold back for the next read: a UTF-8
 * sequence it does not complete, or a lone ESC that may be the first half of
 * an ST. The client's rule, in its feed (src/term/emulator_vterm.cpp),
 * because libvterm decodes a sequence split across two writes as U+FFFD --
 * and a pty read splits wherever it likes. Kept the same at both ends by
 * emulator_test::the_servers_screen_agrees_with_the_clients, which found
 * the server writing U+FFFD for a CJK character the client drew.
 */
static size_t tail_to_hold(const uint8_t *bytes, size_t length) {
	const size_t limit = length < 4 ? length : 4;
	for (size_t back = 1; back <= limit; ++back) {
		const uint8_t byte = bytes[length - back];
		const int needed = utf8_sequence_length(byte);
		if (needed > 0) return (size_t)needed > back ? back : 0;
		/* A continuation byte: keep walking back towards its lead. */
		if ((byte & 0xC0) != 0x80) break;
	}
	return length > 0 && bytes[length - 1] == 0x1b ? 1 : 0;
}

/*
 * One fragment more. A title past the room is cut, at a character, as
 * the client cuts it (BSSH_MAX_TITLE_CHARS): half a title is still a
 * label. A directory past it is dropped, since half a path is another
 * place.
 */
static void take_fragment(said_t *said, VTermStringFragment fragment, int cut) {
	if (fragment.initial) {
		said->building_length = 0;
		said->too_long = 0;
	}
	size_t length = fragment.len;
	if (length > SAID_BYTES - said->building_length) {
		said->too_long = 1;
		length = SAID_BYTES - said->building_length;
	}
	memcpy(said->building + said->building_length, fragment.str, length);
	said->building_length += length;
	if (!fragment.final) return;
	size_t whole = said->building_length;
	if (said->too_long) {
		if (!cut) return;
		/* Back to the start of the character the room ended in. */
		while (whole > 0 && (said->building[whole - 1] & 0xC0) == 0x80) --whole;
		if (whole > 0 && (said->building[whole - 1] & 0x80)) --whole;
	}
	memcpy(said->kept, said->building, whole);
	said->kept_length = whole;
	said->set = 1;
}

static void reset_keyboard_modes(bssh_screen_model_t *model) {
	memset(model->kitty, 0, sizeof model->kitty);
	model->kitty_depth[0] = model->kitty_depth[1] = 1;
	model->modify_other_keys = 0;
}

static int on_settermprop(VTermProp prop, VTermValue *value, void *user) {
	bssh_screen_model_t *model = user;
	if (prop == VTERM_PROP_RESET) {
		reset_keyboard_modes(model);
		model->scheme_reports = 0;
		bssh_extra_cursors_reset(&model->extra);
		if (value->boolean == 2) bssh_program_colours_reset(&model->colours);
	}
	if (prop == VTERM_PROP_ALTSCREEN && value->boolean != model->alternate) bssh_extra_cursors_clear(&model->extra);
	if (prop == VTERM_PROP_CURSORVISIBLE) model->cursor_visible = value->boolean;
	else if (prop == VTERM_PROP_ALTSCREEN) model->alternate = value->boolean;
	else if (prop == VTERM_PROP_TITLE) take_fragment(&model->title, value->string, 1);
	return 1;
}

/* OSC 7, where the shell says it is (sec 6.4), and OSC 66, which is text on
 * the screen; every other OSC is the client's. */
static int on_osc(int command, VTermStringFragment fragment, void *user) {
	bssh_screen_model_t *model = user;
	if (command == 66) {
		if (fragment.initial) model->sized_length = 0;
		size_t length = fragment.len;
		if (length > sizeof model->sized - model->sized_length) length = sizeof model->sized - model->sized_length;
		memcpy(model->sized + model->sized_length, fragment.str, length);
		model->sized_length += length;
		if (fragment.final)
			bssh_sized_text_write(vterm_obtain_state(model->vt), model->sized, model->sized_length, &model->sized_run);
		return 1;
	}
	if (bssh_program_colours_takes(command)) {
		if (fragment.initial) {
			model->colour_length = 0;
			model->colour_too_long = 0;
		}
		if (fragment.len > sizeof model->colour_text - model->colour_length) model->colour_too_long = 1;
		if (!model->colour_too_long) {
			memcpy(model->colour_text + model->colour_length, fragment.str, fragment.len);
			model->colour_length += fragment.len;
		}
		/* A question is the client's to answer. */
		if (fragment.final && !model->colour_too_long)
			bssh_program_colours_osc(&model->colours, command, model->colour_text, model->colour_length, NULL, NULL);
		return 1;
	}
	if (command != 7) return 0;
	take_fragment(&model->directory, fragment, 0);
	return 1;
}

static int on_csi(const char *leader, const long args[], int argcount, const char *intermed, char command,
                  void *user) {
	bssh_screen_model_t *model = user;
	const char lead = leader ? leader[0] : 0;
	if (command == 'J') {
		bssh_extra_cursors_clear(&model->extra);
		return 0;
	}
	if (command == 'q' && lead == '>' && intermed && strcmp(intermed, " ") == 0) {
		VTermPos at = { 0, 0 };
		vterm_state_get_cursorpos(vterm_obtain_state(model->vt), &at);
		bssh_extra_cursors_csi(&model->extra, args, argcount, at.row, at.col, NULL, NULL);
		return 1;
	}
	if ((command == 'P' || command == 'Q') && !lead && intermed && strcmp(intermed, "#") == 0) {
		const int slot = argcount > 0 ? (int)CSI_ARG_OR(args[0], 0) : 0;
		if (command == 'P') bssh_program_colours_push(&model->colours, slot);
		else bssh_program_colours_pop(&model->colours, slot);
		return 1;
	}
	if (intermed && *intermed) return 0;
	if (lead == '?' && (command == 'h' || command == 'l') && argcount > 0 && args[0] == 2031) {
		model->scheme_reports = command == 'h';
		return 1;
	}
	if (command == 'u' && lead) {
		int *stack = model->kitty[model->alternate ? 1 : 0];
		int *depth = &model->kitty_depth[model->alternate ? 1 : 0];
		if (lead == '>') {
			const int flags = (argcount > 0 ? (int)CSI_ARG_OR(args[0], 0) : 0) & BSSH_SCREEN_KITTY_FLAGS;
			/* At the cap the entry above the base goes, as the client's does. */
			if (*depth >= BSSH_SCREEN_KITTY_STACK) {
				memmove(stack + 1, stack + 2, (size_t)(*depth - 2) * sizeof *stack);
				--*depth;
			}
			stack[(*depth)++] = flags;
			return 1;
		}
		if (lead == '<') {
			long count = argcount > 0 ? CSI_ARG_OR(args[0], 1) : 1;
			if (count <= 0) count = 1;
			for (long i = 0; i < count; ++i) {
				if (*depth > 1) {
					--*depth;
				} else {
					stack[0] = 0;
					break;
				}
			}
			return 1;
		}
		if (lead == '=') {
			const int flags = (argcount > 0 ? (int)CSI_ARG_OR(args[0], 0) : 0) & BSSH_SCREEN_KITTY_FLAGS;
			const long mode = argcount > 1 ? CSI_ARG_OR(args[1], 1) : 1;
			int *top = &stack[*depth - 1];
			if (mode == 2) *top |= flags;
			else if (mode == 3) *top &= ~flags;
			else *top = flags;
			return 1;
		}
		return 0;
	}
	if (command == 'm' && lead == '>' && argcount > 0 && args[0] == 4) {
		long level = argcount > 1 ? args[1] : 0;
		if (level > 2) level = 2;
		if (level < 0) level = 0;
		model->modify_other_keys = (int)level;
		return 1;
	}
	return 0;
}

static const VTermStateFallbacks fallbacks = {
	.csi = on_csi,
	.osc = on_osc,
};

static void drop_oldest(bssh_screen_model_t *model);
static int blank(const bssh_screen_cell_t *cell);
static int on_pushline4(int cols, const VTermScreenCell *cells, bool continuation, void *user);
static int on_pushline(int cols, const VTermScreenCell *cells, void *user);
static int on_popline4(int cols, VTermScreenCell *cells, bool *continuation, void *user);
static int on_popline(int cols, VTermScreenCell *cells, void *user);

static const VTermScreenCallbacks callbacks = {
	.settermprop = on_settermprop,
	.sb_pushline = on_pushline,
	.sb_popline = on_popline,
	.sb_pushline4 = on_pushline4,
	.sb_popline4 = on_popline4,
};

/*
 * What the terminal says back -- the answer to a cursor-position query, say.
 * Kept while answering is on, for the host to give the program: the client
 * answers only what it watches live, and a question asked while nobody
 * watched is the server's to answer (sec 5.6). Dropped otherwise, since the
 * client's emulator answers then. Taken either way rather than left unset:
 * libvterm otherwise keeps it in a buffer of its own and complains on stderr
 * when that fills.
 */
static void on_output(const char *bytes, size_t length, void *user) {
	bssh_screen_model_t *model = user;
	if (!model->answering) return;
	const size_t room = sizeof model->answers - model->answers_used;
	/* Past the room, a reply cut short would be worse than none. */
	if (length > room) return;
	memcpy(model->answers + model->answers_used, bytes, length);
	model->answers_used += length;
}

bssh_screen_model_t *bssh_screen_model_new(int rows, int columns) {
	bssh_screen_model_t *model = calloc(1, sizeof *model);
	if (!model) return NULL;
	model->vt = vterm_new(rows > 0 ? rows : 1, columns > 0 ? columns : 1);
	bssh_extra_cursors_resize(&model->extra, rows > 0 ? rows : 1, columns > 0 ? columns : 1);
	if (!model->vt) {
		free(model);
		return NULL;
	}
	model->cursor_visible = 1;
	reset_keyboard_modes(model);
	bssh_screen_model_set_history_limit(model, BSSH_SCREEN_HISTORY_LINES);

	/* As the client's emulator sets it up (src/term/emulator_vterm.cpp),
	 * so a byte means the same at both ends. */
	vterm_set_utf8(model->vt, 1);
	model->screen = vterm_obtain_screen(model->vt);
	vterm_screen_set_callbacks(model->screen, &callbacks, model);
	vterm_screen_callbacks_has_pushline4(model->screen);
	vterm_screen_enable_reflow(model->screen, true);
	vterm_screen_set_damage_merge(model->screen, VTERM_DAMAGE_ROW);
	vterm_screen_enable_altscreen(model->screen, 1);
	vterm_screen_set_unrecognised_fallbacks(model->screen, &fallbacks, model);
	vterm_screen_reset(model->screen, 1);
	vterm_output_set_callback(model->vt, on_output, model);
	return model;
}

void bssh_screen_model_free(bssh_screen_model_t *model) {
	if (!model) return;
	while (model->kept) drop_oldest(model);
	free(model->history);
	vterm_free(model->vt);
	bssh_extra_cursors_reset(&model->extra);
	free(model);
}

static void feed_piece(bssh_screen_model_t *model, const uint8_t *bytes, size_t length) {
	/* What was held, completed from the front of this read. */
	while (model->held_length > 0 && length > 0) {
		model->held[model->held_length++] = *bytes++;
		--length;
		const size_t hold = tail_to_hold(model->held, model->held_length);
		if (hold == 0 || model->held_length == sizeof model->held) {
			vterm_input_write(model->vt, (const char *)model->held, model->held_length);
			model->held_length = 0;
		}
	}
	if (length == 0) return;

	const size_t hold = tail_to_hold(bytes, length);
	if (length > hold) vterm_input_write(model->vt, (const char *)bytes, length - hold);
	memcpy(model->held, bytes + length - hold, hold);
	model->held_length = hold;
}

/*
 * A line at a time, so each line pushed off the top knows how far the bytes
 * had got: up to the end of the line being written, which a client at that
 * offset has seen. Never earlier than the truth -- a line pushed by a wrap
 * part-way along is marked at the line's end -- so a client coming back is
 * sent a line it had sooner than missing one it did not.
 */
void bssh_screen_model_feed(bssh_screen_model_t *model, const uint8_t *bytes, size_t length) {
	if (!model || !bytes || length == 0) return;

	while (length > 0) {
		const uint8_t *newline = memchr(bytes, '\n', length);
		const size_t piece = newline ? (size_t)(newline - bytes) + 1 : length;

		model->pushing_at = model->fed + piece;
		feed_piece(model, bytes, piece);
		model->fed += piece;
		bytes += piece;
		length -= piece;
	}
}

void bssh_screen_model_set_answering(bssh_screen_model_t *model, int answering) {
	if (model) model->answering = answering;
}

size_t bssh_screen_model_take_answers(bssh_screen_model_t *model, uint8_t *out, size_t capacity) {
	if (!model || !out) return 0;
	const size_t length = model->answers_used < capacity ? model->answers_used : capacity;
	memcpy(out, model->answers, length);
	memmove(model->answers, model->answers + length, model->answers_used - length);
	model->answers_used -= length;
	return length;
}

uint64_t bssh_screen_model_offset(const bssh_screen_model_t *model) {
	return model ? model->fed - model->held_length : 0;
}

int bssh_screen_model_history_after(const bssh_screen_model_t *model, uint64_t offset, uint64_t *from) {
	if (!model) {
		if (from) *from = 0;
		return 1;
	}
	/* The marks only grow, so the first line past `offset` is found halving. */
	size_t low = 0, high = model->kept;
	while (low < high) {
		const size_t middle = low + (high - low) / 2;
		if (model->history[(model->oldest + middle) % model->limit].at <= offset) low = middle + 1;
		else high = middle;
	}
	if (from) *from = model->gone + low;
	return low > 0 || model->gone == 0 || model->gone_at <= offset;
}

/* A place in the history being rewrapped: the row it is at before, and how
 * many rows from the newest it is after, once that is known. */
typedef struct place {
	uint64_t *number;
	size_t row;
	size_t from_end;
	uint64_t gone;   /* rows before the oldest, for one dropped already */
	int known;
} place_t;

static int second_half(const bssh_screen_cell_t *cell) {
	return cell->chars[0] == 0xFFFFFFFFu;
}

/*
 * The history rewrapped to `columns`, as the client's is and with its rules
 * (bssh_scrollback::rewrap): a line pulled back by the resize otherwise came
 * at the width it left with, and was cut at the new edge. `keep_last` when
 * the screen's first row goes on from the newest line here, which libvterm
 * rewraps with it.
 *
 * Newest first, into as many rows as are kept at all, so that a window made
 * one column wide costs no more than the limit.
 *
 * The rows get other numbers, and for the same text never a lower one: a
 * client passes over numbers below what it has, so a lower one would be a
 * line missing, where a higher one is at worst a line twice. `next` and
 * `end`, what is being sent, go with the text they stood at: `next` back to
 * the start of its row, `end` on to the end of its.
 */
static int rewrap_history(bssh_screen_model_t *model, int columns, int keep_last, uint64_t *next, uint64_t *end) {
	if (!model->kept) return 0;
	history_line_t *ring = calloc(model->limit, sizeof *ring);
	if (!ring) return 0; /* as it was, rather than none */

	const size_t was_kept = model->kept;
	place_t places[2] = { { next, 0, 0, 0, 0 }, { end, 0, 0, 0, 0 } };
	for (int i = 0; i < 2; ++i) {
		if (!places[i].number) continue;
		const uint64_t number = *places[i].number;
		places[i].row = number <= model->gone ? 0 : (size_t)(number - model->gone);
		if (number < model->gone) places[i].gone = model->gone - number;
		/* At or past the newest: there still. */
		if (places[i].row >= was_kept) places[i].known = 1;
	}

	size_t made = 0;        /* rows in `ring`, filled from its end */
	size_t dropped = 0;     /* the older rows it has no room for */
	uint64_t dropped_at = 0;
	size_t stop = was_kept;
	while (stop > 0) {
		size_t start = stop - 1;
#define OLD(row) model->history[(model->oldest + (row)) % model->limit]
		while (start > 0 && OLD(start).continuation) --start;

		size_t cells = 0;
		for (size_t row = start; row < stop; ++row) cells += (size_t)OLD(row).width;

		const int as_it_is = (keep_last && stop == was_kept)
		                     || (stop == start + 1 && OLD(start).width <= columns
		                         && (OLD(start).width == 0 || !blank(&OLD(start).cells[OLD(start).width - 1])));
		bssh_screen_cell_t *joined = NULL;
		size_t *begins = NULL;   /* where in `joined` each old row began */
		if (!as_it_is) {
			joined = malloc((cells ? cells : 1) * sizeof *joined);
			begins = malloc((stop - start) * sizeof *begins);
		}

		if (!joined || !begins) {
			for (size_t row = stop; row-- > start;) {
				for (int i = 0; i < 2; ++i)
					if (places[i].number && !places[i].known && places[i].row == row) {
						places[i].from_end = made + dropped + 1;
						places[i].known = 1;
					}
				if (made == model->limit) {
					++dropped;
					if (OLD(row).at > dropped_at) dropped_at = OLD(row).at;
					continue;
				}
				ring[model->limit - ++made] = OLD(row);
				OLD(row).cells = NULL; /* moved */
			}
		} else {
			size_t length = 0;
			for (size_t row = start; row < stop; ++row) {
				const history_line_t *piece = &OLD(row);
				/* The cell a wide glyph left empty when it wrapped is not text. */
				if (row > start && length && joined[length - 1].chars[0] == 0 && piece->width
				    && piece->cells[0].width == 2)
					--length;
				begins[row - start] = length;
				if (piece->width) memcpy(joined + length, piece->cells, (size_t)piece->width * sizeof *joined);
				length += (size_t)piece->width;
			}
			while (length && blank(&joined[length - 1])) --length;

			/* Where the new rows begin, forwards, and then made backwards. */
			size_t *cuts = malloc((length + 1) * sizeof *cuts);
			size_t count = 0;
			for (size_t at = 0; cuts && (at < length || count == 0);) {
				size_t take = length - at < (size_t)columns ? length - at : (size_t)columns;
				if (take > 1 && at + take < length && second_half(&joined[at + take])) --take;
				cuts[count++] = at;
				at += take;
			}
			for (int i = 0; i < 2; ++i) {
				place_t *place = &places[i];
				if (!place->number || place->known || place->row < start || place->row >= stop) continue;
				const size_t at = begins[place->row - start];
				size_t row = 0;
				while (row < count && cuts[row] < at) ++row;
				if (i == 0 && row > 0 && (row == count || cuts[row] > at)) --row;
				place->from_end = made + dropped + count - row;
				place->known = 1;
			}
			for (size_t row = count; row-- > 0;) {
				const size_t from = cuts[row];
				const size_t to = row + 1 < count ? cuts[row + 1] : length;
				/* What its last cell came with: marked no earlier than it was. */
				size_t source = stop - 1;
				while (source > start && to <= begins[source - start]) --source;
				const uint64_t at = OLD(source).at;
				if (made == model->limit) {
					++dropped;
					if (at > dropped_at) dropped_at = at;
					continue;
				}
				history_line_t line = { NULL, 0, row ? 1 : OLD(start).continuation, at };
				if (to > from) line.cells = malloc((to - from) * sizeof *line.cells);
				if (line.cells) {
					memcpy(line.cells, joined + from, (to - from) * sizeof *line.cells);
					line.width = (int)(to - from);
				}
				ring[model->limit - ++made] = line;
			}
			free(cuts);
		}
		free(joined);
		free(begins);
		stop = start;
	}
	for (size_t row = 0; row < was_kept; ++row) free(OLD(row).cells);
#undef OLD
	free(model->history);
	model->history = ring;
	model->oldest = made ? model->limit - made : 0;
	model->kept = made;

	/* Fewer rows: counted from the newest, whose number stays. More: from the
	 * oldest, whose stays. Either way none goes down. */
	const uint64_t was_end = model->gone + was_kept;
	if (made + dropped < was_kept) model->gone = was_end - made;
	else model->gone += dropped;
	if (dropped && dropped_at > model->gone_at) model->gone_at = dropped_at;

	for (int i = 0; i < 2; ++i) {
		if (!places[i].number) continue;
		/* Of a row dropped too, so that a client is told how many went. */
		*places[i].number = model->gone + made - places[i].from_end - places[i].gone;
	}
	return 1;
}

static int first_row_continues(const bssh_screen_model_t *model) {
	const VTermLineInfo *info = vterm_state_get_lineinfo(vterm_obtain_state(model->vt), 0);
	return info && info->continuation;
}

void bssh_screen_model_resize(bssh_screen_model_t *model, int rows, int columns) {
	bssh_screen_model_resize_sending(model, rows, columns, NULL, NULL);
}

int bssh_screen_model_resize_sending(bssh_screen_model_t *model, int rows, int columns, uint64_t *next,
                                     uint64_t *end) {
	if (!model || rows < 1 || columns < 1) return 0;
	int were_rows = 0, were_columns = 0;
	vterm_get_size(model->vt, &were_rows, &were_columns);
	const int rewraps = columns != were_columns;
	int renumbered = 0;
	/*
	 * What a resize pushes, a client at the bytes so far has not seen: it is
	 * marked past them. A client that resized with the host while attached
	 * pushed the same lines itself, and one coming back puts its history
	 * back as it stood (bssh_emulator::replace_history) -- so a line twice
	 * at worst, never one missing.
	 */
	model->pushing_at = model->fed + 1;
	/* Before libvterm pulls any of it back, so that what comes back fits, and
	 * after for the rows a shrink pushed at the old width: the client's order. */
	if (rewraps) renumbered = rewrap_history(model, columns, first_row_continues(model), next, end);
	vterm_set_size(model->vt, rows, columns);
	bssh_extra_cursors_resize(&model->extra, rows, columns);
	if (rewraps && rewrap_history(model, columns, first_row_continues(model), next, end)) renumbered = 1;
	return renumbered;
}

void bssh_screen_model_size(const bssh_screen_model_t *model, int *rows, int *columns) {
	int r = 0, c = 0;
	if (model) vterm_get_size(model->vt, &r, &c);
	if (rows) *rows = r;
	if (columns) *columns = c;
}

static bssh_screen_color_t color_of(const VTermColor *color) {
	bssh_screen_color_t out;
	memset(&out, 0, sizeof out);
	/* The theme's default stays the theme's: not an index, not a value. */
	if (VTERM_COLOR_IS_DEFAULT_FG(color) || VTERM_COLOR_IS_DEFAULT_BG(color)) return out;
	if (VTERM_COLOR_IS_INDEXED(color)) {
		out.kind = BSSH_SCREEN_COLOR_INDEXED;
		out.index = color->indexed.idx;
	} else if (VTERM_COLOR_IS_RGB(color)) {
		out.kind = BSSH_SCREEN_COLOR_RGB;
		out.red = color->rgb.red;
		out.green = color->rgb.green;
		out.blue = color->rgb.blue;
	}
	return out;
}

static void convert(const VTermScreenCell *source, bssh_screen_cell_t *out) {
	const VTermScreenCell cell = *source;
	memset(out, 0, sizeof *out);
	/* The marks of a sized block are libvterm's cells' (0037), not text, and
	 * the last two of one: kept apart, since the wire carries what is in
	 * chars. */
	int count = 0;
	while (count < VTERM_MAX_CHARS_PER_CELL && cell.chars[count]) ++count;
	if (count >= 3) {
		const uint32_t low = cell.chars[count - 2] - VTERM_SIZE_MARK_LOW;
		const uint32_t high = cell.chars[count - 1] - VTERM_SIZE_MARK_HIGH;
		if (low >> VTERM_SIZE_MARK_BITS == 0 && high >> VTERM_SIZE_MARK_BITS == 0) {
			out->sized = 1u << 31 | low | high << VTERM_SIZE_MARK_BITS;
			count -= 2;
		}
	}
	for (int i = 0; i < BSSH_SCREEN_CELL_CHARS && i < count; ++i) {
		out->chars[i] = cell.chars[i];
		if (!cell.chars[i]) break;
	}
	out->width = (uint8_t)cell.width;
	uint8_t attrs = 0;
	if (cell.attrs.bold) attrs |= BSSH_SCREEN_BOLD;
	if (cell.attrs.italic) attrs |= BSSH_SCREEN_ITALIC;
	if (cell.attrs.underline) attrs |= BSSH_SCREEN_UNDERLINE;
	if (cell.attrs.reverse) attrs |= BSSH_SCREEN_REVERSE;
	if (cell.attrs.blink) attrs |= BSSH_SCREEN_BLINK;
	if (cell.attrs.strike) attrs |= BSSH_SCREEN_STRIKE;
	if (cell.attrs.dim) attrs |= BSSH_SCREEN_DIM;
	if (cell.attrs.conceal) attrs |= BSSH_SCREEN_CONCEAL;
	out->attrs = attrs;
	out->overline = cell.attrs.overline ? 1 : 0;
	out->fg = color_of(&cell.fg);
	out->bg = color_of(&cell.bg);
	if (cell.attrs.underline) {
		out->underline = (uint8_t)cell.attrs.underline;
		out->underline_colour = color_of(&cell.ul);
	}
}

int bssh_screen_model_cell(const bssh_screen_model_t *model, int row, int column, bssh_screen_cell_t *out) {
	if (!out) return 0;
	memset(out, 0, sizeof *out);
	out->width = 1;
	if (!model) return 0;
	int rows = 0, columns = 0;
	vterm_get_size(model->vt, &rows, &columns);
	if (row < 0 || row >= rows || column < 0 || column >= columns) return 0;

	VTermPos pos = { .row = row, .col = column };
	VTermScreenCell cell;
	if (!vterm_screen_get_cell(model->screen, pos, &cell)) return 0;
	convert(&cell, out);
	return 1;
}

/* Blank as the client's scrollback trims (bssh_scrollback::is_blank): a
 * space or nothing, one cell wide, no attribute, both colours the theme's. */
static int blank(const bssh_screen_cell_t *cell) {
	return (cell->chars[0] == 0 || cell->chars[0] == ' ') && cell->width == 1 && cell->attrs == 0 && !cell->sized
	       && cell->fg.kind == BSSH_SCREEN_COLOR_DEFAULT && cell->bg.kind == BSSH_SCREEN_COLOR_DEFAULT;
}

static void trim(history_line_t *line) {
	while (line->width > 0 && blank(&line->cells[line->width - 1])) --line->width;
}

static void drop_oldest(bssh_screen_model_t *model) {
	model->gone_at = model->history[model->oldest].at;
	free(model->history[model->oldest].cells);
	model->history[model->oldest].cells = NULL;
	model->oldest = (model->oldest + 1) % model->limit;
	--model->kept;
	++model->gone;
}

static int on_pushline4(int cols, const VTermScreenCell *cells, bool continuation, void *user) {
	bssh_screen_model_t *model = user;
	if (model->limit == 0) {
		model->gone_at = model->pushing_at;
		++model->gone;
		return 1;
	}
	/*
	 * The line before is trimmed once this one shows it ended there, as the
	 * client's scrollback does: blanks at the end of a line that wrapped
	 * are text ("ls -l " wrapped is not "ls -l"), so a line is trimmed only
	 * when the next does not continue it, and the newest not yet.
	 */
	if (!continuation && model->kept)
		trim(&model->history[(model->oldest + model->kept - 1) % model->limit]);
	if (model->kept == model->limit) drop_oldest(model);

	history_line_t line = { NULL, 0, continuation ? 1 : 0, model->pushing_at };
	if (cols > 0) line.cells = malloc((size_t)cols * sizeof *line.cells);
	if (line.cells) {
		for (int col = 0; col < cols; ++col) convert(&cells[col], &line.cells[col]);
		line.width = cols;
	}
	/* Out of memory: the line is kept empty, so the numbering still holds. */
	model->history[(model->oldest + model->kept) % model->limit] = line;
	++model->kept;
	return 1;
}

static int on_pushline(int cols, const VTermScreenCell *cells, void *user) {
	return on_pushline4(cols, cells, false, user);
}

/*
 * A resize that grows the screen takes the newest line back down, as the
 * client's does (its pop_line), and the two screens have to agree after the
 * pop as before it: a character with the marks on it, and a sized block with
 * the marks that say so (0037).
 */
static int on_popline4(int cols, VTermScreenCell *cells, bool *continuation, void *user) {
	bssh_screen_model_t *model = user;
	if (model->kept == 0) return 0;
	const size_t slot = (model->oldest + model->kept - 1) % model->limit;
	history_line_t line = model->history[slot];
	--model->kept;

	VTermColor default_fg, default_bg;
	vterm_state_get_default_colors(vterm_obtain_state(model->vt), &default_fg, &default_bg);
	for (int col = 0; col < cols; ++col) {
		VTermScreenCell *to = &cells[col];
		memset(to, 0, sizeof *to);
		to->width = 1;
		to->fg = default_fg;
		to->bg = default_bg;
		if (col >= line.width || !line.cells) continue;
		const bssh_screen_cell_t *from = &line.cells[col];
		int count = 0;
		while (count < BSSH_SCREEN_CELL_CHARS && from->chars[count]) {
			to->chars[count] = from->chars[count];
			++count;
		}
		if (from->sized && count) {
			to->chars[count++] = VTERM_SIZE_MARK_LOW | (from->sized & ((1u << VTERM_SIZE_MARK_BITS) - 1));
			to->chars[count++] = VTERM_SIZE_MARK_HIGH
			                     | (from->sized >> VTERM_SIZE_MARK_BITS & ((1u << VTERM_SIZE_MARK_BITS) - 1));
		}
		to->width = from->width ? from->width : 1;
		if (from->fg.kind == BSSH_SCREEN_COLOR_INDEXED) vterm_color_indexed(&to->fg, from->fg.index);
		else if (from->fg.kind == BSSH_SCREEN_COLOR_RGB)
			vterm_color_rgb(&to->fg, from->fg.red, from->fg.green, from->fg.blue);
		if (from->bg.kind == BSSH_SCREEN_COLOR_INDEXED) vterm_color_indexed(&to->bg, from->bg.index);
		else if (from->bg.kind == BSSH_SCREEN_COLOR_RGB)
			vterm_color_rgb(&to->bg, from->bg.red, from->bg.green, from->bg.blue);
		to->attrs.bold = !!(from->attrs & BSSH_SCREEN_BOLD);
		to->attrs.italic = !!(from->attrs & BSSH_SCREEN_ITALIC);
		to->attrs.underline = (from->attrs & BSSH_SCREEN_UNDERLINE) ? (from->underline ? from->underline : 1) : 0;
		to->attrs.conceal = !!(from->attrs & BSSH_SCREEN_CONCEAL);
		to->attrs.overline = from->overline ? 1 : 0;
		to->ul = default_fg;
		if (from->underline_colour.kind == BSSH_SCREEN_COLOR_INDEXED)
			vterm_color_indexed(&to->ul, from->underline_colour.index);
		else if (from->underline_colour.kind == BSSH_SCREEN_COLOR_RGB)
			vterm_color_rgb(&to->ul, from->underline_colour.red, from->underline_colour.green,
			                from->underline_colour.blue);
		to->attrs.reverse = !!(from->attrs & BSSH_SCREEN_REVERSE);
		to->attrs.blink = !!(from->attrs & BSSH_SCREEN_BLINK);
		to->attrs.strike = !!(from->attrs & BSSH_SCREEN_STRIKE);
		to->attrs.dim = !!(from->attrs & BSSH_SCREEN_DIM);
	}
	if (continuation) *continuation = line.continuation != 0;
	free(line.cells);
	return 1;
}

static int on_popline(int cols, VTermScreenCell *cells, void *user) {
	return on_popline4(cols, cells, NULL, user);
}

void bssh_screen_model_set_history_limit(bssh_screen_model_t *model, size_t lines) {
	if (!model) return;
	while (model->kept > lines) drop_oldest(model);
	history_line_t *ring = lines ? calloc(lines, sizeof *ring) : NULL;
	if (lines && !ring) return; /* keep the old ring rather than none */
	for (size_t i = 0; i < model->kept; ++i) ring[i] = model->history[(model->oldest + i) % model->limit];
	free(model->history);
	model->history = ring;
	model->limit = lines;
	model->oldest = 0;
}

void bssh_screen_model_history(const bssh_screen_model_t *model, uint64_t *first, uint64_t *count) {
	if (first) *first = model ? model->gone : 0;
	if (count) *count = model ? model->kept : 0;
}

int bssh_screen_model_history_line(const bssh_screen_model_t *model, uint64_t number,
                                   bssh_screen_cell_t *out, int capacity, int *continuation) {
	if (!model || number < model->gone || number - model->gone >= model->kept) return -1;
	const history_line_t *line = &model->history[(model->oldest + (size_t)(number - model->gone)) % model->limit];
	const int copy = line->width < capacity ? line->width : capacity;
	if (out && copy > 0) memcpy(out, line->cells, (size_t)copy * sizeof *out);
	if (continuation) *continuation = line->continuation;
	return line->width;
}

void bssh_screen_model_cursor(const bssh_screen_model_t *model, int *row, int *column, int *visible) {
	VTermPos pos = { 0, 0 };
	if (model) vterm_state_get_cursorpos(vterm_obtain_state(model->vt), &pos);
	if (row) *row = pos.row;
	if (column) *column = pos.col;
	if (visible) *visible = model ? model->cursor_visible : 0;
}

int bssh_screen_model_alternate(const bssh_screen_model_t *model) {
	return model ? model->alternate : 0;
}

/* A repaint being written: past `capacity` it only counts. */
typedef struct sink {
	uint8_t *out;
	size_t capacity;
	size_t length;
} sink_t;

static void put(sink_t *sink, const char *bytes, size_t length) {
	for (size_t i = 0; i < length; ++i) {
		if (sink->length < sink->capacity) sink->out[sink->length] = (uint8_t)bytes[i];
		++sink->length;
	}
}

static void put_said(void *sink, const char *bytes, size_t length) {
	put(sink, bytes, length);
}

static void put_text(sink_t *sink, const char *text) {
	put(sink, text, strlen(text));
}

static void put_utf8(sink_t *sink, uint32_t code) {
	char bytes[4];
	size_t length;
	if (code < 0x80) {
		bytes[0] = (char)code;
		length = 1;
	} else if (code < 0x800) {
		bytes[0] = (char)(0xC0 | (code >> 6));
		bytes[1] = (char)(0x80 | (code & 0x3F));
		length = 2;
	} else if (code < 0x10000) {
		bytes[0] = (char)(0xE0 | (code >> 12));
		bytes[1] = (char)(0x80 | ((code >> 6) & 0x3F));
		bytes[2] = (char)(0x80 | (code & 0x3F));
		length = 3;
	} else {
		bytes[0] = (char)(0xF0 | (code >> 18));
		bytes[1] = (char)(0x80 | ((code >> 12) & 0x3F));
		bytes[2] = (char)(0x80 | ((code >> 6) & 0x3F));
		bytes[3] = (char)(0x80 | (code & 0x3F));
		length = 4;
	}
	put(sink, bytes, length);
}

/* which: 1 the foreground (38), 0 the background (48), or 58 the underline. */
static void put_color(sink_t *sink, const bssh_screen_color_t *color, int which) {
	char text[32];
	const int code = which == 58 ? 58 : which ? 38 : 48;
	if (color->kind == BSSH_SCREEN_COLOR_INDEXED)
		snprintf(text, sizeof text, ";%d;5;%u", code, color->index);
	else if (color->kind == BSSH_SCREEN_COLOR_RGB)
		snprintf(text, sizeof text, ";%d;2;%u;%u;%u", code, color->red, color->green, color->blue);
	else
		return; /* the 0 that opens every SGR here has already said default */
	put_text(sink, text);
}

static int same_style(const bssh_screen_cell_t *a, const bssh_screen_cell_t *b) {
	return a->attrs == b->attrs && !memcmp(&a->fg, &b->fg, sizeof a->fg) && !memcmp(&a->bg, &b->bg, sizeof a->bg)
	       && a->underline == b->underline
	       && !memcmp(&a->underline_colour, &b->underline_colour, sizeof a->underline_colour)
	       && a->overline == b->overline;
}

/* From a reset, so nothing set for an earlier cell can leak into this one. */
static void put_style(sink_t *sink, const bssh_screen_cell_t *cell) {
	put_text(sink, "\x1b[0");
	if (cell->attrs & BSSH_SCREEN_BOLD) put_text(sink, ";1");
	if (cell->attrs & BSSH_SCREEN_DIM) put_text(sink, ";2");
	if (cell->attrs & BSSH_SCREEN_ITALIC) put_text(sink, ";3");
	if (cell->attrs & BSSH_SCREEN_UNDERLINE) {
		/* The style as 4:n, which a terminal without it reads as 4. */
		char text[8];
		if (cell->underline > 1 && cell->underline <= 5) snprintf(text, sizeof text, ";4:%u", cell->underline);
		else snprintf(text, sizeof text, ";4");
		put_text(sink, text);
	}
	if (cell->attrs & BSSH_SCREEN_BLINK) put_text(sink, ";5");
	if (cell->attrs & BSSH_SCREEN_REVERSE) put_text(sink, ";7");
	if (cell->attrs & BSSH_SCREEN_CONCEAL) put_text(sink, ";8");
	if (cell->attrs & BSSH_SCREEN_STRIKE) put_text(sink, ";9");
	if (cell->overline) put_text(sink, ";53");
	put_color(sink, &cell->fg, 1);
	put_color(sink, &cell->bg, 0);
	if (cell->attrs & BSSH_SCREEN_UNDERLINE) put_color(sink, &cell->underline_colour, 58);
	put_text(sink, "m");
}

/*
 * One screen's kitty stack, onto the client's for the screen it shows:
 * emptied first, whatever an earlier program left there, then the base
 * set and the rest pushed.
 */
static void put_kitty_stack(sink_t *sink, const bssh_screen_model_t *model, int alternate) {
	char text[24];
	snprintf(text, sizeof text, "\x1b[<%du", BSSH_SCREEN_KITTY_STACK);
	put_text(sink, text);
	snprintf(text, sizeof text, "\x1b[=%d;1u", model->kitty[alternate][0]);
	put_text(sink, text);
	for (int i = 1; i < model->kitty_depth[alternate]; ++i) {
		snprintf(text, sizeof text, "\x1b[>%du", model->kitty[alternate][i]);
		put_text(sink, text);
	}
}

/* A pen, as the style of a cell drawn with it. */
static void put_pen(sink_t *sink, const struct VTermPen *pen) {
	bssh_screen_cell_t cell;
	memset(&cell, 0, sizeof cell);
	if (pen->bold) cell.attrs |= BSSH_SCREEN_BOLD;
	if (pen->dim) cell.attrs |= BSSH_SCREEN_DIM;
	if (pen->italic) cell.attrs |= BSSH_SCREEN_ITALIC;
	if (pen->underline) cell.attrs |= BSSH_SCREEN_UNDERLINE;
	if (pen->blink) cell.attrs |= BSSH_SCREEN_BLINK;
	if (pen->reverse) cell.attrs |= BSSH_SCREEN_REVERSE;
	if (pen->conceal) cell.attrs |= BSSH_SCREEN_CONCEAL;
	if (pen->strike) cell.attrs |= BSSH_SCREEN_STRIKE;
	if (pen->overline) cell.overline = 1;
	cell.fg = color_of(&pen->fg);
	cell.bg = color_of(&pen->bg);
	if (pen->underline) {
		cell.underline = (uint8_t)pen->underline;
		cell.underline_colour = color_of(&pen->ul);
	}
	put_style(sink, &cell);
}

/* A blinking block is what a reset leaves. */
static int cursor_style_is_reset(unsigned shape, unsigned blink) {
	return shape == VTERM_PROP_CURSORSHAPE_BLOCK && blink;
}

/* DECSCUSR: 1 and 2 a block, 3 and 4 an underline, 5 and 6 a bar, the odd one blinking. */
static void put_cursor_style(sink_t *sink, unsigned shape, unsigned blink) {
	int number = shape == VTERM_PROP_CURSORSHAPE_UNDERLINE ? 3 : shape == VTERM_PROP_CURSORSHAPE_BAR_LEFT ? 5 : 1;
	char text[16];
	snprintf(text, sizeof text, "\x1b[%d q", number + (blink ? 0 : 1));
	put_text(sink, text);
}

/*
 * A cell of the screen showing, or of the primary one underneath an alternate
 * screen (vterm-patch/0026): what the repaint draws first when a full-screen
 * program is up, so leaving it shows the shell as it was.
 */
static int read_cell(const bssh_screen_model_t *model, int primary, int row, int column, bssh_screen_cell_t *out) {
	if (!primary || !model->alternate) return bssh_screen_model_cell(model, row, column, out);
	memset(out, 0, sizeof *out);
	out->width = 1;
	int rows = 0, columns = 0;
	vterm_get_size(model->vt, &rows, &columns);
	if (row < 0 || row >= rows || column < 0 || column >= columns) return 0;
	VTermPos pos = { .row = row, .col = column };
	VTermScreenCell cell;
	if (!vterm_screen_get_primary_cell(model->screen, pos, &cell)) return 0;
	convert(&cell, out);
	return 1;
}

/* Whether a row of that screen continues the row above. */
static int row_continues(const bssh_screen_model_t *model, int primary, int row) {
	if (row <= 0) return 0;
	const VTermState *state = vterm_obtain_state(model->vt);
	if (primary && model->alternate)
		return state->lineinfos[BUFIDX_PRIMARY] && state->lineinfos[BUFIDX_PRIMARY][row].continuation;
	const VTermLineInfo *info = vterm_state_get_lineinfo(state, row);
	return info && info->continuation;
}

/*
 * Row `row`'s last column written again, so the cursor waits at the edge and
 * the next character wraps. A wide glyph there is written whole; a cell never
 * written goes as a space, since a wrap needs a character: returns 2 then, for
 * the caller to erase it again once the wrap is made, and 1 otherwise.
 */
static int put_last_column(sink_t *sink, const bssh_screen_model_t *model, int primary, int row, int columns,
                           bssh_screen_cell_t *style) {
	char text[48];
	int col = columns - 1;
	bssh_screen_cell_t cell;
	read_cell(model, primary, row, col, &cell);
	if (cell.chars[0] == 0xFFFFFFFFu && col > 0) read_cell(model, primary, row, --col, &cell);
	snprintf(text, sizeof text, "\x1b[%d;%dH", row + 1, col + 1);
	put_text(sink, text);
	if (!same_style(&cell, style)) {
		put_style(sink, &cell);
		*style = cell;
	}
	if (cell.chars[0] == 0) put_utf8(sink, ' ');
	for (int i = 0; i < BSSH_SCREEN_CELL_CHARS && cell.chars[i]; ++i) put_utf8(sink, cell.chars[i]);
	return cell.chars[0] == 0 ? 2 : 1;
}

/*
 * A stand-in space erased again, in the pen it had: the cell was never
 * written. At the last column by deleting it rather than erasing it, since
 * libvterm takes an erase that reaches the edge as the line ending there and
 * drops the next row's mark -- the one the wrap was written to make.
 */
static void erase_stand_in(sink_t *sink, const bssh_screen_model_t *model, int primary, int row, int col,
                           int columns, bssh_screen_cell_t *style) {
	char text[48];
	bssh_screen_cell_t cell;
	read_cell(model, primary, row, col, &cell);
	snprintf(text, sizeof text, "\x1b[%d;%dH", row + 1, col + 1);
	put_text(sink, text);
	if (!same_style(&cell, style)) {
		put_style(sink, &cell);
		*style = cell;
	}
	put_text(sink, col == columns - 1 ? "\x1b[P" : "\x1b[X");
}

int bssh_screen_model_row_continues(const bssh_screen_model_t *model, int row) {
	int rows = 0, columns = 0;
	if (!model) return 0;
	vterm_get_size(model->vt, &rows, &columns);
	if (row <= 0 || row >= rows) return 0;
	const VTermLineInfo *info = vterm_state_get_lineinfo(vterm_obtain_state(model->vt), row);
	return info && info->continuation;
}

/* The parts of a mark, as VTERM_SIZE_MARK_LOW lays them out. */
static int sized_scale(uint32_t sized) { return (int)(sized & 7); }
static int sized_row(uint32_t sized) { return (int)(sized >> 3 & 7); }
static int sized_width(uint32_t sized) { return (int)(sized >> 6 & 7); }
static int sized_column(uint32_t sized) { return (int)(sized >> 21 & 63); }
static int sized_filler(uint32_t sized) { return (int)(sized >> 27 & 1); }
/* What every cell of one block has the same: all but its place and filler. */
#define SIZED_SHAPE (~(7u << 3 | 63u << 21 | 1u << 27))

/* Whether the block this cell is of stands whole: one written over in part
 * is the ordinary text left of it, as the client draws it. */
static int sized_whole(const bssh_screen_model_t *model, int primary, int row, int col, uint32_t sized) {
	const int top = row - sized_row(sized), left = col - sized_column(sized);
	const int rows = sized_scale(sized), columns = rows * sized_width(sized);
	for (int r = 0; r < rows; ++r) {
		for (int c = 0; c < columns; ++c) {
			bssh_screen_cell_t cell;
			if (!read_cell(model, primary, top + r, left + c, &cell)) return 0;
			if ((cell.sized & SIZED_SHAPE) != (sized & SIZED_SHAPE) || sized_row(cell.sized) != r
			    || sized_column(cell.sized) != c)
				return 0;
		}
	}
	return 1;
}

/* A block said again as the OSC 66 that makes it. */
static void put_sized(sink_t *sink, const bssh_screen_model_t *model, int primary, int row, int col, uint32_t sized) {
	char text[64];
	snprintf(text, sizeof text, "\x1b]66;s=%d:w=%d:n=%u:d=%u:v=%u:h=%u;", sized_scale(sized), sized_width(sized),
	         (unsigned)(sized >> 9 & 15), (unsigned)(sized >> 13 & 15), (unsigned)(sized >> 17 & 3),
	         (unsigned)(sized >> 19 & 3));
	put_text(sink, text);
	for (int c = 0; c < sized_scale(sized) * sized_width(sized); ++c) {
		bssh_screen_cell_t cell;
		if (!read_cell(model, primary, row, col + c, &cell) || sized_filler(cell.sized)) break;
		for (int i = 0; i < BSSH_SCREEN_CELL_CHARS && cell.chars[i]; ++i) put_utf8(sink, cell.chars[i]);
	}
	put_text(sink, "\x1b\\");
}

/* One screen's cells, onto a clean slate the caller has made. */
static void put_screen(sink_t *sink, const bssh_screen_model_t *model, int primary, int rows, int columns) {
	char text[48];
	bssh_screen_cell_t style;
	memset(&style, 0, sizeof style);
	/*
	 * A row that continues the one above is drawn by writing on past the
	 * edge, as the program's text did: the terminal then marks the row
	 * itself, and it is that mark a copy joins by and a narrower window
	 * rewraps by. Placed with a cursor move, the row would be a line of
	 * its own at the client however it looked.
	 */
	int wrapping = 0; /* the last column was just written */
	for (int row = 0; row < rows; ++row) {
		const int continues = row_continues(model, primary, row);
		int stand_in_above = 0;
		if (continues && !wrapping) {
			wrapping = 1;
			stand_in_above = put_last_column(sink, model, primary, row - 1, columns, &style) == 2;
		}

		int at = continues && wrapping ? 0 : -1; /* where the cursor is in this row, if known */
		wrapping = 0;
		for (int col = 0; col < columns; ++col) {
			bssh_screen_cell_t cell;
			if (!read_cell(model, primary, row, col, &cell)) continue;
			if (cell.chars[0] == 0xFFFFFFFFu) continue; /* a wide glyph's far half */
			if (cell.sized && sized_whole(model, primary, row, col, cell.sized)) {
				/* Drawn from its first cell; the rest are that one's. */
				if (sized_row(cell.sized) == 0 && sized_column(cell.sized) == 0) {
					snprintf(text, sizeof text, "\x1b[%d;%dH", row + 1, col + 1);
					put_text(sink, text);
					if (!same_style(&cell, &style)) {
						put_style(sink, &cell);
						style = cell;
					}
					put_sized(sink, model, primary, row, col, cell.sized);
				}
				at = -1;
				continue;
			}
			const int wrap_here = continues && col == 0 && at == 0;
			/* Never written and nothing to show: the slate already says so. */
			if (!wrap_here && cell.chars[0] == 0 && cell.attrs == 0
			    && cell.bg.kind == BSSH_SCREEN_COLOR_DEFAULT && cell.fg.kind == BSSH_SCREEN_COLOR_DEFAULT)
				continue;
			if (at != col) {
				snprintf(text, sizeof text, "\x1b[%d;%dH", row + 1, col + 1);
				put_text(sink, text);
			}
			if (!same_style(&cell, &style)) {
				put_style(sink, &cell);
				style = cell;
			}
			if (cell.chars[0] == 0 && !wrap_here) {
				/* Erased in a colour: erased again, in the same pen. */
				put_text(sink, "\x1b[X");
				at = -1;
				continue;
			}
			/* The wrap needs a character; a space stands for one never written. */
			if (cell.chars[0] == 0) put_utf8(sink, ' ');
			for (int i = 0; i < BSSH_SCREEN_CELL_CHARS && cell.chars[i]; ++i) put_utf8(sink, cell.chars[i]);
			at = col + (cell.width > 0 ? cell.width : 1);
			if (wrap_here) {
				/* The wrap is made: what stood in for unwritten cells goes. */
				if (stand_in_above) erase_stand_in(sink, model, primary, row - 1, columns - 1, columns, &style);
				if (cell.chars[0] == 0) erase_stand_in(sink, model, primary, row, 0, columns, &style);
				if (stand_in_above || cell.chars[0] == 0) at = -1;
			}
			/* The last column leaves the cursor waiting to wrap; say where
			 * the next cell is rather than trust it, unless the next row
			 * is where it wraps to. */
			if (at >= columns) {
				at = -1;
				wrapping = 1;
			}
		}
	}
}

size_t bssh_screen_model_repaint(const bssh_screen_model_t *model, uint8_t *out, size_t capacity) {
	sink_t sink = { out, out ? capacity : 0, 0 };
	if (!model) return 0;
	char text[48];

	int rows = 0, columns = 0;
	vterm_get_size(model->vt, &rows, &columns);
	const VTermState *state_now = vterm_obtain_state(model->vt);

	/*
	 * The primary screen first, then into the alternate one when it is up,
	 * as the program went: leaving it then shows the shell as it was, at
	 * the place its cursor was saved, and not whatever the client had.
	 * Each onto a clean slate; an erased cell is an unwritten one at both
	 * ends, which is what most of a screen is. Nothing the client had set
	 * may bend the drawing: origin mode would move every placement, insert
	 * mode push cells along, and a wrap needs autowrap.
	 */
	/* The alternate screen's kitty stack, through mode 47, which switches
	 * and does no more; then each screen's own as it is drawn. */
	put_text(&sink, "\x1b[?47h");
	put_kitty_stack(&sink, model, 1);
	put_text(&sink, "\x1b[?47l");
	put_text(&sink, "\x1b[?1049l\x1b[?6l\x1b[4l\x1b[r\x1b[?7h\x1b[0m\x1b[H\x1b[2J");
	put_kitty_stack(&sink, model, 0);
	/* The title and the directory, as a program last said them. */
	if (model->title.set) {
		put_text(&sink, "\x1b]2;");
		put(&sink, model->title.kept, model->title.kept_length);
		put_text(&sink, "\x1b\\");
	}
	if (model->directory.set) {
		put_text(&sink, "\x1b]7;");
		put(&sink, model->directory.kept, model->directory.kept_length);
		put_text(&sink, "\x1b\\");
	}
	/* Mode 2027 before any cell, so a sequence drawn is one cell there too. */
	put_text(&sink, state_now->mode.grapheme_clusters ? "\x1b[?2027h" : "\x1b[?2027l");
	if (model->alternate) {
		put_screen(&sink, model, 1, rows, columns);
		snprintf(text, sizeof text, "\x1b[0m\x1b[%d;%dH", state_now->saved_primary.pos.row + 1,
		         state_now->saved_primary.pos.col + 1);
		put_text(&sink, text);
		put_text(&sink, "\x1b[?1049h\x1b[0m\x1b[H\x1b[2J");
	}
	put_screen(&sink, model, 0, rows, columns);

	/*
	 * The modes, each said both ways: the client fed this was somewhere
	 * else, so what it has set is no guide. These are the ones a key, a
	 * paste or a click is sent by, and the ones that move later output.
	 */
	VTermState *state = vterm_obtain_state(model->vt);
	put_text(&sink, state->mode.cursor ? "\x1b[?1h" : "\x1b[?1l");
	put_text(&sink, state->mode.keypad ? "\x1b=" : "\x1b>");
	put_text(&sink, state->mode.bracketpaste ? "\x1b[?2004h" : "\x1b[?2004l");
	put_text(&sink, state->mode.report_focus ? "\x1b[?1004h" : "\x1b[?1004l");
	put_text(&sink, "\x1b[?1000l\x1b[?1002l\x1b[?1003l\x1b[?1005l\x1b[?1006l\x1b[?1015l");
	if (state->mouse_flags & MOUSE_WANT_MOVE) put_text(&sink, "\x1b[?1003h");
	else if (state->mouse_flags & MOUSE_WANT_DRAG) put_text(&sink, "\x1b[?1002h");
	else if (state->mouse_flags & MOUSE_WANT_CLICK) put_text(&sink, "\x1b[?1000h");
	if (state->mouse_protocol == MOUSE_UTF8) put_text(&sink, "\x1b[?1005h");
	else if (state->mouse_protocol == MOUSE_SGR) put_text(&sink, "\x1b[?1006h");
	else if (state->mouse_protocol == MOUSE_RXVT) put_text(&sink, "\x1b[?1015h");
	put_text(&sink, state->mode.autowrap ? "\x1b[?7h" : "\x1b[?7l");
	put_text(&sink, state->mode.insert ? "\x1b[4h" : "\x1b[4l");
	put_text(&sink, state->mode.newline ? "\x1b[20h" : "\x1b[20l");
	put_text(&sink, state->mode.screen ? "\x1b[?5h" : "\x1b[?5l");
	snprintf(text, sizeof text, "\x1b[>4;%dm", model->modify_other_keys);
	put_text(&sink, text);

	/*
	 * The cursor DECSC saved on this screen, with its pen, for a DECRC
	 * after the client comes back: where a status line was drawn from,
	 * say. No region and no origin mode yet, so the place is absolute.
	 * A cursor style goes out only where a program set one, since any
	 * DECSCUSR the view is given replaces the one the preset chose; a
	 * client that had another from an earlier program keeps it.
	 */
	const int saved_style = !cursor_style_is_reset(state->saved.mode.cursor_shape, state->saved.mode.cursor_blink);
	const int style = !cursor_style_is_reset(state->mode.cursor_shape, state->mode.cursor_blink);
	snprintf(text, sizeof text, "\x1b[%d;%dH", state->saved.pos.row + 1, state->saved.pos.col + 1);
	put_text(&sink, text);
	put_pen(&sink, &state->saved.pen);
	put_text(&sink, state->saved.mode.cursor_visible ? "\x1b[?25h" : "\x1b[?25l");
	if (saved_style) put_cursor_style(&sink, state->saved.mode.cursor_shape, state->saved.mode.cursor_blink);
	put_text(&sink, "\x1b" "7");
	if (style || saved_style) put_cursor_style(&sink, state->mode.cursor_shape, state->mode.cursor_blink);

	/* The region and origin mode both send the cursor home, so before it. */
	const int top = state->scrollregion_top;
	const int bottom = SCROLLREGION_BOTTOM(state);
	if (top == 0 && bottom == rows) {
		put_text(&sink, "\x1b[r");
	} else {
		snprintf(text, sizeof text, "\x1b[%d;%dr", top + 1, bottom);
		put_text(&sink, text);
	}
	if (state->mode.origin) put_text(&sink, "\x1b[?6h");

	int row = 0, col = 0, visible = 1;
	bssh_screen_model_cursor(model, &row, &col, &visible);
	/* The colours and the cursors a program set, over whatever the client had. */
	bssh_program_colours_say(&model->colours, put_said, &sink);
	bssh_extra_cursors_say(&model->extra, put_said, &sink);
	put_text(&sink, model->scheme_reports ? "\x1b[?2031h" : "\x1b[?2031l");
	/* And the pen the program will write its next text with. */
	put_pen(&sink, &state->pen);
	/* Under origin mode a position is counted from the region's top. */
	snprintf(text, sizeof text, "\x1b[%d;%dH", (state->mode.origin ? row - top : row) + 1, col + 1);
	put_text(&sink, text);
	put_text(&sink, visible ? "\x1b[?25h" : "\x1b[?25l");
	return sink.length;
}
