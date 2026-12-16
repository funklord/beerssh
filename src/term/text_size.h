#ifndef BSSH_TEXT_SIZE_H
#define BSSH_TEXT_SIZE_H

#include <QHash>
#include <QPair>
#include <QString>

#include "term/grapheme.h"
#include "term/screen.h"

/*
 * Text at a size of its own (kitty's OSC 66, sec 7.0f): a block of
 * scale * width by scale cells holding one piece of text.
 *
 * Every cell of a block says which cell of which shape it is, in two
 * marks libvterm keeps after the cell's characters (vterm-patch/0037) and
 * a cell here keeps in its ch (term/grapheme.h). So nothing that moves
 * cells has to know, and a block is whole exactly where its cells still
 * stand as they were written: one overwritten, or cut by a narrower
 * window, is drawn as the ordinary text it holds.
 */
struct bssh_text_size_t {
	int scale = 1;   /* rows the block is tall */
	int width = 1;   /* columns the text takes at the ordinary size */
	int num = 0;     /* the fraction of the block it is drawn at, or 0 */
	int den = 0;
	int valign = 0;  /* with a fraction: 0 top, 1 bottom, 2 centred */
	int halign = 0;  /* with a fraction: 0 left, 1 right, 2 centred */
	int row = 0;     /* which of the block's cells this one is */
	int col = 0;
	bool filler = false;  /* it holds none of the text */

	int cols() const { return scale * width; }

	/* The same block's shape, wherever in the block the two cells are. */
	bool same_shape(const bssh_text_size_t &other) const {
		return scale == other.scale && width == other.width && num == other.num && den == other.den
		       && valign == other.valign && halign == other.halign;
	}
};

/* Whether a cell's ch is part of a block, and which part. */
bool bssh_text_size_of(char32_t ch, bssh_text_size_t *out);

/* The ch without its marks: the characters as an ordinary cell has them. */
char32_t bssh_text_size_plain(char32_t ch);

/*
 * Whether the block a cell belongs to stands whole, and its text. `cell`
 * is asked for (row, column) and answers any place outside with a blank.
 * One look per block, however many of its cells ask.
 */
template <typename row_t>
class bssh_text_blocks {
public:
	/* The block's text into `out`, where every cell of it is in place. */
	template <typename cell_at_t>
	bool whole(row_t row, int col, const bssh_text_size_t &size, const cell_at_t &cell, QString *out) {
		const QPair<row_t, int> origin(row - size.row, col - size.col);
		const auto seen = m_seen.constFind(origin);
		if (seen != m_seen.constEnd() && seen->size.same_shape(size)) {
			*out = seen->text;
			return seen->whole;
		}

		block_t block;
		block.size = size;
		for (int r = 0; r < size.scale && block.whole; ++r) {
			for (int c = 0; c < size.cols(); ++c) {
				const char32_t ch = cell(origin.first + r, origin.second + c).ch;
				bssh_text_size_t there;
				if (!bssh_text_size_of(ch, &there) || there.row != r || there.col != c || !there.same_shape(size)) {
					block.whole = false;
					break;
				}
				if (!there.filler) block.text += bssh_grapheme_text(ch);
			}
		}
		m_seen.insert(origin, block);
		*out = block.text;
		return block.whole;
	}

private:
	struct block_t {
		bssh_text_size_t size;
		QString text;
		bool whole = true;
	};
	QHash<QPair<row_t, int>, block_t> m_seen;
};

#endif /* BSSH_TEXT_SIZE_H */
