#include <QScopeGuard>
#include <QRegularExpression>
#include <QScrollEvent>
#include <QScrollPrepareEvent>
#include "ui/touch_metrics.h"
#include "ui/terminal_view.h"
#include "term/bidi.h"
#include "term/pointer_shape.h"
#include "term/kitty_diacritics.h"
#include "term/grapheme.h"
#include "term/box_drawing.h"
#include "ui/multiplexer_drawer.h"
#include "ui/pane_corner.h"
#include "ui/input_selector.h"
#include "ui/theme.h"
#include "ui/layout_manager.h"

#include <QCoreApplication>
#include <QDragEnterEvent>
#include <QEnterEvent>
#include <QDropEvent>
#include <QDrag>
#include <QMimeData>
#include <QScrollBar>
#include <QToolButton>
#include <QUrl>

#include "ui/spoken_output.h"
#include "ui/terminal_accessible.h"

#include <QAccessible>

#include <QGesture>
#include <QGestureEvent>
#include <QFontDatabase>
#include <QPen>
#include <QFontMetricsF>

#include <algorithm>
#include <QContextMenuEvent>
#include <QGlyphRun>
#include <QPainter>
#include <QPainterPath>

#include <cmath>
#include <QCursor>
#include <QTimer>
#include <QGuiApplication>
#include <QInputMethod>
#include <QInputMethodEvent>
#include <QKeyEvent>
#include <QAbstractSpinBox>
#include <QApplication>
#include <QLineEdit>
#include <QPlainTextEdit>
#include <QTextEdit>
#include <QMouseEvent>
#include <QWheelEvent>

#include "term/emulator.h"
#include <QResizeEvent>

#include "input/input_router.h"
#include "platform/platform.h"
#include "term/colour_scheme.h"
#include "term/font_catalog.h"
#include "term/grapheme.h"
#include "model/preset.h"

/*
 * Matches bssh_preset_t's default, so a view built before any settings are
 * resolved is already showing the size a session will resolve to rather
 * than jumping one point the moment it connects.
 */
static const int BSSH_DEFAULT_POINT_SIZE = 11;

/*
 * Half a second on, half off -- the rate every other terminal uses, and
 * the one people read as "here is the cursor" rather than as a fault.
 */
static const int BSSH_CURSOR_BLINK_MS = 500;
/* SGR 5's half period: lit, then dark, a blink a second as in xterm. */
static const int BSSH_TEXT_BLINK_MS = 500;


/*
 * Space kept clear at the edges for the focused-pane border (sec 8.3).
 * Without it the border is drawn over the first column and the last, and
 * the leftmost pixel of every line in the focused pane is clipped -- which
 * looks like a rendering fault in the pane the user is working in, the one
 * place they are most likely to notice.
 */
static const int BSSH_GRID_INSET_PX = 1;

/*
 * The placeholder drawn into the empty grid. It exists to prove the cell
 * metrics are right -- it is painted one cell at a time, exactly the way
 * the emulator's row renderer will paint at M2, so a wrong advance width
 * shows up as visibly uneven spacing rather than as a subtle bug later.
 */
static const char *const BSSH_PLACEHOLDER = "BeerSSH -- no session (M0 skeleton)";

namespace {

/*
 * The layer over a pane (paint_over()). Transparent to the pointer, which
 * keeps it out of drops too -- Qt finds a drop target with childAt(),
 * which passes over such a widget -- and it needs no repaint of its own:
 * repainting the view repaints the children over the region.
 */
class pane_overlay : public QWidget {
public:
	explicit pane_overlay(bssh_terminal_view *view) : QWidget(view), m_view(view) {
		setAttribute(Qt::WA_TransparentForMouseEvents);
		setAttribute(Qt::WA_NoSystemBackground);
		setFocusPolicy(Qt::NoFocus);
	}

protected:
	void paintEvent(QPaintEvent *) override {
		QPainter painter(this);
		m_view->paint_over(painter);
	}

private:
	bssh_terminal_view *m_view;
};

} /* namespace */

bssh_terminal_view::bssh_terminal_view(QWidget *parent)
    : QWidget(parent),
      m_dragging_handle(-1),
      m_screen(nullptr),
      m_images(nullptr),
      m_scrollback(nullptr),
      m_reported_button(0),
      m_scroll_offset(0),
      m_scrollbar(nullptr),
      m_scrollbar_position(default_scrollbar_position()),
      m_overlay(nullptr),
      m_focus_border(false),
      m_being_dragged(false),
      m_drop_edge(-1),
      m_pointer_inside(false),
      m_pane_handle(false),
      m_click_count(0),
      m_last_click_line(-1),
      m_selecting(false),
      m_long_press(nullptr),
      m_selection_anchor_line(-1),
      m_selection_anchor_col(0),
      m_selection_focus_line(-1),
      m_selection_focus_col(0),
      m_current_match(-1),
      m_emulator(nullptr),
      m_input_router(nullptr),
      m_font_size(BSSH_DEFAULT_POINT_SIZE),
      m_font_zoom(0),
      m_pinch_scale(1.0),
      m_cursor_style(QStringLiteral("block")),
      m_cursor_on(true),
      m_cursor_blink_wanted(false),
      m_maybe_pane_drag(false),
      m_input_mode(bssh_default_input_mode()),
      m_scroll_dragging(false),
      m_scroll_drag_moved(false),
      m_scroll_drag_start_offset(0),
      m_move_dragging(false),
      m_move_drag_moved(false),
      m_colscroll_dragging(false),
      m_colscroll_moved(false),
      m_blink_timer(nullptr),
      m_background(QColor(0x1c, 0x1c, 0x1c)),
      m_foreground(QColor(0xd0, 0xd0, 0xd0)),
      m_reverse_video(false),
      m_content_revision(1),
      m_raise_contrast(true),
      m_text_brightness(100),
      m_focus_follows_mouse(false),
      m_cell_width(1),
      m_cell_height(1),
      m_baseline(0),
      m_cols(0),
      m_rows(0) {
	m_spoken_output = new bssh_spoken_output(
	        [this](qint64 from) {
		        auto *self = dynamic_cast<bssh_terminal_accessible *>(QAccessible::queryAccessibleInterface(this));
		        return self ? self->rows_from(from) : bssh_spoken_rows_t();
	        },
	        [this](const QString &text) { say(text); }, this);

	/*
	 * The default from the curated set (sec 9.2), by form factor: the
	 * condensed face on a touch-primary device, where the extra columns
	 * are the difference between a usable and an unusable width, and the
	 * legibility-first one everywhere else. Same set both ways -- only the
	 * starting choice differs, so a profile that names a font still means
	 * the same thing on either.
	 *
	 * The catalog degrades on its own when none of the set is installed,
	 * so this is safe before any font has been fetched or bundled.
	 */
	set_colour_scheme(QString());

	/*
	 * A host that never chose a scheme follows the app's appearance (sec
	 * 6.2): white on black while it is dark, black on white while light.
	 */
	connect(bssh_theme::instance(), &bssh_theme::appearance_applied, this, [this] {
		if (!m_scheme_follows_default) return;

		const QString now = bssh_colour_scheme_catalog::instance().default_id();
		if (now == m_scheme_id) return;

		m_scheme_id = now;
		reload_colour_scheme();
	});

	/*
	 * The scrollbar, built now and shown when asked for (sec 8.3). A
	 * child of this widget rather than a sibling, so the grid arithmetic
	 * that has to account for it lives with the code that does the
	 * arithmetic.
	 *
	 * Dragging it scrolls the view rather than the other way round: the
	 * offset is the view's, and scroll_by() is what already tells the
	 * emulator and the repaint about it.
	 */
	/*
	 * Files and text can be dropped here (sec 6.4). A session payload is
	 * refused, so a tab dragged from another window still reaches the
	 * window that knows how to adopt it (sec 8.4).
	 */
	setAcceptDrops(true);

	m_scrollbar = new QScrollBar(Qt::Vertical, this);
	m_scrollbar->setVisible(m_scrollbar_position != SCROLLBAR_NONE);

	/* Made after the bar, so it is stacked above it; the corner and the
	 * drawer come later still and stay above this. */
	m_overlay = new pane_overlay(this);
	m_overlay->setGeometry(rect());

	connect(m_scrollbar, &QScrollBar::valueChanged, this, [this](int value) {
		const int history = m_scrollback ? m_scrollback->count() : 0;
		const int wanted = qBound(0, history - value, history);

		if (wanted == m_scroll_offset) return;
		scroll_by(wanted - m_scroll_offset);
	});

	/*
	 * Press-and-hold opens the menu where there is no right button to
	 * open it with. The gesture itself is bssh_long_press, shared with
	 * the host list, because Qt does not provide it and writing the timer
	 * out twice is the shape this project keeps unpicking.
	 */
	m_long_press = new bssh_long_press(this, this);
	connect(m_long_press, &bssh_long_press::triggered, this, [this](const QPoint &at) {
		/*
		 * NOT the guard the right button gets, and the difference is
		 * the gesture rather than the platform. A right-click is
		 * something the remote asked for and can act on, so it belongs
		 * to a program that grabbed the mouse. A LONG PRESS is not a
		 * thing the remote has any concept of -- no terminal protocol
		 * carries it -- so it cannot be the remote's to take, and
		 * suppressing it left a phone with no menu, no clipboard and no
		 * way to reach either (sec 6.4).
		 */

		/*
		 * And it SELECTS first, which is sec 6.4's touch model: "long
		 * press then drag handles". The menu that follows carries Copy,
		 * so the press that opens it also gives it something to copy --
		 * before this, Copy on a phone was enabled only if the user had
		 * already dragged out a selection, and a drag is the gesture
		 * scrolling needs.
		 *
		 * The word rather than a point, because a zero-width selection
		 * is not one and because a path is what people reach for in a
		 * terminal. Handles adjust it from there.
		 */
		qint64 line = 0;
		int col = 0;
		if (!has_selection() && cell_at(mapFromGlobal(at), line, col)) {
			select_word_at(line, col);
		}

		emit context_menu_requested(at);
	});

	m_font_id = bssh_font_catalog::instance().default_id();
	m_font = bssh_font_catalog::make_font(
	        bssh_font_catalog::instance().family_for(m_font_id), font_point_size(),
	        default_font_ligatures());

	setFocusPolicy(Qt::StrongFocus);

	/*
	 * Pinch-to-zoom (sec 9.5). Grabbed rather than recognised by hand:
	 * Qt's own recogniser wants two touch points and reports a scale,
	 * and a hand-rolled one would be a second answer to "what is a
	 * pinch" living in a terminal widget.
	 *
	 * It does not disturb the one-finger gestures sec 8.7's input
	 * selector routes. Those arrive as the mouse events Qt synthesises
	 * from the primary touch point, and the pinch recogniser needs a
	 * second point before it claims anything -- so a scroll, a select,
	 * a pane move and a column pan all reach mousePressEvent exactly as
	 * they did.
	 */
	grabGesture(Qt::PinchGesture);

	/*
	 * Assistive technology sees a terminal rather than an anonymous
	 * rectangle from here on (sec 14, M11). Installed from the view's own
	 * constructor rather than from main() so that a terminal built in a
	 * test is accessible too -- which is the only place this gets
	 * exercised without a screen reader attached.
	 */
	bssh_terminal_accessible::install();
	setAccessibleName(QStringLiteral("Terminal"));
	/* On for mode 1003, which asks for the pointer with no button held. */
	setMouseTracking(true);
	/* Without this Qt never routes input-method events here at all. */
	setAttribute(Qt::WA_InputMethodEnabled);
	setAttribute(Qt::WA_OpaquePaintEvent);
	update_metrics();

	/*
	 * Compute the grid up front rather than waiting for the first
	 * resizeEvent. Qt does not deliver one to a widget that has never
	 * been shown, so without this the view reports a 0x0 grid until it is
	 * mapped -- and anything that arrives in the meantime (an SSH banner
	 * beats the first paint comfortably) gets trimmed away against a row
	 * count of zero. The emission is a no-op here: nothing can be
	 * connected to a widget still inside its own constructor.
	 */
	recompute_grid();
}


void bssh_terminal_view::set_font_id(const QString &id, int point_size) {
	bssh_font_catalog &catalog = bssh_font_catalog::instance();

	/*
	 * Through effective_id, so this agrees with the picker and with
	 * whatever decides to record an override. An empty value means "the
	 * default", not "no font": every shipped preset leaves the font unset
	 * (sec 10.4), and treating that as a request would drop into the
	 * fallback chain and render every default host in DejaVu.
	 */
	m_font_id = catalog.effective_id(id);

	m_font_size = point_size > 0 ? point_size : BSSH_DEFAULT_POINT_SIZE;

	/*
	 * The zoom is deliberately NOT cleared here. This is the path a
	 * resolve takes -- a preset edit, a host reopened, a pane rebuilt --
	 * and a user who has made this session's text bigger has not asked
	 * for it back every time one of those happens. It is re-clamped
	 * against the new base instead, which is what rebuild_font does.
	 */
	rebuild_font();
}

int bssh_terminal_view::font_point_size() const {
	return qBound(BSSH_PRESET_MIN_POINT_SIZE, m_font_size + m_font_zoom,
	               BSSH_PRESET_MAX_POINT_SIZE);
}

void bssh_terminal_view::set_font_zoom(int steps) {
	if (steps == m_font_zoom) return;

	/*
	 * Stored as asked and clamped in ONE place, rebuild_font, which is
	 * the only code here that knows the base. Clamping in both would be
	 * two answers to one question, and the narrower of them would win
	 * silently.
	 */
	m_font_zoom = steps;
	rebuild_font();
}

void bssh_terminal_view::rebuild_font() {
	bssh_font_catalog &catalog = bssh_font_catalog::instance();

	/*
	 * The one clamp, and it is applied to the ZOOM rather than to the
	 * sum. Bounding only the sum leaves the stored steps climbing while
	 * the drawn size stands still, so the first few steps back do
	 * nothing -- which reads, from the keyboard, as the zoom having
	 * broken. It also re-clamps after a RESOLVE, since a new base can
	 * leave a zoom that was legal against the old one out of range.
	 */
	m_font_zoom = qBound(BSSH_PRESET_MIN_POINT_SIZE - m_font_size, m_font_zoom,
	                      BSSH_PRESET_MAX_POINT_SIZE - m_font_size);

	m_font = bssh_font_catalog::make_font(catalog.family_for(m_font_id),
	                                       font_point_size(),
	                                       default_font_ligatures());

	/*
	 * A different font is a different cell size, which is a different
	 * column count, which the remote end has to be told about -- so this
	 * goes all the way through to window-change (sec 9.5). Changing the
	 * font without that leaves the shell laying out for the old width.
	 */
	update_metrics();
	recompute_grid();
	update();
}

void bssh_terminal_view::remeasure_cell() {
	/*
	 * The same three steps a font change takes, and for the same reason:
	 * a different cell is a different column count, which the remote has
	 * to be told about.
	 */
	update_metrics();
	recompute_grid();
	update();
}

void bssh_terminal_view::set_colour_scheme(const QString &id) {
	m_scheme_follows_default = id.isEmpty();
	const QString wanted = bssh_colour_scheme_catalog::instance().effective_id(id);
	if (wanted == m_scheme_id) return;

	m_scheme_id = wanted;
	reload_colour_scheme();
}

void bssh_terminal_view::reload_colour_scheme() {
	const bssh_colour_scheme_catalog &catalog = bssh_colour_scheme_catalog::instance();

	/*
	 * An unknown scheme draws in the default rather than in nothing. The
	 * id is kept as asked for, so the picker can still show what the
	 * profile wanted and say it is not in this build (sec 10.1).
	 */
	const bssh_colour_scheme_t *scheme = catalog.by_id(m_scheme_id);
	if (!scheme) scheme = catalog.by_id(catalog.default_id());
	if (!scheme) return;

	m_chosen_scheme = *scheme;
	apply_program_colours();
}

const bssh_program_colour_t *bssh_terminal_view::program_colour(int which) const {
	if (!m_emulator) return nullptr;
	const bssh_program_colour_t *colour = &m_emulator->program_colours().now[which];
	return colour->state == BSSH_COLOUR_DEFAULT ? nullptr : colour;
}

/* The scheme chosen, with what the program has set over it. */
void bssh_terminal_view::apply_program_colours() {
	m_scheme = m_chosen_scheme;
	const auto over = [this](int which, QRgb &mine) {
		const bssh_program_colour_t *set = program_colour(which);
		if (set && set->state == BSSH_COLOUR_SET) mine = 0xff000000 | set->rgb;
		return set;
	};
	for (int i = 0; i < 16; ++i) over(i, m_scheme.ansi[i]);
	over(BSSH_COLOUR_FOREGROUND, m_scheme.foreground);
	over(BSSH_COLOUR_BACKGROUND, m_scheme.background);
	const bssh_program_colour_t *cursor = over(BSSH_COLOUR_CURSOR, m_scheme.cursor);
	if (cursor && cursor->state == BSSH_COLOUR_DYNAMIC) m_scheme.cursor = m_scheme.foreground;
	m_background = QColor(m_scheme.background);
	m_foreground = QColor(m_scheme.foreground);
	update();
}

void bssh_terminal_view::set_cursor_style(const QString &style) {
	/*
	 * Anything unrecognised is a block. The value comes from a config file
	 * a person can type into (sec 10.6), so "blok" has to render as
	 * something rather than as no cursor at all.
	 */
	const QString wanted = style.isEmpty() ? QStringLiteral("block") : style.toLower();
	if (wanted == m_cursor_style) return;

	m_cursor_style = wanted;
	update();
}

void bssh_terminal_view::set_cursor_blink(bool blink) {
	if (blink == m_cursor_blink_wanted) return;

	m_cursor_blink_wanted = blink;
	sync_blink_timer();
}

void bssh_terminal_view::set_reverse_video(bool reverse) {
	if (reverse == m_reverse_video) return;

	/*
	 * Reverse video on and straight off again is a visual bell: it is
	 * terminfo's `flash` for xterm, `\E[?5h$<100/>\E[?5l`, which screen
	 * sends for every bell under `vbell on` (Debian's /etc/screenrc) and
	 * vim under `visualbell`. Both halves arrive in one read, so the
	 * reversed screen was shown for a frame at most -- and showed only
	 * the default colours reversed. The holder, 2026-11-23, in screen:
	 * "does not invert the whole terminal like other terminals",
	 * "only flashing a frame". So a pulse shorter than a flash rings
	 * the flash, which inverts everything for long enough to see.
	 */
	if (reverse) {
		m_reverse_since.start();
	} else if (m_reverse_since.isValid() && m_reverse_since.elapsed() < reverse_pulse_ms) {
		flash_bell();
	}
	m_reverse_video = reverse;
	update();
}

void bssh_terminal_view::flash_bell() {
	if (!m_bell_timer) {
		m_bell_timer = new QTimer(this);
		m_bell_timer->setSingleShot(true);
		connect(m_bell_timer, &QTimer::timeout, this, [this] {
			m_bell_flash = false;
			update();
		});
	}
	/* A burst of bells is one flash, held from the last, not a strobe. */
	m_bell_flash = true;
	m_bell_timer->start(bell_flash_ms);
	update();
}

/*
 * The text-blink timer runs while the last paint drew a blinking cell,
 * and stops -- on the lit half -- once none is drawn, so a screen with
 * nothing blinking wakes nobody.
 */
void bssh_terminal_view::sync_text_blink(bool painted_blink) {
	if (painted_blink == (m_text_blink_timer != nullptr)) return;
	if (!painted_blink) {
		delete m_text_blink_timer;
		m_text_blink_timer = nullptr;
		m_text_blink_on = true;
		return;
	}
	m_text_blink_timer = new QTimer(this);
	m_text_blink_timer->setInterval(BSSH_TEXT_BLINK_MS);
	connect(m_text_blink_timer, &QTimer::timeout, this, [this] {
		m_text_blink_on = !m_text_blink_on;
		/* Hidden, nothing paints to stop it: stop it here. */
		if (!isVisible()) {
			sync_text_blink(false);
			return;
		}
		update();
	});
	m_text_blink_timer->start();
}

void bssh_terminal_view::sync_blink_timer() {
	/*
	 * Only the FOCUSED terminal blinks (sec 10.2). Four panes each
	 * animating a cursor is four things moving on a screen where one of
	 * them is the one you are typing into -- the movement is meant to
	 * say "here", and it says nothing when everything says it. It is
	 * also four timers waking twice a second on a phone, which sec 5.1
	 * cares about for its own reasons.
	 */
	const bool running = m_cursor_blink_wanted && hasFocus();
	if (running == (m_blink_timer != nullptr)) return;

	if (!running) {
		delete m_blink_timer;
		m_blink_timer = nullptr;

		/*
		 * Left ON when blinking stops, never wherever the phase happened
		 * to be: a cursor that switches off and stays off looks like a
		 * session that has died.
		 */
		m_cursor_on = true;
		update();
		return;
	}

	m_blink_timer = new QTimer(this);
	m_blink_timer->setInterval(BSSH_CURSOR_BLINK_MS);
	connect(m_blink_timer, &QTimer::timeout, this, [this] {
		m_cursor_on = !m_cursor_on;

		/*
		 * Repaints the cursor cell rather than the whole grid. A full
		 * repaint twice a second, per pane, on a phone, to animate one
		 * cell is exactly the kind of idle wakeup sec 5.1 cares about.
		 */
		if (!m_screen) return;
		update(cursor_cell_rect());
	});
	m_blink_timer->start();
}

QRect bssh_terminal_view::cursor_cell_rect() const {
	if (!m_screen) return QRect();

	/*
	 * In the same coordinates the cursor is drawn in. A region that did
	 * not match left a band of the cursor cell never repainted while it
	 * blinked -- twice a second, until a full update came.
	 */
	return QRect(grid_origin_x() + visual_column(m_screen->cursor_row(), m_screen->cursor_col()) * m_cell_width,
	             BSSH_GRID_INSET_PX + m_screen->cursor_row() * m_cell_height,
	             m_cell_width, m_cell_height);
}

void bssh_terminal_view::hold_cursor_on() {
	/*
	 * The blink restarts from ON at every keystroke and every piece of
	 * output. It ran on its own clock before, so half of all typing
	 * landed while the cursor was off: the character appeared with no
	 * cursor after it, and the cursor came back on the timer's schedule
	 * rather than the typist's. Editors and other terminals hold it
	 * solid while something is happening for that reason.
	 */
	if (!m_blink_timer) return;

	m_blink_timer->start();
	if (m_cursor_on) return;

	m_cursor_on = true;
	update(cursor_cell_rect());
}

QString bssh_terminal_view::font_substitution_note() const {
	return bssh_font_catalog::instance().substitution_note(m_font_id);
}

const QFont &bssh_terminal_view::cell_font(const QString &family, bool bold, bool italic) const {
	/*
	 * The key carries the attributes because a bold face is a different
	 * font object, and the family because the fallback chain can change it
	 * from one cell to the next -- a line of box drawing followed by CJK
	 * followed by ASCII is three families in one row.
	 */
	const QString key = family + (bold ? QLatin1Char('B') : QLatin1Char('b'))
	                           + (italic ? QLatin1Char('I') : QLatin1Char('i'));

	const auto cached = m_font_cache.constFind(key);
	if (cached != m_font_cache.constEnd()) return cached.value();

	QFont font = bssh_font_catalog::make_font(family, font_point_size(),
	                                          default_font_ligatures());
	font.setBold(bold);
	font.setItalic(italic);

	/*
	 * Forced onto the cell grid. Drawing a whole run in one call means Qt
	 * advances by the font's own metrics, which are fractional, while the
	 * cell is a whole number of device pixels (sec 9.5) -- so a run of
	 * eighty characters would drift steadily away from its columns.
	 * Absolute letter spacing pins each advance to exactly one cell, and
	 * is why runs can be drawn at all rather than one glyph at a time.
	 */
	const QFontMetricsF metrics(font);
	const qreal natural = metrics.horizontalAdvance(QLatin1Char('W'));
	font.setLetterSpacing(QFont::AbsoluteSpacing, m_cell_width - natural);

	return *m_font_cache.insert(key, font);
}

/*
 * Attaching a different screen, scrollback or image store is a content
 * change, and each of these bumps the revision to say so.
 *
 * It is the revision that invalidates the accessibility layer's cache of
 * the flattened text (terminal_accessible.cpp), and only
 * on_screen_damaged() used to move it. So a view pointed at another
 * session's screen went on reporting the first session's text to a
 * screen reader until something happened to damage the new one.
 *
 * NOT REACHABLE IN THE APP TODAY, and saying so is the point rather than
 * a hedge: bssh_pane_container::rebuild() constructs a fresh view for
 * every pane, so no view is ever re-attached and the cache is new each
 * time. The contract was therefore true by an accident of how panes are
 * rebuilt rather than by anything here -- which is the shape sec 12.4
 * already records for the scrollbar that tracked its history correctly
 * because two of three signal sites happened to damage the screen as a
 * side effect. A consumer that is right by coincidence looks exactly
 * like a wired one.
 *
 * Found by the sibling qtty asking its own question of a GATE rather
 * than a payload: its frame scheduler compared image COUNTS to decide
 * whether to send a frame, so a picture repainted in place was computed
 * correctly and never transmitted. This is the same fault in the same
 * position -- a change detector reading a property that does not change
 * when the content does.
 */
void bssh_terminal_view::attach_screen(const bssh_screen *screen) {
	if (m_screen != screen) ++m_content_revision;

	m_screen = screen;
	update();
}

void bssh_terminal_view::attach_images(const bssh_image_store *images) {
	if (m_images != images) ++m_content_revision;

	m_images = images;
	update();
}

void bssh_terminal_view::attach_scrollback(const bssh_scrollback *scrollback) {
	if (m_scrollback != scrollback) ++m_content_revision;

	m_scrollback = scrollback;
	update();
}

/*
 * Which piece a placeholder cell is: its image id from the foreground
 * colour (24 bits, or 8 from the 256-colour palette) and a third mark's
 * top byte, its placement id from the underline colour, its row and
 * column from the first two marks. A cell with marks missing takes them
 * from the placeholder to its left with the same colours, one column on,
 * as kitty's rules say.
 */
bssh_kitty_placeholder_t bssh_terminal_view::draw_kitty_placeholder(QPainter &painter, const bssh_cell_t &cell,
                                                                    const bssh_kitty_placeholder_t &left,
                                                                    const QRect &target) const {
	bssh_kitty_placeholder_t here;
	here.valid = true;
	const auto colour_id = [](const bssh_color_t &colour) -> int {
		if (colour.kind == bssh_color_t::RGB) return int(colour.rgb & 0xffffff);
		if (colour.kind == bssh_color_t::INDEXED) return colour.index;
		return 0;
	};
	here.fg = colour_id(cell.fg);
	here.ul = colour_id(cell.underline_colour());

	char32_t chars[8];
	const int count = bssh_grapheme_chars(cell.ch, chars, 8);
	int marks[3] = { -1, -1, -1 };
	for (int i = 1; i < count && i <= 3; ++i) {
		marks[i - 1] = bssh_kitty_diacritic_value(chars[i]);
		if (marks[i - 1] < 0) break;
	}
	const bool same = left.valid && left.fg == here.fg && left.ul == here.ul;
	if (marks[0] >= 0 && marks[1] >= 0) {
		here.row = marks[0];
		here.col = marks[1];
		here.top = qMax(0, marks[2]);
	} else if (marks[0] >= 0) {
		here.row = marks[0];
		const bool follows = same && left.row == here.row;
		here.col = follows ? left.col + 1 : 0;
		here.top = follows ? left.top : 0;
	} else {
		here.row = same ? left.row : 0;
		here.col = same ? left.col + 1 : 0;
		here.top = same ? left.top : 0;
	}

	if (!m_emulator) return here;
	const int image_id = int((quint32(here.top) << 24) | quint32(here.fg));
	QImage image;
	int cols = 0, rows = 0;
	if (!m_emulator->kitty_virtual_placement(image_id, here.ul, &image, &cols, &rows)) return here;
	if (here.row >= rows || here.col >= cols) return here;

	/* Fitted into the placement's cells, its shape kept, centred. */
	const qreal box_w = qreal(cols) * m_cell_width;
	const qreal box_h = qreal(rows) * m_cell_height;
	const qreal scale = qMin(box_w / image.width(), box_h / image.height());
	const QRectF drawn((box_w - image.width() * scale) / 2, (box_h - image.height() * scale) / 2,
	                   image.width() * scale, image.height() * scale);
	const QRectF piece = QRectF(here.col * m_cell_width, here.row * m_cell_height, m_cell_width, m_cell_height)
	                             .intersected(drawn);
	if (piece.isEmpty()) return here;
	const QRectF source((piece.x() - drawn.x()) / scale, (piece.y() - drawn.y()) / scale,
	                    piece.width() / scale, piece.height() / scale);
	const QRectF into(target.x() + piece.x() - here.col * m_cell_width, target.y() + piece.y() - here.row * m_cell_height,
	                  piece.width(), piece.height());
	painter.drawImage(into, image, source);
	return here;
}

/*
 * A widget position as DECSET 1016 counts it: pixels from the grid's top
 * left, clamped inside the grid, which is where a report may point.
 */
QPoint bssh_terminal_view::grid_pixel(const QPoint &at) const {
	const int x = at.x() - grid_origin_x();
	const int y = at.y() - BSSH_GRID_INSET_PX;
	return QPoint(qBound(0, x, qMax(0, m_cols * m_cell_width - 1)), qBound(0, y, qMax(0, m_rows * m_cell_height - 1)));
}

void bssh_terminal_view::show_pointer(const QString &name) {
	if (name.isEmpty()) {
		unsetCursor();
	} else {
		setCursor(QCursor(Qt::CursorShape(bssh_pointer_qt_shape(name))));
	}
}

void bssh_terminal_view::attach_emulator(bssh_emulator *emulator) {
	if (m_emulator == emulator) return;

	disconnect(m_alternate_screen_connection);
	disconnect(m_scrollback_connection);
	disconnect(m_pointer_connection);
	disconnect(m_colours_connection);
	m_emulator = emulator;
	if (m_emulator)
		m_colours_connection = connect(m_emulator, &bssh_emulator::program_colours_changed, this,
		                               &bssh_terminal_view::apply_program_colours);
	apply_program_colours();
	if (!m_emulator) show_pointer(QString());

	/*
	 * Entering the alternate screen takes the history away (see
	 * available_history), so a view left scrolled back when a program
	 * starts has to come forward -- otherwise the shell stays on screen
	 * over the program that just took it.
	 *
	 * Wired here rather than left to whoever connects damaged(), because
	 * the rule is the view's own: a view attached by a test, or by any
	 * future caller that does not happen to wire damage, would otherwise
	 * keep an offset it is no longer entitled to.
	 */
	if (m_emulator) {
		m_alternate_screen_connection =
		        connect(m_emulator, &bssh_emulator::alternate_screen_changed,
		                 this, [this] { set_scroll_offset(m_scroll_offset); });

		/*
		 * And when the history itself changes size. This signal had no
		 * listener anywhere in the tree: pushing and popping happen to
		 * damage the screen, so on_screen_damaged() kept the bar honest
		 * by accident -- but set_scrollback_lines() trims the ring with
		 * no damage at all, so lowering a host's scrollback while the
		 * view was scrolled back left the bar advertising history that
		 * had been dropped, and the offset pointing past the end of what
		 * was left. Blank rows under a scrollbar claiming otherwise,
		 * until the next byte of output repaired it.
		 */
		/*
		 * OSC 22: the pointer the program asks for over its screen
		 * (term/pointer_shape.h). Empty is the view's own, the arrow.
		 */
		m_pointer_connection = connect(m_emulator, &bssh_emulator::pointer_shape_changed, this,
		                               [this](const QString &name) { show_pointer(name); });
		show_pointer(m_emulator->pointer_shape());

		m_scrollback_connection =
		        connect(m_emulator, &bssh_emulator::scrollback_changed, this, [this] {
			/*
			 * The same three things this used to do, plus the two
			 * it did not: the content revision and the reader's
			 * event. A trim changes what the terminal HAS, which
			 * is a content change whether or not a cell was
			 * damaged.
			 */
			drop_evicted_selection();
			drop_evicted_find_matches();
			/*
			 * But not a repaint where the view is on the live screen:
			 * every line output pushes off the top says this, and the
			 * screen it leaves behind is moved and damaged on its own
			 * (on_rows_scrolled). Repainting here undid that, so a
			 * build log drew the whole terminal for every frame of it.
			 */
			if (m_scroll_offset == 0 && !QAccessible::isActive()) {
				++m_content_revision;
				sync_scrollbar();
				return;
			}
			note_content_changed();
		});
	}

	sync_scrollbar();
	update();
}

int bssh_terminal_view::available_history() const {
	/*
	 * The alternate screen has no history of its own -- libvterm pushes
	 * nothing off it -- so everything in the scrollback belongs to the
	 * shell UNDERNEATH the full-screen program. Showing it is not
	 * scrolling back; it is drawing the shell's output over vim's screen.
	 * The lines are kept rather than dropped: leaving the program gives
	 * them back, which is the whole point of the alternate screen.
	 */
	if (m_emulator && m_emulator->alternate_screen()) return 0;

	return m_scrollback ? m_scrollback->count() : 0;
}

bool bssh_terminal_view::jump_to_prompt(int direction) {
	if (!m_screen) return false;
	const int cols = m_screen->cols();
	const auto prompt_on = [this, cols](qint64 line) {
		for (int col = 0; col < cols; ++col)
			if (cell_for_line(line, col).style & bssh_cell_t::PROMPT) return true;
		return false;
	};
	const qint64 history = m_scrollback ? m_scrollback->count() : 0;
	const qint64 first = history_base() + history - available_history();
	const qint64 last = history_base() + history + m_screen->rows() - 1;
	const qint64 top = line_for_row(0);
	const auto starts = [&](qint64 line) {
		return prompt_on(line) && (line == first || !prompt_on(line - 1));
	};

	for (qint64 line = top + (direction < 0 ? -1 : 1); line >= first && line <= last;
	     line += direction < 0 ? -1 : 1) {
		if (!starts(line)) continue;
		/* That line at the top, or the live screen where it is on it. */
		set_scroll_offset(int(qMax<qint64>(0, history_base() + history - line)));
		return true;
	}
	return false;
}

void bssh_terminal_view::set_scroll_offset(int lines) {
	const int clamped = qBound(0, lines, available_history());

	if (clamped == m_scroll_offset) return;

	m_scroll_offset = clamped;

	/*
	 * The bar follows the view however the view was scrolled -- a wheel,
	 * Shift+PageUp, a click that jumped to live. A bar that only moved
	 * when dragged would sit still while the terminal scrolled under it.
	 */
	sync_scrollbar();
	update();

	/* Another part is in sight, which is read by reading it. */
	say(QString());
}

void bssh_terminal_view::scroll_by(int lines) {
	set_scroll_offset(m_scroll_offset + lines);
}

void bssh_terminal_view::set_focus_border(bool focused) {
	if (m_focus_border == focused) return;

	m_focus_border = focused;
	update();
}

void bssh_terminal_view::scroll_to_live() {
	set_scroll_offset(0);
}

bool bssh_terminal_view::event(QEvent *event) {
	/*
	 * The window became, or stopped being, the active one: the corner
	 * shows only on an active window (sec 8.7a). These reach every child;
	 * ActivationChange, tried first, reached only the window itself.
	 */
	if (event->type() == QEvent::WindowActivate || event->type() == QEvent::WindowDeactivate)
		sync_corner();

	/*
	 * Every key is the remote's but the chords the router keeps (sec 6.1).
	 * Qt asks the focused widget first, as ShortcutOverride, before any
	 * window shortcut or menu mnemonic may take a key; unanswered, the
	 * menu bar's &File, &Edit, &View, &Settings and &Help took Alt+F, E,
	 * V, S and H from the shell -- Alt+F is readline's forward-word.
	 * Claimed here, the key comes to keyPressEvent as a key. The window's
	 * own shortcuts are built from the same bindings the router steals
	 * (main_window.cpp), so they still fire; nothing else can.
	 */
	if (event->type() == QEvent::ShortcutOverride) {
		QKeyEvent *key = static_cast<QKeyEvent *>(event);
		if (!bssh_input_router::is_stolen(key->key(), key->modifiers())) {
			event->accept();
			return true;
		}
	}

	/*
	 * Pinch-to-zoom (sec 9.5). Qt recognises the gesture from the touch
	 * points and delivers it here; there is no pinchEvent() to override.
	 *
	 * It emits the SAME signal Ctrl+wheel and the Text Size menu emit,
	 * so every question already settled about zooming stays settled: the
	 * session owns the number, the clamp lives in rebuild_font, and the
	 * host keeps it (sec 9.5). This adds an input route and decides
	 * nothing else.
	 */
	if (event->type() == QEvent::Gesture) {
		QGestureEvent *gestures = static_cast<QGestureEvent *>(event);
		if (QGesture *found = gestures->gesture(Qt::PinchGesture)) {
			QPinchGesture *pinch = static_cast<QPinchGesture *>(found);
			handle_pinch(pinch->scaleFactor());
			gestures->accept(Qt::PinchGesture);
			return true;
		}
	}

	return QWidget::event(event);
}

/*
 * Tab and Shift+Tab are the shell's -- completion, and back through a
 * menu of them -- not a way to move focus to the next widget. Qt offers
 * them to focusNextPrevChild() before keyPressEvent sees them, and with a
 * second tab open the pane's tab bar took focus and the key with it: "tab
 * key is being caught by the gui" (the holder, 2026-11-17). Answering no
 * hands the key on as a key.
 */
bool bssh_terminal_view::focusNextPrevChild(bool) {
	return false;
}

void bssh_terminal_view::handle_pinch(qreal change) {
	/*
	 * A step per 20% of scale, accumulated from the INCREMENTAL factor
	 * each update carries rather than from the gesture's total.
	 *
	 * That choice is what makes this testable at all, and it is not a
	 * compromise. Reading the total needs to know where each pinch
	 * BEGAN, and a gesture's state is set by Qt's recogniser through
	 * private friends -- no test can produce a GestureStarted, so the
	 * reset branch would have been the one thing here nothing could
	 * reach. Accumulating instead has no beginning to detect: a new
	 * pinch simply continues from whatever fraction of a step was left
	 * over, which is at most one step's worth and is what a user who
	 * pinches twice in the same direction would expect anyway.
	 *
	 * Steps rather than a continuous scale because the zoom is an
	 * integer point-size offset (sec 9.5): the grid is whole cells and
	 * there is no half a point to show. A continuous factor would have
	 * to be rounded to these same steps one layer further from the
	 * thing that owns them.
	 */
	static const qreal step = 1.2;

	if (change <= 0.0) return;
	if (m_pinch_scale <= 0.0) m_pinch_scale = 1.0;

	m_pinch_scale *= change;

	int steps = 0;
	while (m_pinch_scale >= step) {
		m_pinch_scale /= step;
		++steps;
	}
	while (m_pinch_scale <= 1.0 / step) {
		m_pinch_scale *= step;
		--steps;
	}

	if (steps != 0) emit zoom_requested(steps);
}

/* Held keys in the emulator's bits, for a report to the remote. */
static quint8 report_modifiers(Qt::KeyboardModifiers modifiers) {
	quint8 out = bssh_emulator::MOD_NONE;
	if (modifiers & Qt::ShiftModifier) out |= bssh_emulator::MOD_SHIFT;
	if (modifiers & Qt::AltModifier) out |= bssh_emulator::MOD_ALT;
	if (modifiers & Qt::ControlModifier) out |= bssh_emulator::MOD_CTRL;
	return out;
}

bool bssh_terminal_view::wheel_to_program(int notches, const QPoint &at,
                                          Qt::KeyboardModifiers modifiers) {
	if (!m_emulator) return false;
	if (m_emulator->mouse_reporting()) {
		qint64 line = 0;
		int col = 0;
		if (notches != 0 && cell_at(at, line, col)) {
			m_emulator->send_mouse_move(screen_row_for_line(line), col, report_modifiers(modifiers), grid_pixel(at));

			/*
			 * One report per notch, and PRESS only: a wheel has no
			 * release, and libvterm emits one for buttons 4 and 5 if
			 * asked, which every client would read as a second turn.
			 */
			const int button = notches > 0 ? 4 : 5;
			for (int i = 0; i < qAbs(notches); ++i) {
				m_emulator->send_mouse_button(button, true, report_modifiers(modifiers));
			}
		}
		return true;
	}

	/*
	 * A full-screen program that did not ask for the mouse -- less, man,
	 * git's pager, nano -- is given arrow keys for the wheel, three a
	 * notch, as Konsole, GNOME Terminal and kitty do ("alternate scroll").
	 * Its screen is the alternate one, which holds no history here, so the
	 * wheel otherwise did nothing at all inside the very programs a user
	 * most expects it to scroll (seen in less, 2026-11-02). Sent as keys,
	 * so the program's cursor-key mode decides how they are spelled.
	 */
	if (m_emulator->alternate_screen() && m_emulator->alternate_scroll()) {
		const int key = notches > 0 ? bssh_emulator::KEY_UP : bssh_emulator::KEY_DOWN;
		for (int i = 0; i < qAbs(notches) * 3; ++i) m_emulator->send_key(key, 0);
		return true;
	}
	return false;
}

void bssh_terminal_view::wheelEvent(QWheelEvent *event) {
	const int notches = event->angleDelta().y() / 120;

	/*
	 * Ctrl+wheel zooms, and it is tested FIRST -- before the remote's
	 * claim on the wheel below -- because that is the one place a user
	 * reaches for it. Text too small to read is most often text inside
	 * less, vim or htop, and those are exactly the programs that have
	 * turned mouse reporting on; a zoom that worked everywhere except
	 * there would be missing at the moment it is wanted.
	 *
	 * It steals nothing from the shell. A wheel is not a key, the remote
	 * hears no zoom either way, and Ctrl+wheel is what every other
	 * terminal does with this gesture.
	 */
	if (event->modifiers().testFlag(Qt::ControlModifier)) {
		if (notches != 0) emit zoom_requested(notches);
		event->accept();
		return;
	}

	/*
	 * When the remote asked for the mouse, the wheel is ITS wheel -- the
	 * same rule a click follows, and Shift is the same escape hatch
	 * (sec 6.4). This is how less, vim and htop scroll, and none of them
	 * has anything in this terminal's scrollback to offer instead: they
	 * are on the alternate screen, where the history belongs to the shell
	 * underneath. Without this the wheel did nothing at all inside a
	 * full-screen program, which is the one place a user reaches for it.
	 *
	 * Buttons 4 and 5 are wheel up and down. The position goes first
	 * because libvterm reports the wheel at the last position it was
	 * told about, so a wheel with no move ahead of it lands wherever the
	 * previous click did.
	 */
	/*
	 * On the desktop the mode decides too (sec 8.7a): Select and Scroll
	 * keep the wheel on this terminal's history, as they keep a drag
	 * local. Touch keeps the wheel the program's whatever the mode -- a
	 * mouse plugged into a phone scrolls vim, as it always has.
	 */
	const bool wheel_touch = bssh_platform::instance()
	                          && bssh_platform::instance()->is_touch_primary();
	const bool wheel_local = !wheel_touch && m_input_mode != BSSH_INPUT_CLICK;
	if (!wheel_local && !event->modifiers().testFlag(Qt::ShiftModifier)
	     && wheel_to_program(notches, event->position().toPoint(), event->modifiers())) {
		event->accept();
		return;
	}

	/*
	 * A full-screen program that did not ask for the mouse -- less, man,
	 * git's pager, nano -- is given arrow keys for the wheel, three a
	 * notch, as Konsole, GNOME Terminal and kitty do ("alternate scroll").
	 * Its screen is the alternate one, which holds no history here, so the
	 * wheel otherwise did nothing at all inside the very programs a user
	 * most expects it to scroll (seen in less, 2026-11-02). Sent as keys,
	 * so the program's cursor-key mode decides how they are spelled.
	 * Shift and the local modes keep the wheel local, as for a program
	 * that did ask.
	 */
	if (!m_scrollback) {
		QWidget::wheelEvent(event);
		return;
	}

	/*
	 * Three lines per notch, the usual desktop convention. Touch
	 * (QScroller, sec 6.4) will drive the same set_scroll_offset rather
	 * than growing a second scrolling path.
	 */
	if (notches != 0) scroll_by(notches * 3);

	event->accept();
}

/*
 * The xterm 256-colour palette: 16 system colours, a 6x6x6 cube, then 24
 * greys. Built rather than tabulated -- the cube and the ramp are exact
 * formulas, and a 256-entry literal is 256 chances to fat-finger one.
 *
 * The 16 system colours are the one part that is a choice rather than a
 * formula, and at M10 they become a preset-owned colour scheme (sec 10.2).
 */
void bssh_terminal_view::draw_images(QPainter &painter, int offset, bool below_text) const {
	if (!m_images) return;

	/*
	 * Cropped at the grid, which is what a terminal does with an image
	 * wider than the room left for it -- and what this did not do. The
	 * cull below is on ROWS only, so an image placed near the right edge,
	 * or one whose cell footprint the remote simply overstated, was drawn
	 * stretched across everything the widget would accept: the grid's own
	 * inset, the scrollbar's strip, and the partial row at the bottom.
	 * Most of that was invisible -- a QPainter on a widget is clipped to
	 * the widget, and a child scrollbar paints over its own rectangle
	 * afterwards -- so what it cost was fidelity and wasted rasterising
	 * on every repaint rather than a visible mess.
	 */
	painter.save();
	painter.setClipRect(0, 0, m_cols * m_cell_width, m_rows * m_cell_height);

	for (const bssh_image_placement_t &placement : m_images->placements()) {
		if ((placement.z < 0) != below_text) continue;

		/*
		 * Shifted by the scroll offset, so an image scrolled into history
		 * comes back with the text it was drawn beside. A negative row is
		 * an image above the live screen (sec 7's image scrollback); with
		 * the view scrolled back far enough it lands on screen again.
		 */
		const int row = placement.row + offset;
		if (row + placement.rows <= 0 || row >= m_rows) continue;

		/*
		 * Through the store rather than the field: a picture scrolled far
		 * enough back has been spilled to disk, and asking for it is what
		 * reads it back (sec 7.1). Null only if it could not be.
		 */
		const QImage image = m_images->image(placement);
		if (image.isNull()) continue;

		const QRect target(placement.col * m_cell_width,
		                    row * m_cell_height,
		                    placement.cols * m_cell_width,
		                    placement.rows * m_cell_height);
		painter.drawImage(target, image);
	}

	painter.restore();
}

QColor bssh_terminal_view::resolve(const bssh_color_t &color, const QColor &fallback) const {
	if (color.kind == bssh_color_t::RGB) return QColor(color.rgb);
	if (color.kind != bssh_color_t::INDEXED) return fallback;

	const int index = color.index;

	/*
	 * The low sixteen come from the host's colour scheme (sec 10.2); the
	 * cube and the grey ramp below do not, because they are exact formulas
	 * every terminal computes identically. A program asking for colour 137
	 * has asked for a particular RGB value, not for the user's taste, and
	 * recolouring those would make this terminal disagree with every
	 * other one about what 256-colour output looks like.
	 */
	/*
	 * Shared with the emulator, which has to give the same answer when a
	 * remote asks with OSC 4 -- a client quantising its own colours into
	 * this palette relies on the two agreeing exactly, and two copies of
	 * a formula is the way they stop.
	 */
	/* Those above sixteen a program may have set too. */
	if (index > 15) {
		const bssh_program_colour_t *set = program_colour(index);
		if (set && set->state == BSSH_COLOUR_SET) return QColor(QRgb(0xff000000 | set->rgb));
	}
	return QColor(bssh_palette_colour(m_scheme.ansi, index));
}

void bssh_terminal_view::update_metrics() {
	/*
	 * Every cached font carries a letter spacing computed from the cell
	 * width it was built against (see cell_font), and the key does not
	 * carry that width -- so a stale entry is indistinguishable from a
	 * fresh one. This is the only function that moves m_cell_width, so
	 * clearing here makes "no cached font outlives the width it was built
	 * against" an invariant rather than a duty each caller remembers.
	 *
	 * It used to be a duty, discharged in set_font_id() alone, and
	 * remeasure_cell() -- the screen-change path from pane_container --
	 * did not discharge it. Its own comment says it takes "the same three
	 * steps a font change takes"; it took three of the four. A window
	 * dragged between monitors of different scaling then drew every glyph
	 * of a run at the OLD advance while the run's origin, the cell
	 * backgrounds, the underlines and the cursor all used the new one:
	 * error zero at the run's first column and growing by the difference
	 * per column after it, so text separated visibly from its own
	 * background and overran the right margin.
	 *
	 * Cheap to throw away: an entry is one QFont plus one advance
	 * measurement, the cache is keyed by family-bold-italic so it is
	 * bounded by the fallback chain, and this runs on construction, on a
	 * font change and on a screen change -- never per frame.
	 *
	 * NOT pinned by a test, and deliberately recorded as such: driving it
	 * needs a device-pixel-ratio change, which the offscreen platform
	 * cannot produce -- the same gap layout_test already records for the
	 * two-screen re-layout it cannot drive either.
	 */
	m_font_cache.clear();
	m_run_faces.clear();

	const QFontMetricsF metrics(m_font);

	/*
	 * Rounded, never fractional: the grid has to land on whole pixels or
	 * the accumulated error across a wide window blurs the right-hand
	 * columns (sec 9.5). Fractional display scaling (125%, 150%) is
	 * exactly where this matters, which is a desktop case Android never
	 * exercises.
	 *
	 * 'W' is the measured glyph rather than the font's averageCharWidth,
	 * which is an average over a proportional-ish sample and is wrong for
	 * some fonts that ARE monospace. A font whose glyphs disagree about
	 * advance width is not a terminal font at all -- sec 9.6's CI check
	 * exists to keep any such font out of the bundled set.
	 */
	m_cell_width = qMax(1, qRound(metrics.horizontalAdvance(QLatin1Char('W'))));
	m_cell_height = qMax(1, qRound(metrics.height()));
	m_baseline = qRound(metrics.ascent());
	m_strike_width = qMax(1, qRound(metrics.lineWidth()));
	m_strike_y = m_baseline - qRound(metrics.strikeOutPos()) - m_strike_width / 2;

	/*
	 * Tall enough for the underscore, which sits lowest of anything a
	 * terminal prints. The font's height is its ascent plus its descent,
	 * rounded, and the baseline its rounded ascent -- and at some sizes the
	 * underscore's ink lands a pixel below the cell that makes. The next
	 * row's background is painted over it, and every underscore on screen
	 * is gone: "a_b__c" read "a b  c" with DejaVu Sans Mono at 11 points,
	 * the desktop default, at 14 and at 16 (seen 2026-11-02). Measured from
	 * the glyph's own ink rather than from the font's descent, which is
	 * what disagreed.
	 */
	const QRectF under = metrics.tightBoundingRect(QStringLiteral("_"));
	if (under.isValid())
		m_cell_height = qMax(m_cell_height, m_baseline + int(std::ceil(under.bottom())));

	/*
	 * ...and whole DEVICE pixels, not merely whole logical ones, which is
	 * what sec 9.5 means by fractional scaling being where this matters.
	 *
	 * At 150% a 9-pixel cell is 13.5 device pixels, so every second
	 * column boundary lands on a half pixel. Each glyph is then
	 * antialiased at a different sub-pixel offset from its neighbour, and
	 * box-drawing characters -- whose whole job is to meet exactly at the
	 * cell edge -- stop meeting. A TUI's borders come out with a faint
	 * seam at every other column, which reads as a cheap terminal rather
	 * than as a scaling artefact. It is plainly visible at 150% and
	 * absent at 100%.
	 *
	 * So the cell is rounded to a multiple of however many logical pixels
	 * it takes to land on a whole device pixel: 1 at 100% and 200%, 2 at
	 * 150%, 4 at 125%. Beyond that the correction would cost more in
	 * glyph fidelity than the seam costs in appearance, so an unusual
	 * ratio is left alone.
	 */
	const qreal ratio = devicePixelRatioF();
	m_cell_width = bssh_snap_to_device_pixels(m_cell_width, ratio);
	m_cell_height = bssh_snap_to_device_pixels(m_cell_height, ratio);
}

int bssh_snap_to_device_pixels(int pixels, qreal device_ratio) {
	if (pixels < 1 || device_ratio <= 0) return qMax(1, pixels);

	/*
	 * How many logical pixels it takes to land on a whole device pixel:
	 * 1 at 100% and 200%, 2 at 150%, 4 at 125%.
	 */
	int period = 0;
	for (int k = 1; k <= 4; ++k) {
		if (qAbs(k * device_ratio - qRound(k * device_ratio)) < 0.001) {
			period = k;
			break;
		}
	}

	/*
	 * An unusual ratio (110%, say) would need a period of ten, and
	 * rounding a nine-pixel cell to ten costs more in glyph fidelity than
	 * the seam costs in appearance. Left alone.
	 */
	if (period <= 1) return pixels;

	return qMax(period, int(qRound(pixels / qreal(period))) * period);
}

namespace {

/*
 * What a new view starts with. A static rather than a constructor
 * argument, because the views are built by the pane container in a loop
 * that has no business knowing about device settings -- and because it is
 * a fact about the device, like the chords (sec 6.1).
 */
bssh_terminal_view::scrollbar_position_t default_position = bssh_terminal_view::SCROLLBAR_NONE;

/* Ligatures off by default (sec 9.2); set once from the device settings,
 * read by every view's font build, for the same reason as the scrollbar. */
bool default_ligatures = false;

/* The remote may change the cursor shape by default (sec 6.4); set from the
 * device settings, read when a DECSCUSR arrives so a change takes hold at
 * once rather than at the next rebuild. */
bool honour_remote_cursor = true;
/* Box drawing and block elements drawn as shapes (term/box_drawing.h). */
bool draw_box_characters = true;

} /* namespace */

void bssh_terminal_view::set_default_scrollbar_position(scrollbar_position_t where) {
	default_position = where;
}

bssh_terminal_view::scrollbar_position_t bssh_terminal_view::default_scrollbar_position() {
	return default_position;
}

void bssh_terminal_view::set_default_font_ligatures(bool ligatures) {
	default_ligatures = ligatures;
}

bool bssh_terminal_view::default_font_ligatures() {
	return default_ligatures;
}

void bssh_terminal_view::set_honour_remote_cursor_shape(bool honour) {
	honour_remote_cursor = honour;
}

void bssh_terminal_view::set_draw_box_characters(bool draw) {
	draw_box_characters = draw;
}

bool bssh_terminal_view::draws_box_characters() {
	return draw_box_characters;
}

bool bssh_terminal_view::honour_remote_cursor_shape() {
	return honour_remote_cursor;
}

int bssh_terminal_view::grid_origin_x() const {
	/*
	 * The grid starts after the inset, and after the bar as well when the
	 * bar is on the left. Everything that converts between pixels and
	 * cells asks this rather than adding the inset itself, which is what
	 * kept a left-hand scrollbar from being a rewrite of the mouse code.
	 */
	if (m_scrollbar_position == SCROLLBAR_LEFT && m_scrollbar && !m_scrollbar->isHidden()) {
		return BSSH_GRID_INSET_PX + m_scrollbar->sizeHint().width();
	}
	return BSSH_GRID_INSET_PX;
}

int bssh_terminal_view::grid_width() const {
	int taken = 2 * BSSH_GRID_INSET_PX;
	if (m_scrollbar && !m_scrollbar->isHidden()) taken += m_scrollbar->sizeHint().width();

	return qMax(0, width() - taken);
}

void bssh_terminal_view::set_scrollbar_position(scrollbar_position_t where) {
	if (where == m_scrollbar_position) return;

	m_scrollbar_position = where;
	m_scrollbar->setVisible(where != SCROLLBAR_NONE);

	place_scrollbar();

	/*
	 * The grid is a different width now, so a view that is ON SCREEN has
	 * to tell the remote -- recompute_grid emits grid_resized, which is
	 * what carries a window-change (sec 7). Without it the far end lays
	 * out for a column that is no longer there.
	 *
	 * And only on screen. A widget that has never been laid out is still
	 * at QWidget's default 100x30, which is about one row: recomputing
	 * there sends the remote a geometry nobody has, and the line that was
	 * on the screen goes into the scrollback to make room for it. Found
	 * by a tear-out test whose windows are never shown -- the same shape
	 * as an Android activity that has not been resumed yet. The next
	 * resizeEvent recomputes with the bar included, which is where a
	 * window that IS shown gets its answer anyway.
	 */
	if (isVisible()) recompute_grid();
	update();
}

void bssh_terminal_view::place_scrollbar() {
	if (!m_scrollbar) return;

	const int bar = m_scrollbar->sizeHint().width();
	const int x = m_scrollbar_position == SCROLLBAR_LEFT ? 0 : width() - bar;

	m_scrollbar->setGeometry(x, 0, bar, height());
	sync_scrollbar();
}

void bssh_terminal_view::sync_scrollbar() {
	if (!m_scrollbar || m_scrollbar->isHidden()) return;

	const int history = available_history();

	/*
	 * The BOTTOM is the live screen, which is where every terminal since
	 * xterm puts it and the opposite of how the offset is counted -- so
	 * the value is the history minus how far back the view is. Getting
	 * this backwards produces a scrollbar that works and moves the wrong
	 * way, which is worse than none.
	 */
	const QSignalBlocker quiet(m_scrollbar);

	m_scrollbar->setRange(0, history);
	m_scrollbar->setPageStep(qMax(1, m_rows));
	m_scrollbar->setSingleStep(1);
	m_scrollbar->setValue(history - qBound(0, m_scroll_offset, history));
}

/*
 * Twenty by four, and both numbers are arguments rather than taste.
 *
 * Twenty columns is about the narrowest that holds a prompt and a short
 * command without wrapping mid-word; four rows shows the prompt, what was
 * typed, and two lines of what came back. Below that a window is not a
 * terminal in any useful sense, and the point of a minimum is to stop the
 * window becoming something it is not.
 *
 * Small enough to constrain nothing that matters: four panes side by side
 * only happen above sec 8.2's 840dp class, and four twenty-column grids
 * fit inside that comfortably.
 */
static const int BSSH_MIN_GRID_COLS = 20;
static const int BSSH_MIN_GRID_ROWS = 4;

QSize bssh_terminal_view::minimumSizeHint() const {
	const QSize wanted = size_for_grid(BSSH_MIN_GRID_COLS, BSSH_MIN_GRID_ROWS);
	return wanted.isEmpty() ? QWidget::minimumSizeHint() : wanted;
}

QSize bssh_terminal_view::size_for_grid(int cols, int rows) const {
	/*
	 * The exact inverse of recompute_grid below: the inset, and the bar
	 * where there is one. A --geometry that ignored the scrollbar would
	 * be a column short the moment somebody turned one on (sec 8.6).
	 */
	int extra = 2 * BSSH_GRID_INSET_PX;
	if (m_scrollbar && !m_scrollbar->isHidden()) extra += m_scrollbar->sizeHint().width();

	return QSize(qMax(1, cols) * m_cell_width + extra,
	              qMax(1, rows) * m_cell_height + 2 * BSSH_GRID_INSET_PX);
}

namespace {

/*
 * A path as a shell will read it back as ONE argument.
 *
 * Single quotes, because inside them a shell interprets nothing at all --
 * no $, no backtick, no backslash, no glob. The one character that cannot
 * appear is a single quote itself, and the standard trick closes the
 * quoting, emits an escaped quote and opens it again: it's -> \'it\''s\'.
 *
 * Only when it is needed. Quoting every path would be safe and would also
 * mean that dropping /etc/hosts pastes something the user then has to
 * clean up, which is the kind of help that stops being help.
 */
QString shell_quoted(const QString &path) {
	static const QString safe = QStringLiteral(
	  "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789"
	  "@%+=:,./-_");

	bool needs_quoting = path.isEmpty();
	for (const QChar c : path) {
		if (!safe.contains(c)) needs_quoting = true;
	}

	if (!needs_quoting) return path;

	QString quoted = path;
	quoted.replace(QLatin1Char('\''), QStringLiteral("'\\''"));

	return QLatin1Char('\'') + quoted + QLatin1Char('\'');
}

} /* namespace */

QString bssh_terminal_view::text_for_drop(const QMimeData *mime) {
	if (!mime) return QString();

	/*
	 * Files first, because a file manager offers BOTH: dragging a file
	 * carries its URL and, as a courtesy, that URL as text. Taking the
	 * text would paste "file:///home/nabbe/notes.txt", which is not a
	 * thing a shell can do anything with.
	 */
	if (mime->hasUrls()) {
		QStringList paths;

		for (const QUrl &url : mime->urls()) {
			/*
			 * A remote URL is pasted as it stands: this terminal may
			 * well be somewhere that can fetch it, and turning it
			 * into a local path would be a guess about a machine
			 * this app is not on.
			 */
			paths.append(url.isLocalFile() ? shell_quoted(url.toLocalFile())
			                                : shell_quoted(url.toString()));
		}

		/*
		 * Space-separated, never newline-separated: several files are
		 * several ARGUMENTS to one command, and joining them with
		 * newlines would run each of them as a command instead.
		 */
		return paths.join(QLatin1Char(' '));
	}

	if (mime->hasText()) return mime->text();

	return QString();
}

QByteArray bssh_session_payload(int registry_index, const QString &handoff_id,
                                const QString &handoff_path) {
	QByteArray payload = QByteArray::number(QCoreApplication::applicationPid()) + ':'
	        + QByteArray::number(registry_index);
	if (!handoff_id.isEmpty() && !handoff_path.isEmpty())
		payload += ':' + handoff_id.toUtf8() + ':' + handoff_path.toUtf8();
	return payload;
}

bool bssh_session_payload_handoff(const QMimeData *mime, QString *path, QString *handoff_id) {
	bool foreign = false;
	bssh_session_payload_index(mime, &foreign);
	if (!foreign) return false;
	const QByteArray data = mime->data(bssh_session_mime_type());
	/* pid, index, id -- and the path, which is everything after. */
	int at = -1;
	for (int field = 0; field < 3; ++field) {
		at = data.indexOf(':', at + 1);
		if (at < 0) return false;
	}
	const QList<QByteArray> head = data.left(at).split(':');
	if (head.size() != 3 || head.at(2).isEmpty() || at + 1 >= data.size()) return false;
	if (handoff_id) *handoff_id = QString::fromUtf8(head.at(2));
	if (path) *path = QString::fromUtf8(data.mid(at + 1));
	return true;
}

int bssh_session_payload_index(const QMimeData *mime, bool *foreign) {
	if (foreign) *foreign = false;
	if (!mime || !mime->hasFormat(bssh_session_mime_type())) return -1;

	const QList<QByteArray> parts = mime->data(bssh_session_mime_type()).split(':');
	bool pid_ok = false, index_ok = false;
	const qint64 pid = parts.size() >= 2 ? parts.at(0).toLongLong(&pid_ok) : -1;
	const int index = parts.size() >= 2 ? parts.at(1).toInt(&index_ok) : -1;
	if (!pid_ok || !index_ok || pid != QCoreApplication::applicationPid()) {
		if (foreign) *foreign = true;
		return -1;
	}
	return index;
}

QString bssh_session_mime_type() {
	return QStringLiteral("application/x-bssh-session");
}

int bssh_drop_edge_at(const QPoint &at, const QSize &pane) {
	if (pane.width() <= 0 || pane.height() <= 0) return bssh_layout_manager::EDGE_MIDDLE;

	/* Distance to each edge as a share of the pane, so a wide pane and a
	 * tall one are divided alike. */
	const double left = double(at.x()) / pane.width();
	const double right = 1.0 - left;
	const double top = double(at.y()) / pane.height();
	const double bottom = 1.0 - top;

	const double nearest = qMin(qMin(left, right), qMin(top, bottom));
	if (nearest >= 0.25) return bssh_layout_manager::EDGE_MIDDLE;

	if (nearest == left) return bssh_layout_manager::EDGE_LEFT;
	if (nearest == right) return bssh_layout_manager::EDGE_RIGHT;
	if (nearest == top) return bssh_layout_manager::EDGE_TOP;
	return bssh_layout_manager::EDGE_BOTTOM;
}

int bssh_drop_zone_at(const QPoint &at, const QSize &pane, int band) {
	const int edge = bssh_drop_edge_at(at, pane);
	if (edge == bssh_layout_manager::EDGE_MIDDLE || band <= 0) return edge;

	int distance = 0;
	switch (edge) {
	case bssh_layout_manager::EDGE_LEFT:   distance = at.x(); break;
	case bssh_layout_manager::EDGE_RIGHT:  distance = pane.width() - 1 - at.x(); break;
	case bssh_layout_manager::EDGE_TOP:    distance = at.y(); break;
	default:                               distance = pane.height() - 1 - at.y(); break;
	}
	return distance < band ? BSSH_DROP_TAB_BASE + edge : edge;
}

/*
 * The tab zones' width: a line of text, so the band reads as a bar's
 * height, and never so thin a pointer cannot stay in it.
 */
int bssh_drop_band(int cell_height) {
	return qMax(12, cell_height + 4);
}

void bssh_terminal_view::attach_program_drag(bssh_tty_drag *drag) {
	if (m_program_drag == drag) return;
	if (m_program_drag) disconnect(m_program_drag, nullptr, this, nullptr);
	m_program_drag = drag;
	/* Queued: it runs the desktop's drag, and this comes from inside a read. */
	if (drag) connect(drag, &bssh_tty_drag::drag_ready, this, &bssh_terminal_view::start_program_drag, Qt::QueuedConnection);
}

bool bssh_terminal_view::drop_is_the_programs(const QDropEvent *event) const {
	return m_program_drag && m_program_drag->takes_drops() && !(event->modifiers() & Qt::ShiftModifier)
	       && !event->mimeData()->hasFormat(bssh_session_mime_type());
}

bssh_tty_drag::place_t bssh_terminal_view::drag_place(const QPoint &at) const {
	qint64 line = 0;
	int col = 0;
	bssh_tty_drag::place_t place;
	if (cell_at(at, line, col)) place.cell = QPoint(col, qMax(0, screen_row_for_line(line)));
	place.pixel = QPoint(qMax(0, at.x()), qMax(0, at.y()));
	return place;
}

/*
 * What a program offers, dragged out of the terminal: the desktop's own drag,
 * whose data is asked of the program when somebody wants it, so a file it
 * offers is not read for a drag that comes to nothing.
 */
namespace {

class program_mime : public QMimeData {
public:
	explicit program_mime(bssh_tty_drag *drag) : m_drag(drag), m_kinds(drag->offered_kinds()) {}
	QStringList formats() const override { return m_kinds; }
	bool hasFormat(const QString &kind) const override { return m_kinds.contains(kind); }

protected:
	QVariant retrieveData(const QString &kind, QMetaType) const override {
		return m_drag && m_kinds.contains(kind) ? m_drag->offered_data(kind) : QByteArray();
	}

private:
	QPointer<bssh_tty_drag> m_drag;
	QStringList m_kinds;
};

bssh_tty_drag::action_t action_of(Qt::DropAction action) {
	return action == Qt::MoveAction   ? bssh_tty_drag::MOVE
	       : action == Qt::IgnoreAction ? bssh_tty_drag::NONE
	                                    : bssh_tty_drag::COPY;
}

int actions_of(Qt::DropActions actions) {
	return (actions & Qt::CopyAction ? int(bssh_tty_drag::COPY) : 0) | (actions & Qt::MoveAction ? int(bssh_tty_drag::MOVE) : 0);
}

}  // namespace

void bssh_terminal_view::start_program_drag() {
	const QPointer<bssh_tty_drag> program = m_program_drag;
	if (!program) return;
	if (!(QGuiApplication::mouseButtons() & Qt::LeftButton)) {
		program->drag_refused();
		return;
	}
	clear_selection();
	const QPointer<bssh_terminal_view> alive(this);
	QDrag *drag = new QDrag(this);
	drag->setMimeData(new program_mime(program));
	const auto show = [drag, this](const QImage &image, const QString &label) {
		QPixmap picture = QPixmap::fromImage(image);
		if (picture.isNull() && !label.isEmpty()) {
			const QRect around = fontMetrics().boundingRect(label).adjusted(-6, -4, 6, 4);
			picture = QPixmap(around.size());
			picture.fill(palette().color(QPalette::ToolTipBase));
			QPainter painter(&picture);
			painter.setPen(palette().color(QPalette::ToolTipText));
			painter.setFont(font());
			painter.drawText(picture.rect(), Qt::AlignCenter, label);
		}
		drag->setPixmap(picture);
	};
	show(program->offered_image(), program->offered_label());
	connect(program, &bssh_tty_drag::drag_image_changed, drag, [show](const QImage &image) { show(image, QString()); });
	connect(program, &bssh_tty_drag::drag_withdrawn, drag, [] { QDrag::cancel(); });
	connect(drag, &QDrag::actionChanged, program, [program](Qt::DropAction action) {
		if (program) program->drag_action_changed(action_of(action));
	});
	const int wanted = program->offered_actions();
	const Qt::DropActions actions = (wanted & bssh_tty_drag::COPY ? Qt::CopyAction : Qt::IgnoreAction)
	                                | (wanted & bssh_tty_drag::MOVE ? Qt::MoveAction : Qt::IgnoreAction);
	program->drag_started();
	const Qt::DropAction done = drag->exec(actions, wanted & bssh_tty_drag::COPY ? Qt::CopyAction : Qt::MoveAction);
	if (program) {
		if (done != Qt::IgnoreAction) program->drag_dropped();
		program->drag_finished(action_of(done));
	}
	/* The drag took the button's release: the program is told it is up. */
	if (alive && m_reported_button != 0) {
		if (m_emulator) m_emulator->send_mouse_button(m_reported_button, false, report_modifiers(Qt::NoModifier));
		m_reported_button = 0;
	}
}

void bssh_terminal_view::dragEnterEvent(QDragEnterEvent *event) {
	if (drop_is_the_programs(event)) {
		m_program_drag->drag_moved(drag_place(event->position().toPoint()), actions_of(event->possibleActions()),
		                           event->mimeData()->formats());
		/* Taken here, or no move would follow for it to answer to. */
		event->acceptProposedAction();
		return;
	}
	/*
	 * Text this view can paste, OR a session for the window to adopt.
	 *
	 * The session half used to be REFUSED here, with a comment saying it
	 * was refused "so that it reaches the window, which is what knows how
	 * to adopt one". That is not how Qt routes a drag. The target is
	 * chosen before delivery -- findDnDTarget() walks up from the widget
	 * under the pointer to the first one with acceptDrops(), and this
	 * view has it -- and a child that ignores the event does NOT hand it
	 * to an ancestor. The whole drag was ignored, the no-drop cursor
	 * shown, and no drop was ever delivered anywhere.
	 *
	 * The view covers essentially the whole pane area, so that was every
	 * drop onto the panes. What the user saw: dragging a tab onto another
	 * window's terminal produced a NEW WINDOW every time, because
	 * start_tab_drag() reads IgnoreAction as "nobody wanted it" and tears
	 * the tab out. sec 8.4's tile-by-dropping could not be reached at all.
	 *
	 * So it is accepted here and handed up, which is the only arrangement
	 * that gets the window the drop.
	 */
	if (event->mimeData()->hasFormat(bssh_session_mime_type())) {
		const int edge = bssh_drop_zone_at(event->position().toPoint(), size(), bssh_drop_band(m_cell_height));
		if (m_drop_planner && m_drop_planner(event->mimeData(), edge) == BSSH_DROP_REFUSED) {
			event->ignore();
			return;
		}
		event->acceptProposedAction();
		return;
	}
	if (!text_for_drop(event->mimeData()).isEmpty()) event->acceptProposedAction();
}

/*
 * Where a pane would land, followed as the pointer moves, so the drop is
 * aimed rather than guessed: the zone under the pointer is lit and the
 * rest of the pane is not.
 */
void bssh_terminal_view::dragMoveEvent(QDragMoveEvent *event) {
	if (drop_is_the_programs(event)) {
		m_program_drag->drag_moved(drag_place(event->position().toPoint()), actions_of(event->possibleActions()),
		                           event->mimeData()->formats());
		const bssh_tty_drag::action_t wanted = m_program_drag->wanted_action();
		if (wanted == bssh_tty_drag::NONE) {
			event->ignore();
			return;
		}
		event->setDropAction(wanted == bssh_tty_drag::MOVE ? Qt::MoveAction : Qt::CopyAction);
		event->accept();
		return;
	}
	if (m_program_drag) m_program_drag->drag_left();   /* Shift pressed over it */
	if (!event->mimeData()->hasFormat(bssh_session_mime_type())) {
		QWidget::dragMoveEvent(event);
		return;
	}

	/*
	 * What the window says the drop would DO, not merely which zone the
	 * pointer is in: a side that does not fit is drawn as the swap it
	 * would become, and the pane being carried as a cancel.
	 */
	const int edge = bssh_drop_zone_at(event->position().toPoint(), size(), bssh_drop_band(m_cell_height));
	const int plan = m_drop_planner ? m_drop_planner(event->mimeData(), edge) : edge;
	if (plan == BSSH_DROP_REFUSED) {
		if (m_drop_edge != -1) {
			m_drop_edge = -1;
			update();
		}
		event->ignore();
		return;
	}
	if (plan != m_drop_edge) {
		m_drop_edge = plan;
		update();
	}
	event->acceptProposedAction();
}

void bssh_terminal_view::dragLeaveEvent(QDragLeaveEvent *event) {
	if (m_program_drag) m_program_drag->drag_left();
	if (m_drop_edge != -1) {
		m_drop_edge = -1;
		update();
	}
	QWidget::dragLeaveEvent(event);
}

void bssh_terminal_view::dropEvent(QDropEvent *event) {
	if (drop_is_the_programs(event)) {
		/* All of it now: it is the drag's, and gone once this returns. */
		const QStringList kinds = event->mimeData()->formats();
		QHash<QString, QByteArray> data;
		qint64 total = 0;
		for (const QString &kind : kinds) {
			const QByteArray bytes = event->mimeData()->data(kind);
			total += bytes.size();
			if (total <= bssh_tty_drag::max_offered) data.insert(kind, bytes);
		}
		const bssh_tty_drag::action_t wanted = m_program_drag->wanted_action();
		event->setDropAction(wanted == bssh_tty_drag::MOVE ? Qt::MoveAction : Qt::CopyAction);
		event->accept();
		setFocus(Qt::MouseFocusReason);
		m_program_drag->dropped(drag_place(event->position().toPoint()), actions_of(event->possibleActions()), kinds, data,
		                        event->source() == this);
		return;
	}
	/*
	 * A session goes up to the window untouched: this view knows how to
	 * paste text and nothing about adopting a session, and sec 8.4 keeps
	 * it that way. Accepted above only so that Qt delivers it here at
	 * all -- refusing meant nobody was delivered anything.
	 */
	if (event->mimeData()->hasFormat(bssh_session_mime_type())) {
		const int edge = bssh_drop_zone_at(event->position().toPoint(), size(), bssh_drop_band(m_cell_height));
		m_drop_edge = -1;
		update();

		/*
		 * Refused -- a payload naming nothing here, another process's
		 * included -- is ignored, and Qt hands an ignored drop to the
		 * window, which answers another process with a link (sec 8.4).
		 */
		if (m_drop_planner && m_drop_planner(event->mimeData(), edge) == BSSH_DROP_REFUSED) {
			event->ignore();
			return;
		}

		event->acceptProposedAction();
		emit session_dropped(event->mimeData(), edge);
		return;
	}

	const QString text = text_for_drop(event->mimeData());
	if (text.isEmpty()) return;

	event->acceptProposedAction();

	/*
	 * Focus first, and it matters. A drop lands on the pane under the
	 * pointer, which need not be the focused one -- and the window pastes
	 * into the session it considers current. Taking focus the way a click
	 * does makes the pane that was dropped on the pane that receives it,
	 * and it is also what wires this signal up: the window connects to
	 * the FOCUSED view (on_pane_focus_changed), so emitting first would emit
	 * into nothing.
	 */
	setFocus(Qt::MouseFocusReason);

	/* Files, every one of them local: copied or pasted, the window asks. */
	QStringList files;
	const QList<QUrl> urls = event->mimeData()->urls();
	for (const QUrl &url : urls)
		if (url.isLocalFile()) files << url.toLocalFile();
	if (!files.isEmpty() && files.size() == urls.size()) {
		emit files_dropped(files, text, mapToGlobal(event->position().toPoint()));
		return;
	}

	emit paste_requested(text);
}

void bssh_terminal_view::recompute_grid() {
	/*
	 * A widget with no width has no grid, and must not claim one.
	 *
	 * The arithmetic below floors at one column and one row, so a view
	 * that has not been given a size yet -- a pane in a window nobody has
	 * shown, a splitter child squeezed to nothing mid-layout -- would
	 * announce a 1-column terminal and the remote would reflow every line
	 * it has to match. Found exactly that way: a tab torn into an unshown
	 * window came out 0 pixels wide, told its session it was one column,
	 * and the line that had been on screen went into the scrollback a
	 * character at a time.
	 *
	 * The floor itself is right -- a terminal is never zero columns -- but
	 * it is an answer to "how small can a grid be", not to "does this
	 * widget have one yet". sec 8.4 records the same shape once already,
	 * in a status line that reported "1x41 cells" on a screen plainly
	 * showing more.
	 */
	if (width() <= 0 || height() <= 0) return;

	/*
	 * The focus border's width is reserved whether or not the border is
	 * drawn. Reserving it only when focused would change the column count
	 * as focus moved between panes -- a window-change message to the
	 * remote every time the user clicked a different pane, and a reflow
	 * of whatever they were reading.
	 */
	/*
	 * Never below the minimum, whatever the window manager allows. The
	 * minimum is only a size hint, and a window dragged past it -- by a
	 * window manager that does not hold it, or under none at all -- gave
	 * the shell a grid one or two columns wide. There even its "> " wraps,
	 * and readline, which redraws its prompt assuming the terminal never
	 * rewraps the line it is editing, wrote over or duplicated the
	 * prompt's other lines once the window grew again (the holder,
	 * 2026-10-29: "duplication of a few lines at the bottom when the
	 * terminal is made minimal"). Below the minimum the view now clips a
	 * grid of the minimum size instead.
	 */
	const int cols = qMax(BSSH_MIN_GRID_COLS, grid_width() / m_cell_width);
	const int rows = qMax(BSSH_MIN_GRID_ROWS, (height() - 2 * BSSH_GRID_INSET_PX) / m_cell_height);

	/* The corner follows the grid's edge, which moves with the cell, the
	 * width and the scrollbar whether or not the count changes. */
	sync_corner();

	if (cols == m_cols && rows == m_rows) return;

	m_cols = cols;
	m_rows = rows;

	/* Every row moved, which is not output: listen from here again. */
	m_spoken_output->stop();

	/* The page step is a screenful, and a screenful just changed. */
	sync_scrollbar();

	/*
	 * Only a view that is ON SCREEN tells its session how big it is.
	 *
	 * A window-change message is a claim about what the user can see, and
	 * a pane in a window nobody has shown is not showing anything. Qt
	 * still lays such a widget out -- with whatever the splitter had
	 * before it had a real size -- and this used to pass that on: the
	 * measured symptom was a session told it was 1x2, which made the
	 * remote reflow every line it had to one column. A tab torn into an
	 * unshown window then had its screen in the scrollback, a character
	 * per line.
	 *
	 * The computed cols and rows above are kept either way, so anything
	 * asking this view what it holds gets an answer; what is withheld is
	 * only the message to the far end. When the window is shown, the
	 * resize that follows says it properly.
	 */
	if (isVisible()) emit grid_resized(m_cols, m_rows);
}

void bssh_terminal_view::contextMenuEvent(QContextMenuEvent *event) {
	/*
	 * One handler for both gestures. Qt raises this from a right-click on
	 * a desktop and from a long press on Android, which is how the host
	 * list already gets its menu on both -- so the two do not need
	 * separate code, only different LAYOUTS, which the window applies.
	 *
	 * Not raised while the remote is reading the mouse: a full-screen
	 * program that asked for button events is entitled to the right
	 * button, and a menu appearing over it would be the terminal
	 * answering for it. Shift is the conventional override there and
	 * reaches the selection path instead, as it does for clicks.
	 */
	if (m_emulator && m_emulator->mouse_reporting()
	     && !(event->modifiers() & Qt::ShiftModifier)) {
		event->ignore();
		return;
	}

	emit context_menu_requested(event->globalPos());
	event->accept();
}

QPoint bssh_terminal_view::menu_point() const {
	QRect cursor;
	if (m_screen)
		cursor = cell_rect((m_scrollback ? m_scrollback->base() + m_scrollback->count() : 0) + m_screen->cursor_row(),
		                   m_screen->cursor_col());
	return mapToGlobal(rect().contains(cursor.bottomLeft()) && !cursor.isNull() ? cursor.bottomLeft() : rect().center());
}

void bssh_terminal_view::keyPressEvent(QKeyEvent *event) {
	/*
	 * The Menu key, where Qt does not make a context menu of it itself: on
	 * Android it did nothing here, and the terminal's menu is a keyboard's
	 * only way out of a terminal. From the event loop, since what is chosen
	 * may rebuild the panes and this view with them.
	 */
	const bssh_platform *platform = bssh_platform::instance();
	if (event->key() == Qt::Key_Menu && event->modifiers() == Qt::NoModifier && platform
	    && !platform->menu_key_opens_menus()) {
		event->accept();
		if (event->isAutoRepeat()) return;
		QMetaObject::invokeMethod(this, [this] { emit context_menu_requested(menu_point()); }, Qt::QueuedConnection);
		return;
	}

	/*
	 * Both paths matter, and this is only one of them. Android delivers
	 * some keys as IME commit text rather than key events (sec 6.1); that
	 * path is inputMethodEvent below, which forwards to the same router.
	 */
	/*
	 * Typing returns to the live screen. Anything else means a keystroke
	 * disappears into history the user is reading -- they type, nothing
	 * appears, and the terminal looks broken.
	 */
	if (m_input_router && m_input_router->handle_key(event)) {
		scroll_to_live();
		hold_cursor_on();
		event->accept();
		return;
	}

	QWidget::keyPressEvent(event);
}

void bssh_terminal_view::keyReleaseEvent(QKeyEvent *event) {
	/*
	 * Releases matter only to the kitty protocol's event types (sec 7.1),
	 * and the router answers only for a key whose press it sent that way.
	 */
	if (m_input_router && m_input_router->handle_key_release(event)) {
		event->accept();
		return;
	}

	QWidget::keyReleaseEvent(event);
}

void bssh_terminal_view::inputMethodEvent(QInputMethodEvent *event) {
	/*
	 * The second delivery path sec 6.1 warns about. On Android some keys
	 * arrive only as IME commit text and never as key events; on desktop
	 * this is where dead keys and compose sequences arrive. A terminal
	 * that implements only keyPressEvent silently drops both.
	 *
	 * Pre-edit text is deliberately ignored: an in-progress composition
	 * is not input yet, and echoing it to the remote would send
	 * characters the user has not committed to.
	 */
	if (m_input_router && !event->commitString().isEmpty()) {
		m_input_router->send_text(event->commitString());
		hold_cursor_on();
		event->accept();
		return;
	}

	QWidget::inputMethodEvent(event);
}

QVariant bssh_terminal_view::inputMethodQuery(Qt::InputMethodQuery query) const {
	/*
	 * Where the cursor is, for an input method's window: a Chinese or
	 * Japanese candidate list opens beside it, and qtty draws its own
	 * cursor there. Unanswered, Qt says a line down the middle of the
	 * widget, and the list opened mid-pane, away from the prompt.
	 */
	if (query == Qt::ImCursorRectangle && m_screen) return QVariant(cursor_cell_rect());
	return QWidget::inputMethodQuery(query);
}

void bssh_terminal_view::tell_input_method_of_the_cursor() {
	/* Only a move, so that output that leaves the cursor still costs nothing. */
	const QRect cursor = m_screen ? cursor_cell_rect() : QRect();
	if (cursor == m_told_input_method) return;
	m_told_input_method = cursor;
	updateMicroFocus(Qt::ImCursorRectangle);
}

/*
 * The resize promised above, when the view had its size before it was
 * shown: a pane built for a terminal is often laid out first and shown
 * after, at a size that no longer changes -- a tab dropped on an edge, a
 * tab behind picked -- and with no resize to follow, the session kept the
 * size it had before and the pane drew its first columns of it, the rest
 * and the cursor off its edge (2026-11-01). The session ignores a size it
 * already has.
 */
void bssh_terminal_view::showEvent(QShowEvent *event) {
	QWidget::showEvent(event);
	if (m_cols > 0 && m_rows > 0 && width() > 0 && height() > 0) emit grid_resized(m_cols, m_rows);
}

void bssh_terminal_view::resizeEvent(QResizeEvent *event) {
	QWidget::resizeEvent(event);
	if (m_overlay) m_overlay->setGeometry(rect());

	/* Placed before the grid is recomputed: the bar's width is part of
	 * the arithmetic, not a decoration applied afterwards. */
	place_scrollbar();
	recompute_grid();
	sync_corner();
	place_multiplexer_drawer();
}

void bssh_terminal_view::leaveEvent(QEvent *event) {
	m_pointer_inside = false;
	update(pane_grip_rect().adjusted(-2, -2, 2, 2));
	sync_multiplexer_drawer_shown();
	QWidget::leaveEvent(event);
}

void bssh_terminal_view::set_pane_handle(bool handle) {
	if (m_pane_handle == handle) return;

	m_pane_handle = handle;

	/*
	 * A pane gets the corner (sec 8.7a); a bare view -- a preview, a
	 * test -- has none, so nothing covers its text.
	 */
	if (handle && !m_corner) {
		m_corner = new bssh_pane_corner(this);
		m_corner->selector()->set_mode(m_input_mode);
		m_corner->selector()->set_column_available(m_column_available);
		connect(m_corner, &bssh_pane_corner::drag_requested,
		         this, &bssh_terminal_view::pane_drag_requested);
		connect(m_corner->selector(), &bssh_input_selector::mode_changed, this,
		         [this](bssh_input_mode_t mode) {
			m_input_mode = mode;
			emit input_mode_chosen(mode);
			setFocus();
		});
		/*
		 * The drawer, over this terminal, on every platform. For two
		 * days the desktop's button opened the window's Terminals list
		 * instead (the holder, 2026-11-21: one list), and that went
		 * wrong (the holder, 2026-11-23: "it comes up on the side of the
		 * whole window, which makes it impossible to use when focus moves
		 * under the mouse. It is to allow you to choose a terminal in
		 * that terminal"): the list follows the focused pane, so with
		 * focus following the pointer, crossing another pane on the way
		 * to the list changed whose sessions it showed. The list keeps
		 * its screen and tmux rows; this button is the one terminal's.
		 * This terminal takes focus, since the drawer closes when focus
		 * leaves it (bssh_multiplexer_drawer).
		 */
		connect(m_corner, &bssh_pane_corner::multiplexer_clicked, this, [this] {
			/*
			 * On the desktop the button opens the window's list of
			 * terminals, screens and tmux sessions over this pane: one
			 * list (the holder, 2026-11-23), where the drawer was a
			 * second. A phone has no such list and keeps the drawer.
			 */
			const bssh_platform *platform = bssh_platform::instance();
			if (!(platform && platform->is_touch_primary())) {
				setFocus(Qt::MouseFocusReason);
				emit terminals_list_requested();
				return;
			}
			if (!m_mux_drawer) return;
			const bool open = !m_mux_drawer->is_open();
			if (open) setFocus(Qt::MouseFocusReason);
			m_mux_drawer->set_open(open);
		});
		connect(m_corner, &bssh_pane_corner::tabs_clicked,
		         this, &bssh_terminal_view::corner_tabs_requested);
		connect(m_corner, &bssh_pane_corner::menu_clicked,
		         this, &bssh_terminal_view::corner_menu_requested);
		connect(m_corner, &bssh_pane_corner::maximise_clicked,
		         this, &bssh_terminal_view::corner_maximise_requested);
		/* Queued: the grip is still delivering its press. */
		connect(m_corner, &bssh_pane_corner::grip_right_clicked,
		         this, &bssh_terminal_view::set_corner_aside, Qt::QueuedConnection);
		connect(m_corner, &bssh_pane_corner::aside_requested,
		         this, &bssh_terminal_view::set_corner_aside, Qt::QueuedConnection);
	} else if (!handle && m_corner) {
		m_corner->deleteLater();
		m_corner = nullptr;
	}
	sync_corner();
}

void bssh_terminal_view::set_input_mode(bssh_input_mode_t mode) {
	m_input_mode = mode;
	if (m_corner) m_corner->selector()->set_mode(mode);
}

void bssh_terminal_view::set_column_available(bool available) {
	m_column_available = available;
	if (m_corner) m_corner->selector()->set_column_available(available);
}

void bssh_terminal_view::set_status_note(const QString &text) {
	if (text == m_status_note) return;
	m_status_note = text;
	update();

	/* Painted, so a reader has it from here and from visible_text(). */
	say(text);
}

void bssh_terminal_view::flash_notice(const QString &text) {
	m_notice = text;
	if (!m_notice_timer) {
		m_notice_timer = new QTimer(this);
		m_notice_timer->setSingleShot(true);
		connect(m_notice_timer, &QTimer::timeout, this, [this] {
			m_notice.clear();
			update();
		});
	}
	m_notice_timer->start(4000);
	update();
	say(text);
}

/*
 * Over the text and see-through: a plate of the terminal's own background
 * at half strength, the words in its foreground, so the screen behind still
 * reads. Large in the middle for the state, smaller in the lower third for
 * a notice. Nothing here takes the pointer -- it is paint, not a widget.
 */
void bssh_terminal_view::paint_notes(QPainter &painter) {
	const auto plate = [this, &painter](const QString &text, qreal scale, int centre_y) {
		QFont font = painter.font();
		font.setBold(true);
		font.setPointSizeF(qMax(8.0, font.pointSizeF() * scale));
		const QFontMetrics metrics(font);
		const int pad = metrics.height() / 2;
		const int room = qMax(10, width() - 4 * pad);
		QRect box = metrics.boundingRect(QRect(0, 0, room, height()), Qt::AlignCenter | Qt::TextWordWrap, text);
		box.adjust(-pad, -pad / 2, pad, pad / 2);
		box.moveCenter(QPoint(width() / 2, centre_y));

		QColor fill = m_background;
		fill.setAlphaF(0.55);
		QColor ink(bssh_raise_contrast(m_foreground.rgb(), m_background.rgb()));
		ink.setAlphaF(0.85);
		painter.save();
		painter.setRenderHint(QPainter::Antialiasing);
		painter.setPen(Qt::NoPen);
		painter.setBrush(fill);
		painter.drawRoundedRect(box, pad / 2, pad / 2);
		painter.setFont(font);
		painter.setPen(ink);
		painter.drawText(box, Qt::AlignCenter | Qt::TextWordWrap, text);
		painter.restore();
	};
	if (!m_status_note.isEmpty()) plate(m_status_note, 1.6, height() / 2);
	if (!m_notice.isEmpty()) plate(m_notice, 1.0, height() * 3 / 4);
}

void bssh_terminal_view::set_corner_tabs(const QString &text) {
	if (text == m_corner_tabs) return;
	m_corner_tabs = text;
	sync_corner();
}

void bssh_terminal_view::set_corner_menu(bool shown) {
	if (shown == m_corner_menu) return;
	m_corner_menu = shown;
	sync_corner();
}

void bssh_terminal_view::set_corner_maximise(int state) {
	if (state == m_corner_maximise) return;
	m_corner_maximise = state;
	sync_corner();
}

void bssh_terminal_view::set_corner_active(bool active) {
	if (active == m_corner_active) return;
	m_corner_active = active;
	sync_corner();
}

bool bssh_terminal_view::grip_visible() const {
	return m_corner && m_corner->isVisible() && m_corner->grip_shown();
}

void bssh_terminal_view::sync_corner() {
	if (!m_corner) return;

	const bssh_platform *platform = bssh_platform::instance();
	const bool touch = platform && platform->is_touch_primary();

	/*
	 * The grip in proportion to the text, clamped so it is neither a
	 * speck on a tiny font nor a slab on a huge one; and none on touch,
	 * where a drag would hand the window to the platform (sec 8.4).
	 */
	m_corner->set_grip_side(touch ? BSSH_TOUCH_TARGET_DP : qBound(14, int(m_cell_height * 1.1), 26));
	m_corner->set_grip_shown(true);
	m_corner->set_faint_when_idle(!touch);
	m_corner->set_multiplexer_text(m_mux_drawer ? m_mux_drawer->button_text() : QString());
	m_corner->multiplexer_button()->setToolTip(m_mux_drawer ? m_mux_drawer->handle_text() : QString());
	m_corner->set_tabs_text(m_corner_tabs);
	m_corner->set_menu_shown(m_corner_menu);
	m_corner->set_maximise(bssh_pane_corner::maximise_t(m_corner_maximise));
	m_corner->selector()->set_program_listening(m_emulator && m_emulator->mouse_reporting());

	/*
	 * Three rows of drum where they fit, one where they do not (sec 8.7a)
	 * -- the corner is the only mode control a phone has, so a short pane
	 * gets a smaller one rather than none -- and none only where even one
	 * row would hang off the view's edge.
	 */
	const auto fits_in = [this](const QSize &size) {
		return width() >= size.width() * 2 && height() >= size.height() + 2 * BSSH_GRID_INSET_PX;
	};
	m_corner->set_drum_rows(3);
	if (!fits_in(m_corner->sizeHint())) m_corner->set_drum_rows(1);
	const QSize size = m_corner->sizeHint();
	const bool fits = fits_in(size);

	/*
	 * And none while its window is not the active one, on the desktop:
	 * the holder found it showing over a window nobody was using. A phone
	 * shows one app, and whether Android calls it active is not a
	 * question its user is asking.
	 */
	const bool window_active = touch || (window() && window()->isActiveWindow());
	m_corner->setVisible(m_corner_active && fits && window_active && !m_corner_aside);
	place_corner();
}

/* How often a corner standing aside looks for the pointer to have gone. */
static const int BSSH_CORNER_ASIDE_POLL_MS = 100;

void bssh_terminal_view::set_corner_aside() {
	if (!m_corner || !m_corner->isVisible()) return;

	/*
	 * Back once the pointer is out of where the corner was, with a few
	 * pixels to spare so a click on its very edge is not the moment it
	 * returns -- not on a clock, which would bring it back under a click
	 * still being aimed.
	 */
	m_corner_aside_from = m_corner->geometry().adjusted(-4, -4, 4, 4);
	m_corner_aside = true;

	/*
	 * A finger leaves no pointer behind to watch: on touch it is back at
	 * the first press outside where it was (mousePressEvent), so the
	 * spot can be tapped as often as wanted.
	 */
	const bssh_platform *platform = bssh_platform::instance();
	if (platform && platform->is_touch_primary()) {
		sync_corner();
		return;
	}
	if (!m_corner_aside_watch) {
		m_corner_aside_watch = new QTimer(this);
		m_corner_aside_watch->setInterval(BSSH_CORNER_ASIDE_POLL_MS);
		connect(m_corner_aside_watch, &QTimer::timeout, this, [this] {
			if (m_corner_aside_from.contains(mapFromGlobal(QCursor::pos()))) return;
			m_corner_aside_watch->stop();
			m_corner_aside = false;
			sync_corner();
		});
	}
	m_corner_aside_watch->start();
	sync_corner();
}

void bssh_terminal_view::place_corner() {
	if (!m_corner) return;

	/*
	 * Against the GRID's right edge, not the view's: a right-hand
	 * scrollbar is a column the grid gave up, and the corner is an
	 * overlay that takes nothing, so it sits left of the bar over the
	 * same cells whatever the scrollbar setting (sec 8.7a).
	 */
	const QSize size = m_corner->sizeHint();
	const int right = grid_origin_x() + grid_width();
	m_corner->setGeometry(right - size.width(), BSSH_GRID_INSET_PX, size.width(), size.height());
	m_corner->raise();
	if (m_mux_drawer && m_mux_drawer->is_open()) m_mux_drawer->raise();
	/*
	 * A file panel lying over the terminal (a phone, sec 6.4) stays over
	 * the corner as well: raised beneath it, the corner covered the
	 * panel's own buttons, its close among them -- seen on an API 36
	 * emulator, 2026-11-12. The corner's modes are the terminal's, which
	 * the panel covers anyway.
	 */
	if (QWidget *panel = findChild<QWidget *>(QStringLiteral("file-panel"), Qt::FindDirectChildrenOnly))
		panel->raise();
}


void bssh_terminal_view::show_drop_zone(int edge) {
	if (edge == m_drop_edge) return;
	m_drop_edge = edge;
	update();
}

void bssh_terminal_view::show_tab_ring(bool shown) {
	if (shown == m_tab_ring) return;
	m_tab_ring = shown;
	update();
}

void bssh_terminal_view::set_being_dragged(bool dragged) {
	if (m_being_dragged == dragged) return;

	m_being_dragged = dragged;
	update();
}

QRect bssh_terminal_view::pane_grip_rect() const {
	if (!m_corner || !m_corner->isVisible()) return QRect();
	const QRect grip = m_corner->grip_rect();
	return grip.isNull() ? QRect() : grip.translated(m_corner->pos());
}

void bssh_terminal_view::paint_over(QPainter &painter) {
	if (m_focus_border) {
		/*
		 * Drawn last, over everything, and inset by half a pen width so
		 * the whole line lands inside the widget rather than half of it
		 * being clipped away by the neighbouring pane.
		 */
		/*
		 * The theme's accent rather than a third copy of the literal
		 * (sec 6.2). Read from the palette so it follows whatever is
		 * applied, including a palette the platform supplied.
		 */
		QPen border(palette().color(QPalette::Highlight));
		border.setWidth(2);
		painter.setPen(border);
		painter.drawRect(rect().adjusted(1, 1, -1, -1));
	}


	/*
	 * And, while a drag is carrying this pane, a net over the whole of
	 * it and a border around it.
	 *
	 * Drawn LAST, over the focus border and the grip, because it is the
	 * one thing on the pane that has to be unmistakable: the question a
	 * user is asking mid-drag is "which terminal am I about to move",
	 * and an answer that a cursor or a title bar could obscure is not an
	 * answer. The diagonal net rather than a tint, because a tint over a
	 * dark scheme is a slightly different dark and reads as nothing.
	 */
	/*
	 * The zone a dragged pane would land in: half the pane at the edge it
	 * would split (the half the arrival would get), or a frame inset from
	 * all four sides for the swap. Filled rather than hatched, because the
	 * hatch already means "this is the pane being carried".
	 */
	if (m_drop_edge == BSSH_DROP_CANCEL) {
		/*
		 * Letting go here does nothing, and the pane says so: a ring with
		 * a bar through it, in the middle, over the hatch that already
		 * marks this as the pane being carried.
		 */
		const int radius = qMax(12, qMin(width(), height()) / 8);
		const QPoint centre = rect().center();
		QPen ring(palette().color(QPalette::Highlight));
		ring.setWidthF(qMax(2.0, radius / 5.0));
		painter.setPen(ring);
		painter.setBrush(Qt::NoBrush);
		painter.drawEllipse(centre, radius, radius);
		const qreal reach = radius * 0.7071;
		painter.drawLine(QPointF(centre) + QPointF(-reach, -reach),
		                 QPointF(centre) + QPointF(reach, reach));
	} else if (bssh_is_tab_drop(m_drop_edge)) {
		/*
		 * A tab bar made by the drop: a bar's thickness along that side,
		 * solid enough to read as a bar rather than as a split's half.
		 */
		const int band = bssh_drop_band(m_cell_height);
		const int side = m_drop_edge - BSSH_DROP_TAB_BASE;
		QRect strip = rect();
		switch (side) {
		case bssh_layout_manager::EDGE_LEFT:   strip.setWidth(band); break;
		case bssh_layout_manager::EDGE_RIGHT:  strip.setLeft(width() - band); break;
		case bssh_layout_manager::EDGE_TOP:    strip.setHeight(band); break;
		default:                               strip.setTop(height() - band); break;
		}
		QColor fill(palette().color(QPalette::Highlight));
		fill.setAlphaF(0.75);
		painter.fillRect(strip, fill);

		/* Said where it is lit, so the side reads as a choice of side. */
		painter.save();
		painter.setPen(palette().color(QPalette::HighlightedText));
		const QString label = QStringLiteral("Tab bar here");
		if (side == bssh_layout_manager::EDGE_LEFT || side == bssh_layout_manager::EDGE_RIGHT) {
			painter.translate(strip.center());
			painter.rotate(side == bssh_layout_manager::EDGE_LEFT ? -90 : 90);
			painter.drawText(QRect(-strip.height() / 2, -strip.width() / 2, strip.height(), strip.width()),
			                 Qt::AlignCenter, label);
		} else {
			painter.drawText(strip, Qt::AlignCenter, label);
		}
		painter.restore();
	} else if (m_drop_edge == BSSH_DROP_PLACE) {
		/* The whole pane, and said: no split and no swap, but a place in a row. */
		QColor fill(palette().color(QPalette::Highlight));
		fill.setAlphaF(0.55);
		painter.fillRect(rect(), fill);
		painter.save();
		painter.setPen(palette().color(QPalette::HighlightedText));
		painter.drawText(rect(), Qt::AlignCenter | Qt::TextWordWrap, tr("To this place, the rest moving along"));
		painter.restore();
	} else if (m_drop_edge >= 0) {
		QRect zone = rect();
		switch (m_drop_edge) {
		case bssh_layout_manager::EDGE_LEFT:   zone.setWidth(width() / 2); break;
		case bssh_layout_manager::EDGE_RIGHT:  zone.setLeft(width() / 2); break;
		case bssh_layout_manager::EDGE_TOP:    zone.setHeight(height() / 2); break;
		case bssh_layout_manager::EDGE_BOTTOM: zone.setTop(height() / 2); break;
		default:
			zone = rect().adjusted(width() / 4, height() / 4, -width() / 4, -height() / 4);
			break;
		}

		QColor fill(palette().color(QPalette::Highlight));
		fill.setAlphaF(0.35);
		painter.fillRect(zone, fill);
	}

	/*
	 * The ring: the four bands at once, faint, with a dashed line where
	 * they end -- inside it a drop splits or swaps, on it a drop makes a
	 * tab with its bar on that side.
	 */
	if (m_tab_ring && !m_being_dragged) {
		const int band = bssh_drop_band(m_cell_height);
		const QRect inner = rect().adjusted(band, band, -band, -band);
		QColor faint(palette().color(QPalette::Highlight));
		faint.setAlphaF(0.14);
		QPainterPath ring;
		ring.addRect(rect());
		ring.addRect(inner);
		ring.setFillRule(Qt::OddEvenFill);
		painter.fillPath(ring, faint);
		QPen line(palette().color(QPalette::Highlight));
		line.setStyle(Qt::DashLine);
		painter.save();
		painter.setPen(line);
		painter.setBrush(Qt::NoBrush);
		painter.drawRect(inner.adjusted(0, 0, -1, -1));
		painter.restore();
	}

	if (m_being_dragged) {
		const QColor accent = palette().color(QPalette::Highlight);

		QColor mesh(accent);
		mesh.setAlphaF(0.35);
		QPen net(mesh);
		net.setWidthF(qMax(1.0, m_cell_height / 8.0));
		painter.setPen(net);

		const int step = qMax(10, m_cell_height);
		for (int x = -height(); x < width(); x += step) {
			painter.drawLine(x, height(), x + height(), 0);
		}

		QColor edge(accent);
		edge.setAlphaF(0.9);
		QPen outline(edge);
		outline.setWidth(qMax(3, m_cell_height / 4));
		painter.setPen(outline);
		painter.setBrush(Qt::NoBrush);
		const int inset = outline.width() / 2;
		painter.drawRect(rect().adjusted(inset, inset, -inset - 1, -inset - 1));
	}

	/*
	 * The visual bell, last and over everything: every pixel of the pane
	 * inverted, as other terminals do. It swapped the default colours
	 * once, which left any cell in a colour of its own, the pictures and
	 * the scrollbar as they were -- the holder, 2026-11-23: "does not
	 * invert the whole terminal like other terminals". White by
	 * difference is the inverse of whatever is underneath.
	 */
	if (m_bell_flash) {
		painter.setCompositionMode(QPainter::CompositionMode_Difference);
		painter.fillRect(rect(), Qt::white);
	}
}

/*
 * One emoji in its cells. Sized from the cell rather than the terminal
 * font, since a colour face's pictures are taller than a monospace
 * font's letters at one point size: a pixel size a little under the
 * smaller of the box's sides, so a wide emoji fills its two cells' height
 * and a narrow one (U+2764 alone, text by default) fits its one.
 */
/*
 * The underline styles (vterm-patch/0029), each at the font's own line
 * width and along the cell's bottom edge, where the single line always
 * was. Dots, dashes and the wave are laid out from the view's left edge
 * rather than the cell's, so a run of cells reads as one line rather than
 * a pattern restarting at every cell: the wave has one period a cell, and
 * every cell starts where the last ended. Undercurl is what an editor
 * marks a spelling or a compiler error with, in the error's colour (SGR
 * 58); drawn as a plain line, it said "link" instead.
 */
void bssh_terminal_view::draw_underline(QPainter &painter, int style, const QRect &box,
                                        const QColor &colour) const {
	const int line = qMax(1, m_strike_width);
	const int bottom = box.bottom() + 1;
	const int left = box.left(), right = box.right() + 1;

	switch (style) {
	case bssh_cell_t::UNDERLINE_DOUBLE:
		painter.fillRect(left, bottom - line, box.width(), line, colour);
		painter.fillRect(left, bottom - 3 * line, box.width(), line, colour);
		break;
	case bssh_cell_t::UNDERLINE_CURLY: {
		const double amplitude = qMax(1.0, 1.5 * line);
		const double middle = bottom - amplitude - line / 2.0;
		const double period = qMax(4, m_cell_width);
		QPainterPath path;
		for (int px = left; px <= right; ++px) {
			const double py = middle + amplitude * std::sin(6.283185307179586 * px / period);
			if (px == left) path.moveTo(px, py);
			else path.lineTo(px, py);
		}
		painter.save();
		painter.setRenderHint(QPainter::Antialiasing, true);
		painter.setPen(QPen(colour, line, Qt::SolidLine, Qt::FlatCap, Qt::RoundJoin));
		painter.setBrush(Qt::NoBrush);
		painter.drawPath(path);
		painter.restore();
		break;
	}
	case bssh_cell_t::UNDERLINE_DOTTED:
	case bssh_cell_t::UNDERLINE_DASHED: {
		const bool dotted = style == bssh_cell_t::UNDERLINE_DOTTED;
		const int on = dotted ? line : qMax(2, 3 * line);
		const int period = on + (dotted ? line : qMax(2, 2 * line));
		for (int px = left - left % period; px < right; px += period) {
			const int from = qMax(px, left), to = qMin(px + on, right);
			if (to > from) painter.fillRect(from, bottom - line, to - from, line, colour);
		}
		break;
	}
	default:
		painter.fillRect(left, bottom - line, box.width(), line, colour);
		break;
	}
}

bool bssh_terminal_view::s_shape_every_run = false;

/*
 * A run of ordinary cells by its glyphs, each put in its column, where
 * drawText would shape the text again on every frame: find its script,
 * run HarfBuzz over it, measure it -- to learn that each character is one
 * glyph, one cell along. That was most of what scrolling output cost.
 *
 * Only where that is all shaping would do: ligatures off, and every
 * character with a glyph of its own in the face. A cell with marks is a
 * run by itself, which the caller gives to drawText, and anything past
 * the BMP is refused here.
 */
bool bssh_terminal_view::draw_run_glyphs(QPainter &painter, const QPointF &at, const QString &text,
                                          const QString &family, bool bold, bool italic) {
	if (default_font_ligatures() || s_shape_every_run) return false;

	const QString key = family + (bold ? QLatin1Char('B') : QLatin1Char('b'))
	                           + (italic ? QLatin1Char('I') : QLatin1Char('i'));
	auto face = m_run_faces.find(key);
	if (face == m_run_faces.end()) {
		run_face_t made;
		made.font = QRawFont::fromFont(cell_font(family, bold, italic));
		face = m_run_faces.insert(key, made);
	}
	if (!face->font.isValid()) return false;

	m_run_glyphs.resize(text.size());
	m_run_places.resize(text.size());
	for (int i = 0; i < text.size(); ++i) {
		const QChar ch = text.at(i);
		auto glyph = face->glyphs.constFind(ch.unicode());
		if (glyph == face->glyphs.constEnd()) {
			const QList<quint32> found = ch.isSurrogate() ? QList<quint32>()
			                                              : face->font.glyphIndexesForString(QString(ch));
			glyph = face->glyphs.insert(ch.unicode(), found.size() == 1 ? found.first() : 0);
		}
		if (glyph.value() == 0) return false;
		m_run_glyphs[i] = glyph.value();
		m_run_places[i] = QPointF(i * m_cell_width, 0);
	}

	QGlyphRun run;
	run.setRawFont(face->font);
	run.setGlyphIndexes(m_run_glyphs);
	run.setPositions(m_run_places);
	painter.drawGlyphRun(at, run);
	return true;
}

void bssh_terminal_view::draw_emoji(QPainter &painter, const QString &text, const QRect &box) {
	QFont font(bssh_font_catalog::instance().emoji_family());
	font.setPixelSize(qMax(1, int(qMin(box.height(), box.width()) * 0.85)));
	painter.save();
	painter.setClipRect(box);
	painter.setFont(font);
	painter.drawText(box, Qt::AlignCenter, text);
	painter.restore();
}

void bssh_terminal_view::draw_sized_text(QPainter &painter, const QRect &box, const QString &text,
                                          const bssh_text_size_t &size, const bssh_cell_t &cell, const QColor &colour) {
	const qreal fraction = size.den > 0 ? qreal(size.num) / size.den : 1.0;
	const qreal factor = size.scale * fraction;
	const QList<uint> characters = text.toUcs4();
	const bssh_font_catalog &catalog = bssh_font_catalog::instance();
	const QString family = catalog.family_for_cell(m_font_id, cell.ch);
	const bool emoji = catalog.is_emoji_family(family);
	const QFont &font = cell_font(family, cell.attrs & bssh_cell_t::BOLD, cell.attrs & bssh_cell_t::ITALIC);

	/* As wide as the text is at its size, narrowed where the program gave
	 * it fewer columns than it takes here. */
	const qreal natural = emoji ? box.width() * fraction : QFontMetricsF(font).horizontalAdvance(text) * factor;
	const qreal wide = qMin<qreal>(natural, box.width());
	const qreal tall = m_cell_height * factor;
	if (wide <= 0 || tall <= 0) return;

	/* Aligned in the block where there is a fraction to leave room. */
	const auto placed = [](int align, qreal room) { return align == 1 ? room : align == 2 ? room / 2 : 0.0; };
	const qreal x = box.left() + (size.den > 0 ? placed(size.halign, box.width() - wide) : 0.0);
	const qreal y = box.top() + (size.den > 0 ? placed(size.valign, box.height() - tall) : 0.0);

	painter.save();
	painter.setClipRect(box, Qt::IntersectClip);
	/* The text's own columns: the block's, unless a fraction leaves room. */
	const int columns = size.den > 0 ? qMax(1, qRound(wide / factor / qMax(1, m_cell_width))) : size.width;
	const QRect row(0, 0, columns * m_cell_width, m_cell_height);
	if (emoji) draw_emoji(painter, text, QRectF(x, y, wide, tall).toRect());
	painter.translate(x, y);
	painter.scale(factor, factor);
	if (!emoji) {
		painter.save();
		painter.scale(wide / natural, 1);
		if (characters.size() == 1 && draw_box_characters && bssh_box_drawn(characters.first())) {
			bssh_draw_box(painter, characters.first(), row, colour);
		} else {
			painter.setFont(font);
			painter.setPen(colour);
			painter.drawText(QPointF(0, m_baseline), text);
		}
		painter.restore();
	}
	if (cell.attrs & bssh_cell_t::UNDERLINE) {
		const bssh_color_t own = cell.underline_colour();
		draw_underline(painter, cell.underline() ? cell.underline() : bssh_cell_t::UNDERLINE_SINGLE, row,
		               own.kind == bssh_color_t::DEFAULT ? colour : resolve(own, m_foreground));
	}
	if (cell.attrs & bssh_cell_t::STRIKE) painter.fillRect(0, m_strike_y, row.width(), m_strike_width, colour);
	if (cell.style & bssh_cell_t::OVERLINE) painter.fillRect(0, 0, row.width(), m_strike_width, colour);
	painter.restore();
}

void bssh_terminal_view::paintEvent(QPaintEvent *event) {
	bool painted_blink = false;
	/* A paint of some rows that met no blinking text says nothing of the
	 * others: ended there, the blink left text in its dark half unseen. */
	const bool whole = QRegion(rect()).subtracted(event->region()).isEmpty();
	const auto settle_blink = qScopeGuard([this, &painted_blink, whole] {
		if (painted_blink || whole) sync_text_blink(painted_blink);
	});
	QPainter painter(this);
	painter.fillRect(rect(), effective_background());
	painter.setFont(m_font);
	painter.setPen(m_foreground);

	/*
	 * Everything below is drawn in GRID coordinates, inset far enough for
	 * the focus border to sit beside the cells rather than on top of them.
	 * The border itself is drawn at the end, after the transform is put
	 * back.
	 */
	painter.translate(grid_origin_x(), BSSH_GRID_INSET_PX);

	if (!m_screen) {
		/* No session yet: name the app rather than showing a blank void. */
		const QString placeholder = QString::fromLatin1(BSSH_PLACEHOLDER);
		for (int col = 0; col < placeholder.size() && col < m_cols; ++col) {
			painter.drawText(QPointF(col * m_cell_width, m_baseline), QString(placeholder.at(col)));
		}
		return;
	}

	const int rows = qMin(m_rows, m_screen->rows());
	const int cols = qMin(m_cols, m_screen->cols());

	/*
	 * With an offset, the top of the view comes from the scrollback and
	 * the live screen slides down out of sight by the same amount. The
	 * screen itself is untouched: scrolling back is something the VIEW
	 * does, so the session carries on and the grid the remote believes in
	 * never changes.
	 */
	const int history = m_scrollback ? m_scrollback->count() : 0;
	const int offset = qBound(0, m_scroll_offset, history);

	/*
	 * Images the remote asked to put UNDER the text (kitty's z < 0, how a
	 * program puts a background behind a TUI). This pass has to run before
	 * the cells are drawn, which is why there are two of them.
	 *
	 * The comment here used to describe exactly this, next to a single
	 * loop that drew everything over the text -- a comment describing an
	 * intention rather than the code beneath it, which is worse than no
	 * comment at all because it stops the reader looking.
	 *
	 * One frame for both passes: a picture read back from disk and drawn
	 * in this frame is kept while another is read back (sec 7.1).
	 */
	if (m_images) m_images->begin_frame();
	draw_images(painter, offset, true);

	/*
	 * Cell by cell, and per-cell QFont changes for bold/italic. That is
	 * the naive renderer on purpose: sec 9.5's shared glyph atlas and
	 * per-row glyph runs are M9, and building a cache now -- before the
	 * font pipeline exists and before there is anything to profile --
	 * would be a cache written to be thrown away.
	 */
	/*
	 * Only the rows the paint was asked for (update_rows()): the painter
	 * clips to them anyway, so drawing the rest is work nobody sees. One
	 * row more on each side, because a glyph can reach into the next row
	 * -- an accent above, a descender below -- and its part inside the
	 * repainted band has to be drawn again over the background that was
	 * just filled there.
	 */
	const QRect asked = event->rect();
	const int first_row = qMax(0, (asked.top() - BSSH_GRID_INSET_PX) / qMax(1, m_cell_height) - 1);
	const int last_row = qMin(rows - 1, (asked.bottom() - BSSH_GRID_INSET_PX) / qMax(1, m_cell_height) + 1);

	/*
	 * Text at a size of its own (OSC 66, sec 7.0f) stands over several
	 * rows, so its cells' backgrounds are drawn with their rows and the
	 * text after them all, once for each block.
	 */
	struct sized_text_t {
		QRect box;
		QString text;
		bssh_text_size_t size;
		bssh_cell_t cell;
		QColor colour;
	};
	QList<sized_text_t> sized_texts;
	QSet<QPair<qint64, int>> sized_seen;
	bssh_text_blocks<qint64> blocks;
	const auto stored_cell = [this](qint64 line, int col) -> const bssh_cell_t & { return cell_for_line(line, col); };

	/*
	 * And of those only the ones some part of the asked region touches,
	 * which is not its bounding rectangle: output scrolling asks for the
	 * new rows at the bottom and for what is under the pane's corner at
	 * the top, and the rectangle round both is the whole screen. The same
	 * row more on each side.
	 */
	const QRegion &region = event->region();
	const auto row_asked = [&](int row) {
		return region.intersects(QRect(0, BSSH_GRID_INSET_PX + (row - 1) * m_cell_height, width(), 3 * m_cell_height));
	};

	for (int row = first_row; row <= last_row; ++row) {
		if (!row_asked(row)) continue;
		const qreal baseline = m_baseline + row * m_cell_height;

		/*
		 * Rows above the fold come from history; the rest from the live
		 * screen, shifted down by however far back the view is.
		 */
		const int history_index = history - offset + row;
		const bool from_history = offset > 0 && history_index < history;
		const QList<bssh_cell_t> &history_line =
		        from_history ? m_scrollback->line(history_index) : QList<bssh_cell_t>();
		const int screen_row = row - offset;

		/*
		 * Drawn in RUNS rather than cell by cell (sec 9.5's "per-row
		 * glyph runs"). One drawText per cell measured at 94 ms for a
		 * full screen -- eleven frames a second, which is visible lag
		 * while output is streaming -- because each call re-sets the
		 * painter's font and re-lays out a one-character string.
		 *
		 * A run is a stretch of ordinary cells sharing everything that
		 * decides how they are drawn. Anything that changes mid-row
		 * (colour, weight, the family serving the glyph, a wide glyph,
		 * the selection) ends the run and starts the next.
		 */
		QString run_text;
		int run_start = 0;
		QColor run_fg;
		QString run_family;
		bool run_bold = false;
		bool run_italic = false;
		bool run_sequence = false;  /* one cell's character and its marks */

		auto flush_run = [&] {
			if (run_text.isEmpty()) return;

			painter.setPen(run_fg);
			const QPointF at(run_start * m_cell_width, baseline);
			if (run_sequence || !draw_run_glyphs(painter, at, run_text, run_family, run_bold, run_italic)) {
				painter.setFont(cell_font(run_family, run_bold, run_italic));
				painter.drawText(at, run_text);
			}

			run_text.clear();
		};

		const auto logical_cell = [&](int at) -> const bssh_cell_t & {
			static const bssh_cell_t blank;
			if (at >= cols) return blank;
			return from_history ? (at < history_line.size() ? history_line.at(at) : blank)
			                    : (screen_row >= 0 ? m_screen->cell(screen_row, at) : blank);
		};

		/*
		 * Right-to-left text in its order where the program asked for it
		 * (BDSM, CSI 8 h): the row drawn as bssh_bidi_visual_order puts it,
		 * a bracket in right-to-left text mirrored. The grid is untouched.
		 */
		QList<bssh_cell_t> reordered;
		QList<int> visual;
		if (m_emulator && m_emulator->bidi_implicit()) {
			QList<bssh_cell_t> logical;
			logical.reserve(cols);
			for (int col = 0; col < cols; ++col) logical.append(logical_cell(col));
			QList<bool> mirrored;
			visual = bssh_bidi_visual_order(logical, &mirrored, m_emulator->bidi_paragraph());
			for (int at = 0; at < visual.size(); ++at) {
				bssh_cell_t cell = logical.at(visual.at(at));
				if (mirrored.at(at)) cell.ch = QChar::mirroredChar(cell.ch);
				reordered.append(cell);
			}
		}
		const auto cell_at = [&](int at) -> const bssh_cell_t & {
			static const bssh_cell_t blank;
			if (!reordered.isEmpty()) return at < reordered.size() ? reordered.at(at) : blank;
			return logical_cell(at);
		};

		/*
		 * Regional indicators pair from the first of a run into flags
		 * (sec 9.3), each letter a cell as wcwidth counts it: the pair
		 * is one picture over its two cells, drawn with the first.
		 */
		const auto regional = [](char32_t ch) { return ch >= 0x1f1e6 && ch <= 0x1f1ff; };
		int regional_run = 0;
		int flag_drawn_to = -1;

		/*
		 * DEC's double-size lines: libvterm lays such a line out in half
		 * the columns, and it is drawn twice as wide -- DECDHL's halves
		 * twice as tall as well, each showing its half -- by scaling the
		 * row, clipped to its own band. Drawn at normal size until
		 * 2026-12-15.
		 */
		const quint8 line_size = cell_at(0).style & bssh_cell_t::LINE_SIZE;
		if (line_size) {
			const int top = row * m_cell_height;
			const bool tall = line_size & bssh_cell_t::LINE_TALL;
			const bool lower = line_size == bssh_cell_t::LINE_SIZE;
			painter.save();
			painter.setClipRect(QRect(0, top, cols * m_cell_width, m_cell_height), Qt::IntersectClip);
			painter.translate(0, top - (lower ? m_cell_height : 0));
			painter.scale(2, tall ? 2 : 1);
			painter.translate(0, -top);
		}

		bssh_kitty_placeholder_t left_placeholder;
		for (int col = 0; col < cols; ++col) {
			const bssh_cell_t &own = cell_at(col);

			/*
			 * A cell of a sized block takes its colours, its selection and
			 * its find mark from the block's first cell, as one character
			 * does. One whose block no longer stands whole is the ordinary
			 * cell it would have been, and so on a line drawn reordered or
			 * at DEC's double size.
			 */
			bssh_text_size_t size;
			QString sized_text;
			const bool sized = bssh_text_size_of(own.ch, &size);
			const bool in_block = sized && visual.isEmpty() && !line_size
			                      && blocks.whole(line_for_row(row), col, size, stored_cell, &sized_text);
			bssh_cell_t plain;
			if (sized && !in_block) {
				plain = own;
				plain.ch = bssh_text_size_plain(own.ch);
				plain.width = 1;
			}
			const qint64 cell_line = line_for_row(row) - (in_block ? size.row : 0);
			const int cell_col = col - (in_block ? size.col : 0);
			const bssh_cell_t &cell = in_block ? stored_cell(cell_line, cell_col) : sized ? plain : own;

			/* The far half of a double-width glyph: already drawn. */
			if (cell.width == 0) continue;
			regional_run = regional(cell.ch) ? regional_run + 1 : 0;
			/* SGR 8: the cell keeps its background and underline and
			 * draws no glyph; selecting and copying it still gives the
			 * text, as in xterm. */
			/*
			 * SGR 5: blinking text spends half of each second without its
			 * glyph, as xterm and Konsole draw it; drawn steady until
			 * 2026-12-15. The timer runs only while a blinking cell is
			 * on screen.
			 */
			if (cell.attrs & bssh_cell_t::BLINK) painted_blink = true;
			const bool concealed = (cell.style & bssh_cell_t::CONCEAL)
			                       || ((cell.attrs & bssh_cell_t::BLINK) && !m_text_blink_on);
			const bool flag_first = !concealed && regional_run % 2 == 1 && cell.width == 1 && regional(cell_at(col + 1).ch)
			                        && !bssh_font_catalog::instance().emoji_family().isEmpty();

			QColor fg = resolve(cell.fg, m_foreground);
			QColor bg = resolve(cell.bg, m_background);

			if (cell.attrs & bssh_cell_t::INVERSE) std::swap(fg, bg);

			/*
			 * DECSCNM reverse video (sec 6.4) flips the whole screen, so
			 * it swaps every cell here, on top of the per-cell inverse and
			 * before the selection swap -- a selection stays visible by
			 * re-inverting whatever it lands on. The comparisons below use
			 * effective_background(), so a default cell now matches the
			 * base fill and is not redundantly repainted.
			 */
			if (painted_reverse()) std::swap(fg, bg);

			/*
			 * Selection inverts rather than tinting: it stays visible
			 * whatever colours the cell already carries, which a fixed
			 * highlight colour cannot promise against 256 possible
			 * backgrounds.
			 */
			/* By the cell's place in the grid, which is what a selection holds. */
			if (is_selected(cell_line, visual.isEmpty() ? cell_col : visual.value(col, col))) {
				std::swap(fg, bg);
				if (const auto *set = program_colour(BSSH_COLOUR_SELECTION_BACKGROUND))
					if (set->state == BSSH_COLOUR_SET) bg = QColor(QRgb(0xff000000 | set->rgb));
				if (const auto *set = program_colour(BSSH_COLOUR_SELECTION_FOREGROUND))
					if (set->state == BSSH_COLOUR_SET) fg = QColor(QRgb(0xff000000 | set->rgb));
			}

			/*
			 * sec 9.3's floor, applied AFTER both swaps and to the
			 * colour that ends up drawing the glyph, against the one
			 * that ends up behind it.
			 *
			 * The order is the whole point. Lifting before the swaps
			 * puts a lifted colour behind an inverse cell, which
			 * repaints a faithful palette's background block for no
			 * readability gain -- the text on that block is the other
			 * colour, and lifting THAT is what makes it readable. A
			 * background is not text, and only text is lifted.
			 */
			if (m_raise_contrast) fg = QColor(bssh_raise_contrast(fg.rgb(), bg.rgb()));

			/*
			 * Faint text (SGR 2) halfway to what is behind it, as VTE
			 * draws it. After the floor, which would otherwise lift it
			 * straight back to full strength, and a blend rather than a
			 * darkening so it fades on a light scheme as on a dark one.
			 * Drawn at full strength before, faint output -- the grey
			 * half of a modern tool's status line -- had no emphasis
			 * left to lose.
			 */
			if (cell.attrs & bssh_cell_t::DIM) {
				fg = QColor((fg.red() + bg.red()) / 2, (fg.green() + bg.green()) / 2,
				            (fg.blue() + bg.blue()) / 2);
			}

			/*
			 * And dimmed after the floor, never before: the floor
			 * lifts until it clears, so a dim applied first is simply
			 * undone. Text only -- the background keeps its pure
			 * black, so this turns the light down rather than
			 * greying the screen out.
			 */
			if (m_text_brightness != 100) {
				fg = QColor(bssh_dim(fg.rgb(), m_text_brightness));

				/*
				 * And the block behind it, where there is one. An
				 * inverse cell and a selection both draw a solid
				 * rectangle in what was the FOREGROUND -- the
				 * brightest object on the screen -- so leaving it
				 * alone made the night setting miss the one thing
				 * most likely to have prompted it. Measured: at 50%
				 * the text went 255 -> 127 and the inverse block
				 * stayed 255.
				 *
				 * The terminal's own background is excluded by the
				 * same test the fill below uses, so pure black stays
				 * pure black and only a cell that asked for a colour
				 * of its own comes down.
				 */
				if (bg != effective_background()) {
					bg = QColor(bssh_dim(bg.rgb(), m_text_brightness));
				}
			}

			/*
			 * Find highlight (sec 6.4), last so the brightness slider does
			 * not dim the one thing a search exists to make findable: the
			 * current match burns amber, the rest a muted amber, dark text
			 * on both. A fixed pair rather than the scheme's, because a
			 * match has to stand out against 256 possible backgrounds the
			 * way a browser's find does.
			 */
			if (!m_find_matches.isEmpty()) {
				if (is_current_find_match(cell_line, cell_col)) {
					bg = QColor(0xff, 0xd5, 0x4f);
					fg = QColor(0x1c, 0x1c, 0x1c);
				} else if (is_find_match(cell_line, cell_col)) {
					bg = QColor(0x9a, 0x7a, 0x00);
					fg = QColor(0xf4, 0xf4, 0xf4);
				}
			}

			const int x = col * m_cell_width;
			const int y = row * m_cell_height;
			const int width = qMax(1, int(cell.width)) * m_cell_width;

			if (bg != effective_background()) painter.fillRect(x, y, width, m_cell_height, bg);

			if (in_block) {
				flush_run();
				const QPair<qint64, int> origin(cell_line, cell_col);
				if (!concealed && !sized_seen.contains(origin)) {
					sized_seen.insert(origin);
					sized_texts.append({ QRect(cell_col * m_cell_width, (row - size.row) * m_cell_height,
					                           size.cols() * m_cell_width, size.scale * m_cell_height),
					                     sized_text, size, cell, fg });
				}
				continue;
			}

			const bool blank_cell = concealed || cell.ch == U'\0' || cell.ch == U' ';
			const bool wide = cell.width > 1;

			/*
			 * A line or block character drawn as shapes filling the cell
			 * (term/box_drawing.h): the font's glyph, drawn to the font's
			 * advance, left a dot at every cell boundary of a line -- the
			 * rules a TUI drew round its prompt, the holder, 2026-11-13.
			 */
			/*
			 * kitty's Unicode placeholder (U+10EEEE): this cell's piece of
			 * the picture its colours and marks name, in place of a glyph
			 * (term/kitty_diacritics.h). How a picture reaches a terminal
			 * through tmux, which passes text and drops everything else.
			 */
			const bool placeholder = bssh_grapheme_base(cell.ch) == 0x10EEEE;
			if (placeholder) {
				flush_run();
				left_placeholder = draw_kitty_placeholder(painter, cell, left_placeholder, QRect(x, y, width, m_cell_height));
			} else {
				left_placeholder = bssh_kitty_placeholder_t();
			}

			if (placeholder) {
				/* Drawn above; nothing of the cell's own glyph. */
			} else if (col == flag_drawn_to) {
				/* The flag's second letter, drawn with the first. */
				flush_run();
			} else if (flag_first) {
				flush_run();
				const char32_t pair[] = { cell.ch, cell_at(col + 1).ch };
				draw_emoji(painter, QString::fromUcs4(pair, 2), QRect(x, y, 2 * m_cell_width, m_cell_height));
				flag_drawn_to = col + 1;
			} else if (!blank_cell && draw_box_characters && bssh_box_drawn(cell.ch)) {
				flush_run();
				bssh_draw_box(painter, cell.ch, QRect(x, y, width, m_cell_height), fg);
			} else if (!blank_cell && bssh_font_catalog::instance().is_emoji_family(
			                   bssh_font_catalog::instance().family_for_cell(m_font_id, cell.ch))) {
				/*
				 * A colour emoji (sec 9.3) is a picture in a face with no
				 * fixed pitch: drawn alone, centred and scaled to the cells
				 * the emulator gave it, two for a wide one.
				 */
				flush_run();
				draw_emoji(painter, bssh_grapheme_text(cell.ch), QRect(x, y, width, m_cell_height));
			} else if (!blank_cell) {
				/*
				 * Which family carries THIS character (sec 9.3). Asked
				 * per cell because that is the granularity the answer
				 * changes at, and cheap because the catalog caches
				 * coverage: the work is a hash lookup, not a font
				 * construction.
				 */
				const QString family =
				        bssh_font_catalog::instance().family_for_cell(m_font_id, cell.ch);

				const bool bold = cell.attrs & bssh_cell_t::BOLD;
				const bool italic = cell.attrs & bssh_cell_t::ITALIC;

				/* A character with its marks is drawn alone too, the run
				 * counting one character to a cell (term/grapheme.h). */
				const bool sequence = bssh_grapheme_is_sequence(cell.ch);
				const bool continues = !run_text.isEmpty() && !wide && !sequence &&
				                        run_start + run_text.size() == col &&
				                        family == run_family && fg == run_fg &&
				                        bold == run_bold && italic == run_italic;

				if (!continues) {
					flush_run();
					run_start = col;
					run_fg = fg;
					run_family = family;
					run_bold = bold;
					run_italic = italic;
					run_sequence = sequence;
				}

				/*
				 * Appended without building a temporary QString per
				 * character: fromUcs4 allocates, and this runs once per
				 * cell on screen per repaint. Only the rare non-BMP
				 * codepoint needs the slow path.
				 */
				if (cell.ch < 0x10000) {
					run_text.append(QChar(char16_t(cell.ch)));
				} else {
					run_text.append(bssh_grapheme_text(cell.ch));
				}

				/*
				 * A double-width glyph is drawn alone: the run relies on
				 * every glyph advancing exactly one cell (see
				 * cell_font's letter spacing), and a glyph that advances
				 * two would push the rest of the run half a screen out
				 * of line.
				 */
				if (wide || sequence) flush_run();
			} else {
				flush_run();
			}

			/*
			 * A link is underlined so it is visibly one. Terminals
			 * differ on whether to colour them too; underlining alone
			 * keeps the remote's own colours intact, which matters when
			 * the link IS the output (ls --color, a compiler error).
			 */
			bssh_cell_t::underline_t underline = cell.underline();
			if (!underline && (cell.link != 0 || (cell.attrs & bssh_cell_t::UNDERLINE)))
				underline = bssh_cell_t::UNDERLINE_SINGLE;
			if (underline) {
				/* SGR 58's colour where the remote gave one, else the
				 * text's, after every swap and dim the text had. */
				const bssh_color_t own = cell.underline_colour();
				QColor colour = fg;
				if (own.kind != bssh_color_t::DEFAULT) {
					colour = resolve(own, m_foreground);
					if (m_text_brightness != 100) colour = QColor(bssh_dim(colour.rgb(), m_text_brightness));
				}
				draw_underline(painter, underline, QRect(x, y, width, m_cell_height), colour);
			}
			/* SGR 9, through the middle at the font's own height and
			 * weight, filled cell edge to cell edge so a struck run is
			 * one line. Kept per cell since 2026-10-26 and drawn since
			 * 2026-11-13; until then struck text showed as plain. */
			if (cell.attrs & bssh_cell_t::STRIKE)
				painter.fillRect(x, y + m_strike_y, width, m_strike_width, fg);
			/* SGR 53, along the cell's top edge at the strike's weight:
			 * a rule over a row without a row of its own. */
			if (cell.style & bssh_cell_t::OVERLINE)
				painter.fillRect(x, y, width, m_strike_width, fg);
		}

		flush_run();
		if (line_size) painter.restore();
	}

	for (const sized_text_t &each : std::as_const(sized_texts)) {
		draw_sized_text(painter, each.box, each.text, each.size, each.cell, each.colour);
	}
	/* Kept true by a paint of some rows that has none: the rest may. */
	if (!sized_texts.isEmpty()) m_sized_text_shown = true;
	else if (whole) m_sized_text_shown = false;

	/*
	 * A command that failed, as its shell reported (OSC 133 D): a bar
	 * down the left of its prompt's line, as Ghostty marks one. Over the
	 * cells' backgrounds, in the grid's first pixels, so it takes no column.
	 */
	if (m_emulator) {
		const qint64 top = line_for_row(0);
		for (const bssh_emulator::command_mark_t &mark : m_emulator->command_marks()) {
			if (mark.status <= 0 || mark.line < top || mark.line >= top + rows) continue;
			painter.fillRect(QRect(0, int(mark.line - top) * m_cell_height, qMax(2, m_cell_width / 4), m_cell_height),
			                 QColor(0xe0, 0x40, 0x40));
		}
	}

	/* The second of the two image passes: everything at z >= 0, over the
	 * text it covers. The z < 0 pass ran before the cells were drawn. */
	draw_images(painter, offset, false);

	/* The main cursor's colour and that of the text under it: the scheme's or
	 * the program's, lifted and dimmed as below. */
	const auto cursor_ink_now = [this] {
		const QRgb ink = m_raise_contrast ? bssh_raise_contrast(m_scheme.cursor, effective_background().rgb())
		                                  : m_scheme.cursor;
		return QColor(bssh_dim(ink, m_text_brightness));
	};
	const bssh_program_colour_t *under = program_colour(BSSH_COLOUR_CURSOR_TEXT);
	const QColor cursor_text = under && under->state == BSSH_COLOUR_SET ? QColor(QRgb(0xff000000 | under->rgb))
	                                                                    : effective_background();
	if (offset == 0 && m_cursor_on && m_emulator && m_emulator->extra_cursors().count > 0)
		draw_extra_cursors(painter, cursor_ink_now(), cursor_text);

	/*
	 * No cursor while reading history: it belongs to the live screen. And
	 * none on the dark half of a blink (sec 10.2).
	 */
	if (m_screen->cursor_visible() && offset == 0 && m_cursor_on) {
		int x = visual_column(m_screen->cursor_row(), m_screen->cursor_col()) * m_cell_width;
		int y = m_screen->cursor_row() * m_cell_height;
		int cursor_width = m_cell_width;
		int cursor_height = m_cell_height;
		const bssh_cell_t &cell = m_screen->cell(m_screen->cursor_row(), m_screen->cursor_col());

		/* On text at a size of its own the cursor covers the whole block,
		 * as the protocol asks and kitty draws it. */
		bssh_text_size_t size;
		QString sized_text;
		const bool in_block = bssh_text_size_of(cell.ch, &size) && !(cell.style & bssh_cell_t::LINE_SIZE)
		                      && x == m_screen->cursor_col() * m_cell_width
		                      && blocks.whole(line_for_row(m_screen->cursor_row()), m_screen->cursor_col(), size,
		                                      stored_cell, &sized_text);
		if (in_block) {
			x -= size.col * m_cell_width;
			y -= size.row * m_cell_height;
			cursor_width = size.cols() * m_cell_width;
			cursor_height = size.scale * m_cell_height;
		}

		/* On a double-size line the cursor is as wide as its cell. */
		const bool cursor_doubled = cell.style & bssh_cell_t::LINE_SIZE;
		if (cursor_doubled) {
			painter.save();
			painter.scale(2, 1);
		}
		const auto unscale = qScopeGuard([&painter, cursor_doubled] {
			if (cursor_doubled) painter.restore();
		});

		/*
		 * Underline and bar are thin marks laid over the cell, so the
		 * character stays as it was drawn. Only the block has to punch
		 * the glyph out of itself: a solid block that simply covered the
		 * cell would hide the one character the user is looking at.
		 */
		/*
		 * Dimmed with everything else. A block cursor is the brightest
		 * thing on the screen and it BLINKS, so leaving it at full
		 * strength would leave the one object most likely to be the
		 * reason somebody reached for the slider.
		 */
		/*
		 * sec 9.3's floor reaches the cursor too, and it did not.
		 *
		 * The setting says it lifts "a drawn colour ... when the
		 * scheme's own value falls under it", and a cursor is a drawn
		 * colour a person picks: the colour editor offers Background,
		 * Text and Cursor, so a cursor that vanishes into its own
		 * background is reachable through the feature that exists to
		 * choose one. The five shipped schemes all set cursor equal to
		 * foreground, which is why nothing had ever noticed -- their
		 * cursor clears the floor because their TEXT does.
		 *
		 * Against the background, before the dim, in that order: the
		 * comment on the text path twenty lines up says why -- the
		 * floor lifts until it clears, so a dim applied first is simply
		 * undone.
		 */
		const QColor cursor_colour = cursor_ink_now();

		/*
		 * An UNFOCUSED terminal gets a hollow block, whatever shape it
		 * would otherwise draw -- konsole's convention, and xterm's and
		 * gnome-terminal's before it (sec 10.2).
		 *
		 * Whatever shape, because the outline is doing a different job
		 * from the shape. The shape says what kind of cursor the host
		 * asked for; the outline says "your keystrokes are not going
		 * here", and an unfilled bar or underline is a one-pixel line
		 * with a one-pixel hole in it -- a distinction nobody can see at
		 * the moment they most need it. This is the same safety question
		 * sec 8.3 calls non-negotiable about the focus border, asked of
		 * the one mark that is on screen even with a single pane, where
		 * that border is deliberately not drawn.
		 *
		 * hasFocus() rather than the focus border's flag: the border is
		 * suppressed when there is only one pane, and a lone terminal in
		 * a window the user has clicked away from is exactly a terminal
		 * that should not look live.
		 */
		if (!hasFocus()) {
			const qreal pen = qMax(1, m_cell_height / 12);
			painter.setPen(QPen(cursor_colour, pen));
			painter.setBrush(Qt::NoBrush);
			painter.drawRect(QRectF(x + pen / 2.0, y + pen / 2.0,
			                         cursor_width - pen, cursor_height - pen));
		} else if (m_cursor_style == QStringLiteral("underline")) {
			const int thickness = qMax(1, m_cell_height / 10);
			painter.fillRect(x, y + cursor_height - thickness,
			                  cursor_width, thickness, cursor_colour);
		} else if (m_cursor_style == QStringLiteral("bar")) {
			const int thickness = qMax(1, m_cell_width / 6);
			painter.fillRect(x, y, thickness, cursor_height, cursor_colour);
		} else {
			painter.fillRect(x, y, cursor_width, cursor_height, cursor_colour);
			if (in_block) {
				draw_sized_text(painter, QRect(x, y, cursor_width, cursor_height), sized_text, size,
				                m_screen->cell(m_screen->cursor_row() - size.row, m_screen->cursor_col() - size.col),
				                cursor_text);
			} else if (cell.ch != U'\0' && cell.ch != U' ') {
				/*
				 * The font the CELL was drawn with, not m_font:
				 * the family that actually covers this glyph
				 * (sec 9.3) and cell_font's letter spacing.
				 * m_font is neither, so the punch-out was a
				 * different shape and a different width from the
				 * glyph it is cutting out of the block -- and for
				 * anything outside the chosen family it was the
				 * notdef box, since make_font sets NoFontMerging.
				 */
				const QString family = bssh_font_catalog::instance()
				        .family_for_cell(m_font_id, cell.ch);
				painter.setFont(cell_font(family,
				                            cell.attrs & bssh_cell_t::BOLD,
				                            cell.attrs & bssh_cell_t::ITALIC));
				/*
				 * The screen's background, and it needs no
				 * floor of its own: the block above was lifted
				 * AGAINST this very colour, so the glyph drawn
				 * on it clears the floor by construction
				 * whenever the setting is on -- and when it is
				 * off, faithful colours are what was asked for.
				 *
				 * Written down because the obvious edit here is
				 * to raise it against the cursor, which was
				 * tried: it is a no-op in every reachable case,
				 * and a change nothing can observe is one the
				 * next reader has to re-derive.
				 */
				painter.setPen(cursor_text);
				painter.drawText(QPointF(x, m_baseline + m_screen->cursor_row() * m_cell_height),
				                  bssh_grapheme_text(cell.ch));
			}
		}
	}

	/*
	 * The grid transform comes off only now. Everything above is in GRID
	 * coordinates -- including the cursor, which used to be drawn below
	 * this line in raw widget coordinates and therefore landed one pixel
	 * left and up of the cell it marks, or a whole scrollbar's width away
	 * with the bar on the left. Measured: the cell painted at x 1..9 and
	 * the block at 0..9. Only the focus border belongs outside, because
	 * it frames the widget rather than the grid.
	 */
	painter.resetTransform();

	/*
	 * The pane's drag handle is the corner's top slot now (sec 8.7a), a
	 * child widget over this one -- not painted here. While it shows,
	 * Click marks whether the program here is listening to the mouse,
	 * which a program changes by writing output, and output repaints.
	 */
	if (m_corner && m_corner->isVisible())
		m_corner->selector()->set_program_listening(m_emulator && m_emulator->mouse_reporting());


	paint_notes(painter);

	/*
	 * The selection handles, last so nothing draws over them (sec 6.4).
	 *
	 * Drawn SMALLER than the rect that answers for them: the circle is a
	 * third of the touch target, because a 48dp disc over a terminal hides
	 * several cells of the text it is there to help select, while the
	 * thing a finger has to hit stays 48dp. What you see is a marker and
	 * what you press is a target.
	 */
	for (int which = 0; which < 2; ++which) {
		const QRect box = selection_handle_rect(which == 0);
		if (!box.isValid()) continue;

		const int radius = box.width() / 6;
		const QPoint centre(box.center().x(), box.top() + radius);

		painter.setPen(Qt::NoPen);
		painter.setBrush(palette().highlight());
		painter.drawEllipse(centre, radius, radius);

		/* A stem up to the cell, so the disc reads as attached to the
		 * end of the selection rather than floating under it. */
		QPen stem(palette().highlight().color());
		stem.setWidth(qMax(2, radius / 3));
		painter.setPen(stem);
		painter.drawLine(centre.x(), box.top() - m_cell_height,
		                  centre.x(), box.top());
	}
}

/*
 * The cursors a program has added (kitty's multiple cursors, sec 7.1): each
 * in the shape it was given, or the main one's, and in the main one's colours
 * unless the program chose a pair for them all. Hollow where the main one is,
 * the pane not having the keyboard, and dark with it as it blinks.
 */
void bssh_terminal_view::draw_extra_cursors(QPainter &painter, const QColor &main_colour, const QColor &main_text) {
	const bssh_extra_cursors_t &extra = m_emulator->extra_cursors();
	const auto chosen = [this](const bssh_extra_colour_t &colour) {
		if (colour.space == BSSH_EXTRA_COLOUR_RGB) return QColor(colour.value[0], colour.value[1], colour.value[2]);
		bssh_color_t indexed;
		indexed.kind = bssh_color_t::INDEXED;
		indexed.index = colour.value[0];
		return resolve(indexed, m_foreground);
	};
	const int rows = qMin(extra.rows, m_screen->rows());
	const int columns = qMin(extra.columns, m_screen->cols());
	for (int row = 0; row < rows; ++row) {
		for (int col = 0; col < columns; ++col) {
			int shape = bssh_extra_cursor_at(&extra, row, col);
			if (shape == BSSH_EXTRA_CURSOR_NONE) continue;
			/* The second half of a wide character has no cursor of its own. */
			const bssh_cell_t &cell = m_screen->cell(row, col);
			if (shape == BSSH_EXTRA_CURSOR_AS_MAIN)
				shape = m_cursor_style == QLatin1String("underline") ? BSSH_EXTRA_CURSOR_UNDERLINE
				        : m_cursor_style == QLatin1String("bar")     ? BSSH_EXTRA_CURSOR_BEAM
				                                                     : BSSH_EXTRA_CURSOR_BLOCK;

			QColor ink = resolve(cell.fg, m_foreground);
			QColor paper = resolve(cell.bg, m_background);
			if (bool(cell.attrs & bssh_cell_t::INVERSE) != painted_reverse()) std::swap(ink, paper);
			const bool reverse = extra.cursor.space == BSSH_EXTRA_COLOUR_REVERSE;
			const QColor colour = reverse                                          ? ink
			                      : extra.cursor.space == BSSH_EXTRA_COLOUR_AS_MAIN ? main_colour
			                                                                        : chosen(extra.cursor);
			const QColor text = reverse || extra.text.space == BSSH_EXTRA_COLOUR_REVERSE ? paper
			                    : extra.text.space == BSSH_EXTRA_COLOUR_AS_MAIN           ? main_text
			                                                                              : chosen(extra.text);

			const int x = visual_column(row, col) * m_cell_width;
			const int y = row * m_cell_height;
			if (!hasFocus()) {
				const qreal pen = qMax(1, m_cell_height / 12);
				painter.setPen(QPen(colour, pen));
				painter.setBrush(Qt::NoBrush);
				painter.drawRect(QRectF(x + pen / 2.0, y + pen / 2.0, m_cell_width - pen, m_cell_height - pen));
			} else if (shape == BSSH_EXTRA_CURSOR_UNDERLINE) {
				const int thickness = qMax(1, m_cell_height / 10);
				painter.fillRect(x, y + m_cell_height - thickness, m_cell_width, thickness, colour);
			} else if (shape == BSSH_EXTRA_CURSOR_BEAM) {
				painter.fillRect(x, y, qMax(1, m_cell_width / 6), m_cell_height, colour);
			} else {
				painter.fillRect(x, y, m_cell_width, m_cell_height, colour);
				if (cell.ch == U'\0' || cell.ch == U' ') continue;
				painter.setFont(cell_font(bssh_font_catalog::instance().family_for_cell(m_font_id, cell.ch),
				                          cell.attrs & bssh_cell_t::BOLD, cell.attrs & bssh_cell_t::ITALIC));
				painter.setPen(text);
				painter.drawText(QPointF(x, m_baseline + y), bssh_grapheme_text(cell.ch));
			}
		}
	}
}

/*
 * Absolute line numbering: history lines come first, the live screen
 * continues straight on from them. One coordinate space for both is what
 * lets a selection span the fold and survive scrolling.
 */
QRect bssh_terminal_view::cell_rect(qint64 line, int col) const {
	/*
	 * A VIEW row here, unlike screen_row_for_line below: this answers
	 * "where is it drawn", and what is drawn includes the scrollback, so
	 * the offset belongs in. The two conversions sit next to each other
	 * deliberately -- they differ by exactly that offset, and picking the
	 * wrong one is how a click while scrolled back named the wrong line.
	 */
	const qint64 row = line - line_for_row(0);
	if (row < 0 || row >= m_rows || col < 0 || col >= m_cols) return QRect();

	return QRect(grid_origin_x() + col * m_cell_width,
	              BSSH_GRID_INSET_PX + int(row) * m_cell_height,
	              m_cell_width, m_cell_height);
}

bool bssh_terminal_view::take_shift_override(Qt::KeyboardModifiers modifiers) {
	if (modifiers.testFlag(Qt::ShiftModifier)) return true;

	if (!m_input_router) return false;
	if (!(m_input_router->effective_modifiers() & bssh_emulator::MOD_SHIFT)) return false;

	/*
	 * The ARMED half is consumed, like a key consumes it: leaving it set
	 * would make the next tap select too, which is not what "one shot"
	 * means anywhere else.
	 *
	 * The LOCKED half is deliberately NOT consumed. A user who locked
	 * Shift to work inside a program that has grabbed the mouse (sec 6.2)
	 * wants the next tap to select as well; a lock that the first tap
	 * quietly released would be a lock for exactly as long as it went
	 * unused.
	 */
	m_input_router->set_sticky_modifiers(
	        m_input_router->sticky_modifiers() & ~quint8(bssh_emulator::MOD_SHIFT));

	return true;
}

int bssh_terminal_view::screen_row_for_line(qint64 line) const {
	/*
	 * libvterm's mouse reports are in LIVE SCREEN rows, so the scroll
	 * offset must come out -- `line - line_for_row(0)` leaves it in, and
	 * a click while scrolled back then named a row that far down the
	 * screen. Scrolled back five lines, a mouse-aware program on the
	 * primary screen acted on the wrong line every time.
	 */
	const qint64 history = m_scrollback ? m_scrollback->count() : 0;
	return int(line - history_base() - history);
}

qint64 bssh_terminal_view::history_base() const {
	/*
	 * Where the scrollback's own line 0 sits in absolute numbering. Zero
	 * until the ring first evicts, and then one higher per line dropped
	 * -- which is what stops an anchored selection sliding down the
	 * content as output arrives (see bssh_scrollback::base).
	 */
	return m_scrollback ? m_scrollback->base() : 0;
}

qint64 bssh_terminal_view::line_for_row(int row) const {
	const qint64 history = m_scrollback ? m_scrollback->count() : 0;
	return history_base() + history - m_scroll_offset + row;
}

const bssh_cell_t &bssh_terminal_view::cell_for_line(qint64 line, int col) const {
	/* Nothing wrote it, which selection_text() tells from a typed space. */
	static const bssh_cell_t blank = [] {
		bssh_cell_t cell;
		cell.attrs = bssh_cell_t::UNWRITTEN;
		return cell;
	}();

	const qint64 history = m_scrollback ? m_scrollback->count() : 0;

	/*
	 * Absolute in, buffer index out. A line whose name is below the base
	 * has been evicted -- it is gone rather than renumbered, so the
	 * honest answer is blank rather than whatever now sits at that index.
	 */
	const qint64 index = line - history_base();
	if (index < 0) return blank;

	if (index < history) {
		const QList<bssh_cell_t> &stored = m_scrollback->line(int(index));
		return col >= 0 && col < stored.size() ? stored.at(col) : blank;
	}

	if (!m_screen) return blank;
	return m_screen->cell(screen_row_for_line(line), col);
}

bool bssh_terminal_view::cell_at(const QPoint &point, qint64 &line, int &col) const {
	if (m_cell_width <= 0 || m_cell_height <= 0) return false;

	const int row = qBound(0, (point.y() - BSSH_GRID_INSET_PX) / m_cell_height,
	                        qMax(0, m_rows - 1));
	col = qBound(0, (point.x() - grid_origin_x()) / m_cell_width, qMax(0, m_cols - 1));
	line = line_for_row(row);
	/* Where right-to-left text is drawn reordered, the cell drawn there. */
	if (m_emulator && m_emulator->bidi_implicit()) {
		QList<bssh_cell_t> cells;
		for (int at = 0; at < m_cols; ++at) cells.append(cell_for_line(line, at));
		const QList<int> visual = bssh_bidi_visual_order(cells, nullptr, m_emulator->bidi_paragraph());
		if (!visual.isEmpty()) col = visual.value(col, col);
	}
	return true;
}

void bssh_terminal_view::normalised_selection(qint64 &first_line, int &first_col,
                                               qint64 &last_line, int &last_col) const {
	first_line = m_selection_anchor_line;
	first_col = m_selection_anchor_col;
	last_line = m_selection_focus_line;
	last_col = m_selection_focus_col;

	/* Dragging upwards or leftwards is the same selection, backwards. */
	if (last_line < first_line || (last_line == first_line && last_col < first_col)) {
		qSwap(first_line, last_line);
		qSwap(first_col, last_col);
	}
}

bool bssh_terminal_view::is_selected(qint64 line, int col) const {
	if (!has_selection()) return false;

	qint64 first_line = 0;
	int first_col = 0;
	qint64 last_line = 0;
	int last_col = 0;
	normalised_selection(first_line, first_col, last_line, last_col);

	if (line < first_line || line > last_line) return false;
	if (line == first_line && col < first_col) return false;
	if (line == last_line && col > last_col) return false;
	return true;
}

bool bssh_terminal_view::has_selection() const {
	if (m_selection_anchor_line < 0 || m_selection_focus_line < 0) return false;
	return m_selection_anchor_line != m_selection_focus_line
	        || m_selection_anchor_col != m_selection_focus_col;
}

void bssh_terminal_view::set_long_press_menu(bool enabled) {
	m_long_press->set_enabled(enabled);
}

bool bssh_terminal_view::select_command_output(qint64 line) {
	if (!m_screen) return false;
	const int cols = m_screen->cols();
	const auto prompt_on = [this, cols](qint64 at) {
		for (int col = 0; col < cols; ++col)
			if (cell_for_line(at, col).style & bssh_cell_t::PROMPT) return true;
		return false;
	};
	const qint64 history = m_scrollback ? m_scrollback->count() : 0;
	const qint64 first = history_base() + history - available_history();
	const qint64 last = history_base() + history + m_screen->rows() - 1;

	/* The prompt the output belongs to: at or above the line asked about,
	 * or with -1 the one before the prompt at the bottom. */
	qint64 prompt = -1;
	if (line < 0) {
		qint64 at = last;
		while (at >= first && !prompt_on(at)) --at;
		while (at >= first && prompt_on(at)) --at;
		line = at;
	}
	for (qint64 at = qMin(line, last); at >= first; --at) {
		if (prompt_on(at)) {
			prompt = at;
			break;
		}
	}
	if (prompt < 0) return false;

	qint64 start = prompt;
	while (start <= last && prompt_on(start)) ++start;
	qint64 end = start;
	while (end <= last && !prompt_on(end)) ++end;
	--end;
	/* A prompt with no output after it, or one still waiting for a command. */
	while (end >= start) {
		bool blank = true;
		for (int col = 0; col < cols && blank; ++col)
			blank = cell_for_line(end, col).attrs & bssh_cell_t::UNWRITTEN;
		if (!blank) break;
		--end;
	}
	if (end < start) return false;

	m_selection_anchor_line = start;
	m_selection_anchor_col = 0;
	m_selection_focus_line = end;
	m_selection_focus_col = qMax(0, cols - 1);
	update();
	note_selection_changed();
	return true;
}

void bssh_terminal_view::select_all() {
	/*
	 * From the BASE, not from zero.
	 *
	 * Line names carry history_base() everywhere else in this file --
	 * line_for_row builds them with it, cell_for_line and
	 * line_is_continuation subtract it -- because once the ring evicts, a
	 * name below the base does not describe anything. This function named
	 * 0 .. count+rows-1 and so selected a window that begins below the
	 * base and ends before the live screen: the front resolves to blanks
	 * and what the user is actually looking at falls outside the
	 * selection.
	 *
	 * Measured on an eight-line ring with sixty lines fed through it:
	 * Select All then Copy produced twelve characters and none of the
	 * screen. The painting agrees with the anchors, so it looks right and
	 * only the clipboard disagrees -- which is word for word how the
	 * defect that introduced base() behaved.
	 */
	const qint64 base = history_base();
	const qint64 history = m_scrollback ? m_scrollback->count() : 0;
	const qint64 last_line = base + history + qMax(0, m_rows - 1);

	m_selection_anchor_line = base;
	m_selection_anchor_col = 0;
	m_selection_focus_line = last_line;
	m_selection_focus_col = qMax(0, m_cols - 1);

	update();
	note_selection_changed();
}

void bssh_terminal_view::drop_evicted_selection() {
	if (!has_selection()) return;

	/*
	 * bssh_scrollback::clear says why this is necessary rather than
	 * tidy: "a cleared line is gone rather than renumbered, so anything
	 * still holding a name for one must fail to find it". A selection is
	 * exactly such a name -- two absolute line numbers -- and failing to
	 * find them is not something the view noticed. It went on reporting
	 * a selection, so Copy stayed enabled and answered with the blanks
	 * those lines resolve to, which reaches the clipboard as newlines.
	 *
	 * Only when the WHOLE selection has gone. A ring evicting its oldest
	 * line under a selection that reaches down into the live screen has
	 * taken part of it, and the part that survives still copies what it
	 * says -- dropping that would lose a selection because output
	 * arrived, which is the commonest thing a terminal does.
	 */
	const qint64 base = history_base();
	if (m_selection_anchor_line >= base || m_selection_focus_line >= base) return;

	clear_selection();
}

void bssh_terminal_view::clear_selection() {
	if (m_selection_anchor_line < 0) return;

	m_selection_anchor_line = -1;
	m_selection_focus_line = -1;
	update();
	note_selection_changed();
}

bool bssh_terminal_view::line_is_continuation(qint64 line) const {
	const qint64 history = m_scrollback ? m_scrollback->count() : 0;
	const qint64 index = line - history_base();

	/* Evicted: gone rather than renumbered, so nothing is known of it. */
	if (index < 0) return false;

	if (index < history) {
		return m_scrollback && m_scrollback->is_continuation(int(index));
	}

	return m_emulator && m_emulator->row_is_continuation(int(index - history));
}

QString bssh_terminal_view::selection_text() const {
	if (!has_selection()) return QString();

	qint64 first_line = 0;
	int first_col = 0;
	qint64 last_line = 0;
	int last_col = 0;
	normalised_selection(first_line, first_col, last_line, last_col);

	QString out;
	bool continued_into_this = false;

	for (qint64 line = first_line; line <= last_line; ++line) {
		const int from = line == first_line ? first_col : 0;
		const int to = line == last_line ? last_col : m_cols - 1;

		QString text;
		int unwritten_tail = 0;
		for (int col = from; col <= to; ++col) {
			const bssh_cell_t &cell = cell_for_line(line, col);
			if (cell.width == 0) continue;
			text.append(bssh_grapheme_text(cell.ch));
			unwritten_tail = (cell.attrs & bssh_cell_t::UNWRITTEN) ? unwritten_tail + 1 : 0;
		}

		/*
		 * WRAPPED lines are rejoined, because they were never two
		 * lines. libvterm knows which rows are the tail of the row
		 * above; a newline inserted between them turns one command into
		 * two, and pasting that into a shell runs both halves -- the
		 * larger version of the padding problem below, which this
		 * function was already careful about.
		 */
		const bool continued = line < last_line && line_is_continuation(line + 1);

		/*
		 * Trailing blanks are padding, not content: a terminal line is
		 * always m_cols wide, and pasting the padding back into a shell
		 * is how a copied command arrives with a tail of spaces.
		 *
		 * Not on a row that CONTINUES, though: there the last column is
		 * where the text carries on, so a space at the end of it is
		 * content and trimming it would silently join two words.
		 */
		if (!continued) {
			while (text.endsWith(QLatin1Char(' '))) text.chop(1);
		} else {
			/*
			 * Except cells nothing wrote: the gap a double-width glyph
			 * leaves at the edge when it wraps to the next row, which
			 * copied as a space inside the word (bssh_cell_t::UNWRITTEN).
			 */
			text.chop(unwritten_tail);
		}

		if (!out.isEmpty() || line != first_line) {
			if (!continued_into_this) out.append(QLatin1Char('\n'));
		}
		out.append(text);
		continued_into_this = continued;
	}

	return out;
}

namespace {

/*
 * Where a URL stops, which is not where the whitespace does.
 *
 * `(see https://example.com/page).' ends the address at `page', and a
 * terminal that hands the browser `page).' has found the URL and broken
 * it. Trailing sentence punctuation is never part of an address in
 * practice, and a closing bracket only is when its opener is inside the
 * URL -- which is why the count matters rather than the character:
 * Wikipedia's own addresses carry balanced parens.
 */
QString trim_url_tail(QString url) {
	forever {
		if (url.isEmpty()) break;

		const QChar last = url.at(url.size() - 1);

		if (QStringLiteral(".,;:!?'\"").contains(last)) {
			url.chop(1);
			continue;
		}

		if (last == QLatin1Char(')') || last == QLatin1Char(']')
		    || last == QLatin1Char('>')) {
			const QChar opener = last == QLatin1Char(')') ? QLatin1Char('(')
			                   : last == QLatin1Char(']') ? QLatin1Char('[')
			                                              : QLatin1Char('<');
			if (url.count(opener) < url.count(last)) {
				url.chop(1);
				continue;
			}
		}

		break;
	}
	return url;
}

} /* namespace */

QString bssh_terminal_view::link_at(const QPoint &widget_pos) const {
	qint64 line = 0;
	int col = 0;
	if (!cell_at(widget_pos, line, col)) return QString();

	/* A marked link first: it is what the program that drew it meant,
	 * and it carries a target the text need not contain. */
	if (m_emulator) {
		const bssh_cell_t &cell = cell_for_line(line, col);
		if (cell.link != 0) {
			const QString uri = m_emulator->link_uri(cell.link);
			if (!uri.isEmpty()) return uri;
		}
	}

	return url_at(line, col);
}

QString bssh_terminal_view::url_at(qint64 line, int col) const {
	const qint64 history = m_scrollback ? m_scrollback->count() : 0;
	const qint64 base = history_base();
	const qint64 end = base + history + m_rows;

	if (line < base || line >= end) return QString();

	const int width = m_screen ? m_screen->cols() : m_cols;
	if (width <= 0) return QString();

	/*
	 * Back to the row the logical line starts on. A click lands on
	 * whichever physical row the eye found, and that is as likely to be
	 * the continuation as the start.
	 */
	qint64 first = line;
	while (first > base && line_is_continuation(first)) --first;

	QString text;
	int clicked = -1;

	qint64 phys = first;
	do {
		for (int c = 0; c < width; ++c) {
			const bssh_cell_t &cell = cell_for_line(phys, c);
			if (cell.width == 0) continue;
			if (phys == line && c == col) clicked = text.size();
			text.append(cell.ch ? bssh_grapheme_text(cell.ch) : QStringLiteral(" "));
		}
		++phys;
	} while (phys < end && line_is_continuation(phys));

	if (clicked < 0) return QString();

	static const QRegularExpression pattern(
	        QStringLiteral("https?://[^\\s]+"),
	        QRegularExpression::CaseInsensitiveOption);

	QRegularExpressionMatchIterator it = pattern.globalMatch(text);
	while (it.hasNext()) {
		const QRegularExpressionMatch match = it.next();
		const QString trimmed = trim_url_tail(match.captured());
		if (trimmed.isEmpty()) continue;

		const int start = match.capturedStart();
		if (clicked < start || clicked >= start + trimmed.size()) continue;

		/*
		 * A scheme and something after it. `https://' alone is not an
		 * address, and QUrl will happily accept it.
		 */
		const QUrl url(trimmed);
		if (!url.isValid() || url.host().isEmpty()) return QString();

		return trimmed;
	}

	return QString();
}

int bssh_terminal_view::find_text(const QString &query) {
	m_find_matches.clear();
	m_current_match = -1;
	m_find_query = query;

	if (query.isEmpty()) {
		update();
		return 0;
	}

	const qint64 history = m_scrollback ? m_scrollback->count() : 0;
	const qint64 base = history_base();
	const qint64 end = base + history + m_rows;

	/*
	 * The content's width, not the widget's: the scrollback and screen are
	 * the emulator's size, which a laid-out view matches but an unshown one
	 * (m_cols still zero) does not. Searching what is stored rather than
	 * what is on screen keeps find independent of the pane's pixel size.
	 */
	const int width = m_screen ? m_screen->cols() : m_cols;

	/*
	 * Search LOGICAL lines, not physical rows: a line that wrapped is
	 * stored as several rows, and a match straddling the wrap would be
	 * missed if each row were searched alone. So a row is joined with the
	 * continuation rows below it -- line_is_continuation marks them, the
	 * fact selection_text rejoins on -- and each character remembers which
	 * row and column it came from, so a match maps back to cells that may
	 * span rows.
	 */
	for (qint64 line = base; line < end;) {
		QString text;
		QList<qint64> line_of;
		QList<int> col_of;

		qint64 phys = line;
		do {
			for (int col = 0; col < width; ++col) {
				const bssh_cell_t &cell = cell_for_line(phys, col);
				if (cell.width == 0) continue;
				/* One entry per character of the text, a cell's marks too. */
				const QString piece = cell.ch ? bssh_grapheme_text(cell.ch) : QStringLiteral(" ");
				text.append(piece);
				for (qsizetype k = 0; k < piece.size(); ++k) {
					line_of.append(phys);
					col_of.append(col);
				}
			}
			++phys;
		} while (phys < end && line_is_continuation(phys));

		/* Trailing padding on the last row is not content, as selection has it. */
		while (text.endsWith(QLatin1Char(' '))) {
			text.chop(1);
			line_of.removeLast();
			col_of.removeLast();
		}

		int from = 0;
		while (from <= text.size() - query.size()) {
			const int idx = text.indexOf(query, from, Qt::CaseInsensitive);
			if (idx < 0) break;

			const int last = idx + query.size() - 1;
			find_match_t match;
			match.start_line = line_of.at(idx);
			match.start_col = col_of.at(idx);
			match.end_line = line_of.at(last);
			/*
			 * The far edge of the last matched cell: the column before the
			 * next character when it is on the same row, else the row's end
			 * -- which covers a wide glyph's second cell and a match ending
			 * at a wrap.
			 */
			match.end_col =
			        (last + 1 < col_of.size() && line_of.at(last + 1) == match.end_line)
			                ? col_of.at(last + 1) - 1
			                : width - 1;
			m_find_matches.append(match);
			from = idx + 1;
		}

		line = phys;
	}

	if (!m_find_matches.isEmpty()) {
		/* The last match is the one nearest the live screen -- where a
		 * search usually means "the most recent time this appeared". */
		m_current_match = m_find_matches.size() - 1;
		scroll_find_match_into_view(m_find_matches.at(m_current_match));
	}

	update();
	return m_find_matches.size();
}

void bssh_terminal_view::find_step(int direction) {
	if (m_find_matches.isEmpty()) return;

	const int n = m_find_matches.size();
	const int step = direction < 0 ? -1 : 1;
	m_current_match = ((m_current_match + step) % n + n) % n;

	scroll_find_match_into_view(m_find_matches.at(m_current_match));
	update();
}

void bssh_terminal_view::drop_evicted_find_matches() {
	if (m_find_matches.isEmpty()) return;

	/*
	 * A match is a pair of absolute line numbers, which is the same kind
	 * of name a selection is and fails the same way when the scrollback
	 * drops the lines under it. What a person sees is worse than a stale
	 * highlight, because the count is a NUMBER: the bar goes on saying
	 * three matches with none of them anywhere, Next walks lines that are
	 * gone, and the view scrolls to where they used to be.
	 *
	 * Dropped on the START line, unlike the selection's all-or-nothing
	 * rule, and for a reason rather than for variety. A selection is a
	 * range the user drew and half of it is still half of it; a match is
	 * an occurrence of a string, and an occurrence whose beginning has
	 * gone is not a shorter occurrence -- it is not one.
	 */
	const qint64 base = history_base();

	const int before = m_find_matches.size();
	const find_match_t current = m_current_match >= 0 && m_current_match < before
	                              ? m_find_matches.at(m_current_match)
	                              : find_match_t{ -1, 0, -1, 0 };

	QList<find_match_t> kept;
	for (const find_match_t &match : m_find_matches) {
		if (match.start_line >= base) kept.append(match);
	}

	if (kept.size() == before) return;

	m_find_matches = kept;

	/*
	 * Keep the user on the match they were on where it survived. Falling
	 * back to the last one matches what a fresh search does -- nearest
	 * the live screen -- rather than to an index that now names somebody
	 * else's match.
	 */
	m_current_match = -1;
	for (int i = 0; i < m_find_matches.size(); ++i) {
		if (m_find_matches.at(i).start_line == current.start_line
		    && m_find_matches.at(i).start_col == current.start_col) {
			m_current_match = i;
			break;
		}
	}
	if (m_current_match < 0 && !m_find_matches.isEmpty())
		m_current_match = m_find_matches.size() - 1;

	update();
	emit find_matches_changed();
}

void bssh_terminal_view::clear_find() {
	if (m_find_matches.isEmpty() && m_find_query.isEmpty()) return;

	m_find_matches.clear();
	m_current_match = -1;
	m_find_query.clear();
	update();
}

int bssh_terminal_view::current_find_index() const {
	return m_current_match < 0 ? 0 : m_current_match + 1;
}

bool bssh_terminal_view::is_find_match(qint64 line, int col) const {
	for (const find_match_t &match : m_find_matches) {
		if (line < match.start_line || line > match.end_line) continue;
		if (line == match.start_line && col < match.start_col) continue;
		if (line == match.end_line && col > match.end_col) continue;
		return true;
	}
	return false;
}

bool bssh_terminal_view::is_current_find_match(qint64 line, int col) const {
	if (m_current_match < 0) return false;

	const find_match_t &match = m_find_matches.at(m_current_match);
	if (line < match.start_line || line > match.end_line) return false;
	if (line == match.start_line && col < match.start_col) return false;
	if (line == match.end_line && col > match.end_col) return false;
	return true;
}

void bssh_terminal_view::scroll_find_match_into_view(const find_match_t &match) {
	const qint64 history = m_scrollback ? m_scrollback->count() : 0;
	const qint64 top = history_base() + history - m_scroll_offset;
	const qint64 bottom = top + m_rows - 1;

	/* Already on screen: leave the view where it is rather than jumping. */
	if (match.start_line >= top && match.start_line <= bottom) return;

	/*
	 * Otherwise place its first row a third of the way down, so there is
	 * context above. set_scroll_offset clamps to the available history.
	 */
	const qint64 target_row = m_rows / 3;
	const qint64 offset = history_base() + history + target_row - match.start_line;
	set_scroll_offset(int(qBound(qint64(0), offset, qint64(available_history()))));
}

void bssh_terminal_view::focusInEvent(QFocusEvent *event) {
	QWidget::focusInEvent(event);

	/*
	 * On focusIn rather than on the mouse press, so every route in is
	 * covered by one hook: a click, a tap, Tab between panes, and the
	 * container's own setFocus. Handling it in mousePressEvent would have
	 * left Tab moving the keyboard without moving the border.
	 */
	emit focus_received();
	if (QAccessible::isActive()) m_spoken_output->start();

	/*
	 * And ask for the keyboard, because nothing else will (sec 6.2).
	 * Here as well as on a tap: focusIn covers arriving by Tab, by the
	 * container's own setFocus and by the first touch, and a tap covers
	 * coming back after the user has dismissed the panel -- which does
	 * not move focus, so this alone would never fire again.
	 */
	request_input_panel();

	/* Blinking belongs to whoever has focus. */
	sync_blink_timer();

	/* Filled cursor here, hollow in the pane that just lost it. */
	update();
}

void bssh_terminal_view::enterEvent(QEnterEvent *event) {
	QWidget::enterEvent(event);

	/*
	 * The drag grip shows itself under the pointer, whatever the focus
	 * policy is: it is a handle on this pane rather than a consequence
	 * of focusing it, and the early return below is about focus.
	 */
	m_pointer_inside = true;
	update(pane_grip_rect().adjusted(-2, -2, 2, 2));
	sync_multiplexer_drawer_shown();

	if (!m_focus_follows_mouse) return;

	/*
	 * Not out of a text field elsewhere in this window -- the find bar,
	 * a file panel's name, a settings field: crossing a pane on the way
	 * would send the rest of what was being typed into a shell, the
	 * wrong-shell hazard sec 8.3's focus border exists for. Another
	 * terminal, or a list or button, is left as before.
	 */
	if (const QWidget *holder = QApplication::focusWidget()) {
		const bool typing = qobject_cast<const QLineEdit *>(holder)
		                    || qobject_cast<const QAbstractSpinBox *>(holder)
		                    || qobject_cast<const QTextEdit *>(holder)
		                    || qobject_cast<const QPlainTextEdit *>(holder);
		if (typing && holder->window() == window() && !isAncestorOf(holder)) return;
	}

	/*
	 * MouseFocusReason, because that is what this is: the pointer chose
	 * the pane. Anything downstream that distinguishes how focus arrived
	 * sees a mouse, which is true.
	 */
	setFocus(Qt::MouseFocusReason);
}

void bssh_terminal_view::focusOutEvent(QFocusEvent *event) {
	QWidget::focusOutEvent(event);
	emit focus_lost();
	m_spoken_output->stop();

	sync_blink_timer();
	update();
}

void bssh_terminal_view::mousePressEvent(QMouseEvent *event) {
	/*
	 * A corner put aside on touch comes back at a press elsewhere
	 * (set_corner_aside); the press itself goes on to be the terminal's.
	 */
	if (m_corner_aside && !m_corner_aside_from.contains(event->position().toPoint())) {
		const bssh_platform *platform = bssh_platform::instance();
		if (platform && platform->is_touch_primary()) {
			m_corner_aside = false;
			sync_corner();
		}
	}

	/*
	 * When the remote has asked for the mouse, clicks are its business --
	 * unless Shift is held, the conventional override that lets a user
	 * select text out of a full-screen program (sec 6.4).
	 */
	/*
	 * Alt and the left button picks the PANE up (sec 8.4). Before
	 * anything else, including the remote's mouse reporting: a drag that
	 * only works outside vim is not a way to rearrange a window, and
	 * Alt+click is not a gesture any terminal program expects -- the meta
	 * prefix belongs to the keyboard, where it still goes.
	 *
	 * The drag is not started here. It starts when the pointer has
	 * actually moved, so that Alt+click on its own is not a gesture at
	 * all: pressing a modifier and clicking is something people do by
	 * accident, and a window that rearranges itself on one is worse than
	 * one that cannot be rearranged.
	 */
	/*
	 * The handle does the same thing without the modifier, which is the
	 * whole reason it exists: Alt+drag works and nobody discovers it. It
	 * is the corner's grip (sec 8.7a), a widget of its own, so its press
	 * never arrives here.
	 */
	if (event->button() == Qt::LeftButton && (event->modifiers() & Qt::AltModifier)) {
		m_pane_drag_from = event->pos();
		m_maybe_pane_drag = true;
		event->accept();
		return;
	}

	/*
	 * A selection handle claims the press before anything else looks at
	 * it (sec 6.4), and BEFORE sec 8.7's input mode is consulted.
	 *
	 * Dragging a handle is neither scrolling nor starting a selection,
	 * so neither mode should see it -- and in the DEFAULT touch mode the
	 * scroll branch returns before any of the selection code runs, which
	 * left the handles unreachable exactly where they are for. Found by
	 * the test rather than by reading: the handle drew, the hit-test was
	 * correct, and nothing ever called it.
	 */
	if (has_selection()) {
		for (int which = 0; which < 2; ++which) {
			if (!selection_handle_rect(which == 0).contains(event->pos())) continue;

			m_dragging_handle = which;
			event->accept();
			return;
		}
	}

	const bool touch = bssh_platform::instance()
	                    && bssh_platform::instance()->is_touch_primary();
	const bool shift = take_shift_override(event->modifiers());

	/* The press may be the start of dragging something out of the program. */
	m_maybe_program_drag = event->button() == Qt::LeftButton && !shift && m_program_drag && m_program_drag->offers_drags();
	m_program_drag_from = event->pos();

	/*
	 * The input mode is the override that Shift is (sec 8.7): scroll and
	 * select keep the gesture local, click lets the remote have it. A
	 * phone has no Shift, so without this a full-screen program that
	 * grabbed the mouse could be neither scrolled nor selected out of --
	 * the defect sec 8.7 answers. On the desktop Shift still works in any
	 * mode, and Click, the desktop's default, is exactly the old
	 * behaviour (sec 8.7a).
	 */
	const bool keep_local = shift || m_input_mode != BSSH_INPUT_CLICK;

	if (m_emulator && m_emulator->mouse_reporting() && !keep_local) {
		qint64 line = 0;
		int col = 0;
		if (cell_at(event->pos(), line, col)) {
			const int button = event->button() == Qt::RightButton ? 3
			                    : event->button() == Qt::MiddleButton ? 2 : 1;

			const quint8 modifiers = report_modifiers(event->modifiers());
			m_emulator->send_mouse_move(screen_row_for_line(line), col, modifiers, grid_pixel(event->pos()));
			m_emulator->send_mouse_button(button, true, modifiers);

			/* The release is the press's business -- see below. */
			m_reported_button = button;
		}
		event->accept();
		return;
	}

	/*
	 * Middle-click pastes the primary selection: X11's own convention,
	 * older than any of the menus below and still the fastest way to move
	 * a word between two terminals. The selection half of it was already
	 * here -- selecting text published it -- so only the receiving half
	 * was missing, which made the convention work in one direction and
	 * look broken in the other.
	 */
	if (event->button() == Qt::MiddleButton) {
		emit primary_paste_requested();
		event->accept();
		return;
	}

	if (event->button() != Qt::LeftButton) {
		QWidget::mousePressEvent(event);
		return;
	}

	qint64 line = 0;
	int col = 0;
	if (!cell_at(event->pos(), line, col)) return;

	/*
	 * Ctrl+click opens a hyperlink, not a plain click. The URL comes from
	 * the remote host, so a stray tap on a line of output should not be
	 * able to launch a browser at an address someone else chose -- which
	 * is why every terminal that supports OSC 8 asks for a modifier.
	 */
	/*
	 * Ctrl+click is the pointer's way in. The long-press menu is the
	 * other, and both ask link_at so the two front doors cannot answer
	 * differently -- the same signal either way, so the window's prompt
	 * applies whichever was used.
	 */
	if (event->modifiers().testFlag(Qt::ControlModifier)) {
		const QString uri = link_at(event->pos());
		if (!uri.isEmpty()) {
			emit link_activated(uri);
			event->accept();
			return;
		}
	}

	/*
	 * Touch in every mode; the desktop in the ones that are not Click,
	 * whose drag selects as it always did (sec 8.7a).
	 */
	if (touch || m_input_mode != BSSH_INPUT_CLICK) {
		/*
		 * A body drag scrolls this terminal's scrollback (sec 8.7's
		 * default), captured absolutely from the press so the offset
		 * cannot drift; a tap is told from a drag on release. Select mode
		 * falls through to the selection path below. Click mode has
		 * already reached the remote where it wanted the mouse, and with
		 * nothing listening a tap here just asks for the keyboard on
		 * release rather than starting a selection the mode disallows.
		 */
		if (m_input_mode == BSSH_INPUT_SCROLL) {
			m_scroll_dragging = true;
			m_scroll_drag_moved = false;
			m_scroll_drag_from = event->pos();
			m_scroll_drag_start_offset = m_scroll_offset;
			m_scroll_drag_sent = 0;
			event->accept();
			return;
		}
		/*
		 * Move mode: a drag reorders this pane in the column. The reorder
		 * itself waits for release (it rebuilds the panes and would
		 * destroy this view mid-gesture), so the press only arms it.
		 */
		if (m_input_mode == BSSH_INPUT_MOVE) {
			m_move_dragging = true;
			m_move_drag_moved = false;
			m_move_drag_from = event->pos();
			event->accept();
			return;
		}
		/*
		 * Pan mode: a drag scrolls the column's viewport. Tracked from the
		 * press so each move can emit the step since the last one.
		 */
		if (m_input_mode == BSSH_INPUT_COLUMN_SCROLL) {
			m_colscroll_dragging = true;
			m_colscroll_moved = false;
			m_colscroll_last = event->pos();
			event->accept();
			return;
		}
		if (m_input_mode != BSSH_INPUT_SELECT) {
			event->accept();
			return;
		}
	}

	/*
	 * Qt delivers a triple-click as press, double-click, press -- there is
	 * no triple-click event -- so the third press is counted here. The
	 * interval is the platform's own double-click time, because a
	 * hardcoded one is wrong for anyone who has changed it, and the row
	 * must match too: three clicks that wandered onto another line are
	 * three clicks, not a line selection.
	 */
	const bool in_time = m_multi_click_timer.isValid()
	        && m_multi_click_timer.elapsed() < QApplication::doubleClickInterval();
	m_click_count = (in_time && line == m_last_click_line) ? m_click_count + 1 : 1;
	m_multi_click_timer.restart();
	m_last_click_line = line;

	if (m_click_count >= 3) {
		/*
		 * The whole line, trailing blanks included in the range but
		 * trimmed by selection_text() -- selecting a line should give
		 * the line, not the line plus the padding a terminal row always
		 * carries.
		 */
		m_selection_anchor_line = line;
		m_selection_anchor_col = 0;
		m_selection_focus_line = line;
		m_selection_focus_col = qMax(0, m_cols - 1);
		m_selecting = false;
		m_click_count = 0;

		update();
		note_selection_changed();
		event->accept();
		return;
	}

	m_selecting = true;
	m_selection_anchor_line = line;
	m_selection_anchor_col = col;
	m_selection_focus_line = line;
	m_selection_focus_col = col;

	update();
	event->accept();
}

void bssh_terminal_view::mouseMoveEvent(QMouseEvent *event) {
	if (m_maybe_program_drag && m_program_drag
	    && (event->pos() - m_program_drag_from).manhattanLength() >= QApplication::startDragDistance()) {
		m_maybe_program_drag = false;
		m_program_drag->drag_begun(drag_place(m_program_drag_from));
	}

	/*
	 * A button the remote was told about is the remote's until it comes
	 * up, so the drag is too: tmux's pane borders and vim's selection are
	 * this. With no button held only mode 1003 asks, under the rule a press
	 * goes by. libvterm says nothing for a cell the pointer has not left,
	 * or for a mode that did not ask.
	 */
	const bool hover = !event->buttons() && m_emulator && m_emulator->mouse_wants_motion()
	                   && m_input_mode == BSSH_INPUT_CLICK && !event->modifiers().testFlag(Qt::ShiftModifier);
	if (m_emulator && (m_reported_button != 0 || hover)) {
		qint64 line = 0;
		int col = 0;
		if (cell_at(event->pos(), line, col)) {
			m_emulator->send_mouse_move(screen_row_for_line(line), col, report_modifiers(event->modifiers()),
			                            grid_pixel(event->pos()));
		}
		event->accept();
		return;
	}

	/*
	 * Moving a handle moves ONE end and leaves the other where it is,
	 * which is what a handle means -- dragging the start up must not
	 * carry the end with it.
	 */
	if (m_dragging_handle >= 0) {
		qint64 line = 0;
		int col = 0;
		if (cell_at(event->pos(), line, col)) {
			qint64 first_line = 0;
			int first_col = 0;
			qint64 last_line = 0;
			int last_col = 0;
			normalised_selection(first_line, first_col, last_line, last_col);

			/*
			 * Anchor the end NOT being dragged, then move the other.
			 * Normalising afterwards lets a handle be dragged past its
			 * partner and keep working, rather than collapsing the
			 * selection the moment the two cross.
			 */
			if (m_dragging_handle == 0) {
				m_selection_anchor_line = last_line;
				m_selection_anchor_col = last_col;
			} else {
				m_selection_anchor_line = first_line;
				m_selection_anchor_col = first_col;
			}
			m_selection_focus_line = line;
			m_selection_focus_col = col;

			update();
			note_selection_changed();
		}
		event->accept();
		return;
	}

	/*
	 * The pane drag begins once the pointer has moved far enough to be a
	 * drag rather than a click -- Qt's own threshold, so it agrees with
	 * every other drag the user has ever started.
	 *
	 * The view emits and does not act. It has no idea which session it is
	 * showing, which window holds it, or what a drop would mean; the
	 * container knows the first and the window knows the rest (sec 8.4's
	 * "a window asks the registry and never reaches into another
	 * window"). One flag, one signal.
	 */
	if (m_maybe_pane_drag) {
		if ((event->pos() - m_pane_drag_from).manhattanLength()
		    < QApplication::startDragDistance()) {
			event->accept();
			return;
		}

		m_maybe_pane_drag = false;
		emit pane_drag_requested();
		event->accept();
		return;
	}

	if (m_scroll_dragging) {
		const QPoint delta = event->pos() - m_scroll_drag_from;
		if (!m_scroll_drag_moved
		    && delta.manhattanLength() >= QApplication::startDragDistance())
			m_scroll_drag_moved = true;

		if (m_scroll_drag_moved && m_cell_height > 0) {
			/*
			 * Content follows the finger: dragging down reveals the
			 * lines above, which is further back in the scrollback, so
			 * a downward delta raises the offset. Measured from the
			 * offset at the press, so a slow drag cannot accumulate
			 * rounding into a drift.
			 */
			const int lines = delta.y() / m_cell_height;

			/*
			 * Over a full-screen program -- tmux, screen, less, vim --
			 * there is no scrollback here to move: the alternate screen
			 * keeps none. The finger is a wheel there instead, a notch
			 * for every three lines it travels, as on the desktop (the
			 * holder, 2026-12-12: "scroll doesn't seem to work on
			 * android", in tmux and the like, where the drag did
			 * nothing). A program that took the mouse on the main
			 * screen keeps the drag local: there is history here.
			 */
			if (m_emulator && m_emulator->alternate_screen()) {
				const int notches = (lines - m_scroll_drag_sent) / 3;
				if (notches != 0 && wheel_to_program(notches, event->pos(), event->modifiers()))
					m_scroll_drag_sent += notches * 3;
			} else {
				set_scroll_offset(m_scroll_drag_start_offset + lines);
			}
		}

		event->accept();
		return;
	}

	if (m_move_dragging) {
		/*
		 * Only tell a drag from a tap here; the reorder is decided on
		 * release, from the net direction the finger travelled. Doing it
		 * live would reorder and rebuild the panes under the finger.
		 */
		if (!m_move_drag_moved
		    && (event->pos() - m_move_drag_from).manhattanLength()
		           >= QApplication::startDragDistance())
			m_move_drag_moved = true;
		event->accept();
		return;
	}

	if (m_colscroll_dragging) {
		/*
		 * Emit the step since the last move and remember where the finger
		 * is now: the container has the scroll area, so the view reports
		 * deltas and keeps no offset of its own.
		 */
		const int dy = event->pos().y() - m_colscroll_last.y();
		m_colscroll_last = event->pos();
		if (dy != 0) {
			m_colscroll_moved = true;
			emit column_scroll_requested(dy);
		}
		event->accept();
		return;
	}

	if (!m_selecting) {
		QWidget::mouseMoveEvent(event);
		return;
	}

	qint64 line = 0;
	int col = 0;
	if (cell_at(event->pos(), line, col)) {
		m_selection_focus_line = line;
		m_selection_focus_col = col;
		update();
	}

	event->accept();
}

void bssh_terminal_view::mouseReleaseEvent(QMouseEvent *event) {
	m_maybe_program_drag = false;
	if (m_program_drag && event->button() == Qt::LeftButton) m_program_drag->drag_abandoned();

	if (m_dragging_handle >= 0) {
		m_dragging_handle = -1;
		event->accept();
		return;
	}

	/* An Alt+click that never moved is not a gesture. */
	if (m_maybe_pane_drag) {
		m_maybe_pane_drag = false;
		event->accept();
		return;
	}

	if (m_scroll_dragging) {
		const bool tap = !m_scroll_drag_moved;
		m_scroll_dragging = false;

		/*
		 * A press that never became a drag is a tap, and a tap asks for
		 * the keyboard -- the same thing the no-selection release below
		 * does, said here because the scroll path returns before it.
		 */
		if (tap) request_input_panel();
		event->accept();
		return;
	}

	if (m_move_dragging) {
		const bool moved = m_move_drag_moved;
		const int dy = event->pos().y() - m_move_drag_from.y();
		m_move_dragging = false;

		/*
		 * A drag with vertical travel reorders by one place -- up the
		 * screen toward the top of the column, down toward the bottom.
		 * A press that never moved is a tap and asks for the keyboard,
		 * as the scroll path above does; a purely sideways drag reorders
		 * nothing and is left alone.
		 */
		if (moved && dy != 0) emit pane_move_requested(dy < 0 ? -1 : 1);
		else if (!moved) request_input_panel();
		event->accept();
		return;
	}

	if (m_colscroll_dragging) {
		const bool tap = !m_colscroll_moved;
		m_colscroll_dragging = false;

		/* A press that never scrolled is a tap, and asks for the keyboard
		 * as the other drag paths do. */
		if (tap) request_input_panel();
		else emit column_scroll_settled();
		event->accept();
		return;
	}

	/*
	 * A release answers the PRESS. It used to hardcode button 1 and to
	 * re-read Shift at release time, and both are wrong for the same
	 * reason: libvterm keeps a button MASK, so a release naming a button
	 * that was never pressed clears the wrong bit and leaves the real one
	 * set. After one right-click inside a mouse-reporting program the
	 * remote never saw the release, and every later right-click hit
	 * libvterm's "no change" early return and vanished -- right-click
	 * worked exactly once per session.
	 *
	 * Not re-checked against mouse_reporting() either. If the remote
	 * turned the mode off between the press and the release, the release
	 * still has to go: libvterm drops the bytes but clears the mask
	 * first, which is what stops the bit being stranded.
	 */
	if (m_reported_button != 0) {
		if (m_emulator) m_emulator->send_mouse_button(m_reported_button, false, report_modifiers(event->modifiers()));
		m_reported_button = 0;
		event->accept();
		return;
	}

	if (!m_selecting) {
		/*
		 * A tap that selected nothing is somebody asking to type. This
		 * is where QLineEdit asks too, and for the same reason: the
		 * panel can be dismissed without focus moving, so a release is
		 * the only event left that means "I want the keyboard back".
		 */
		request_input_panel();
		QWidget::mouseReleaseEvent(event);
		return;
	}

	m_selecting = false;
	/* A click, not a drag, on a prompt that asked for clicks to move its cursor. */
	if (!has_selection() && event->button() == Qt::LeftButton && event->modifiers() == Qt::NoModifier)
		click_moves_cursor(event->pos());
	note_selection_changed();
	event->accept();
}

/*
 * kitty's click_events (OSC 133 A), as kitty and Ghostty answer it: the
 * cursor moved along the line being typed by as many arrow keys as there
 * are characters between it and the click. Only on the live screen, the
 * cursor's own line, and never in a program reading the mouse itself.
 */
int bssh_terminal_view::visual_column(int row, int col) const {
	if (!m_emulator || !m_screen || !m_emulator->bidi_implicit()) return col;
	QList<bssh_cell_t> line;
	for (int at = 0; at < m_screen->cols(); ++at) line.append(m_screen->cell(row, at));
	const QList<int> visual = bssh_bidi_visual_order(line, nullptr, m_emulator->bidi_paragraph());
	const int found = visual.indexOf(col);
	return found < 0 ? col : found;
}

bool bssh_terminal_view::click_moves_cursor(const QPoint &point) {
	if (!m_emulator || !m_screen || !m_emulator->clicks_move_cursor()) return false;
	if (m_scroll_offset != 0 || m_emulator->mouse_reporting()) return false;
	qint64 line = 0;
	int col = 0;
	if (!cell_at(point, line, col)) return false;
	if (line != line_for_row(m_screen->cursor_row())) return false;
	const int from = m_screen->cursor_col();
	if (col == from) return false;
	int steps = 0;
	for (int at = qMin(col, from); at < qMax(col, from); ++at)
		if (m_screen->cell(m_screen->cursor_row(), at).width != 0) ++steps;
	for (int i = 0; i < steps; ++i)
		m_emulator->send_key(col > from ? bssh_emulator::KEY_RIGHT : bssh_emulator::KEY_LEFT, 0);
	return steps > 0;
}

void bssh_terminal_view::request_input_panel() {
	/*
	 * Said first and unconditionally: the gesture happened, whatever is
	 * going to answer it. The built-in keyboard is hidden by its own key
	 * (sec 6.2) and a tap is what brings it back, so a report gated on
	 * the system panel's attribute would be silent in the one mode that
	 * needs it.
	 */
	emit input_panel_requested();

	/*
	 * And only then the SYSTEM panel, when this widget would actually
	 * receive what it sends. The built-in keyboard clears
	 * WA_InputMethodEnabled precisely to decline the system one, and
	 * asking for it anyway would stack two keyboards on a screen that had
	 * room for neither.
	 */
	if (!testAttribute(Qt::WA_InputMethodEnabled)) return;

	QGuiApplication::inputMethod()->show();
}

QRect bssh_terminal_view::selection_handle_rect(bool start) const {
	const bssh_platform *platform = bssh_platform::instance();
	if (!platform || !platform->is_touch_primary()) return QRect();
	if (!has_selection()) return QRect();

	qint64 first_line = 0;
	int first_col = 0;
	qint64 last_line = 0;
	int last_col = 0;
	normalised_selection(first_line, first_col, last_line, last_col);

	/*
	 * The start handle hangs under the LEFT edge of the first cell and
	 * the end handle under the RIGHT edge of the last, which is where
	 * every touch platform puts them -- a handle over the text would
	 * cover the thing being selected.
	 */
	const QRect cell = start ? cell_rect(first_line, first_col)
	                         : cell_rect(last_line, last_col);
	if (!cell.isValid()) return QRect();

	const int side = BSSH_TOUCH_TARGET_DP;
	const int x = (start ? cell.left() : cell.right() + 1) - side / 2;
	return QRect(x, cell.bottom(), side, side);
}

void bssh_terminal_view::select_word_at(qint64 line, int col) {
	/*
	 * Word selection, using the same word characters a shell does -- a
	 * double-click on a path should take the whole path, which is most of
	 * what anyone double-clicks in a terminal for.
	 */
	const QString word_chars = QStringLiteral("_-./~:@");
	int from = col;
	int to = col;

	while (from > 0) {
		const QChar previous = QChar(char16_t(bssh_grapheme_base(cell_for_line(line, from - 1).ch)));
		if (!previous.isLetterOrNumber() && !word_chars.contains(previous)) break;
		--from;
	}
	while (to < m_cols - 1) {
		const QChar next = QChar(char16_t(bssh_grapheme_base(cell_for_line(line, to + 1).ch)));
		if (!next.isLetterOrNumber() && !word_chars.contains(next)) break;
		++to;
	}

	m_selection_anchor_line = line;
	m_selection_anchor_col = from;
	m_selection_focus_line = line;
	m_selection_focus_col = to;
	m_selecting = false;

	update();
	note_selection_changed();
}

void bssh_terminal_view::mouseDoubleClickEvent(QMouseEvent *event) {
	/*
	 * On touch a second swipe soon after the first arrives as a double
	 * click, not a press, and it selected a word and scrolled nothing: a
	 * long scroll by flicking moved every other flick (the holder,
	 * 2026-12-12: "scroll doesn't seem to work on android"). In the modes
	 * whose drag is the gesture it is a press like any other; selecting a
	 * word on touch is Select mode's and the held finger's (sec 6.4).
	 */
	const bssh_platform *platform = bssh_platform::instance();
	if (platform && platform->is_touch_primary()
	    && (m_input_mode == BSSH_INPUT_SCROLL || m_input_mode == BSSH_INPUT_MOVE
	        || m_input_mode == BSSH_INPUT_COLUMN_SCROLL)) {
		mousePressEvent(event);
		return;
	}

	qint64 line = 0;
	int col = 0;
	if (event->button() != Qt::LeftButton || !cell_at(event->pos(), line, col)) {
		QWidget::mouseDoubleClickEvent(event);
		return;
	}

	select_word_at(line, col);

	/*
	 * The double-click counts itself. Qt delivers press, double-click,
	 * press for a triple-click, and a double-click does NOT arrive as a
	 * press -- so counting only presses leaves the third one at two, and
	 * the line selection never fires.
	 */
	m_click_count = 2;
	m_multi_click_timer.restart();
	m_last_click_line = line;

	update();
	note_selection_changed();
	event->accept();
}

void bssh_apply_appearance(bssh_terminal_view *view, const QJsonObject &settings) {
	if (!view) return;

	view->set_colour_scheme(settings.value(QStringLiteral("colour_scheme")).toString());
	view->set_cursor_style(settings.value(QStringLiteral("cursor_style")).toString());
	view->set_cursor_blink(settings.value(QStringLiteral("cursor_blink")).toBool());

	/*
	 * The font and its size go together in one call: they are two halves
	 * of one cell measurement, and applying them separately means two
	 * grid recomputations and two window-change messages for what the
	 * user did as a single change.
	 */
	const QString family = settings.value(QStringLiteral("font_family")).toString();
	const int size = settings.value(QStringLiteral("font_size")).toInt();

	view->set_font_id(family, size);
}

void bssh_terminal_view::note_content_changed(int first_row, int last_row) {
	/*
	 * The revision the accessibility layer caches its flattened text
	 * against. It was bumped here and nowhere else, so the one content
	 * change that damages nothing -- set_scrollback_lines() trimming the
	 * ring -- left a reader describing lines that had been dropped, with
	 * every offset past the trim wrong. characterRect made it worse
	 * rather than better: it asks the view for geometry using
	 * history_base(), which the trim DOES move, so the rectangles
	 * pointed at the wrong rows too.
	 *
	 * That is sec 9.5's scrollbar defect exactly, arriving at the second
	 * consumer of one signal: scrollback_changed was wired for the bar
	 * and not for this.
	 */
	++m_content_revision;

	/*
	 * Entering the alternate screen takes the history away, so an offset
	 * that was legal a moment ago need not be now -- and a view left
	 * scrolled back when a program starts would keep the shell on screen
	 * over it.
	 */
	set_scroll_offset(m_scroll_offset);

	/* Output scrolling off the top is more history to point at. */
	sync_scrollbar();
	update_rows(first_row, last_row);

	/*
	 * Only when something is listening. QAccessible::isActive() is false
	 * with no assistive client attached, which is the common case, and
	 * flattening the screen for an event nobody receives would put that
	 * cost on every damaged() -- the signal this project has spent two
	 * commits making cheap.
	 */
	if (!QAccessible::isActive()) return;

	if (hasFocus()) m_spoken_output->changed();

	QAccessibleTextUpdateEvent event(this, 0, QString(), QString());
	QAccessible::updateAccessibility(&event);

	/*
	 * And the CARET, which was never announced either.
	 *
	 * This is the same defect note_selection_changed() records and fixes
	 * one function below, left standing one function above it:
	 * cursorPosition() answers correctly whenever it is asked, and
	 * nothing ever said it had moved, so a client learned of a move only
	 * by re-querying. For a terminal that is the worse half to leave out
	 * -- the caret is where your own typing appears, and following it is
	 * how a reader follows you typing.
	 *
	 * libvterm's movecursor callback routes through notify_damaged() like
	 * everything else, so a caret move reached a client as "the text
	 * changed" and never as "the caret moved".
	 *
	 * Offsets come from the accessible interface rather than being
	 * recomputed here, for the reason given below: the mapping from a
	 * cell to an offset in the flattened text is that class's, and a
	 * second copy is how the two stop agreeing. flatten() is cached on
	 * the content revision, so asking costs one flatten per damage and
	 * only while a client is attached.
	 *
	 * Sent only when it CHANGED. Output that does not move the cursor is
	 * common -- a scrolling log leaves it on the last line -- and a
	 * caret event per damage would be a reader announcing a move that
	 * did not happen.
	 */
	QAccessibleInterface *self = QAccessible::queryAccessibleInterface(this);
	QAccessibleTextInterface *as_text = self ? self->textInterface() : nullptr;
	if (!as_text) return;

	const int offset = as_text->cursorPosition();
	if (offset == m_last_cursor_offset) return;
	m_last_cursor_offset = offset;

	QAccessibleTextCursorEvent moved(this, offset);
	QAccessible::updateAccessibility(&moved);
}

bool bssh_terminal_view::on_alternate_screen() const {
	return m_emulator && m_emulator->alternate_screen();
}

void bssh_terminal_view::attach_input_router(bssh_input_router *router) {
	if (m_input_router) disconnect(m_input_router, &bssh_input_router::typed, m_spoken_output, nullptr);
	m_input_router = router;
	if (router) connect(router, &bssh_input_router::typed, m_spoken_output, &bssh_spoken_output::typed);
}

/* The output has settled: `text` is what it came to, empty where that is nothing. */
void bssh_terminal_view::say(const QString &text) {
	if (!QAccessible::isActive() || !hasFocus()) return;

#if QT_VERSION >= QT_VERSION_CHECK(6, 8, 0)
	if (!text.isEmpty()) {
		QAccessibleAnnouncementEvent event(this, text);
		QAccessible::updateAccessibility(&event);
	}
#else
	Q_UNUSED(text);
#endif

	/*
	 * Android keeps the description it was given until told the control
	 * changed, and DescriptionChanged would read the whole screen aloud.
	 * Qt's bridge marks it changed, silently, when it has moved.
	 */
	if (!bssh_platform::instance()->screen_reader_reads_text()) {
		QAccessibleEvent changed(this, QAccessible::LocationChanged);
		QAccessible::updateAccessibility(&changed);
	}
}

void bssh_terminal_view::on_screen_damaged() {
	note_content_changed();
	hold_cursor_on();
	tell_input_method_of_the_cursor();
}

/* How often an open tmux/screen drawer lists what is running again. */
static const int BSSH_MUX_RELIST_MS = 3000;

void bssh_terminal_view::offer_multiplexers(const QList<bssh_mux_session_t> &found) {
	if (found.isEmpty()) {
		withdraw_multiplexers();
		return;
	}
	if (!m_mux_drawer) {
		m_mux_drawer = new bssh_multiplexer_drawer(this);
		connect(m_mux_drawer, &bssh_multiplexer_drawer::open_changed, this, [this](bool open) {
			place_multiplexer_drawer();
			sync_multiplexer_drawer_shown();
			/*
			 * Listed when it opens and every three seconds while it is
			 * open: one listing is a command run beside the shell, and
			 * the drawer is open only while somebody is choosing.
			 */
			if (!m_mux_relist) {
				m_mux_relist = new QTimer(this);
				m_mux_relist->setInterval(BSSH_MUX_RELIST_MS);
				connect(m_mux_relist, &QTimer::timeout, this, &bssh_terminal_view::multiplexers_wanted);
			}
			if (open) {
				m_mux_relist->start();
				emit multiplexers_wanted();
			} else {
				m_mux_relist->stop();
			}
		});
		connect(m_mux_drawer, &bssh_multiplexer_drawer::session_chosen, this,
		         [this](const bssh_mux_session_t &chosen) {
			emit multiplexer_chosen(chosen);
			setFocus();
		});
	}
	m_mux_drawer->set_sessions(found);
	place_multiplexer_drawer();
	sync_multiplexer_drawer_shown();
	sync_corner();
}

void bssh_terminal_view::sync_multiplexer_drawer_shown() {
	if (!m_mux_drawer) return;

	/*
	 * Closed, the drawer is the corner's button (sec 8.7a) and shows
	 * nothing of its own; open, it stays until closed or chosen from.
	 */
	m_mux_drawer->setVisible(m_mux_drawer->is_open());
}

void bssh_terminal_view::withdraw_multiplexers() {
	if (m_mux_relist) m_mux_relist->stop();
	if (!m_mux_drawer) return;
	m_mux_drawer->deleteLater();
	m_mux_drawer = nullptr;
	sync_corner();
}

QRect bssh_terminal_view::side_panel_rect(const QSize &hint) const {
	/*
	 * Over the terminal, beside the corner that opened it, as wide as it
	 * asks and never wider than most of the pane, so the text behind
	 * stays in sight beside it.
	 */
	int right = grid_origin_x() + grid_width();
	/*
	 * Clear of the corner whether it shows now or not: it hides until the
	 * pointer comes near and then stands over the panel's x, as a list
	 * opened by its chord with the corner hidden found (2026-11-23).
	 */
	if (m_corner && m_corner->width() > 0) right = qMin(right, m_corner->x() - 2);
	const int wide = qMin(hint.width(), qMax(hint.width() / 2, right * 3 / 4));
	const int high = height() - 2 * BSSH_GRID_INSET_PX;
	return QRect(qMax(0, right - wide), BSSH_GRID_INSET_PX, wide, high);
}

void bssh_terminal_view::place_multiplexer_drawer() {
	if (m_side_panel && !m_side_panel->isHidden()) {
		m_side_panel->setGeometry(side_panel_rect(m_side_panel->sizeHint()));
		m_side_panel->raise();
	}
	if (!m_mux_drawer || !m_mux_drawer->is_open()) return;

	m_mux_drawer->setGeometry(side_panel_rect(m_mux_drawer->sizeHint()));
	m_mux_drawer->raise();
}

void bssh_terminal_view::show_side_panel(QWidget *panel) {
	if (!panel) return;
	if (panel->parentWidget() != this) panel->setParent(this);
	m_side_panel = panel;
	panel->show();
	place_multiplexer_drawer();
}

void bssh_terminal_view::on_rows_damaged(int first_row, int last_row) {
	note_content_changed(first_row, last_row);
	tell_input_method_of_the_cursor();
	hold_cursor_on();
	check_selection_text();
}

void bssh_terminal_view::on_rows_scrolled(int first_row, int last_row, int delta) {
	/*
	 * Output scrolling moves what is on screen up, and painting every row
	 * of it again is the cost update_rows() exists to avoid, met at its
	 * largest: a build log redraws the whole terminal per chunk. So the
	 * pixels already painted are moved instead -- QWidget::scroll, which
	 * on X moves them in the server's copy, the blit TDE Konsole does --
	 * and only the rows the emulator damaged, which come next, are
	 * painted. Measured as the window's own pixels against a full repaint
	 * in a_scrolled_terminal_matches_a_full_repaint.
	 *
	 * Not while scrolled back into history, where the screen's rows are
	 * not where the view draws them, nor under what sits over the grid at
	 * a fixed place and lasts a moment -- a drag's overlays, a notice, the
	 * bell's flash, a selection's handles: those repaint everything.
	 */
	if (!m_screen || m_scroll_offset != 0 || m_cell_height <= 0 || m_cell_width <= 0 ||
	    m_being_dragged || m_drop_edge != -1 || m_tab_ring || m_bell_flash || !m_status_note.isEmpty() || !m_notice.isEmpty() ||
	    selection_handle_rect(true).isValid() || selection_handle_rect(false).isValid()) {
		update();
		return;
	}

	const int first = qMax(0, first_row);
	const int last = qMin(qMin(m_rows, m_screen->rows()) - 1, last_row);
	if (last < first || delta == 0) return;

	const QRect rows(grid_origin_x(), BSSH_GRID_INSET_PX + first * m_cell_height,
	                 qMin(m_cols, m_screen->cols()) * m_cell_width,
	                 (last - first + 1) * m_cell_height);
	scroll(0, delta * m_cell_height, rows);

	/*
	 * What lies over the text -- the pane's corner, a drawer, the
	 * Terminals list, the find bar -- stays, and its pixels went with the
	 * text's: painted again where it is, and the text where they landed.
	 * Seen as the corner wiped out by its own copy, once output stopped
	 * repainting the whole terminal and covering for it (2026-12-16).
	 */
	for (QObject *child : children()) {
		const QWidget *over = qobject_cast<QWidget *>(child);
		if (!over || over == m_overlay || over->isWindow() || !over->isVisible() || !over->geometry().intersects(rows)) continue;
		update(over->geometry());
		update(over->geometry().translated(0, delta * m_cell_height).intersected(rows));
	}

	/* The focus border's top and bottom lines reach into the grid by the
	 * pixel they are wider than its inset; its sides move onto themselves. */
	if (m_focus_border) {
		for (const QRect &line : { QRect(0, 0, width(), 2), QRect(0, height() - 2, width(), 2) }) {
			update(line);
			update(line.translated(0, delta * m_cell_height).intersected(rows));
		}
	}

	/* The grip is drawn over the grid's corner and must not travel with
	 * the text: painted again where it belongs. */
	if (grip_visible()) update(pane_grip_rect().adjusted(-2, -2, 2, 2));

	/*
	 * And the cursor, which does not move with the text either. Deleting
	 * lines under it scrolls the rows below up without the cursor moving,
	 * so nothing damages its row -- the conformance test found the window
	 * showing no cursor at all where a full repaint drew one.
	 */
	const int cursor_row = m_screen->cursor_row();
	if (cursor_row >= first && cursor_row <= last) update(cursor_cell_rect());
}

void bssh_terminal_view::update_rows(int first_row, int last_row) {
	/*
	 * Only the rows that changed. A whole-view update for every keystroke
	 * repainted every cell and handed the X server the whole window
	 * again, where TDE Konsole sends the cells that changed -- and the
	 * difference is felt. Measured on the holder's NVIDIA X server: an
	 * upload of a 1700x1000 terminal costs 2.3 ms at the median and up to
	 * 8 under load, one 18-pixel row 0.1 ms, before counting the paint.
	 *
	 * Scrolled back, the screen's rows are not where the view draws
	 * them, so that case repaints everything; so does a change to half
	 * the screen or more, where the saving is gone anyway.
	 */
	if (!m_screen || m_scroll_offset != 0 || m_cell_height <= 0 || m_sized_text_shown) {
		update();
		return;
	}

	const int first = qMax(0, first_row);
	const int last = qMin(m_rows - 1, last_row);
	if (last < first) return;
	if ((last - first + 1) * 2 >= m_rows) {
		update();
		return;
	}

	update(0, BSSH_GRID_INSET_PX + first * m_cell_height,
	       width(), (last - first + 1) * m_cell_height);
}

void bssh_terminal_view::check_selection_text() {
	if (m_selecting || m_selection_anchor_line < 0) return;
	qint64 first_line = 0;
	qint64 last_line = 0;
	int first_col = 0;
	int last_col = 0;
	if (!selection_range(first_line, first_col, last_line, last_col)) return;
	const qint64 history = m_scrollback ? m_scrollback->count() : 0;
	if (last_line < history_base() + history) return;
	if (selection_text() != m_selection_snapshot) clear_selection();
}

void bssh_terminal_view::note_selection_changed() {
	m_selection_snapshot = m_selection_anchor_line >= 0 ? selection_text() : QString();
	emit selection_changed();

	/*
	 * And the reader, which was never told. sec 14's M11 exposes the
	 * selection through the text interface -- selectionCount() and
	 * selection() answer correctly whenever they are asked -- but
	 * nothing ever announced a change, so an assistive client learned of
	 * one only if it happened to re-query. For a terminal that is the
	 * wrong half to leave out: the selection is what the user is about
	 * to copy, and being told what it now covers is the whole feedback.
	 *
	 * The one accessibility event this program emitted was the text
	 * update in note_content_changed(). This is the second.
	 *
	 * Offsets come from the accessible interface rather than being
	 * recomputed here, because the mapping from a selection in cells to
	 * an offset in the flattened history-and-screen text is that class's
	 * and a second copy is how the two stop agreeing (sec 8.4's rule
	 * about one place computing one thing).
	 *
	 * Guarded like the text event: QAccessible::isActive() is false with
	 * no client attached, which is the common case, and flattening for
	 * an event nobody receives would put that cost on every drag.
	 */
	if (!QAccessible::isActive()) return;

	QAccessibleInterface *self = QAccessible::queryAccessibleInterface(this);
	QAccessibleTextInterface *as_text = self ? self->textInterface() : nullptr;
	if (!as_text) return;

	int start = 0;
	int end = 0;
	if (as_text->selectionCount() > 0) as_text->selection(0, &start, &end);

	QAccessibleTextSelectionEvent event(this, start, end);
	QAccessible::updateAccessibility(&event);
}

void bssh_terminal_view::set_raise_contrast(bool raise) {
	if (m_raise_contrast == raise) return;

	m_raise_contrast = raise;
	update();
}

void bssh_terminal_view::set_text_brightness(int percent) {
	const int wanted = qBound(10, percent, 100);
	if (m_text_brightness == wanted) return;

	m_text_brightness = wanted;
	update();
}

bool bssh_terminal_view::selection_range(qint64 &first_line, int &first_col,
                                          qint64 &last_line, int &last_col) const {
	if (!has_selection()) return false;

	normalised_selection(first_line, first_col, last_line, last_col);
	return true;
}
