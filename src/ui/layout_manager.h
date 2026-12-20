#ifndef BSSH_LAYOUT_MANAGER_H
#define BSSH_LAYOUT_MANAGER_H

#include <QList>
#include <QObject>
#include <QSize>

#include <functional>
#include <vector>

class bssh_session;

/*
 * The shape of a tiled window: a tree of splits whose leaves are sessions
 * (sec 8.1). A leaf has a session; a split has none, an orientation and
 * two or more children laid out along it -- Qt::Horizontal is side by
 * side, Qt::Vertical is one above the other.
 *
 * std::vector rather than QList because a node holds a list of itself,
 * which the standard guarantees for vector since C++17 and Qt does not
 * promise for QList.
 */
struct bssh_pane_node {
	/* A leaf's FRONT session: the one its pane shows. */
	bssh_session *session = nullptr;

	/*
	 * A leaf's tabs, in their order, the front among them (sec 8.3's bar
	 * per pane). Empty means the front alone, so a leaf built with just a
	 * session -- every leaf before tabs were per pane -- is a pane of one.
	 */
	QList<bssh_session *> tabs;

	/*
	 * The side a leaf's bar is on, when it has been put somewhere of its
	 * own; none means the window's setting. A pane's, not a session's:
	 * it stays as the front changes and a tab carried off leaves it.
	 */
	Qt::Edges bar_edge;

	Qt::Orientation orientation = Qt::Horizontal;
	std::vector<bssh_pane_node> children;

	bool is_leaf() const { return session != nullptr; }
	bool is_empty() const { return !session && children.empty(); }
	QList<bssh_session *> pane_tabs() const {
		if (!session) return {};
		return tabs.isEmpty() ? QList<bssh_session *>{ session } : tabs;
	}
};

/*
 * bssh_layout_manager -- the only thing that decides tabs versus splits
 * (project.md sec 8.4).
 *
 * Widgets ask; they never decide. The reason that rule is worth enforcing
 * is that the decision has three inputs -- window width, how many panes
 * the user asked for, and what the layout was before it last collapsed --
 * and any widget that answers it locally will get a different answer from
 * the widget next to it.
 *
 * It takes a WIDTH, in logical pixels, and knows nothing about which
 * platform supplied it (sec 8.1). That is what makes a desktop window
 * dragged narrow behave exactly like a folded foldable, and what makes
 * this testable by handing it numbers.
 */
class bssh_layout_manager : public QObject {
	Q_OBJECT

public:
	/*
	 * Android's window size classes, applied everywhere. The thresholds
	 * are theirs; the point is that they describe the WINDOW, so
	 * multi-window, freeform and tiling window managers all land in the
	 * right class without special cases.
	 */
	enum size_class_t {
		COMPACT,  /* < 600dp  -- phone portrait, narrow desktop window */
		MEDIUM,   /* 600-840  -- tablet portrait, unfolded, half-screen */
		EXPANDED  /* >= 840   -- tablet landscape, maximised desktop */
	};

	/*
	 * How the visible terminals occupy the window (sec 8.7). This is the
	 * `arrangement` dimension the three-way naming bought, introduced with
	 * its first consumer rather than as a standalone refactor: `column` is
	 * the portrait scrollable stack, `tiled` is everything sec 8.4 built.
	 *
	 * It is set here, defaulting from the idiom (mobile -> column, desktop
	 * -> tiled) and then free to be anything, because `tiled` has to be
	 * runnable on a phone and `column` on a desktop or neither can be
	 * tested without two devices. The manager is TOLD the arrangement and
	 * does not infer it, which keeps it as platform-free as the width it
	 * already takes.
	 *
	 * `row`, the landscape mirror, is deliberately absent: it has no
	 * decision and no consumer (sec 8.7 leaves it open), so an enum value
	 * nothing produces would be the scaffolding this split exists to avoid.
	 */
	enum arrangement_t {
		TILED,   /* side by side, dividers vertical (sec 8.4) */
		COLUMN   /* stacked, holds every session, scrolls (sec 8.7) */
	};

	/*
	 * A column's sanity ceiling, not a design cap: it holds every session
	 * (sec 8.7), and this only stops a runaway from stacking an absurd
	 * number. The common case is one or two.
	 */
	static constexpr int BSSH_COLUMN_PANE_LIMIT = 64;

	/*
	 * A desktop's tiled ceiling, once it has told the layout its room
	 * (set_room): what limits it below this is whether the panes fit, not
	 * a count -- the holder, 2026-10-30, of the old four: "there seems to
	 * be a limit of 4 terminals". Like the column's, a ceiling against a
	 * runaway rather than the answer.
	 */
	static constexpr int BSSH_TILED_PANE_LIMIT = 16;

	/*
	 * Which arrangement a window takes, and how many terminals a column
	 * shows at once (sec 8.7) -- the holder's rule, answered 2026-09-25:
	 * a screen at least 600dp both ways (a Fold unfolded, either way up)
	 * is side by side; anything smaller stacks, one terminal on screen in
	 * landscape and two in portrait, the rest scrolled to. The phone's
	 * cover screen turned sideways is landscape and gets one.
	 *
	 * `screen` is the device's screen in dp, invalid where there is none
	 * to follow (a desktop), which keeps the older answer: touch stacks,
	 * a pointer tiles, and a column shows what fits. `wanted` is the
	 * setting; only AUTOMATIC reads the screen, but a column chosen by
	 * hand on a phone still follows the orientation for its count.
	 *
	 * `visible` is 0 for "no count": the panes share the space and the
	 * column scrolls only when they stop fitting.
	 */
	enum preference_t { PREFER_AUTO, PREFER_TILED, PREFER_COLUMN };
	struct arrangement_choice_t {
		arrangement_t arrangement;
		int visible;
	};
	static arrangement_choice_t choose_arrangement(preference_t wanted, bool touch,
	                                               const QSize &screen);

	explicit bssh_layout_manager(QObject *parent = nullptr);

	static size_class_t size_class_for(int width_dp);

	/*
	 * How many panes may be shown at this width, however they are nested.
	 * Capped at 4 (sec 8.1). This once also held splits to a single level
	 * for v1; the holder asked for panes to be dropped above and below as
	 * well as beside each other (2026-09-25), which is a tree, and the cap
	 * on COUNT is what still keeps a window from being carved into panes
	 * too small to hold a shell.
	 *
	 * This is the TILED answer, keyed on width because side-by-side panes
	 * are what a narrow window cannot hold. A column stacks instead, so it
	 * is not width that limits it -- see max_panes().
	 */
	static int max_panes_for(size_class_t size_class);

	/*
	 * The effective cap right now, arrangement and width together. A
	 * column ignores width entirely, because stacking is not what a
	 * narrow window runs out of room for; tiled defers to max_panes_for.
	 *
	 * The "is there room for another pane" question every split and drop
	 * asks goes through here rather than max_panes_for, or a phone in
	 * column arrangement -- COMPACT, so max_panes_for is 1 -- would refuse
	 * the second terminal the column exists to show.
	 *
	 * This used to say a column shows AT MOST TWO, citing sec 8.7's "one
	 * full-screen or two half-screen", and it was true of the first
	 * increment and of nothing since: the column learned to hold every
	 * session, and BSSH_COLUMN_PANE_LIMIT became the sanity ceiling its
	 * own comment describes. The two claims sat eight lines apart in this
	 * header, and this is the one a reader meets first -- somebody
	 * following it would conclude that Split must be refused at two
	 * panes, which is the opposite of what a column is for. "One
	 * full-screen or two half-screen" remains true of the DIVIDER's
	 * detent, which is where pane_snap.h still says it.
	 */
	int max_panes() const;

	void set_width(int width_dp);
	int width() const { return m_width_dp; }

	/*
	 * The room a desktop's tiled panes have, in pixels: the panes' area,
	 * the least one pane can be (a terminal's 20x4 and its bar), and a
	 * divider. Once set, a wide tiled window shows as many panes as FIT
	 * rather than four: the panes past what fits become tabs, as a narrow
	 * window's do (sec 8.2), and come back when the window grows. Touch
	 * never sets it -- a keyboard opening resizes the window on every
	 * frame, and a rebuild per frame is what made the app untypable once
	 * (see resizeEvent) -- so a tablet keeps the count it had.
	 */
	void set_room(const QSize &area, const QSize &least_pane, int divider);

	/* The least a tree can be laid out in: side by side adds up across,
	 * stacked adds up down, each pane at least `least_pane`. */
	static QSize least_size(const bssh_pane_node &node, const QSize &least_pane, int divider);

	/*
	 * Whether `target`'s pane can be split at `edge` for a new pane: under
	 * the ceiling, and where room is known, the tree with the new pane
	 * still fits. Every split and every drop that makes a pane asks this.
	 *
	 * `moving` is a pane that leaves its place to go there. Moved out of
	 * a stack into a full row it needs a column the window may not have,
	 * and the fold that keeps a tree in its room would then make the LAST
	 * pane a tab -- a drop on one terminal making another disappear.
	 */
	bool room_to_split(bssh_session *target, int edge, bssh_session *moving = nullptr) const;
	size_class_t size_class() const { return size_class_for(m_width_dp); }

	void set_arrangement(arrangement_t arrangement);
	arrangement_t arrangement() const { return m_arrangement; }

	/* Sessions the user asked to see side by side, in order. */
	void set_intent(const QList<bssh_session *> &sessions);
	const QList<bssh_session *> &intent() const { return m_intent; }

	/*
	 * What can actually be shown right now: the intent, truncated to what
	 * the current width allows. Everything else is reachable as a tab --
	 * never closed, never disconnected (sec 8.2).
	 */
	QList<bssh_session *> visible_panes() const;

	/* True when the intent does not fit and the rest became tabs. */
	bool is_collapsed() const;

	/*
	 * What would be shown were no pane maximised: visible_panes() before
	 * maximised() narrows it to one. What a saved layout counts, and what
	 * room for another pane is measured against.
	 */
	QList<bssh_session *> fitted_panes() const;

	/*
	 * One tiled pane over the rest, for a while (sec 8.3): the holder's
	 * "temporary fullscreen" for a terminal among others, Terminator's
	 * maximise and tmux's zoom. The pane holding `member` becomes the only
	 * one shown; the others are not closed, folded or moved -- the tree
	 * is as it was, and its bar lists their tabs, as a narrow window's
	 * last pane does (sec 8.2). Null puts every pane back, at the sizes
	 * they had.
	 *
	 * It lasts until it is put back or the shape changes: a split, a
	 * drop, a session opened or closed as a pane, or a tab of another
	 * pane picked -- which shows that pane where it was, since showing
	 * it in the maximised pane's place would move it. Only tiled: a
	 * column shows every session already, one or two to a screen.
	 *
	 * maximised() is the front of that pane while it applies, else null:
	 * not tiled, the pane gone, or alone with nothing to cover.
	 */
	void set_maximised(bssh_session *member);
	bssh_session *maximised() const;

	/* Out of the tree, wherever it is: a pane left empty closes. */
	void forget(bssh_session *session);

	/*
	 * Each pane is a stack of sessions with a bar of its own (sec 8.3,
	 * agreed 2026-10-10). The intent stays the panes' FRONT sessions, so
	 * everything reading it as a list goes on meaning the panes.
	 */

	/*
	 * Every session in the window, pane by pane, each pane's tabs in
	 * order: the workspace shown first, then the others in their order.
	 */
	QList<bssh_session *> sessions() const;

	/*
	 * Workspaces (sec 8.1; the holder, 2026-12-12: whole-window tabs, "call
	 * them workspaces"). A window holds several trees and shows one; every
	 * call above -- the intent, the tree, placing, tabs, maximise, Tile All
	 * -- is about the one shown. The others keep their shapes whole while
	 * hidden, and sessions() and forget() reach them too, so the window's
	 * own list of what it holds stays true. A workspace whose last session
	 * goes is closed, unless it is the only one, and so is an empty one
	 * switched away from.
	 */
	int workspace_count() const { return int(m_others.size()) + 1; }
	int current_workspace() const { return m_current; }
	/* A workspace's panes, by their front sessions, as intent() is. */
	QList<bssh_session *> workspace_panes(int index) const;
	/* Which workspace a session is in, -1 for none. */
	int workspace_of(bssh_session *session) const;
	/* An empty workspace after the one shown, which is shown. */
	void add_workspace();
	void switch_workspace(int index);
	/* The workspace at `from` put at `to`, the ones between closing up. The
	 * one shown stays shown, so no pane is laid out again. */
	void move_workspace(int from, int to);
	/*
	 * An ordered window (sec 8.1a; the holder, 2026-12-19): one list of
	 * terminals over as many workspaces as it takes, each a grid of
	 * `places` -- columns by rows. Where one goes is computed from its
	 * number in the list and never stored, so one added goes last, one
	 * taken out is closed up after, across the workspaces, and a last
	 * workspace left empty goes. An empty size turns it off.
	 *
	 * Every call that changes the panes then changes the list: place() puts
	 * a session where the target is and the rest move along, whatever the
	 * edge; add_tab() appends; and no pane has tabs or splits of its own.
	 * The places are the window's whatever its size, so nothing is folded
	 * away into tabs (sec 8.2), and the empty ones at the end stay empty.
	 */
	struct place_t {
		int workspace = 0;
		int row = 0;
		int column = 0;
	};
	static place_t place_of(int number, const QSize &places);
	void set_places(const QSize &places);
	QSize places() const { return m_places; }
	bool is_ordered() const { return !m_places.isEmpty(); }
	/* The list: every workspace's panes, the first's first. */
	QList<bssh_session *> order() const;
	/* The list as given, showing the workspace `show` is in, or as near the
	 * one shown as there still is. Nothing unless ordered. */
	void set_order(const QList<bssh_session *> &order, bssh_session *show = nullptr);

	/* A session carried to another workspace, as a pane beside the rest. */
	bool move_to_workspace(bssh_session *session, int index);
	/* A workspace's whole shape, for saving it. */
	bssh_pane_node workspace_tree(int index) const;
	/* Every workspace at once, a restored set: empty ones dropped, `shown`
	 * shown (or the nearest left). */
	void set_workspaces(const std::vector<bssh_pane_node> &trees, int shown);

	/* The tabs of the pane holding `member`, in order; empty if none does. */
	QList<bssh_session *> tabs(bssh_session *member) const;

	/* The front of the pane holding `member`, or null. */
	bssh_session *front_of(bssh_session *member) const;

	/*
	 * What the bar of the pane showing `front` lists: its own tabs, and
	 * on the last pane a narrow window shows, the tabs of every pane it
	 * cannot (sec 8.2) -- never closed, reachable from there.
	 */
	QList<bssh_session *> bar_tabs(bssh_session *front) const;

	/*
	 * `session` joins the pane holding `member` as a tab at `slot` (past
	 * the end appends) and comes to the front, leaving wherever it was --
	 * its old pane closes if it was that pane's last tab. False, changing
	 * nothing, when no pane holds `member`.
	 */
	bool add_tab(bssh_session *session, bssh_session *member, int slot);

	/*
	 * The tab picked: `session` becomes the front of its pane. One whose
	 * pane a narrow window does not show trades places with the last pane
	 * it does, so picking it from that pane's bar shows it. False when the
	 * tree does not hold it.
	 */
	bool bring_to_front(bssh_session *session);

	/*
	 * The side of its pane that the bar of the pane holding `member` was
	 * put on, or none when it follows the window's setting. Setting it
	 * moves that pane's bar alone (the holder, 2026-11-02: moving one bar
	 * took every other along); clearing them all puts every bar back on
	 * the setting, which is what choosing one in Settings means.
	 */
	Qt::Edges bar_edge(bssh_session *member) const;
	void set_bar_edge(bssh_session *member, Qt::Edges edge);
	void clear_bar_edges();

	/*
	 * Where a dropped pane goes, relative to the pane it was dropped on
	 * (sec 8.3). An edge splits the target that way -- left and right
	 * side by side, top and bottom one above the other -- and the middle
	 * swaps the two.
	 */
	enum drop_edge_t { EDGE_LEFT, EDGE_RIGHT, EDGE_TOP, EDGE_BOTTOM, EDGE_MIDDLE };

	/*
	 * Puts `session` at `edge` of the pane showing `target`, which must be
	 * in the intent. `session` may already be a pane here (it moves), a
	 * tab in some pane's stack (it leaves that stack), or not in the tree
	 * (it arrives); an edge gives it a pane of its own. The middle swaps:
	 * two fronts swap their panes whole, tabs and all; a tab trades places
	 * with the target, which goes into the bar the tab came from; and an
	 * arrival takes the target's place, the target leaving the tree for
	 * the caller to keep (sec 8.2). The caller asks max_panes() first when
	 * a session arrives; this places what it is told to.
	 *
	 * False, changing nothing, for a target that is not a pane or a
	 * session dropped on itself.
	 */
	bool place(bssh_session *session, bssh_session *target, drop_edge_t edge);

	/*
	 * The whole shape, and the shape as shown: the latter is pruned to
	 * visible_panes(), so a window too narrow for all of it shows the
	 * first panes in their places and the rest as tabs -- the same
	 * truncation the flat list has always had, applied to a tree.
	 *
	 * The leaves in depth-first order ARE the intent, always; everything
	 * that reads the intent as a list goes on working unchanged.
	 */
	const bssh_pane_node &tree() const { return m_tree; }
	bssh_pane_node visible_tree() const;

	/*
	 * Replaces the whole shape -- a restored one (sec 8.4's layout.ini).
	 * Normalized, and the intent becomes its leaves in order.
	 */
	void set_tree(const bssh_pane_node &tree);

	/*
	 * Tile All (the holder, 2026-12-12): the panes there are, as an even
	 * grid of `columns` -- rows of that many, the last row the rest -- each
	 * pane keeping its tabs and its bar's side, in the order they were.
	 * Tabs stay tabs ("we do not change tabs into tiles"). A maximised
	 * pane is let go. Equal sizes are the container's to give, once the
	 * new splits have their room. False, changing nothing, with fewer
	 * than two panes or in a column.
	 */
	bool tile(int columns);

	/*
	 * How many columns a grid of `panes` takes in `area`, with characters
	 * `cell` big: the count whose panes come nearest an 80x24 terminal's
	 * shape, a slot left empty counting a little against it.
	 */
	static int grid_columns(int panes, const QSize &area, const QSize &cell);

	/*
	 * The shape as text and back, for saving it: "H(a,V(b,c))", with each
	 * leaf named by `name` -- a profile id when it is written to disk,
	 * since sessions do not survive a restart and hosts do. A leaf that
	 * `name` gives nothing for is left out, and one that `find` cannot
	 * resolve on the way back is dropped, the shape closing around it:
	 * a host deleted since the save does not come back as a hole.
	 * A pane whose bar was put on a side of its own carries it after its
	 * tabs, as "a|*b@l" -- l, r, t or b.
	 * Unparseable text reads as an empty tree, which callers treat as
	 * "nothing saved".
	 */
	static QString shape_text(const bssh_pane_node &node,
	                          const std::function<QString(bssh_session *)> &name);
	static bssh_pane_node parse_shape(const QString &text,
	                                  const std::function<bssh_session *(const QString &)> &find);

signals:
	/* The visible arrangement changed; the pane container rebuilds. */
	void layout_changed();
	/* A workspace was added, closed or shown. */
	void workspaces_changed();

private:
	/* Room is known and applies: a desktop's wide, tiled window. */
	bool fit_applies() const;
	bool fits(const bssh_pane_node &tree) const;
	/* The pane maximised goes; one it held carries on to another tab of it. */
	void release_maximised(bssh_session *leaving);

	int m_width_dp;
	QSize m_room_area;
	QSize m_room_least;
	int m_room_divider = 0;
	arrangement_t m_arrangement;
	QList<bssh_session *> m_intent;
	bssh_pane_node m_tree;
	/* Any tab of the maximised pane; see set_maximised. */
	bssh_session *m_maximised = nullptr;

	/* A workspace not shown: what the three above are for the one shown. */
	struct workspace_t {
		QList<bssh_session *> intent;
		bssh_pane_node tree;
		bssh_session *maximised = nullptr;
	};
	/* The others, in workspace order with the shown one's slot left out:
	 * workspace i is m_others[i] below m_current and m_others[i - 1] above. */
	std::vector<workspace_t> m_others;
	int m_current = 0;
	workspace_t &other(int index) { return m_others[size_t(index < m_current ? index : index - 1)]; }
	const workspace_t &other(int index) const {
		return m_others[size_t(index < m_current ? index : index - 1)];
	}
	void close_shown_workspace();

	QSize m_places;
	/* `session` at `number` in the list, wherever it was or if it was not. */
	void put_in_order(bssh_session *session, int number);
	/* The shown workspace's part of the list replaced by these. */
	void set_shown_order(const QList<bssh_session *> &sessions);
};

#endif /* BSSH_LAYOUT_MANAGER_H */
