#include "term/extra_cursors.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <vterm.h>

void bssh_extra_cursors_reset(bssh_extra_cursors_t *cursors) {
	const int rows = cursors->rows, columns = cursors->columns;
	free(cursors->shape);
	memset(cursors, 0, sizeof *cursors);
	cursors->rows = rows;
	cursors->columns = columns;
}

int bssh_extra_cursors_clear(bssh_extra_cursors_t *cursors) {
	const int had = cursors->count;
	free(cursors->shape);
	cursors->shape = NULL;
	cursors->count = 0;
	return had > 0;
}

void bssh_extra_cursors_resize(bssh_extra_cursors_t *cursors, int rows, int columns) {
	if (rows == cursors->rows && columns == cursors->columns) return;
	uint8_t *shape = NULL;
	int count = 0;
	if (cursors->shape && rows > 0 && columns > 0) shape = calloc((size_t)rows, (size_t)columns);
	for (int row = 0; shape && row < rows && row < cursors->rows; ++row) {
		for (int column = 0; column < columns && column < cursors->columns; ++column) {
			const uint8_t was = cursors->shape[(size_t)row * (size_t)cursors->columns + (size_t)column];
			shape[(size_t)row * (size_t)columns + (size_t)column] = was;
			if (was) ++count;
		}
	}
	free(cursors->shape);
	cursors->shape = shape;
	cursors->rows = rows;
	cursors->columns = columns;
	cursors->count = count;
}

int bssh_extra_cursor_at(const bssh_extra_cursors_t *cursors, int row, int column) {
	if (!cursors->shape || row < 0 || column < 0 || row >= cursors->rows || column >= cursors->columns)
		return BSSH_EXTRA_CURSOR_NONE;
	return cursors->shape[(size_t)row * (size_t)cursors->columns + (size_t)column];
}

/* One cell, counted from 0; off the screen is nothing. */
static int put(bssh_extra_cursors_t *cursors, long row, long column, int shape) {
	if (row < 0 || column < 0 || row >= cursors->rows || column >= cursors->columns) return 0;
	if (!cursors->shape) {
		if (shape == BSSH_EXTRA_CURSOR_NONE) return 0;
		cursors->shape = calloc((size_t)cursors->rows, (size_t)cursors->columns);
		if (!cursors->shape) return 0;
	}
	uint8_t *cell = &cursors->shape[(size_t)row * (size_t)cursors->columns + (size_t)column];
	if (*cell == shape) return 0;
	cursors->count += (shape != 0) - (*cell != 0);
	*cell = (uint8_t)shape;
	return 1;
}

static int put_rectangle(bssh_extra_cursors_t *cursors, long top, long left, long bottom, long right, int shape) {
	int changed = 0;
	if (top < 0) top = 0;
	if (left < 0) left = 0;
	if (bottom >= cursors->rows) bottom = cursors->rows - 1;
	if (right >= cursors->columns) right = cursors->columns - 1;
	for (long row = top; row <= bottom; ++row)
		for (long column = left; column <= right; ++column) changed |= put(cursors, row, column, shape);
	return changed;
}

/* The parameters after args[at] in its group, up to the next ';'. */
static int group_end(const long args[], int count, int at) {
	while (at < count && CSI_ARG_HAS_MORE(args[at])) ++at;
	return at < count ? at + 1 : count;
}

static void say(bssh_cursor_sink_fn sink, void *user, const char *text) {
	sink(user, text, strlen(text));
}

static void say_colour(const bssh_extra_colour_t *colour, int which, char between, bssh_cursor_sink_fn sink,
                       void *user) {
	char text[48];
	if (colour->space == BSSH_EXTRA_COLOUR_RGB)
		snprintf(text, sizeof text, "%d%c2:%d:%d:%d", which, between, colour->value[0], colour->value[1],
		         colour->value[2]);
	else if (colour->space == BSSH_EXTRA_COLOUR_INDEXED)
		snprintf(text, sizeof text, "%d%c5:%d", which, between, colour->value[0]);
	else
		snprintf(text, sizeof text, "%d%c%d", which, between, colour->space);
	say(sink, user, text);
}

/* Each run of one shape along a row, as a rectangle of one row, whatever
 * `begin` makes of it before and `end` after. */
static void say_runs(const bssh_extra_cursors_t *cursors, const char *begin, char between, const char *end,
                     bssh_cursor_sink_fn sink, void *user) {
	char text[96];
	if (!cursors->count) return;
	for (int row = 0; row < cursors->rows; ++row) {
		for (int column = 0; column < cursors->columns;) {
			const int shape = bssh_extra_cursor_at(cursors, row, column);
			int last = column;
			while (last + 1 < cursors->columns && bssh_extra_cursor_at(cursors, row, last + 1) == shape) ++last;
			if (shape && last == column)
				snprintf(text, sizeof text, "%s%d%c2:%d:%d%s", begin, shape, between, row + 1, column + 1, end);
			else if (shape)
				snprintf(text, sizeof text, "%s%d%c4:%d:%d:%d:%d%s", begin, shape, between, row + 1, column + 1,
				         row + 1, last + 1, end);
			if (shape) say(sink, user, text);
			column = last + 1;
		}
	}
}

int bssh_extra_cursors_csi(bssh_extra_cursors_t *cursors, const long args[], int count, int main_row,
                           int main_column, bssh_cursor_sink_fn reply, void *user) {
	const long what = count > 0 && !CSI_ARG_IS_MISSING(args[0]) ? CSI_ARG(args[0]) : -1;
	if (what == -1) {
		if (count <= 1 && reply) say(reply, user, "\x1b[>1;2;3;29;30;40;100;101 q");
		return 0;
	}
	if (what == 100) {
		if (!reply) return 0;
		say(reply, user, "\x1b[>100");
		say_runs(cursors, ";", ':', "", reply, user);
		say(reply, user, " q");
		return 0;
	}
	if (what == 101) {
		if (!reply) return 0;
		say(reply, user, "\x1b[>101;");
		say_colour(&cursors->text, 30, ':', reply, user);
		say(reply, user, ";");
		say_colour(&cursors->cursor, 40, ':', reply, user);
		say(reply, user, " q");
		return 0;
	}

	/* args[0] is the shape, a group of its own. */
	int at = group_end(args, count, 0);
	if (what == 30 || what == 40) {
		bssh_extra_colour_t colour = { 0, { 0, 0, 0 } };
		const int end = group_end(args, count, at);
		const long space = at < end ? CSI_ARG_OR(args[at], 0) : 0;
		const int wanted = space == 2 ? 3 : space == 5 ? 1 : 0;
		if (space != 0 && space != 1 && space != 2 && space != 5) return 0;
		if (end - at - 1 < wanted) return 0;
		colour.space = (uint8_t)space;
		for (int i = 0; i < wanted; ++i) {
			const long value = CSI_ARG_OR(args[at + 1 + i], 0);
			if (value > 255) return 0;
			colour.value[i] = (uint8_t)value;
		}
		bssh_extra_colour_t *mine = what == 30 ? &cursors->text : &cursors->cursor;
		if (memcmp(mine, &colour, sizeof colour) == 0) return 0;
		*mine = colour;
		return cursors->count > 0;
	}

	if (what != BSSH_EXTRA_CURSOR_NONE && what != BSSH_EXTRA_CURSOR_BLOCK && what != BSSH_EXTRA_CURSOR_BEAM
	    && what != BSSH_EXTRA_CURSOR_UNDERLINE && what != BSSH_EXTRA_CURSOR_AS_MAIN)
		return 0;

	int changed = 0;
	while (at < count) {
		const int end = group_end(args, count, at);
		const long type = CSI_ARG_OR(args[at], -1);
		const long *place = args + at + 1;
		const int places = end - at - 1;
		/* Counted from 1; a number left out is off the screen. */
		if (type == 0) {
			changed |= put(cursors, main_row, main_column, (int)what);
		} else if (type == 2) {
			for (int i = 0; i + 1 < places; i += 2)
				changed |= put(cursors, CSI_ARG_OR(place[i], 0) - 1, CSI_ARG_OR(place[i + 1], 0) - 1, (int)what);
		} else if (type == 4 && places == 0) {
			changed |= put_rectangle(cursors, 0, 0, cursors->rows - 1, cursors->columns - 1, (int)what);
		} else if (type == 4) {
			for (int i = 0; i + 3 < places; i += 4)
				changed |= put_rectangle(cursors, CSI_ARG_OR(place[i], 1) - 1, CSI_ARG_OR(place[i + 1], 1) - 1,
				                         CSI_ARG_OR(place[i + 2], 0) - 1, CSI_ARG_OR(place[i + 3], 0) - 1,
				                         (int)what);
		}
		at = end;
	}
	if (cursors->count == 0) bssh_extra_cursors_clear(cursors);
	return changed;
}

void bssh_extra_cursors_say(const bssh_extra_cursors_t *cursors, bssh_cursor_sink_fn sink, void *user) {
	say(sink, user, "\x1b[>0;4 q\x1b[>");
	say_colour(&cursors->text, 30, ';', sink, user);
	say(sink, user, " q\x1b[>");
	say_colour(&cursors->cursor, 40, ';', sink, user);
	say(sink, user, " q");
	say_runs(cursors, "\x1b[>", ';', " q", sink, user);
}
