#include "ui/layout_manager.h"

#include <cmath>

#include <functional>
#include <utility>

#include <QHash>
#include <QStringList>

namespace {

void collect_leaves(const bssh_pane_node &node, QList<bssh_session *> &out) {
	if (node.is_leaf()) {
		out.append(node.session);
		return;
	}
	for (const bssh_pane_node &child : node.children) collect_leaves(child, out);
}

/*
 * The one shape each arrangement has: no empty nodes, no split of one
 * child, and no split directly inside another of the same orientation.
 * The last is what makes "is the parent already this way round" a
 * complete answer when placing a pane -- two nested side-by-side splits
 * look like one to the user, so they are one here.
 */
void normalize(bssh_pane_node &node) {
	if (node.is_leaf()) return;

	std::vector<bssh_pane_node> kept;
	for (bssh_pane_node &child : node.children) {
		normalize(child);
		if (child.is_empty()) continue;

		if (!child.is_leaf() && child.orientation == node.orientation) {
			for (bssh_pane_node &grandchild : child.children)
				kept.push_back(std::move(grandchild));
		} else {
			kept.push_back(std::move(child));
		}
	}
	node.children = std::move(kept);

	if (node.children.size() == 1) {
		bssh_pane_node only = std::move(node.children.front());
		node = std::move(only);
	}
}

/* Leaves whose session `keep` refuses go; the shape around them closes up. */
void prune(bssh_pane_node &node, const std::function<bool(bssh_session *)> &keep) {
	if (node.is_leaf()) {
		if (!keep(node.session)) node = bssh_pane_node();
		return;
	}
	for (bssh_pane_node &child : node.children) prune(child, keep);
	normalize(node);
}

/* Every leaf's tabs, leaf by leaf. */
void collect_all(const bssh_pane_node &node, QList<bssh_session *> &out) {
	if (node.is_leaf()) {
		out.append(node.pane_tabs());
		return;
	}
	for (const bssh_pane_node &child : node.children) collect_all(child, out);
}

/* Each leaf as it is -- tabs and bar side -- keyed by its front, so a
 * front can be moved with them. */
void collect_stacks(const bssh_pane_node &node,
                    QHash<bssh_session *, bssh_pane_node> &out) {
	if (node.is_leaf()) {
		out.insert(node.session, node);
		return;
	}
	for (const bssh_pane_node &child : node.children) collect_stacks(child, out);
}

/*
 * Hands `order` out to the leaves in depth-first order, so a list that
 * is a permutation of the leaves reorders the sessions and keeps the
 * shape: what the list callers mean by "move this pane along". A front
 * takes its tabs with it (sec 8.3: the pane moves, not one session of
 * it); one new to the tree arrives alone.
 */
void assign_leaves(bssh_pane_node &node, const QList<bssh_session *> &order, int &next,
                   const QHash<bssh_session *, bssh_pane_node> &stacks) {
	if (node.is_leaf()) {
		if (next < order.size()) {
			const bssh_pane_node was = stacks.value(order.at(next));
			node.session = order.at(next);
			node.tabs = was.tabs;
			node.bar_edge = was.bar_edge;
		}
		++next;
		return;
	}
	for (bssh_pane_node &child : node.children) assign_leaves(child, order, next, stacks);
}

void assign_leaves(bssh_pane_node &root, const QList<bssh_session *> &order) {
	QHash<bssh_session *, bssh_pane_node> stacks;
	collect_stacks(root, stacks);
	int next = 0;
	assign_leaves(root, order, next, stacks);
}

/* The leaf whose tabs hold `session`, front or not. */
bssh_pane_node *find_pane(bssh_pane_node &node, bssh_session *session) {
	if (node.is_leaf()) return node.pane_tabs().contains(session) ? &node : nullptr;
	for (bssh_pane_node &child : node.children) {
		if (bssh_pane_node *found = find_pane(child, session)) return found;
	}
	return nullptr;
}

const bssh_pane_node *find_pane(const bssh_pane_node &node, bssh_session *session) {
	return find_pane(const_cast<bssh_pane_node &>(node), session);
}

/* `in` where `out` was in a pane: its front if that was, its slot among the tabs. */
void trade(bssh_pane_node &pane, bssh_session *out, bssh_session *in) {
	if (pane.session == out) pane.session = in;
	const qsizetype at = pane.tabs.indexOf(out);
	if (at >= 0) pane.tabs[at] = in;
}

bssh_pane_node *find_leaf(bssh_pane_node &node, bssh_session *session,
                          bssh_pane_node **parent) {
	if (node.is_leaf()) return node.session == session ? &node : nullptr;

	for (bssh_pane_node &child : node.children) {
		if (child.is_leaf() && child.session == session) {
			*parent = &node;
			return &child;
		}
		if (bssh_pane_node *found = find_leaf(child, session, parent)) return found;
	}
	return nullptr;
}

bssh_pane_node leaf(bssh_session *session) {
	bssh_pane_node node;
	node.session = session;
	return node;
}

/*
 * `session` out of whichever pane holds it. Another tab takes the front
 * if it was there -- the one after it, or before it at the end, as a
 * browser does -- and a pane left with nothing closes, its split closing
 * around it. Nothing happens to a session the tree does not hold.
 */
void take_out(bssh_pane_node &root, bssh_session *session) {
	bssh_pane_node *pane = find_pane(root, session);
	if (!pane) return;

	QList<bssh_session *> rest = pane->pane_tabs();
	const int at = rest.indexOf(session);
	rest.removeAt(at);
	if (rest.isEmpty()) {
		prune(root, [session](bssh_session *each) { return each != session; });
		return;
	}
	if (pane->session == session) pane->session = rest.at(qMin(at, int(rest.size()) - 1));
	pane->tabs = rest.size() > 1 ? rest : QList<bssh_session *>();
}

/*
 * A session the tree has never held joins it BESIDE everything else --
 * what "Show beside current" and a split have always meant -- so the
 * common case, a row of panes, is exactly the flat list it always was.
 */
void append_beside(bssh_pane_node &root, bssh_session *session) {
	if (root.is_empty()) {
		root = leaf(session);
		return;
	}
	if (!root.is_leaf() && root.orientation == Qt::Horizontal) {
		root.children.push_back(leaf(session));
		return;
	}

	bssh_pane_node split;
	split.orientation = Qt::Horizontal;
	split.children.push_back(std::move(root));
	split.children.push_back(leaf(session));
	root = std::move(split);
}

} /* namespace */

bssh_layout_manager::bssh_layout_manager(QObject *parent)
    : QObject(parent),
      m_width_dp(0),
      m_arrangement(TILED) {
}

bssh_layout_manager::size_class_t bssh_layout_manager::size_class_for(int width_dp) {
	if (width_dp < 600) return COMPACT;
	if (width_dp < 840) return MEDIUM;
	return EXPANDED;
}

bssh_layout_manager::arrangement_choice_t
bssh_layout_manager::choose_arrangement(preference_t wanted, bool touch, const QSize &screen) {
	if (wanted == PREFER_TILED) return {TILED, 0};

	arrangement_t arrangement = COLUMN;
	if (wanted == PREFER_AUTO) {
		if (!touch) arrangement = TILED;
		else if (screen.isValid()
		         && qMin(screen.width(), screen.height()) >= 600) arrangement = TILED;
	}
	if (arrangement == TILED) return {TILED, 0};

	/*
	 * One on screen held sideways, two held upright. Only where there is
	 * a device to hold: a desktop's column shows what fits.
	 */
	if (!screen.isValid()) return {COLUMN, 0};
	return {COLUMN, screen.width() > screen.height() ? 1 : 2};
}

int bssh_layout_manager::max_panes_for(size_class_t size_class) {
	switch (size_class) {
	case COMPACT:
		/*
		 * Tabs only, and this is the call the whole section exists to
		 * make: an 80-column shell needs horizontal room, and two
		 * 40-column panes on a phone are worse than useless.
		 */
		return 1;
	case MEDIUM:
		return 2;
	case EXPANDED:
		return 4;
	}
	return 1;
}

int bssh_layout_manager::max_panes() const {
	if (is_ordered()) return m_places.width() * m_places.height();

	/*
	 * A column holds every session the window shows (sec 8.7): it stacks
	 * them and scrolls, so there is nothing to truncate to a tab and the
	 * tab bar's off-by-one goes with the concept. What keeps that cheap is
	 * not a pane cap but that a resize moves one neighbour, and a phone
	 * rarely stacks more than two -- so this is a sanity ceiling against a
	 * runaway, not the "one full or two half" of the common case. Tiled is
	 * width's question, and stays capped by what fits side by side.
	 */
	if (m_arrangement == COLUMN) return BSSH_COLUMN_PANE_LIMIT;
	if (fit_applies()) return BSSH_TILED_PANE_LIMIT;
	return max_panes_for(size_class());
}

bool bssh_layout_manager::fit_applies() const {
	return !is_ordered() && m_arrangement == TILED && size_class() == EXPANDED
	       && m_room_area.isValid() && !m_room_area.isEmpty() && m_room_least.isValid();
}

QSize bssh_layout_manager::least_size(const bssh_pane_node &node, const QSize &least_pane,
                                      int divider) {
	if (node.is_leaf()) return least_pane;
	if (node.children.empty()) return QSize(0, 0);
	const bool across = node.orientation == Qt::Horizontal;
	int along = divider * int(node.children.size() - 1);
	int thick = 0;
	for (const bssh_pane_node &child : node.children) {
		const QSize least = least_size(child, least_pane, divider);
		along += across ? least.width() : least.height();
		thick = qMax(thick, across ? least.height() : least.width());
	}
	return across ? QSize(along, thick) : QSize(thick, along);
}

bool bssh_layout_manager::fits(const bssh_pane_node &tree) const {
	const QSize least = least_size(tree, m_room_least, m_room_divider);
	return least.width() <= m_room_area.width() && least.height() <= m_room_area.height();
}

void bssh_layout_manager::set_room(const QSize &area, const QSize &least_pane, int divider) {
	if (area == m_room_area && least_pane == m_room_least && divider == m_room_divider) return;
	const QList<bssh_session *> before = visible_panes();
	m_room_area = area;
	m_room_least = least_pane;
	m_room_divider = divider;

	/* A rebuild only when what is shown changes: a drag of the window's
	 * edge is a resize per pixel, and most of them fit as before. */
	if (visible_panes() != before) emit layout_changed();
}

bool bssh_layout_manager::room_to_split(bssh_session *target, int edge,
                                        bssh_session *moving) const {
	/* A pane that moves takes its place along: no new pane is made. */
	const bssh_pane_node *from = moving ? find_pane(m_tree, moving) : nullptr;
	const bool leaves = from && from->is_leaf() && from->pane_tabs().size() == 1
	                    && m_intent.contains(moving);
	if (!leaves && m_intent.size() >= max_panes()) return false;
	if (!fit_applies()) return true;

	/* The tree as shown, without the pane that moves, and with the
	 * target's pane halved at that edge. */
	const QList<bssh_session *> fitted = fitted_panes();
	bssh_pane_node tree = m_tree;
	prune(tree, [&fitted](bssh_session *session) { return fitted.contains(session); });
	if (leaves) prune(tree, [moving](bssh_session *session) { return session != moving; });
	bssh_pane_node *leaf = find_pane(tree, target);
	if (!leaf || !leaf->is_leaf()) return true;
	bssh_pane_node half = *leaf;
	bssh_pane_node split;
	split.orientation = edge == EDGE_TOP || edge == EDGE_BOTTOM ? Qt::Vertical : Qt::Horizontal;
	split.children.push_back(half);
	split.children.push_back(half);
	*leaf = split;
	return fits(tree);
}

void bssh_layout_manager::set_arrangement(arrangement_t arrangement) {
	if (arrangement == m_arrangement) return;

	m_arrangement = arrangement;
	m_maximised = nullptr;

	/*
	 * A changed arrangement is a changed layout even at a fixed width:
	 * the same two sessions are side by side or stacked, and the pane
	 * container rebuilds to the new shape. So it emits like set_intent
	 * rather than gating on a class change the way set_width does.
	 */
	emit layout_changed();
}

void bssh_layout_manager::set_width(int width_dp) {
	if (width_dp == m_width_dp) return;

	const size_class_t before = size_class_for(m_width_dp);
	m_width_dp = width_dp;
	const size_class_t after = size_class();

	/*
	 * Only a change of CLASS changes the layout. A desktop window drag
	 * produces a continuous stream of widths, and rebuilding the pane
	 * tree on each one would be a rebuild per pixel -- the same reason
	 * the grid only reports real size changes (sec 8.1).
	 */
	if (before != after) emit layout_changed();
}

void bssh_layout_manager::set_intent(const QList<bssh_session *> &sessions) {
	if (is_ordered()) {
		set_shown_order(sessions);
		return;
	}

	/*
	 * The list callers go on saying what they always said -- these
	 * sessions, in this order -- and the tree keeps whatever shape it can
	 * around that: leaves no longer listed go and their space closes up,
	 * new ones arrive beside the rest, and the order is handed back out
	 * to the leaves. So reordering the list moves sessions between the
	 * places a user built, rather than flattening the places.
	 */
	prune(m_tree, [&sessions](bssh_session *session) { return sessions.contains(session); });

	QList<bssh_session *> present;
	collect_leaves(m_tree, present);
	for (bssh_session *session : sessions) {
		if (present.contains(session)) continue;

		/* A tab named as a pane leaves its stack for a pane of its own. */
		take_out(m_tree, session);
		append_beside(m_tree, session);
	}

	assign_leaves(m_tree, sessions);

	/* A pane more or fewer is a shape changed, which puts them all back. */
	if (sessions != m_intent) m_maximised = nullptr;
	m_intent = sessions;
	emit layout_changed();
}

bool bssh_layout_manager::place(bssh_session *session, bssh_session *target,
                                 drop_edge_t edge) {
	if (!session || session == target || !m_intent.contains(target)) return false;

	if (is_ordered()) {
		put_in_order(session, int(order().indexOf(target)));
		return true;
	}

	/* Whatever it does, the panes it does it among are all shown again. */
	m_maximised = nullptr;

	/* Carried here from a workspace not shown: it leaves that one first,
	 * or, for a swap, the target goes there into its place. */
	const int from_workspace = workspace_of(session);
	const bool from_another = from_workspace >= 0 && from_workspace != m_current;
	if (from_another && edge == EDGE_MIDDLE) {
		workspace_t &hidden = other(from_workspace);
		hidden.maximised = nullptr;
		trade(*find_pane(hidden.tree, session), session, target);
		trade(*find_pane(m_tree, target), target, session);
		hidden.intent.clear();
		collect_leaves(hidden.tree, hidden.intent);
		m_intent.clear();
		collect_leaves(m_tree, m_intent);
		emit workspaces_changed();
		emit layout_changed();
		return true;
	}
	if (from_another) forget(session);

	if (edge == EDGE_MIDDLE) {
		bssh_pane_node *there = find_pane(m_tree, target);
		bssh_pane_node *here = find_pane(m_tree, session);

		if (m_intent.contains(session) || !here) {
			/*
			 * Two fronts: the panes swap whole, their tabs going with
			 * them. An arrival takes the target's place and the target
			 * leaves the tree -- still shown, for the caller to keep,
			 * because leaving is never closing (sec 8.2).
			 */
			QList<bssh_session *> order = m_intent;
			const int at = order.indexOf(target);
			const int from = order.indexOf(session);
			if (from >= 0) {
				order.swapItemsAt(from, at);
				assign_leaves(m_tree, order);
			} else {
				QList<bssh_session *> tabs = there->pane_tabs();
				tabs[tabs.indexOf(target)] = session;
				there->session = session;
				there->tabs = tabs.size() > 1 ? tabs : QList<bssh_session *>();
			}
		} else if (here == there) {
			/* A tab of the target's own pane: it simply comes to the front. */
			there->session = session;
		} else {
			/*
			 * A tab of another pane trades places with the target: it
			 * fronts the target's pane in the target's slot, and the
			 * target goes into the bar it came from, in its slot.
			 */
			QList<bssh_session *> to = there->pane_tabs();
			QList<bssh_session *> from = here->pane_tabs();
			to[to.indexOf(target)] = session;
			from[from.indexOf(session)] = target;
			there->session = session;
			there->tabs = to.size() > 1 ? to : QList<bssh_session *>();
			here->tabs = from.size() > 1 ? from : QList<bssh_session *>();
		}

		m_intent.clear();
		collect_leaves(m_tree, m_intent);
		emit layout_changed();
		return true;
	}

	/* Whatever it was, it leaves its old place first, and that space closes. */
	take_out(m_tree, session);

	const Qt::Orientation along =
	        (edge == EDGE_LEFT || edge == EDGE_RIGHT) ? Qt::Horizontal : Qt::Vertical;
	const bool before = edge == EDGE_LEFT || edge == EDGE_TOP;

	bssh_pane_node *parent = nullptr;
	bssh_pane_node *found = find_leaf(m_tree, target, &parent);
	if (!found) return false;

	if (parent && parent->orientation == along) {
		/* Already running that way: one more beside the target. */
		std::size_t index = 0;
		while (&parent->children[index] != found) ++index;
		parent->children.insert(parent->children.begin() + long(before ? index : index + 1),
		                        leaf(session));
	} else {
		/*
		 * Across the target's run: the target itself is split in two --
		 * the target's node as it is, tabs and all, not a new leaf of it
		 * alone, which dropped every tab behind it.
		 */
		bssh_pane_node kept = *found;
		bssh_pane_node split;
		split.orientation = along;
		split.children.push_back(before ? leaf(session) : kept);
		split.children.push_back(before ? kept : leaf(session));
		*found = std::move(split);
	}

	normalize(m_tree);

	m_intent.clear();
	collect_leaves(m_tree, m_intent);
	emit layout_changed();
	return true;
}

void bssh_layout_manager::set_tree(const bssh_pane_node &tree) {
	if (is_ordered()) {
		QList<bssh_session *> all;
		collect_all(tree, all);
		set_shown_order(all);
		return;
	}

	m_maximised = nullptr;
	m_tree = tree;
	normalize(m_tree);

	m_intent.clear();
	collect_leaves(m_tree, m_intent);
	emit layout_changed();
}

namespace {

/* The leaves of `node`, whole -- tabs and bar side -- in depth-first order. */
void collect_leaf_nodes(const bssh_pane_node &node, std::vector<bssh_pane_node> &out) {
	if (node.is_leaf()) {
		out.push_back(node);
		return;
	}
	for (const bssh_pane_node &child : node.children) collect_leaf_nodes(child, out);
}

} /* namespace */

bool bssh_layout_manager::tile(int columns) {
	if (m_arrangement != TILED) return false;
	if (is_ordered()) return false;
	std::vector<bssh_pane_node> leaves;
	collect_leaf_nodes(m_tree, leaves);
	const int count = int(leaves.size());
	if (count < 2) return false;
	columns = qBound(1, columns, count);

	bssh_pane_node grid;
	grid.orientation = Qt::Vertical;
	for (int first = 0; first < count; first += columns) {
		bssh_pane_node row;
		row.orientation = Qt::Horizontal;
		for (int i = first; i < qMin(first + columns, count); ++i) row.children.push_back(leaves.at(i));
		if (row.children.size() == 1) grid.children.push_back(row.children.front());
		else grid.children.push_back(row);
	}
	/*
	 * One row: the row itself. Taken out before it is assigned -- assigning
	 * grid a node held inside it destroyed that node first under libc++,
	 * and macOS's CI got a grid of nothing (2026-12-12).
	 */
	if (grid.children.size() == 1) {
		bssh_pane_node only = std::move(grid.children.front());
		grid = std::move(only);
	}
	set_tree(grid);
	return true;
}

int bssh_layout_manager::grid_columns(int panes, const QSize &area, const QSize &cell) {
	if (panes < 2 || area.isEmpty() || cell.isEmpty()) return qMax(1, panes);

	/* An 80x24 terminal, the shape every program here is written for. */
	const double wanted = 80.0 / 24.0;
	int best = 1;
	double best_score = 0;
	bool scored = false;
	for (int columns = 1; columns <= panes; ++columns) {
		const int rows = (panes + columns - 1) / columns;
		const double across = double(area.width()) / columns / cell.width();
		const double down = double(area.height()) / rows / cell.height();
		if (across < 1 || down < 1) continue;
		const double score = std::abs(std::log(across / down / wanted))
		                     + 0.1 * (rows * columns - panes);
		if (!scored || score < best_score) {
			scored = true;
			best = columns;
			best_score = score;
		}
	}
	return best;
}

namespace {

/* A bar side in a saved shape, and back: l, r, t, b. */
QChar edge_letter(Qt::Edges edge) {
	if (edge & Qt::LeftEdge) return QLatin1Char('l');
	if (edge & Qt::RightEdge) return QLatin1Char('r');
	if (edge & Qt::BottomEdge) return QLatin1Char('b');
	return QLatin1Char('t');
}

Qt::Edges letter_edge(QChar letter) {
	switch (letter.unicode()) {
	case 'l': return Qt::LeftEdge;
	case 'r': return Qt::RightEdge;
	case 'b': return Qt::BottomEdge;
	case 't': return Qt::TopEdge;
	default:  return {};
	}
}

} /* namespace */

QString bssh_layout_manager::shape_text(const bssh_pane_node &node,
                                        const std::function<QString(bssh_session *)> &name) {
	if (node.is_leaf()) {
		/*
		 * A pane of tabs as "b|*a|c": in their order, the front marked.
		 * Those with no name are left out; the front's going, the first
		 * left takes its mark.
		 */
		const QList<bssh_session *> tabs = node.pane_tabs();
		QStringList named;
		int front = -1;
		for (bssh_session *each : tabs) {
			const QString text = name(each);
			if (text.isEmpty()) continue;
			if (each == node.session) front = int(named.size());
			named.append(text);
		}
		QString text;
		if (named.size() < 2) {
			text = named.value(0);
		} else {
			named[qMax(0, front)].prepend(QLatin1Char('*'));
			text = named.join(QLatin1Char('|'));
		}
		if (text.isEmpty() || !node.bar_edge) return text;
		return text + QLatin1Char('@') + edge_letter(node.bar_edge);
	}
	if (node.is_empty()) return QString();

	QStringList parts;
	for (const bssh_pane_node &child : node.children) {
		const QString part = shape_text(child, name);
		if (!part.isEmpty()) parts.append(part);
	}
	if (parts.isEmpty()) return QString();
	if (parts.size() == 1) return parts.first();

	return (node.orientation == Qt::Horizontal ? QStringLiteral("H(") : QStringLiteral("V("))
	       + parts.join(QLatin1Char(',')) + QLatin1Char(')');
}

namespace {

/*
 * One node from `text` at `at`: a split "H(" or "V(", its children and
 * ")", or a leaf running to the next ',' or ')'. False on anything else,
 * and the caller then keeps nothing -- a half-read shape is not one the
 * user made.
 */
bool parse_node(const QString &text, int &at, bssh_pane_node &out,
                const std::function<bssh_session *(const QString &)> &find) {
	if (at + 1 < text.size() && text.at(at + 1) == QLatin1Char('(')
	    && (text.at(at) == QLatin1Char('H') || text.at(at) == QLatin1Char('V'))) {
		out.orientation = text.at(at) == QLatin1Char('H') ? Qt::Horizontal : Qt::Vertical;
		at += 2;

		for (;;) {
			bssh_pane_node child;
			if (!parse_node(text, at, child, find)) return false;
			if (!child.is_empty()) out.children.push_back(std::move(child));

			if (at >= text.size()) return false;
			if (text.at(at) == QLatin1Char(')')) { ++at; return true; }
			if (text.at(at) != QLatin1Char(',')) return false;
			++at;
		}
	}

	const int start = at;
	while (at < text.size() && text.at(at) != QLatin1Char(',') && text.at(at) != QLatin1Char(')'))
		++at;
	if (at == start) return false;

	/* "b|*a|c": tabs, the front marked; hosts not found are dropped.
	 * "@l" after them is the side the pane's bar was put on. */
	QString leaf_text = text.mid(start, at - start);
	Qt::Edges edge;
	const int mark = leaf_text.lastIndexOf(QLatin1Char('@'));
	if (mark >= 0 && mark == leaf_text.size() - 2) {
		edge = letter_edge(leaf_text.at(mark + 1));
		if (edge) leaf_text.truncate(mark);
	}
	QList<bssh_session *> tabs;
	bssh_session *front = nullptr;
	for (QString part : leaf_text.split(QLatin1Char('|'))) {
		const bool marked = part.startsWith(QLatin1Char('*'));
		if (marked) part.remove(0, 1);
		bssh_session *found = part.isEmpty() ? nullptr : find(part);
		if (!found || tabs.contains(found)) continue;
		tabs.append(found);
		if (marked) front = found;
	}
	if (tabs.isEmpty()) return true;
	out.session = front ? front : tabs.first();
	if (tabs.size() > 1) out.tabs = tabs;
	out.bar_edge = edge;
	return true;
}

} /* namespace */

bssh_pane_node bssh_layout_manager::parse_shape(
        const QString &text, const std::function<bssh_session *(const QString &)> &find) {
	bssh_pane_node tree;
	int at = 0;
	if (text.isEmpty() || !parse_node(text, at, tree, find) || at != text.size())
		return bssh_pane_node();

	normalize(tree);
	return tree;
}

bssh_pane_node bssh_layout_manager::visible_tree() const {
	const QList<bssh_session *> visible = visible_panes();

	bssh_pane_node shown = m_tree;
	prune(shown, [&visible](bssh_session *session) { return visible.contains(session); });
	return shown;
}

QList<bssh_session *> bssh_layout_manager::visible_panes() const {
	bssh_session *alone = maximised();
	if (alone) return { alone };
	return fitted_panes();
}

QList<bssh_session *> bssh_layout_manager::fitted_panes() const {
	const int allowed = max_panes();

	QList<bssh_session *> visible = m_intent;
	while (visible.size() > allowed) {
		/*
		 * Truncated from the end, so the first pane -- the one the user
		 * started from -- is the one that survives a shrink. The rest
		 * are NOT closed: they stay in the registry and become tabs,
		 * which is the whole of sec 8.2.
		 */
		visible.removeLast();
	}

	/* And on a desktop, the same from the end until what is left fits. */
	if (fit_applies()) {
		while (visible.size() > 1) {
			bssh_pane_node shown = m_tree;
			prune(shown, [&visible](bssh_session *session) { return visible.contains(session); });
			if (fits(shown)) break;
			visible.removeLast();
		}
	}
	return visible;
}

void bssh_layout_manager::set_maximised(bssh_session *member) {
	bssh_session *const before = maximised();
	m_maximised = member && find_pane(m_tree, member) ? member : nullptr;
	if (maximised() != before) emit layout_changed();
}

bssh_session *bssh_layout_manager::maximised() const {
	if (!m_maximised || m_arrangement != TILED) return nullptr;
	bssh_session *front = front_of(m_maximised);
	const QList<bssh_session *> fitted = fitted_panes();
	if (!front || fitted.size() < 2 || !fitted.contains(front)) return nullptr;
	return front;
}

void bssh_layout_manager::release_maximised(bssh_session *leaving) {
	if (leaving != m_maximised) return;
	m_maximised = nullptr;
	for (bssh_session *tab : tabs(leaving)) {
		if (tab != leaving) {
			m_maximised = tab;
			break;
		}
	}
}

bool bssh_layout_manager::is_collapsed() const {
	return m_intent.size() > visible_panes().size();
}

void bssh_layout_manager::forget(bssh_session *session) {
	if (is_ordered()) {
		QList<bssh_session *> rest = order();
		if (rest.removeAll(session)) set_order(rest);
		return;
	}

	if (!find_pane(m_tree, session)) {
		/* In a workspace not shown: its shape closes round the gap there. */
		const int index = workspace_of(session);
		if (index < 0) return;
		workspace_t &hidden = other(index);
		if (hidden.maximised == session) hidden.maximised = nullptr;
		take_out(hidden.tree, session);
		normalize(hidden.tree);
		hidden.intent.clear();
		collect_leaves(hidden.tree, hidden.intent);
		if (hidden.tree.is_empty()) {
			m_others.erase(m_others.begin() + (index < m_current ? index : index - 1));
			if (index < m_current) --m_current;
			emit workspaces_changed();
		}
		return;
	}

	release_maximised(session);
	take_out(m_tree, session);
	normalize(m_tree);
	m_intent.clear();
	collect_leaves(m_tree, m_intent);

	/* The shown workspace emptied: the one before it is shown instead. */
	if (m_tree.is_empty() && !m_others.empty()) {
		close_shown_workspace();
		return;
	}
	emit layout_changed();
}

QList<bssh_session *> bssh_layout_manager::sessions() const {
	QList<bssh_session *> all;
	collect_all(m_tree, all);
	for (const workspace_t &hidden : m_others) collect_all(hidden.tree, all);
	return all;
}

QList<bssh_session *> bssh_layout_manager::workspace_panes(int index) const {
	if (index == m_current) return m_intent;
	if (index < 0 || index >= workspace_count()) return {};
	return other(index).intent;
}

bssh_pane_node bssh_layout_manager::workspace_tree(int index) const {
	if (index == m_current) return m_tree;
	if (index < 0 || index >= workspace_count()) return bssh_pane_node();
	return other(index).tree;
}

void bssh_layout_manager::set_workspaces(const std::vector<bssh_pane_node> &trees, int shown) {
	if (is_ordered()) {
		QList<bssh_session *> all;
		for (const bssh_pane_node &tree : trees) collect_all(tree, all);
		set_order(all);
		switch_workspace(qBound(0, shown, workspace_count() - 1));
		return;
	}

	std::vector<workspace_t> all;
	int chosen = 0;
	for (size_t i = 0; i < trees.size(); ++i) {
		bssh_pane_node tree = trees[i];
		normalize(tree);
		if (tree.is_empty()) continue;
		if (int(i) <= shown) chosen = int(all.size());
		workspace_t one;
		one.tree = tree;
		collect_leaves(one.tree, one.intent);
		all.push_back(one);
	}
	if (all.empty()) all.push_back(workspace_t());

	const workspace_t front = all[size_t(chosen)];
	all.erase(all.begin() + chosen);
	m_others = all;
	m_current = chosen;
	m_tree = front.tree;
	m_intent = front.intent;
	m_maximised = nullptr;
	emit workspaces_changed();
	emit layout_changed();
}

int bssh_layout_manager::workspace_of(bssh_session *session) const {
	if (!session) return -1;
	if (find_pane(m_tree, session)) return m_current;
	for (int index = 0; index < workspace_count(); ++index) {
		if (index == m_current) continue;
		if (find_pane(other(index).tree, session)) return index;
	}
	return -1;
}

void bssh_layout_manager::add_workspace() {
	/* Workspaces come and go with the list there. */
	if (is_ordered()) return;

	workspace_t shown{ m_intent, m_tree, m_maximised };
	m_others.insert(m_others.begin() + m_current, shown);
	++m_current;
	m_intent.clear();
	m_tree = bssh_pane_node();
	m_maximised = nullptr;
	emit workspaces_changed();
	emit layout_changed();
}

void bssh_layout_manager::switch_workspace(int index) {
	if (index == m_current || index < 0 || index >= workspace_count()) return;

	/* All of them in order, the shown one in its place; the target out.
	 * An empty one left behind goes -- a New Workspace whose host list was
	 * closed without a choice -- and the numbers after it close up. */
	std::vector<workspace_t> all = m_others;
	const bool shown_empty = m_tree.is_empty();
	if (!shown_empty) all.insert(all.begin() + m_current, workspace_t{ m_intent, m_tree, m_maximised });
	const int at = shown_empty && index > m_current ? index - 1 : index;
	const workspace_t target = all[size_t(at)];
	all.erase(all.begin() + at);

	m_others = all;
	m_current = at;
	m_intent = target.intent;
	m_tree = target.tree;
	m_maximised = target.maximised;
	emit workspaces_changed();
	emit layout_changed();
}

void bssh_layout_manager::move_workspace(int from, int to) {
	const int count = workspace_count();
	if (from == to || from < 0 || to < 0 || from >= count || to >= count) return;
	if (is_ordered()) return;

	if (from == m_current) {
		/* m_others leaves the shown one out: only its number changes. */
		m_current = to;
	} else {
		const int others_from = from < m_current ? from : from - 1;
		const workspace_t moved = m_others[size_t(others_from)];
		m_others.erase(m_others.begin() + others_from);
		if (from < m_current && to >= m_current) --m_current;
		else if (from > m_current && to <= m_current) ++m_current;
		m_others.insert(m_others.begin() + (to < m_current ? to : to - 1), moved);
	}
	emit workspaces_changed();
}

bssh_layout_manager::place_t bssh_layout_manager::place_of(int number, const QSize &places) {
	place_t place;
	if (number < 0 || places.isEmpty()) return place;
	const int each = places.width() * places.height();
	place.workspace = number / each;
	place.row = number % each / places.width();
	place.column = number % places.width();
	return place;
}

void bssh_layout_manager::set_places(const QSize &places) {
	if (places == m_places) return;
	const QList<bssh_session *> all = order();
	bssh_session *const first = m_intent.value(0);
	m_places = places;
	if (is_ordered()) set_order(all, first);
}

QList<bssh_session *> bssh_layout_manager::order() const {
	QList<bssh_session *> all;
	for (int index = 0; index < workspace_count(); ++index) all += workspace_panes(index);
	return all;
}

void bssh_layout_manager::set_order(const QList<bssh_session *> &order, bssh_session *show) {
	if (!is_ordered()) return;

	std::vector<workspace_t> all;
	for (int number = 0; number < order.size(); ++number) {
		const place_t place = place_of(number, m_places);
		if (place.row == 0 && place.column == 0) {
			all.push_back(workspace_t());
			all.back().tree.orientation = Qt::Vertical;
		}
		workspace_t &there = all.back();
		if (place.column == 0) {
			there.tree.children.push_back(bssh_pane_node());
			there.tree.children.back().orientation = Qt::Horizontal;
		}
		there.tree.children.back().children.push_back(leaf(order.at(number)));
		there.intent.append(order.at(number));
	}
	if (all.empty()) all.push_back(workspace_t());
	for (workspace_t &each : all) normalize(each.tree);

	const int wanted = show ? place_of(int(order.indexOf(show)), m_places).workspace : m_current;
	m_current = qBound(0, wanted, int(all.size()) - 1);
	const workspace_t shown = all[size_t(m_current)];
	all.erase(all.begin() + m_current);
	m_others = all;
	m_tree = shown.tree;
	m_intent = shown.intent;
	if (!m_intent.contains(m_maximised)) m_maximised = nullptr;
	emit workspaces_changed();
	emit layout_changed();
}

void bssh_layout_manager::put_in_order(bssh_session *session, int number) {
	QList<bssh_session *> all = order();
	all.removeAll(session);
	all.insert(qBound(0, number, int(all.size())), session);
	set_order(all, session);
}

void bssh_layout_manager::set_shown_order(const QList<bssh_session *> &sessions) {
	QList<bssh_session *> before;
	QList<bssh_session *> after;
	for (int index = 0; index < workspace_count(); ++index) {
		if (index == m_current) continue;
		for (bssh_session *each : workspace_panes(index))
			if (!sessions.contains(each)) (index < m_current ? before : after).append(each);
	}
	set_order(before + sessions + after, sessions.value(0));
}

void bssh_layout_manager::close_shown_workspace() {
	/* The one before, or after the first: in m_others, which leaves the
	 * shown one out, either is at that number. */
	const int back_to = m_current > 0 ? m_current - 1 : 0;
	const workspace_t target = m_others[size_t(back_to)];
	m_others.erase(m_others.begin() + back_to);
	m_intent = target.intent;
	m_tree = target.tree;
	m_maximised = target.maximised;
	m_current = back_to;
	emit workspaces_changed();
	emit layout_changed();
}

bool bssh_layout_manager::move_to_workspace(bssh_session *session, int index) {
	const int from = workspace_of(session);
	if (from < 0 || index < 0 || index >= workspace_count() || index == from) return false;

	if (is_ordered()) {
		put_in_order(session, index * m_places.width() * m_places.height());
		return true;
	}

	/* Taken out where it is, leaving that shape closed round it. */
	if (from == m_current) {
		release_maximised(session);
		take_out(m_tree, session);
		normalize(m_tree);
		m_intent.clear();
		collect_leaves(m_tree, m_intent);
	} else {
		workspace_t &hidden = other(from);
		if (hidden.maximised == session) hidden.maximised = nullptr;
		take_out(hidden.tree, session);
		normalize(hidden.tree);
		hidden.intent.clear();
		collect_leaves(hidden.tree, hidden.intent);
	}

	/* A pane beside the rest there. */
	if (index == m_current) {
		append_beside(m_tree, session);
		normalize(m_tree);
		m_intent.clear();
		collect_leaves(m_tree, m_intent);
	} else {
		workspace_t &there = other(index);
		append_beside(there.tree, session);
		normalize(there.tree);
		there.intent.clear();
		collect_leaves(there.tree, there.intent);
	}

	/* The one it left may now be empty, and goes as any emptied one does. */
	const bool shown_emptied = m_tree.is_empty() && !m_others.empty();
	if (shown_emptied) {
		close_shown_workspace();
		return true;
	}
	if (from != m_current && other(from).tree.is_empty()) {
		m_others.erase(m_others.begin() + (from < m_current ? from : from - 1));
		if (from < m_current) --m_current;
		emit workspaces_changed();
	}
	emit layout_changed();
	return true;
}

QList<bssh_session *> bssh_layout_manager::tabs(bssh_session *member) const {
	const bssh_pane_node *pane = find_pane(m_tree, member);
	return pane ? pane->pane_tabs() : QList<bssh_session *>();
}

bssh_session *bssh_layout_manager::front_of(bssh_session *member) const {
	const bssh_pane_node *pane = find_pane(m_tree, member);
	return pane ? pane->session : nullptr;
}

QList<bssh_session *> bssh_layout_manager::bar_tabs(bssh_session *front) const {
	QList<bssh_session *> bar = tabs(front);
	const QList<bssh_session *> visible = visible_panes();
	if (visible.isEmpty() || front != visible.last()) return bar;

	for (bssh_session *hidden : m_intent) {
		if (!visible.contains(hidden)) bar.append(tabs(hidden));
	}
	return bar;
}

bool bssh_layout_manager::add_tab(bssh_session *session, bssh_session *member, int slot) {
	if (is_ordered()) {
		if (!session) return false;
		if (!order().contains(session)) put_in_order(session, int(order().size()));
		return true;
	}
	if (!session || !find_pane(m_tree, member)) return false;

	/* Carried here from a workspace not shown, which it leaves. */
	if (!find_pane(m_tree, session)) forget(session);
	bssh_pane_node *pane = find_pane(m_tree, member);

	QList<bssh_session *> list = pane->pane_tabs();
	const int from = list.indexOf(session);
	if (from >= 0) {
		/* Along its own bar: the slot counts the tabs as they are now. */
		list.removeAt(from);
		if (slot > from) --slot;
	} else {
		/* From another pane, which closes if this was its last tab. */
		release_maximised(session);
		take_out(m_tree, session);
		pane = find_pane(m_tree, member);
		list = pane->pane_tabs();
	}

	list.insert(qBound(0, slot, int(list.size())), session);
	pane->session = session;
	pane->tabs = list.size() > 1 ? list : QList<bssh_session *>();

	normalize(m_tree);
	m_intent.clear();
	collect_leaves(m_tree, m_intent);
	emit layout_changed();
	return true;
}

bool bssh_layout_manager::bring_to_front(bssh_session *session) {
	if (is_ordered() && workspace_of(session) >= 0) switch_workspace(workspace_of(session));
	bssh_pane_node *pane = find_pane(m_tree, session);
	if (!pane) return false;

	/* Another pane's tab: that pane, where it is, with the rest. */
	if (m_maximised && find_pane(m_tree, m_maximised) != pane) m_maximised = nullptr;

	pane->session = session;
	m_intent.clear();
	collect_leaves(m_tree, m_intent);

	/* Its pane not shown: it trades places with the last that is. */
	const QList<bssh_session *> visible = visible_panes();
	if (!visible.isEmpty() && !visible.contains(session)) {
		QList<bssh_session *> order = m_intent;
		order.swapItemsAt(order.indexOf(session), order.indexOf(visible.last()));
		assign_leaves(m_tree, order);
		m_intent = order;
	}

	emit layout_changed();
	return true;
}

Qt::Edges bssh_layout_manager::bar_edge(bssh_session *member) const {
	const bssh_pane_node *pane = find_pane(m_tree, member);
	return pane ? pane->bar_edge : Qt::Edges();
}

void bssh_layout_manager::set_bar_edge(bssh_session *member, Qt::Edges edge) {
	bssh_pane_node *pane = find_pane(m_tree, member);
	if (!pane || pane->bar_edge == edge) return;
	pane->bar_edge = edge;
	emit layout_changed();
}

namespace {

bool clear_edges(bssh_pane_node &node) {
	if (node.is_leaf()) return std::exchange(node.bar_edge, Qt::Edges()) != Qt::Edges();
	bool any = false;
	for (bssh_pane_node &child : node.children) any = clear_edges(child) || any;
	return any;
}

} /* namespace */

void bssh_layout_manager::clear_bar_edges() {
	if (clear_edges(m_tree)) emit layout_changed();
}
