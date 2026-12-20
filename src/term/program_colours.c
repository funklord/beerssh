#include "term/program_colours.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* X's names, the ones programs use: the basics, the greys' two, and the
 * rest of what terminal themes are written with. Lower case. */
static const struct {
	const char *name;
	uint32_t rgb;
} names[] = {
	{ "black", 0x000000 },     { "white", 0xffffff },       { "red", 0xff0000 },
	{ "green", 0x00ff00 },     { "blue", 0x0000ff },        { "yellow", 0xffff00 },
	{ "cyan", 0x00ffff },      { "magenta", 0xff00ff },     { "gray", 0xbebebe },
	{ "grey", 0xbebebe },      { "darkgray", 0xa9a9a9 },    { "darkgrey", 0xa9a9a9 },
	{ "dimgray", 0x696969 },   { "dimgrey", 0x696969 },     { "lightgray", 0xd3d3d3 },
	{ "lightgrey", 0xd3d3d3 }, { "slategray", 0x708090 },   { "slategrey", 0x708090 },
	{ "orange", 0xffa500 },    { "darkorange", 0xff8c00 },  { "brown", 0xa52a2a },
	{ "pink", 0xffc0cb },      { "hotpink", 0xff69b4 },     { "purple", 0xa020f0 },
	{ "violet", 0xee82ee },    { "indigo", 0x4b0082 },      { "navy", 0x000080 },
	{ "maroon", 0xb03060 },    { "olive", 0x808000 },       { "teal", 0x008080 },
	{ "gold", 0xffd700 },      { "silver", 0xc0c0c0 },      { "beige", 0xf5f5dc },
	{ "ivory", 0xfffff0 },     { "khaki", 0xf0e68c },       { "salmon", 0xfa8072 },
	{ "coral", 0xff7f50 },     { "tomato", 0xff6347 },      { "orchid", 0xda70d6 },
	{ "plum", 0xdda0dd },      { "turquoise", 0x40e0d0 },   { "skyblue", 0x87ceeb },
	{ "steelblue", 0x4682b4 }, { "royalblue", 0x4169e1 },   { "darkblue", 0x00008b },
	{ "darkgreen", 0x006400 }, { "darkred", 0x8b0000 },     { "darkcyan", 0x008b8b },
	{ "darkmagenta", 0x8b008b }, { "lightblue", 0xadd8e6 }, { "lightgreen", 0x90ee90 },
	{ "lightyellow", 0xffffe0 }, { "lightcyan", 0xe0ffff }, { "firebrick", 0xb22222 },
	{ "wheat", 0xf5deb3 },     { "tan", 0xd2b48c },         { "chocolate", 0xd2691e },
	{ "crimson", 0xdc143c },   { "lavender", 0xe6e6fa },    { "linen", 0xfaf0e6 },
	{ "snow", 0xfffafa },      { "aquamarine", 0x7fffd4 },  { "chartreuse", 0x7fff00 },
};

/* kitty's names for OSC 21, beside the numbers. */
static const struct {
	const char *name;
	int which;
} keys[] = {
	{ "foreground", BSSH_COLOUR_FOREGROUND },
	{ "background", BSSH_COLOUR_BACKGROUND },
	{ "cursor", BSSH_COLOUR_CURSOR },
	{ "cursor_text", BSSH_COLOUR_CURSOR_TEXT },
	{ "selection_background", BSSH_COLOUR_SELECTION_BACKGROUND },
	{ "selection_foreground", BSSH_COLOUR_SELECTION_FOREGROUND },
};

static int hex_digit(char c) {
	if (c >= '0' && c <= '9') return c - '0';
	if (c >= 'a' && c <= 'f') return c - 'a' + 10;
	if (c >= 'A' && c <= 'F') return c - 'A' + 10;
	return -1;
}

static char lower(char c) {
	return c >= 'A' && c <= 'Z' ? (char)(c - 'A' + 'a') : c;
}

static void trim(const char **text, size_t *length) {
	while (*length > 0 && (**text == ' ' || **text == '\t')) {
		++*text;
		--*length;
	}
	while (*length > 0 && ((*text)[*length - 1] == ' ' || (*text)[*length - 1] == '\t')) --*length;
}

static int starts(const char *text, size_t length, const char *with) {
	const size_t wanted = strlen(with);
	if (length < wanted) return 0;
	for (size_t i = 0; i < wanted; ++i)
		if (lower(text[i]) != with[i]) return 0;
	return 1;
}

int bssh_parse_colour(const char *text, size_t length, uint32_t *rgb) {
	trim(&text, &length);
	/* kitty's opacity after it, which no colour here has a use for. */
	const char *at = memchr(text, '@', length);
	if (at) length = (size_t)(at - text);
	if (length == 0) return 0;

	if (text[0] == '#') {
		/* The most significant bits of each, not a share of the whole. */
		const size_t digits = (length - 1) / 3;
		if ((length - 1) % 3 != 0 || digits < 1 || digits > 4) return 0;
		uint32_t out = 0;
		for (size_t part = 0; part < 3; ++part) {
			unsigned value = 0;
			for (size_t i = 0; i < digits; ++i) {
				const int digit = hex_digit(text[1 + part * digits + i]);
				if (digit < 0) return 0;
				value = value << 4 | (unsigned)digit;
			}
			value = digits == 1 ? value << 4 : value >> (4 * (digits - 2));
			out = out << 8 | (value & 0xff);
		}
		*rgb = out;
		return 1;
	}

	const int scaled = starts(text, length, "rgb:");
	const int decimal = starts(text, length, "rgbi:");
	if (scaled || decimal) {
		text += scaled ? 4 : 5;
		length -= scaled ? 4 : 5;
		uint32_t out = 0;
		for (int part = 0; part < 3; ++part) {
			const char *slash = part < 2 ? memchr(text, '/', length) : text + length;
			if (!slash) return 0;
			const size_t size = (size_t)(slash - text);
			unsigned byte = 0;
			if (scaled) {
				if (size < 1 || size > 4) return 0;
				unsigned value = 0;
				for (size_t i = 0; i < size; ++i) {
					const int digit = hex_digit(text[i]);
					if (digit < 0) return 0;
					value = value << 4 | (unsigned)digit;
				}
				const unsigned most = (1u << (4 * size)) - 1;
				byte = (value * 255 + most / 2) / most;
			} else {
				char copy[24];
				if (size < 1 || size >= sizeof copy) return 0;
				memcpy(copy, text, size);
				copy[size] = 0;
				for (size_t i = 0; i < size; ++i)
					if (!strchr("0123456789.+-eE", copy[i])) return 0;
				char *end = NULL;
				const double value = strtod(copy, &end);
				if (end != copy + size) return 0;
				byte = !(value > 0) ? 0 : value >= 1 ? 255 : (unsigned)(value * 255 + 0.5);
			}
			out = out << 8 | byte;
			if (part < 2) {
				length -= size + 1;
				text = slash + 1;
			}
		}
		*rgb = out;
		return 1;
	}

	/* "Dark Orange" and "darkorange" are one, as they are to X. */
	char name[24];
	size_t used = 0;
	for (size_t i = 0; i < length; ++i) {
		if (text[i] == ' ') continue;
		if (used + 1 >= sizeof name) return 0;
		name[used++] = lower(text[i]);
	}
	name[used] = 0;
	for (size_t i = 0; i < sizeof names / sizeof *names; ++i) {
		if (strcmp(names[i].name, name) != 0) continue;
		*rgb = names[i].rgb;
		return 1;
	}
	return 0;
}

void bssh_program_colours_reset(bssh_program_colours_t *colours) {
	memset(colours, 0, sizeof *colours);
}

static int put(bssh_program_colours_t *colours, int which, bssh_colour_state_t state, uint32_t rgb) {
	bssh_program_colour_t *now = &colours->now[which];
	if (now->state == state && now->rgb == rgb) return 0;
	now->state = (uint8_t)state;
	now->rgb = rgb;
	return 1;
}

static int put_back(bssh_program_colours_t *colours, int which) {
	return put(colours, which, BSSH_COLOUR_DEFAULT, 0);
}

/* A number from 0 to 255, or -1. */
static int palette_index(const char *text, size_t length) {
	trim(&text, &length);
	if (length < 1 || length > 3) return -1;
	int value = 0;
	for (size_t i = 0; i < length; ++i) {
		if (text[i] < '0' || text[i] > '9') return -1;
		value = value * 10 + (text[i] - '0');
	}
	return value > 255 ? -1 : value;
}

/* The next field up to `between`; 0 when there is no more. */
static int next_field(const char **rest, const char *end, char between, const char **field, size_t *length) {
	if (!*rest) return 0;
	const char *stop = memchr(*rest, between, (size_t)(end - *rest));
	*field = *rest;
	*length = (size_t)((stop ? stop : end) - *rest);
	*rest = stop ? stop + 1 : NULL;
	return 1;
}

static int is_question(const char *text, size_t length) {
	trim(&text, &length);
	return length == 1 && *text == '?';
}

/* OSC 10 and on: each further colour is for the next number. */
static int numbered(int command) {
	switch (command) {
	case 10: return BSSH_COLOUR_FOREGROUND;
	case 11: return BSSH_COLOUR_BACKGROUND;
	case 12: return BSSH_COLOUR_CURSOR;
	case 17: return BSSH_COLOUR_SELECTION_BACKGROUND;
	case 19: return BSSH_COLOUR_SELECTION_FOREGROUND;
	default: return -1;
	}
}

int bssh_program_colours_takes(int command) {
	return command == 4 || command == 104 || command == 21 || command == 30001 || command == 30101
	       || numbered(command) >= 0 || (command > 100 && numbered(command - 100) >= 0);
}

int bssh_program_colours_osc(bssh_program_colours_t *colours, int command, const char *payload, size_t length,
                             bssh_colour_question_fn question, void *user) {
	const char *rest = payload;
	const char *const end = payload + length;
	const char *field = NULL;
	size_t size = 0;
	int changed = 0;

	if (command == 30001) return bssh_program_colours_push(colours, 0);
	if (command == 30101) return bssh_program_colours_pop(colours, 0);

	if (command == 4) {
		while (next_field(&rest, end, ';', &field, &size)) {
			const int which = palette_index(field, size);
			if (!next_field(&rest, end, ';', &field, &size)) break;
			if (which < 0) continue;
			uint32_t rgb = 0;
			if (is_question(field, size)) {
				if (question) question(user, command, which, NULL, 0);
			} else if (bssh_parse_colour(field, size, &rgb)) {
				changed |= put(colours, which, BSSH_COLOUR_SET, rgb);
			}
		}
		return changed;
	}

	if (command == 104) {
		int any = 0;
		while (length > 0 && next_field(&rest, end, ';', &field, &size)) {
			const int which = palette_index(field, size);
			any = 1;
			if (which >= 0) changed |= put_back(colours, which);
		}
		for (int i = 0; !any && i < 256; ++i) changed |= put_back(colours, i);
		return changed;
	}

	if (command == 21) {
		while (length > 0 && next_field(&rest, end, ';', &field, &size)) {
			const char *equals = memchr(field, '=', size);
			const char *key = field;
			size_t key_length = equals ? (size_t)(equals - field) : size;
			trim(&key, &key_length);
			int which = palette_index(key, key_length);
			for (size_t i = 0; which < 0 && i < sizeof keys / sizeof *keys; ++i)
				if (strlen(keys[i].name) == key_length && memcmp(keys[i].name, key, key_length) == 0)
					which = keys[i].which;

			const char *value = equals ? equals + 1 : NULL;
			size_t value_length = equals ? (size_t)(field + size - value) : 0;
			if (equals) trim(&value, &value_length);
			uint32_t rgb = 0;
			if (equals && is_question(value, value_length)) {
				if (question && key_length) question(user, command, which, key, key_length);
			} else if (which < 0) {
				continue;
			} else if (!equals) {
				changed |= put_back(colours, which);
			} else if (value_length == 0) {
				/* The palette, the text and the background are never left
				 * to be worked out: there is nothing to work them out from. */
				if (which > BSSH_COLOUR_BACKGROUND) changed |= put(colours, which, BSSH_COLOUR_DYNAMIC, 0);
			} else if (bssh_parse_colour(value, value_length, &rgb)) {
				changed |= put(colours, which, BSSH_COLOUR_SET, rgb);
			}
		}
		return changed;
	}

	if (command > 100) {
		const int which = numbered(command - 100);
		return which >= 0 ? put_back(colours, which) : 0;
	}

	for (int at = command; at <= 19 && next_field(&rest, end, ';', &field, &size); ++at) {
		const int which = numbered(at);
		uint32_t rgb = 0;
		if (which < 0) continue;
		if (is_question(field, size)) {
			if (question) question(user, at, which, NULL, 0);
		} else if (bssh_parse_colour(field, size, &rgb)) {
			changed |= put(colours, which, BSSH_COLOUR_SET, rgb);
		}
	}
	return changed;
}

int bssh_program_colours_push(bssh_program_colours_t *colours, int slot) {
	if (slot < 0 || slot > BSSH_COLOUR_STACK) return 0;
	if (slot == 0) {
		/* Full, the oldest goes, so the pop that matches this push finds it. */
		if (colours->depth == BSSH_COLOUR_STACK) {
			memmove(colours->saved[0], colours->saved[1], (BSSH_COLOUR_STACK - 1) * sizeof colours->saved[0]);
			--colours->depth;
		}
		slot = ++colours->depth;
	}
	memcpy(colours->saved[slot - 1], colours->now, sizeof colours->now);
	return 0;
}

int bssh_program_colours_pop(bssh_program_colours_t *colours, int slot) {
	if (slot < 0 || slot > BSSH_COLOUR_STACK) return 0;
	if (slot == 0) {
		if (colours->depth == 0) return 0;
		slot = colours->depth--;
	}
	int changed = 0;
	for (int i = 0; i < BSSH_COLOUR_COUNT; ++i) {
		const bssh_program_colour_t was = colours->saved[slot - 1][i];
		changed |= put(colours, i, (bssh_colour_state_t)was.state, was.rgb);
	}
	return changed;
}

static void say_table(const bssh_program_colour_t *table, bssh_colour_sink_fn sink, void *user) {
	char text[64];
	for (int i = 0; i < BSSH_COLOUR_COUNT; ++i) {
		if (table[i].state == BSSH_COLOUR_DEFAULT) continue;
		char key[24];
		if (i < 256) snprintf(key, sizeof key, "%d", i);
		else snprintf(key, sizeof key, "%s", keys[i - 256].name);
		const int set = table[i].state == BSSH_COLOUR_SET;
		const int length = set ? snprintf(text, sizeof text, "\x1b]21;%s=#%06x\x1b\\", key, (unsigned)table[i].rgb)
		                       : snprintf(text, sizeof text, "\x1b]21;%s=\x1b\\", key);
		sink(user, text, (size_t)length);
	}
}

static void say_none(bssh_colour_sink_fn sink, void *user) {
	static const char none[] = "\x1b]104\x1b\\\x1b]21;foreground;background;cursor;cursor_text;"
	                           "selection_background;selection_foreground\x1b\\";
	sink(user, none, sizeof none - 1);
}

void bssh_program_colours_say(const bssh_program_colours_t *colours, bssh_colour_sink_fn sink, void *user) {
	/* A pop with nothing pushed does nothing, so this empties any stack. */
	for (int i = 0; i < BSSH_COLOUR_STACK; ++i) sink(user, "\x1b]30101\x1b\\", 9);
	for (int i = 0; i < colours->depth; ++i) {
		say_none(sink, user);
		say_table(colours->saved[i], sink, user);
		sink(user, "\x1b]30001\x1b\\", 9);
	}
	say_none(sink, user);
	say_table(colours->now, sink, user);
}
