#ifndef BSSH_PANE_CORNER_H
#define BSSH_PANE_CORNER_H

#include <QWidget>

class QToolButton;
class bssh_input_selector;

/*
 * bssh_pane_corner -- everything that covers a pane's text, in one place
 * (project.md sec 8.7a): the drag grip, the input mode drum, and the tmux
 * and screen button, stacked top to bottom over the grid's top-right
 * corner. The holder: "we keep all of the annoying things that can cover
 * the terminal in one place, and hidden while that window is inactive."
 *
 * An overlay, never a column: it takes no space from the grid, so showing
 * it never resizes the terminal. The view places it (place_corner) and
 * shows it only on the focused pane.
 */
class bssh_pane_corner : public QWidget {
	Q_OBJECT

public:
	/*
	 * `with_drum` false for a view with no terminal to steer -- the host
	 * list's corner: none is built, so a window has one drum, the
	 * terminal's, and selector() is null.
	 */
	explicit bssh_pane_corner(QWidget *parent = nullptr, bool with_drum = true);

	bssh_input_selector *selector() const { return m_selector; }

	/* The drag grip: the desktop's, and only on a pane (sec 8.4). */
	void set_grip_shown(bool shown);
	bool grip_shown() const;

	/*
	 * The mode drum, there on a terminal and not on a view with none --
	 * the host list's corner (sec 8.7a): the same widget everywhere, what
	 * means nothing in a view left out of it.
	 */
	void set_selector_shown(bool shown);

	/* The drum's rows, three or one (bssh_input_selector::set_rows). */
	void set_drum_rows(int rows);

	/* Its side, in proportion to the text it sits over. */
	void set_grip_side(int side);

	/* The grip's rect in this widget, empty while it is hidden. */
	QRect grip_rect() const;

	/* What the multiplexer button reads; empty hides it (sec 10.2a). */
	void set_multiplexer_text(const QString &text);
	QToolButton *multiplexer_button() const { return m_multiplexer; }

	/*
	 * The bars that are hidden, reached from here instead (sec 8.7a): the
	 * pane's tabs while the tab bar is hidden ("tabs 3"; empty hides the
	 * button), and the menu bar's menus while it is.
	 */
	void set_tabs_text(const QString &text);
	QToolButton *tabs_button() const { return m_tabs; }
	void set_menu_shown(bool shown);
	QToolButton *menu_button() const { return m_menu; }

	/*
	 * The maximise button (sec 8.3): this pane over the others in its
	 * window, and back. Offered where there are others to cover, and
	 * while it covers them as the way back.
	 */
	enum maximise_t { MAXIMISE_NONE, MAXIMISE_OFFERED, MAXIMISE_ON };
	void set_maximise(maximise_t state);
	QToolButton *maximise_button() const { return m_maximise; }

	/*
	 * Faint until the pointer is over it -- the desktop's, where the
	 * holder asked for it "transparent until the mouse is over it". Touch
	 * has nothing that hovers, so there it is always solid.
	 */
	void set_faint_when_idle(bool faint);
	bool is_faint() const;

	QSize sizeHint() const override;

signals:
	/* The grip was dragged far enough to mean it (sec 8.4). */
	void drag_requested();

	void multiplexer_clicked();

	/* Where to put the popup: under the button, in global coordinates. */
	void tabs_clicked(const QPoint &global);
	void menu_clicked(const QPoint &global);
	void maximise_clicked();

	/*
	 * The grip clicked with the right button: the corner is to stand
	 * aside, so the text under it can be clicked
	 * (bssh_terminal_view::corner_aside).
	 */
	void grip_right_clicked();

	/*
	 * The same, on touch, where there is no grip and no right button: a
	 * finger held on any part of the corner, then lifted
	 * (bssh_terminal_view::set_corner_aside).
	 */
	void aside_requested();

protected:
	void paintEvent(QPaintEvent *event) override;
	void resizeEvent(QResizeEvent *event) override;
	void enterEvent(QEnterEvent *event) override;
	void leaveEvent(QEvent *event) override;
	void showEvent(QShowEvent *event) override;
	void hideEvent(QHideEvent *event) override;

private:
	void relayout();
	void sync_opacity();

	QWidget *m_grip;
	bssh_input_selector *m_selector;
	QToolButton *m_multiplexer;
	QToolButton *m_tabs;
	QToolButton *m_menu;
	QToolButton *m_maximise;
	maximise_t m_maximise_state = MAXIMISE_NONE;
	int m_grip_side = 18;
	bool m_faint_when_idle = false;
	bool m_hovered = false;
	/*
	 * Asked while it believes it is pointed at: shown under a pointer
	 * standing still -- focus following the mouse onto its pane -- it got
	 * no enter from Qt, and so no leave when the pointer moved off, and
	 * stayed solid (seen under Xvfb, 2026-11-13).
	 */
	QTimer *m_hover_check = nullptr;
	void set_hovered(bool hovered);
	class QGraphicsOpacityEffect *m_opacity;
};

#endif /* BSSH_PANE_CORNER_H */
