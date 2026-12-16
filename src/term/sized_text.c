#include "term/sized_text.h"

#include <string.h>

/* One key's value where it is a number the key may have, else `unset`. */
static int value_of(const char *metadata, size_t length, char key, int most, int unset) {
	int found = unset;
	size_t at = 0;
	while (at < length) {
		size_t end = at;
		while (end < length && metadata[end] != ':') ++end;
		if (end - at >= 3 && end - at <= 4 && metadata[at] == key && metadata[at + 1] == '=') {
			int value = 0;
			size_t digit = at + 2;
			for (; digit < end && metadata[digit] >= '0' && metadata[digit] <= '9'; ++digit)
				value = value * 10 + (metadata[digit] - '0');
			if (digit == end && value <= most) found = value;
		}
		at = end + 1;
	}
	return found;
}

int bssh_sized_text_write(VTermState *state, const char *payload, size_t length, VTermSizedRun *run) {
	const char *split = memchr(payload, ';', length);
	if (!split) return 0;
	const size_t metadata = (size_t)(split - payload);

	VTermTextSize size;
	size.scale = value_of(payload, metadata, 's', 7, 1);
	size.width = value_of(payload, metadata, 'w', 7, 0);
	size.num = value_of(payload, metadata, 'n', 15, 0);
	size.den = value_of(payload, metadata, 'd', 15, 0);
	size.valign = value_of(payload, metadata, 'v', 2, 0);
	size.halign = value_of(payload, metadata, 'h', 2, 0);
	if (size.scale < 1) size.scale = 1;

	/* Text only: what could move the cursor or start a sequence is dropped. */
	char text[BSSH_MAX_SIZED_TEXT_BYTES];
	size_t used = 0;
	for (const char *at = split + 1; at < payload + length && used < sizeof text; ++at) {
		const unsigned char byte = (unsigned char)*at;
		if (byte >= 0x20 && byte != 0x7f) text[used++] = *at;
	}
	if (used == 0) return 1;

	const int fraction = size.num > 0 && size.num < size.den;
	if (size.scale > 1 || fraction) {
		vterm_state_write_sized(state, text, used, &size, run);
		return 1;
	}

	/*
	 * The ordinary size: ordinary cells, which every other part of a
	 * terminal knows. With w= taking exactly that many -- the program
	 * saying how wide its text is, so an emoji or a cluster the two sides
	 * count differently does not shift the line.
	 */
	VTermPos before, after;
	vterm_state_get_cursorpos(state, &before);
	vterm_state_write_text(state, text, used);
	if (size.width > 0) {
		vterm_state_get_cursorpos(state, &after);
		const int taken = after.row == before.row ? after.col - before.col : size.width;
		if (taken < size.width) vterm_state_write_text(state, "       ", (size_t)(size.width - taken));
	}
	return 1;
}
