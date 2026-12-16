#include "term/text_size.h"

namespace {

/* libvterm's VTERM_SIZE_MARK_* (vterm-patch/0037), which this file, knowing
 * no libvterm, has again; emulator_test reads what the one wrote by the other. */
const char32_t BSSH_SIZE_MARK_LOW = 0x100000;
const char32_t BSSH_SIZE_MARK_HIGH = 0x104000;
const int BSSH_SIZE_MARK_BITS = 14;
const int BSSH_SIZE_CHARS = 12;  /* as many as a sequence has */

/* The characters of a cell that is part of a block, its marks not counted;
 * 0 where it is none. */
int split(char32_t ch, char32_t *chars, quint32 *bits) {
	if (!bssh_grapheme_is_sequence(ch)) return 0;
	const int count = bssh_grapheme_chars(ch, chars, BSSH_SIZE_CHARS);
	if (count < 3) return 0;
	const quint32 low = quint32(chars[count - 2]) - BSSH_SIZE_MARK_LOW;
	const quint32 high = quint32(chars[count - 1]) - BSSH_SIZE_MARK_HIGH;
	const quint32 room = 1u << BSSH_SIZE_MARK_BITS;
	if (low >= room || high >= room) return 0;
	*bits = low | (high << BSSH_SIZE_MARK_BITS);
	return count - 2;
}

}  // namespace

bool bssh_text_size_of(char32_t ch, bssh_text_size_t *out) {
	char32_t chars[BSSH_SIZE_CHARS];
	quint32 bits = 0;
	if (split(ch, chars, &bits) == 0) return false;

	bssh_text_size_t size;
	size.scale = bits & 7;
	size.row = (bits >> 3) & 7;
	size.width = (bits >> 6) & 7;
	size.num = (bits >> 9) & 15;
	size.den = (bits >> 13) & 15;
	size.valign = (bits >> 17) & 3;
	size.halign = (bits >> 19) & 3;
	size.col = (bits >> 21) & 63;
	size.filler = (bits >> 27) & 1;
	/* Read from a file or another process, these can say anything. */
	if (size.scale < 1 || size.width < 1 || size.row >= size.scale || size.col >= size.cols()) return false;
	if (size.num < 1 || size.num >= size.den) size.num = size.den = 0;
	if (out) *out = size;
	return true;
}

char32_t bssh_text_size_plain(char32_t ch) {
	char32_t chars[BSSH_SIZE_CHARS];
	quint32 bits = 0;
	const int count = split(ch, chars, &bits);
	return count > 0 ? bssh_grapheme_intern(chars, count) : ch;
}
