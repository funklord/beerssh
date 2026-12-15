#include "term/bidi.h"

#include <QChar>

#include <algorithm>

namespace {

enum kind_t { LEFT, RIGHT, NUMBER, NEUTRAL };

kind_t kind_of(char32_t ch) {
	switch (QChar::direction(ch)) {
	case QChar::DirR:
	case QChar::DirAL:
		return RIGHT;
	case QChar::DirL:
		return LEFT;
	case QChar::DirEN:
	case QChar::DirAN:
		return NUMBER;
	default:
		return NEUTRAL;
	}
}

/* One glyph: its first column and how many it takes. */
struct unit_t {
	int column;
	int width;
	kind_t kind;
	int level;
	bool has_mirror;
	bool white;
	char32_t ch;
	/* For a number: the direction it counts as, from the strong letter before it (W7). */
	kind_t acts_as;
};

/* A level for text of this direction in a paragraph at `base` (I1, I2). */
int level_for(kind_t direction, int base) {
	if (direction == RIGHT) return base == 0 ? 1 : 1;
	return base == 0 ? 0 : 2;
}

}  // namespace

QList<int> bssh_bidi_visual_order(const QList<bssh_cell_t> &line, QList<bool> *mirrored,
                                  bssh_bidi_paragraph_t paragraph) {
	if (mirrored) mirrored->clear();
	QList<unit_t> units;
	bool any_right = false;
	kind_t first_strong = NEUTRAL;
	for (int col = 0; col < line.size(); ++col) {
		const bssh_cell_t &cell = line.at(col);
		if (cell.width == 0 && !units.isEmpty()) {
			++units.last().width;
			continue;
		}
		const bool blank = (cell.attrs & bssh_cell_t::UNWRITTEN) || cell.ch == 0;
		const kind_t kind = blank ? NEUTRAL : kind_of(cell.ch);
		any_right |= kind == RIGHT;
		if (first_strong == NEUTRAL && (kind == LEFT || kind == RIGHT)) first_strong = kind;
		const bool white = blank || QChar::direction(cell.ch) == QChar::DirWS;
		units.append({ col, 1, kind, 0, !blank && QChar::hasMirrored(cell.ch), white, blank ? U' ' : cell.ch, LEFT });
	}

	/* The paragraph's level (P2, P3), or SCP's. */
	int base = paragraph == BSSH_BIDI_RTL || paragraph == BSSH_BIDI_AUTO_RTL ? 1 : 0;
	if ((paragraph == BSSH_BIDI_AUTO_LTR || paragraph == BSSH_BIDI_AUTO_RTL) && first_strong != NEUTRAL)
		base = first_strong == RIGHT ? 1 : 0;
	if (base == 0 && !any_right) return QList<int>();
	const kind_t embedding = base == 0 ? LEFT : RIGHT;

	/* Strong letters, and numbers by the strong letter before them (W7, I1, I2). */
	kind_t last_strong = embedding;
	for (unit_t &unit : units) {
		if (unit.kind == LEFT || unit.kind == RIGHT) {
			unit.level = level_for(unit.kind, base);
			last_strong = unit.kind;
		} else if (unit.kind == NUMBER) {
			unit.acts_as = last_strong;
			/* A number in right-to-left text, or any in a right-to-left paragraph, sits above it. */
			unit.level = last_strong == RIGHT || base == 1 ? 2 : 0;
		}
	}
	const auto direction_of = [&units](int at) {
		const unit_t &unit = units.at(at);
		if (unit.kind == LEFT || unit.kind == RIGHT) return unit.kind;
		/* N1: a number counts as right to left, unless W7 made it left to right. */
		if (unit.kind == NUMBER) return unit.acts_as == LEFT ? LEFT : RIGHT;
		return NEUTRAL;
	};

	/*
	 * N0, for the ASCII pairs: a pair holding text of the paragraph's
	 * direction takes it; one holding only the other direction takes that
	 * where the text before it is of it too.
	 */
	QList<int> open;
	for (int i = 0; i < units.size(); ++i) {
		const char32_t ch = units.at(i).ch;
		if (ch == U'(' || ch == U'[' || ch == U'{') {
			open.append(i);
			continue;
		}
		const char32_t opener = ch == U')' ? U'(' : ch == U']' ? U'[' : ch == U'}' ? U'{' : 0;
		if (!opener) continue;
		int match = open.size() - 1;
		while (match >= 0 && units.at(open.at(match)).ch != opener) --match;
		if (match < 0) continue;
		const int first = open.at(match);
		open.resize(match);
		bool same_inside = false, other_inside = false;
		for (int j = first + 1; j < i; ++j) {
			const kind_t direction = direction_of(j);
			same_inside |= direction == embedding;
			other_inside |= direction != NEUTRAL && direction != embedding;
		}
		kind_t pair = NEUTRAL;
		if (same_inside) {
			pair = embedding;
		} else if (other_inside) {
			kind_t before = embedding;
			for (int j = first - 1; j >= 0; --j)
				if (direction_of(j) != NEUTRAL) {
					before = direction_of(j);
					break;
				}
			pair = before != embedding ? before : embedding;
		}
		if (pair == NEUTRAL) continue;
		for (const int at : { first, i }) {
			units[at].kind = pair;
			units[at].level = level_for(pair, base);
		}
	}

	/*
	 * N1, N2: neutrals between text of one direction take it, otherwise
	 * the paragraph's. L1: whitespace at the end is the paragraph's.
	 */
	int trailing = units.size();
	while (trailing > 0 && units.at(trailing - 1).white) --trailing;
	for (int i = trailing; i < units.size(); ++i) units[i].level = base;
	for (int i = 0; i < trailing; ++i) {
		if (units.at(i).kind != NEUTRAL) continue;
		int end = i;
		while (end < trailing && units.at(end).kind == NEUTRAL) ++end;
		const kind_t before = i > 0 ? direction_of(i - 1) : embedding;
		const kind_t after = end < trailing ? direction_of(end) : embedding;
		const int level = before == after ? level_for(before, base) : base;
		for (int j = i; j < end; ++j) units[j].level = level;
		i = end - 1;
	}

	/* L2: from the highest level down to the lowest odd one, each run reversed. */
	int highest = 0;
	for (const unit_t &unit : units) highest = qMax(highest, unit.level);
	QList<int> order;
	order.reserve(units.size());
	for (int i = 0; i < units.size(); ++i) order.append(i);
	for (int level = highest; level >= 1; --level) {
		for (int i = 0; i < order.size(); ++i) {
			if (units.at(order.at(i)).level < level) continue;
			int end = i;
			while (end < order.size() && units.at(order.at(end)).level >= level) ++end;
			std::reverse(order.begin() + i, order.begin() + end);
			i = end;
		}
	}

	QList<int> visual;
	visual.reserve(line.size());
	for (const int index : order) {
		const unit_t &unit = units.at(index);
		for (int k = 0; k < unit.width; ++k) {
			visual.append(unit.column + k);
			if (mirrored) mirrored->append(unit.level % 2 == 1 && unit.has_mirror);
		}
	}
	return visual;
}
