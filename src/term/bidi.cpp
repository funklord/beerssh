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
};

}  // namespace

QList<int> bssh_bidi_visual_order(const QList<bssh_cell_t> &line, QList<bool> *mirrored) {
	if (mirrored) mirrored->clear();
	QList<unit_t> units;
	bool any_right = false;
	for (int col = 0; col < line.size(); ++col) {
		const bssh_cell_t &cell = line.at(col);
		if (cell.width == 0 && !units.isEmpty()) {
			++units.last().width;
			continue;
		}
		const bool blank = (cell.attrs & bssh_cell_t::UNWRITTEN) || cell.ch == 0;
		const kind_t kind = blank ? NEUTRAL : kind_of(cell.ch);
		any_right |= kind == RIGHT;
		const bool white = blank || QChar::direction(cell.ch) == QChar::DirWS;
		units.append({ col, 1, kind, 0, !blank && QChar::hasMirrored(cell.ch), white, blank ? U' ' : cell.ch });
	}
	if (!any_right) return QList<int>();

	/* Strong letters, and numbers after a right-to-left letter (W2, W7 in short). */
	kind_t last_strong = LEFT;
	for (unit_t &unit : units) {
		if (unit.kind == RIGHT) unit.level = 1;
		else if (unit.kind == NUMBER) unit.level = last_strong == RIGHT ? 2 : 0;
		if (unit.kind == LEFT || unit.kind == RIGHT) last_strong = unit.kind;
	}

	/*
	 * Neutrals between two of one direction take it, numbers counting as
	 * right-to-left (N1); otherwise the paragraph's, left to right (N2).
	 * Trailing ones stay at the paragraph's level (L1).
	 */
	const auto direction_of = [&units](int at) {
		const unit_t &unit = units.at(at);
		if (unit.kind == LEFT) return LEFT;
		if (unit.kind == RIGHT || unit.kind == NUMBER) return unit.level > 0 ? RIGHT : LEFT;
		return NEUTRAL;
	};
	/*
	 * N0, for the ASCII pairs: a pair holding right-to-left text, after
	 * right-to-left text, is right-to-left itself, so "x(y)" in Hebrew
	 * keeps its brackets with its words.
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
		bool left_inside = false, right_inside = false;
		for (int j = first + 1; j < i; ++j) {
			left_inside |= units.at(j).kind == LEFT;
			right_inside |= units.at(j).kind == RIGHT || (units.at(j).kind == NUMBER && units.at(j).level > 0);
		}
		if (left_inside || !right_inside) continue;
		kind_t before = LEFT;
		for (int j = first - 1; j >= 0; --j)
			if (units.at(j).kind == LEFT || units.at(j).kind == RIGHT) {
				before = units.at(j).kind;
				break;
			}
		if (before != RIGHT) continue;
		for (const int at : { first, i }) {
			units[at].kind = RIGHT;
			units[at].level = 1;
		}
	}

	/* L1: only whitespace at the end stays at the paragraph's level. */
	int trailing = units.size();
	while (trailing > 0 && units.at(trailing - 1).white) --trailing;
	for (int i = trailing; i < units.size(); ++i) units[i].level = 0;
	for (int i = 0; i < trailing; ++i) {
		if (units.at(i).kind != NEUTRAL) continue;
		int end = i;
		while (end < trailing && units.at(end).kind == NEUTRAL) ++end;
		const kind_t before = i > 0 ? direction_of(i - 1) : LEFT;
		const kind_t after = end < trailing ? direction_of(end) : LEFT;
		const int level = before == RIGHT && after == RIGHT ? 1 : 0;
		for (int j = i; j < end; ++j) units[j].level = level;
		i = end - 1;
	}

	/* L2: from the highest level down, each run at or above it reversed. */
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
