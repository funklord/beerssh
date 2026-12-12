#ifndef BSSH_GRAPHEME_H
#define BSSH_GRAPHEME_H

#include <QDataStream>
#include <QString>

/*
 * A character and the marks that follow it, in one cell (sec 9.3).
 *
 * libvterm keeps a base character and up to five combining ones per cell:
 * an accent typed as e U+0301, the emoji selector U+FE0F, a keycap's
 * U+20E3, a zero-width joiner. A cell here has one char32_t, and the marks
 * were dropped. Rather than widen every cell for the few that have them,
 * a cell's ch may be past Unicode's last code point, U+10FFFF, naming the
 * whole sequence in a table this process keeps. Scrollback, rewrapping
 * and copying cells carry it unchanged; what turns a cell into text asks
 * here. The same sequence is one value, so the table grows with the
 * distinct sequences seen, and stops at 65536 of them, past which a cell
 * keeps its base character only, as before.
 */

/* The cell value for these characters: the first alone, or a sequence's. */
char32_t bssh_grapheme_intern(const char32_t *chars, int count);

bool bssh_grapheme_is_sequence(char32_t ch);

/* The base character, which decides the font and the word a cell is in. */
char32_t bssh_grapheme_base(char32_t ch);

/* Everything the cell holds, as text, and as code points into `out`
 * (at most `capacity`; the number written is returned). */
QString bssh_grapheme_text(char32_t ch);
int bssh_grapheme_chars(char32_t ch, char32_t *out, int capacity);

/* Whether the sequence carries this code point after its base. */
bool bssh_grapheme_has_mark(char32_t ch, char32_t mark);

/*
 * A cell's character across processes, where the table's numbers mean
 * nothing: a plain code point as itself, a sequence as its length with
 * the top bit set and then its code points. Read back, it is interned
 * in this process's table.
 */
void bssh_grapheme_write(QDataStream &out, char32_t ch);
char32_t bssh_grapheme_read(QDataStream &in);

#endif /* BSSH_GRAPHEME_H */
