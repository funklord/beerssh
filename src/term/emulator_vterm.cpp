#include "term/emulator.h"
#include "term/grapheme.h"
#include "term/sized_text.h"
#include "term/text_size.h"
#include "term/colour_scheme.h"
#include "term/extra_cursors.h"
#include "term/program_colours.h"

#include <QUrl>
#include <QDataStream>
#include <QHash>
#include <QIODevice>
#include <QTimer>
#include <QThreadPool>
#include <QPointer>
#include <QCoreApplication>
#include <QLoggingCategory>

#include <cstring>
#include <QElapsedTimer>
#include <QPainter>

#include <vterm.h>

#include "term/graphics_internal.h"
#include "term/pointer_shape.h"
#include "session/screen_model.h"
#include "term/vterm_modes.h"

namespace {

/*
 * The kitty protocol's modifier bits from ours: shift, alt and ctrl are
 * the same, and Super is our 0x10 and its 8 (see MOD_SUPER).
 */
int kitty_modifier_bits(quint8 modifiers) {
	return (modifiers & 0x07) | ((modifiers & bssh_emulator::MOD_SUPER) ? 0x08 : 0);
}

} /* namespace */

/* A frame held for its sound: why it waited, and for how long. */
Q_LOGGING_CATEGORY(bssh_media_hold_log, "bssh.media.hold", QtInfoMsg)

/* The commands a shell marked with OSC 133 that are remembered, newest kept. */
const int BSSH_MAX_COMMAND_MARKS = 1000;

/* A terminal written out for another build to read (export_rendering). */
Q_LOGGING_CATEGORY(bssh_term_log, "bssh.term", QtInfoMsg)

/* The media APC's bounds on a frame held for its sound (finish_frame). */
const qint64 BSSH_MEDIA_MAX_HOLD_MS = 2000;
const int BSSH_MEDIA_MAX_HELD_BYTES = 64 * 1024 * 1024;

/*
 * The libvterm binding. This file is the only one in the tree that
 * includes vterm.h.
 *
 * libvterm owns the parsing and its own copy of the screen; this code
 * mirrors the damaged parts of it into bssh_screen, which is what the
 * renderer and the tests see. Mirroring rather than reading libvterm's
 * cells directly at paint time is deliberate: it keeps the parser off the
 * UI thread's critical path later, and it means a golden-file test asserts
 * on OUR grid, so replacing the parser would not invalidate every test.
 */

struct bssh_emulator_private {
	VTerm *vt;
	VTermScreen *vts;
	bssh_screen screen;
	QByteArray pending_output;
	QByteArray pending_input;
	QString title;
	/* CSI 22 t / CSI 23 t: titles pushed by a program, to put back when
	 * it pops them. At most BSSH_MAX_TITLE_STACK, as xterm's. */
	QStringList title_stack;
	QString reported_directory;

	/*
	 * Kitty keyboard protocol flags, as a stack: the protocol is defined
	 * as push/pop precisely so a full-screen program can enable what it
	 * needs and restore whatever the shell had without knowing what that
	 * was. Bottom entry is 0 -- legacy -- and is never popped.
	 *
	 * TWO, one per screen, because the specification requires it: "the
	 * main and alternate screens in the terminal emulator must maintain
	 * their own, independent, keyboard mode stacks". An editor that
	 * pushes its modes on the alternate screen and exits without popping
	 * would otherwise leave them on the shell's screen -- where Ctrl+C
	 * then arrives as CSI 99;5u instead of an interrupt.
	 */
	QList<int> kitty_stacks[2];
	QList<int> &kitty_stack_ref() { return kitty_stacks[alt_screen ? 1 : 0]; }
	const QList<int> &kitty_stack_ref() const { return kitty_stacks[alt_screen ? 1 : 0]; }
	bssh_emulator *owner;
	int modify_other_keys;
	bool mouse_reporting;

	/*
	 * Kept so DECRQM can answer for them (sec 7.1). A bool is enough to
	 * decide whether to send mouse reports; it is not enough to say
	 * WHICH mode is set, and a terminal that answers 1000 while 1003 is
	 * what is running has told the remote something worse than nothing.
	 */
	int mouse_mode;
	bool alt_screen;

	/*
	 * What TERM the app told the remote, so XTGETTCAP's TN answers with
	 * the same string rather than a plausible guess. A terminal that
	 * names itself one thing in the environment and another when asked
	 * is worse than one that will not say.
	 */
	QString term_name;
	bool sync_output;
	bool sync_damage_pending;
	/* A picture placed, moved or deleted while 2026 holds the frame. */
	bool sync_images_pending;

	/*
	 * DEC 2048, in-band resize: the remote asked to be told the size in
	 * the stream, CSI 48 ; rows ; cols ; height ; width t, when it is set
	 * and at every change -- which reaches it in order with the output,
	 * where SIGWINCH arrives whenever the signal does.
	 */
	bool in_band_resize = false;

	/*
	 * DEC 1007, alternate scroll: the wheel as arrow keys on the
	 * alternate screen (terminal_view's wheel_to_program). On by
	 * default, as it was before it was a mode -- less, man and nano
	 * scroll -- and a program that wants the wheel left alone says
	 * CSI ? 1007 l.
	 */
	bool alternate_scroll = true;

	/* OSC 22: the pointer asked for, and kitty's stack of them. */
	QString pointer_shape;
	QStringList pointer_stack;

	/*
	 * kitty's virtual placements (a=p,U=1): an image's size in cells,
	 * keyed by image and placement id, shown by the U+10EEEE cells that
	 * name it rather than at the cursor.
	 */
	struct virtual_placement_t {
		int cols = 0;
		int rows = 0;
	};
	QHash<QPair<int, int>, virtual_placement_t> kitty_virtual;
	void place_virtual(int id, const QImage &image, const QMap<QString, QString> &controls);

	/* OSC 99: the pieces of kitty notifications not yet finished, by id. */
	QHash<QByteArray, bssh_kitty_notification_t> pending_notifications;
	QHash<QByteArray, QByteArray> pending_notification_text[3];
	QByteArray notification_support = "p=title,body,?:o=always";

	/* OSC 133: the commands a shell marked, oldest first. */
	QList<bssh_emulator::command_mark_t> command_marks;
	bool prompt_clicks = false;

	/* kitty's t=f, t=t and t=s allowed: the program runs on this machine. */
	bool local_media = false;

	/* BDSM (CSI 8 h): right-to-left text reordered where it is drawn. */
	bool bidi_implicit = false;
	/* SCP (CSI 2 SP k): paragraphs right to left; DEC 2501: from their first strong letter. */
	bool paragraph_rtl = false;
	bool paragraph_auto = false;
	void shell_mark(const QByteArray &text);
	qint64 cursor_line() const;

	/* OSC 9;4: the progress a program reports. */
	int progress_state = 0;
	int progress_percent = 0;
	void report_size();

	/*
	 * The rows changed since damage was last announced, for a view that
	 * repaints only those. Empty while first > last.
	 */
	int damaged_first = INT_MAX;
	int damaged_last = -1;

	/*
	 * A scroll since damage was last announced: rows first..last moved by
	 * delta (negative is up), announced as rows_scrolled() so a view can
	 * move the pixels it has rather than paint every row again. None while
	 * scroll_last < scroll_first. Damage gathered meanwhile is kept in the
	 * coordinates after the scroll -- see note_scroll().
	 */
	int scroll_first = 0;
	int scroll_last = -1;
	int scroll_delta = 0;

	/* Inside feed(): announced once at its end, not per callback. */
	bool in_feed = false;

	/* What is fed is a replay: set_quiet(). */
	bool quiet = false;
	bool replaying() const { return quiet && in_feed; }

	/* Where answers go while export_rendering() asks libvterm for modes. */
	QByteArray *capture = nullptr;
	QTimer *sync_timeout;

	bssh_image_store images;
	bssh_scrollback scrollback;

	/*
	 * Set across vterm_set_size, whose pushes are paid for by one
	 * shift_rows over every picture afterwards -- moving the history's
	 * pictures per push as well would move them twice.
	 */
	bool resizing = false;
	bssh_graphics_transmission_t graphics;   /* chunked kitty transmissions */
	bssh_kitty_kept_t kitty_kept;            /* a=t's images, for a=p */
	bssh_term_features_t features;
	/* Whether this host may set the clipboard, which the window asks of its settings. */
	bool clipboard_writable = false;
	bool writes_clipboard() const { return clipboard_writable && features.enabled(bssh_term_features_t::CLIPBOARD_WRITE); }
	QByteArray apc_buffer;        /* an APC split across reads */
	QByteArray osc_buffer;
	/* Where the last sized text ended (OSC 66), for the next to wrap below. */
	VTermSizedRun sized_run = {};

	/* Set when a payload passed the cap; see bssh_accumulate. */
	bool apc_oversized = false;
	bool osc_oversized = false;
	bool dcs_oversized = false;

	/* Accumulates a selection payload across fragments (OSC 52). */
	QByteArray selection_buffer;
	bool selection_oversized = false;

	/*
	 * libvterm decodes the base64 into a buffer WE own and it does not
	 * grow: it is a cap as much as a buffer. 64 KB is more than any
	 * plausible yank and far less than a problem, and the payload is
	 * attacker-controlled -- without a bound a host could spend the
	 * terminal's memory for the price of writing to a socket.
	 */
	char selection_storage[64 * 1024];
	QByteArray dcs_buffer;

	/* OSC 8 hyperlinks (sec 7.1). */
	struct link_range_t {
		int row;
		int from;
		int to;
		quint16 id;
	};

	QHash<quint16, QString> links;

	/* What `links` is holding, in bytes; see begin_link. */
	qint64 link_bytes = 0;
	QList<link_range_t> pending_links;
	quint16 next_link_id;
	quint16 open_link_id;
	int link_start_row;
	int link_start_col;
	int cell_width;
	int cell_height;

	/* What OSC 10, 11 and 12 answer with, told by the view. */
	QRgb foreground_rgb;
	QRgb background_rgb;
	QRgb cursor_rgb = qRgb(0xd0, 0xd0, 0xd0);

	/* And the host's low sixteen, for OSC 4. */
	QRgb ansi[16];

	/* What the program has set over those, and the cursors it has added. */
	bssh_program_colours_t colours = {};
	bssh_extra_cursors_t extra = {};

	/*
	 * DEC 2031: the remote asked to be told when the terminal turns dark or
	 * light. By the scheme's own background: one a program sets is its own
	 * doing, and telling it so would be an answer to itself.
	 */
	bool scheme_reports = false;
	bool is_dark() const { return bssh_relative_luminance(background_rgb) < 0.18; }
	void report_scheme() { reply(is_dark() ? "\x1b[?997;1n" : "\x1b[?997;2n"); }
	void colours_set();
	void say_extras(QByteArray &out) const;
	void take_extras(const QByteArray &said);
	void extra_changed(bool changed);

	/*
	 * Rows the cursor owes an image. It cannot be applied inside the APC
	 * callback: moving our own mirror's cursor there is invisible to
	 * libvterm, which then writes the next text over the image it just
	 * placed. libvterm exposes no cursor setter, so the movement is fed
	 * back to it as a real CUD once the current write has finished.
	 */
	int pending_cursor_advance;

	/*
	 * The cursor shape and blink the REMOTE asked for, kept so an
	 * imported terminal can say them again (export_state). Only after
	 * construction: libvterm reports its defaults once from the initial
	 * reset, before any view listens, and repeating those would override
	 * the preset's shape, which stands until the remote asks.
	 */
	bool constructed = false;
	QString cursor_style;
	int cursor_blink = -1;

	void apply_graphics(const bssh_graphics_result_t &result);
	void place_image(bssh_image_placement_t placement, bool move_cursor);
	void kitty_answer(const bssh_graphics_result_t &result, const QByteArray &error);
	void delete_kitty_images(const bssh_graphics_result_t &result);
	void retransmit(int id, const QImage &image);
	void kitty_frame(const bssh_graphics_result_t &result);
	void kitty_animate(const bssh_graphics_result_t &result);
	void kitty_compose(const bssh_graphics_result_t &result);
	void show_kitty_frame(int id);
	void schedule_animation();
	void step_animations();

	/* kitty animations played by the terminal (a=a,s=3). */
	QTimer *animation_timer = nullptr;
	QElapsedTimer animation_clock;

	/* Feeds the owed cursor-down, if there is one. */
	void settle_cursor_advance();

	/*
	 * The single point every repaint request goes through, which is what
	 * makes the synchronised-output hold possible at all: a hold spread
	 * across the six places that emit damage would leak one of them.
	 */
	/* Rows first_row..last_row changed; the defaults are all of them. */
	void notify_damaged(int first_row = 0, int last_row = INT_MAX);

	/* Rows first..last moved by delta, every column of them. */
	void note_scroll(int first, int last, int delta);

	/* Announces what notify_damaged() gathered: rows_damaged(), then
	 * damaged(). The one place either is emitted, so a view listening to
	 * the rows cannot miss a change that skipped them. */
	void emit_damage();
	void begin_sync();
	void end_sync();
	void announce_images();

	/*
	 * The media APC (doc/terminal-standards.md). a=at names the sample a
	 * frame waits for; the ?2026l that ends the frame then holds the
	 * display, and every byte after it, until the session's clock says
	 * the stream has been heard that far -- never longer than
	 * BSSH_MEDIA_MAX_HOLD_MS, and never with more than
	 * BSSH_MEDIA_MAX_HELD_BYTES waiting.
	 */
	void media_command();
	void finish_frame();
	void release_hold();
	QByteArray media_answer;
	std::function<qint64(int, qint64)> media_wait;
	int at_stream = -1;
	qint64 at_sample = -1;
	int hold_stream = -1;
	qint64 hold_sample = -1;
	bool holding = false;
	QByteArray held_input;

	/*
	 * A large kitty picture being decoded on a pool thread (P9): the
	 * input after it waits in held_input, as for a media hold, until
	 * decoded() applies it where it stood in the stream. The generation
	 * tells a decode that a reset has made stale.
	 */
	bool decoding = false;
	quint64 decode_generation = 0;
	void decode_elsewhere(const bssh_graphics_result_t &result);
	void decoded(quint64 generation, const QImage &image, const QMap<QString, QString> &controls);
	void feed_held();
	QTimer *hold_timer = nullptr;
	QElapsedTimer hold_clock;

	void begin_link(const QString &uri);
	void end_link();
	void apply_pending_links();
	VTermPos cursor_position() const;

	bssh_emulator_private(int cols, int rows, bssh_emulator *owner)
	    : vt(nullptr), vts(nullptr), screen(cols, rows), owner(owner),
	      modify_other_keys(0), mouse_reporting(false), mouse_mode(0), alt_screen(false),
	    term_name(QStringLiteral("xterm-256color")), sync_output(false),
	      sync_damage_pending(false), sync_images_pending(false), sync_timeout(nullptr),
	      next_link_id(0), open_link_id(0), link_start_row(0), link_start_col(0), cell_width(8), cell_height(16),
	      foreground_rgb(qRgb(0xdc, 0xdc, 0xdc)),
	      background_rgb(qRgb(0x1c, 0x1c, 0x1c)),
	      pending_cursor_advance(0) {
		/*
	 * A plain xterm palette until a view says otherwise, which is what
	 * an emulator with no view attached should answer: the standard
	 * table is the honest default, since it is what every terminal
	 * agrees on and what a client would have assumed anyway.
	 */
		static const QRgb xterm_ansi[16] = {
			qRgb(0x00, 0x00, 0x00), qRgb(0xcd, 0x00, 0x00),
			qRgb(0x00, 0xcd, 0x00), qRgb(0xcd, 0xcd, 0x00),
			qRgb(0x00, 0x00, 0xee), qRgb(0xcd, 0x00, 0xcd),
			qRgb(0x00, 0xcd, 0xcd), qRgb(0xe5, 0xe5, 0xe5),
			qRgb(0x7f, 0x7f, 0x7f), qRgb(0xff, 0x00, 0x00),
			qRgb(0x00, 0xff, 0x00), qRgb(0xff, 0xff, 0x00),
			qRgb(0x5c, 0x5c, 0xff), qRgb(0xff, 0x00, 0xff),
			qRgb(0x00, 0xff, 0xff), qRgb(0xff, 0xff, 0xff)
		};
		for (int i = 0; i < 16; ++i) ansi[i] = xterm_ansi[i];

		kitty_stacks[0].append(0);
		kitty_stacks[1].append(0);
	}

	int kitty_flags() const { return kitty_stack_ref().last(); }
	bool encode_modern_key(char32_t ch, quint8 modifiers);
	void reply(const QByteArray &bytes);

	int copy_cell(int row, int col);
	void copy_rect(const VTermRect &rect);
	bssh_cell_t convert_cell(const VTermScreenCell &source) const;
};

namespace {

/*
 * How many bytes the UTF-8 sequence starting with this lead byte needs,
 * or 0 if it is not a lead byte.
 */
int utf8_sequence_length(unsigned char byte) {
	if ((byte & 0xE0) == 0xC0) return 2;
	if ((byte & 0xF0) == 0xE0) return 3;
	if ((byte & 0xF8) == 0xF0) return 4;
	return 0;
}

/*
 * Length of the incomplete UTF-8 sequence at the end of a buffer, or 0 if
 * it ends cleanly.
 *
 * libvterm does NOT tolerate a sequence split across two
 * vterm_input_write() calls -- verified against the library directly: the
 * bytes "68 c3" then "a9 6c 6c 6f" decode to h,U+FFFD,l,l,o rather than
 * h,U+00E9,l,l,o. Since SSH reads split wherever the network happened to
 * put a packet boundary, holding the tail back until it is complete is
 * the caller's job, and this is that caller.
 */
int incomplete_tail_length(const QByteArray &bytes) {
	const int max_sequence = 4;
	const int limit = qMin(max_sequence, bytes.size());

	for (int back = 1; back <= limit; ++back) {
		const unsigned char byte = static_cast<unsigned char>(bytes.at(bytes.size() - back));
		const int needed = utf8_sequence_length(byte);

		if (needed > 0) return needed > back ? back : 0;

		/* A continuation byte: keep walking back towards its lead. */
		if ((byte & 0xC0) != 0x80) return 0;
	}

	/*
	 * Four continuation bytes with no lead in sight is malformed input,
	 * not a split sequence. Pass it through and let libvterm render the
	 * replacement character -- stalling the stream waiting for a lead
	 * byte that is never coming would hang the terminal on one bad byte.
	 */
	return 0;
}

bssh_color_t to_bssh_color(const VTermColor &color, bool foreground) {
	bssh_color_t out;

	if (VTERM_COLOR_IS_DEFAULT_FG(&color) || VTERM_COLOR_IS_DEFAULT_BG(&color)) {
		/*
		 * "Whatever the theme says" is preserved as DEFAULT rather than
		 * resolved to a concrete value here -- resolving it at parse
		 * time would bake today's colour scheme into every cell already
		 * on screen (see bssh_color_t).
		 */
		Q_UNUSED(foreground);
		return out;
	}
	if (VTERM_COLOR_IS_INDEXED(&color)) {
		out.kind = bssh_color_t::INDEXED;
		out.index = color.indexed.idx;
		return out;
	}
	if (VTERM_COLOR_IS_RGB(&color)) {
		out.kind = bssh_color_t::RGB;
		out.rgb = qRgb(color.rgb.red, color.rgb.green, color.rgb.blue);
	}
	return out;
}

/*
 * The far half of a double-width glyph, built from the half that carries
 * the character (sec 9.3).
 *
 * There is one of these rather than two because the screen and the
 * scrollback have to agree: the renderer skips a continuation on
 * `width == 0` and draws everything else, so a path that spells the
 * continuation differently gets its cell drawn -- and libvterm's own
 * marker for one is chars[0] == (uint32_t)-1, which is not a character at
 * all. The colours come from the base cell because a background spans the
 * whole glyph, and because libvterm leaves the marker cell's pen at
 * whatever happened to be there before.
 */
bssh_cell_t continuation_of(const bssh_cell_t &base) {
	bssh_cell_t out;
	out.ch = U'\0';
	out.width = 0;
	out.attrs = base.attrs;
	out.fg = base.fg;
	out.bg = base.bg;
	return out;
}

quint8 to_bssh_attrs(const VTermScreenCellAttrs &attrs) {
	quint8 out = bssh_cell_t::NONE;

	if (attrs.bold) out |= bssh_cell_t::BOLD;
	if (attrs.italic) out |= bssh_cell_t::ITALIC;
	if (attrs.underline) out |= bssh_cell_t::UNDERLINE;
	if (attrs.reverse) out |= bssh_cell_t::INVERSE;
	if (attrs.blink) out |= bssh_cell_t::BLINK;
	if (attrs.strike) out |= bssh_cell_t::STRIKE;
	if (attrs.dim) out |= bssh_cell_t::DIM;
	return out;
}

int on_damage(VTermRect rect, void *user) {
	bssh_emulator_private *self = static_cast<bssh_emulator_private *>(user);
	self->copy_rect(rect);
	self->notify_damaged(rect.start_row, rect.end_row - 1);
	return 1;
}

int on_move_cursor(VTermPos pos, VTermPos oldpos, int visible, void *user) {
	Q_UNUSED(visible);
	bssh_emulator_private *self = static_cast<bssh_emulator_private *>(user);
	self->screen.set_cursor(pos.row, pos.col);

	/* The row it left, to erase it there, and the row it is on now. */
	self->notify_damaged(qMin(pos.row, oldpos.row), qMax(pos.row, oldpos.row));
	return 1;
}

int on_move_rect(VTermRect dest, VTermRect src, void *user) {
	bssh_emulator_private *self = static_cast<bssh_emulator_private *>(user);
	/*
	 * A scroll, done by moving the mirror's own rows.
	 *
	 * Re-copying the destination out of libvterm was correct and cost a
	 * full-screen read per scrolled line: a 200x50 grid scrolling one
	 * line re-read ten thousand cells and converted every one. Plain
	 * scrolling output ran at 0.2 MB/s while a full-screen TUI repaint --
	 * more bytes, no scrolling -- managed 21 MB/s, and the gap scaled
	 * with the grid rather than with the output.
	 *
	 * The mirror already holds these cells; moving them is a memmove per
	 * row. libvterm damages whatever the scroll exposed, so the newly
	 * blank line arrives through on_damage as usual.
	 */
	self->screen.move_rect(dest.start_row, dest.start_col,
	                        src.start_row, src.start_col,
	                        qMin(dest.end_row - dest.start_row, src.end_row - src.start_row),
	                        qMin(dest.end_col - dest.start_col, src.end_col - src.start_col));

	/*
	 * Images move with the text they were drawn beside. An image pinned
	 * to its original row while everything around it scrolls looks like
	 * the terminal has come apart.
	 */
	if (dest.start_col == src.start_col && dest.start_row != src.start_row &&
	    self->images.count() > 0) {
		self->images.scrolled(qMin(dest.start_row, src.start_row),
		                       qMax(dest.end_row, src.end_row),
		                       src.start_row - dest.start_row);

		/*
		 * And a picture whose text has now left the scrollback goes with
		 * it. Here rather than in push_top_line, which runs before this
		 * move: there the rows are one scroll stale, and the count and
		 * the rows agree only once both have moved.
		 */
		self->images.forget_beyond(self->scrollback.count());
		self->announce_images();
	}

	/*
	 * A scroll of whole rows is announced as one, so a view moves the
	 * pixels it already has -- the copy TDE Konsole's blit does -- instead
	 * of painting and re-sending every row (sec 9.5a). Anything else is
	 * damage, as is a scroll inside a synchronised frame, which is
	 * repainted whole when it is released anyway.
	 */
	const int cols = self->screen.cols();
	const bool whole_rows = dest.start_col == 0 && src.start_col == 0 &&
	                        dest.end_col >= cols && src.end_col >= cols &&
	                        dest.start_row != src.start_row;
	const int first = qMin(dest.start_row, src.start_row);
	const int last = qMax(dest.end_row, src.end_row) - 1;
	if (whole_rows && !self->sync_output)
		self->note_scroll(first, last, dest.start_row - src.start_row);
	else
		self->notify_damaged(first, last);
	return 1;
}

/*
 * A tab label, not a document. See the cap's use in on_set_term_prop.
 */
const int BSSH_MAX_TITLE_CHARS = 1024;
const int BSSH_MAX_TITLE_STACK = 10;

/*
 * The longest OSC 8 URI this terminal will hold. The convention's own
 * document asks emulators to support at least 2083 bytes -- the old IE
 * limit -- so this clears that with room and is still far past any
 * address anybody sends on purpose.
 *
 * A URI over it is DROPPED WHOLE rather than truncated, which is the
 * distinction on_selection_set and the title cap already draw between
 * them: half a title is still a label and nothing executes it, while
 * half a URI is a DIFFERENT address, and this one is offered to a
 * browser. Truncating would turn a refusal into a wrong destination.
 */
const int BSSH_MAX_LINK_CHARS = 4096;


int on_set_term_prop(VTermProp prop, VTermValue *value, void *user) {
	bssh_emulator_private *self = static_cast<bssh_emulator_private *>(user);

	switch (prop) {
	case VTERM_PROP_TITLE:
		/*
		 * Delivered as fragments, not as a whole string: a long title
		 * split across two reads arrives as two callbacks, and treating
		 * either one as complete is how a tab ends up labelled with half
		 * a path.
		 *
		 * BOUNDED, for the reason on_selection_set already gives about
		 * OSC 52 six hundred lines below: libvterm hands a long string
		 * over in pieces as its own buffer fills, so accumulating them
		 * without a cap of our own puts the cap back where it started
		 * and the REMOTE decides how much memory this costs. A title
		 * needs no terminator to keep arriving, so a host that opens one
		 * and never closes it grew this buffer without limit -- and this
		 * string reaches the tab label, the window title and, on
		 * Android, the notification.
		 *
		 * TRUNCATED where the selection is dropped whole, and the
		 * difference is deliberate. Half a clipboard is a different
		 * string and pasting it is worse than pasting nothing; half a
		 * title is still a label, and nothing executes it. sec 8.3 wants
		 * a name for a tab, and 1024 characters is far past any name
		 * somebody meant.
		 */
		if (value->string.initial) self->title.clear();
		if (self->title.size() < BSSH_MAX_TITLE_CHARS) {
			self->title.append(QString::fromUtf8(value->string.str, value->string.len));
			if (self->title.size() > BSSH_MAX_TITLE_CHARS) {
				self->title.truncate(BSSH_MAX_TITLE_CHARS);
			}
		}
		if (value->string.final) emit self->owner->title_changed(self->title);
		return 1;
	case VTERM_PROP_MOUSE:
		/*
		 * The remote turned mouse tracking on or off. Worth mirroring
		 * rather than querying: the view has to decide on every click
		 * whether it is selecting text or sending a report, and asking
		 * libvterm per event would be a lookup for something that
		 * changes twice a session.
		 */
		self->mouse_reporting = value->number != VTERM_PROP_MOUSE_NONE;
		self->mouse_mode = int(value->number);
		return 1;
	case VTERM_PROP_ALTSCREEN:
		/*
		 * libvterm owns the screens themselves; returning 0 here would
		 * leave it to its own default handling, and this returns 1
		 * having only recorded which one is up. That answers DECRQM for
		 * 1049, and it tells the view whose history the scrollback
		 * currently holds (sec 6.4).
		 */
		if (value->boolean != self->alt_screen) {
			self->alt_screen = value->boolean;
			self->extra_changed(bssh_extra_cursors_clear(&self->extra));
			emit self->owner->alternate_screen_changed(self->alt_screen);
		}
		return 1;
	case VTERM_PROP_CURSORVISIBLE:
		self->screen.set_cursor_visible(value->boolean);
		self->notify_damaged(self->screen.cursor_row(), self->screen.cursor_row());
		return 1;
	case VTERM_PROP_CURSORSHAPE: {
		/*
		 * DECSCUSR, mapped by libvterm to a shape. The view speaks
		 * "block"/"underline"/"bar" (the preset's words), so translate
		 * here rather than teaching the view libvterm's enum. An unknown
		 * value is a block, which is every terminal's default cursor.
		 *
		 * This fires once at startup too, from the initial screen reset --
		 * harmless, because no view is connected yet, so the preset's
		 * chosen shape still stands until the remote actually asks.
		 */
		QString style;
		switch (value->number) {
		case VTERM_PROP_CURSORSHAPE_UNDERLINE:
			style = QStringLiteral("underline");
			break;
		case VTERM_PROP_CURSORSHAPE_BAR_LEFT:
			style = QStringLiteral("bar");
			break;
		default:
			style = QStringLiteral("block");
			break;
		}
		if (self->constructed) self->cursor_style = style;
		emit self->owner->cursor_shape_changed(style);
		return 1;
	}
	case VTERM_PROP_CURSORBLINK:
		if (self->constructed) self->cursor_blink = value->boolean ? 1 : 0;
		emit self->owner->cursor_blink_changed(value->boolean);
		return 1;
	case VTERM_PROP_REVERSE:
		/*
		 * DECSCNM: the whole screen paints in reverse. libvterm tracks the
		 * mode and answers DECRQM for it; the swap itself is the view's,
		 * so forward it and let the view repaint. Announced at the initial
		 * reset too, before a view is connected, so a default screen is
		 * not reverse until the remote asks.
		 */
		emit self->owner->reverse_video_changed(value->boolean);
		return 1;
	case VTERM_PROP_RESET:
		/*
		 * The terminal was reset -- RIS, DECSTR, or our own
		 * reset_modes(). libvterm has already put back everything it
		 * models and told us about the two we mirror; what is left is
		 * the modes it does not model at all, which are ours and which
		 * nothing else can clear (vterm-patch/0005).
		 *
		 * Both specifications say a reset clears them, and the cost of
		 * not doing it is not cosmetic: kitty flags left set encode
		 * Ctrl+C as CSI 99;5u, so no SIGINT is delivered and the escape
		 * lands on the shell's command line instead.
		 */
		self->modify_other_keys = 0;
		self->in_band_resize = false;
		self->scheme_reports = false;
		/* RIS, not DECSTR, which programs send as they start: as in xterm,
		 * the colours a shell's own start has set stay. */
		if (value->boolean == 2) {
			bssh_program_colours_reset(&self->colours);
			self->colours_set();
		}
		self->extra_changed(self->extra.count > 0);
		bssh_extra_cursors_reset(&self->extra);
		self->alternate_scroll = true;
		self->pointer_stack.clear();
		self->bidi_implicit = false;
		self->paragraph_rtl = false;
		self->paragraph_auto = false;
		self->prompt_clicks = false;
		self->pending_notifications.clear();
		for (auto &texts : self->pending_notification_text) texts.clear();
		if (self->progress_state != 0) {
			self->progress_state = 0;
			self->progress_percent = 0;
			emit self->owner->progress_changed(0, 0);
		}
		if (!self->pointer_shape.isEmpty()) {
			self->pointer_shape.clear();
			emit self->owner->pointer_shape_changed(QString());
		}
		for (QList<int> &stack : self->kitty_stacks) {
			stack.clear();
			stack.append(0);
		}

		/*
		 * The hyperlinks too, which are ours in exactly the sense this
		 * comment means: libvterm does not model OSC 8, so nothing else
		 * can drop them, and they were never dropped at all. A reset
		 * clears the screen the links were anchored to, so keeping the
		 * uris is keeping the one thing that cannot be reached.
		 */
		self->links.clear();
		self->link_bytes = 0;
		self->open_link_id = 0;

		self->at_sample = -1;
		self->end_sync();
		return 1;
	default:
		return 0;
	}
}

/*
 * Everything libvterm does not recognise arrives here (sec 7.1). This is
 * its documented extension hook, so the vendored copy stays unpatched --
 * which matters, because a patched dependency is one that has to be
 * re-patched on every update.
 */
/*
 * DECRQM's answer for one mode (sec 7.1), for the modes THIS terminal
 * implements on top of libvterm.
 *
 * Almost nothing belongs here. libvterm answers DECRQM itself for every
 * mode it models -- the cursor, autowrap, each mouse mode, bracketed
 * paste -- and it knows their state better than this side does; a second
 * opinion here would be the "two places computing one thing" that this
 * project keeps having to unpick. What it cannot answer for is a mode it
 * does not model, which is exactly the set an application implements on
 * top of it. Those queries only arrive here at all because of patch 0004.
 *
 * Returns -1 for "not ours", which leaves libvterm to send its own "not
 * recognised".
 */
/*
 * The feature a DEC private mode belongs to, or FEATURE_COUNT for a mode
 * this terminal does not gate.
 *
 * One table for both halves of a mode -- setting it and answering for it
 * -- because the two must agree exactly. A mode refused on the way in and
 * still reported present on the way out is the failure sec 7.1 keeps
 * naming, and it is the failure a client notices: qtty reported that "2"
 * (recognised but reset) leaves it believing the terminal has the mode,
 * and only "0" (not recognised) turns the capability off.
 */
bssh_term_features_t::feature_t feature_for_dec_mode(int mode) {
	switch (mode) {
	case 2004:
		return bssh_term_features_t::BRACKETED_PASTE;
	case 9:     /* X10 mouse: presses only (vterm-patch/0033) */
	case 1000:  /* X11 button reporting */
	case 1002:  /* button-event tracking */
	case 1003:  /* any-event tracking */
	case 1005:  /* UTF-8 encoding */
	case 1006:  /* SGR encoding */
	case 1015:  /* urxvt encoding */
	case 1016:  /* SGR in pixels (vterm-patch/0033) */
		/*
		 * The whole mouse family under one switch. Splitting the
		 * encodings from the tracking modes would let a client enable
		 * tracking and then find no encoding it could use, which is a
		 * stranger terminal than either "has a mouse" or "has none" --
		 * and neither of those is a terminal anybody has tested
		 * against.
		 */
		return bssh_term_features_t::SGR_MOUSE;
	case 1004:
		return bssh_term_features_t::FOCUS_REPORTING;
	case 2027:
		/* Modelled in libvterm (vterm-patch 0027), so declined here. */
		return bssh_term_features_t::GRAPHEME_CLUSTERS;
	default:
		break;
	}
	return bssh_term_features_t::FEATURE_COUNT;
}

/* True when the mode belongs to a feature that is switched off. */
bool dec_mode_is_off(const bssh_emulator_private *self, int mode) {
	const bssh_term_features_t::feature_t feature = feature_for_dec_mode(mode);
	if (feature == bssh_term_features_t::FEATURE_COUNT) return false;

	return !self->features.enabled(feature);
}

int decrqm_state(const bssh_emulator_private *self, int mode) {
	/*
	 * A mode this terminal has been told not to speak answers "0 -- not
	 * recognised", which is the only definite no in DECRPM. "2" means
	 * recognised and currently reset, and a client reading 2 keeps
	 * believing the mode is there and enables it again.
	 *
	 * Reachable at all only because patches 0002 and 0004 consult the
	 * fallback BEFORE libvterm's own switch: these are modes libvterm
	 * models, so it would otherwise answer from its own state and there
	 * would be no way to decline one.
	 */
	if (dec_mode_is_off(self, mode)) return 0;

	switch (mode) {
	case 1007:
		return self->alternate_scroll ? 1 : 2;
	case 2501:
		return self->paragraph_auto ? 1 : 2;
	case 2031:
		if (!self->features.enabled(bssh_term_features_t::COLOUR_QUERY)) return -1;
		return self->scheme_reports ? 1 : 2;
	case 2048:
		/* In-band resize, ours as 2026 is, and part of the window-size
		 * reports: off, it is not recognised. */
		if (!self->features.enabled(bssh_term_features_t::WINDOW_SIZE)) return -1;
		return self->in_band_resize ? 1 : 2;
	case 2026:
		/*
		 * Synchronised output, which this terminal implements and
		 * libvterm does not model. It is the mode clients actually
		 * probe, and answering it is the whole point: "2" means
		 * understood and currently off, which is how a client learns
		 * the feature is there before using it. Without patch 0004 the
		 * answer was "0", telling every client the terminal lacked a
		 * feature it has.
		 */
		/*
		 * And "-1" when the feature is switched off, so libvterm sends
		 * the real "0 -- not recognised". That is the honest answer
		 * for a terminal that does not have it, and it is the same
		 * byte the defect above was sending dishonestly.
		 */
		if (!self->features.enabled(bssh_term_features_t::SYNCHRONISED_OUTPUT)) {
			return -1;
		}
		return self->sync_output ? 1 : 2;
	case 1049:
		/*
		 * The alternate screen with cursor save and restore, which
		 * libvterm implements and does not answer DECRQM for: its
		 * table knows 1047 and stops there, so `CSI ? 1049 $p` fell
		 * through to "0 -- not recognised" while `CSI ? 1049 h`
		 * worked perfectly.
		 *
		 * That is the same defect sec 7.1 records for DEC 2026 and it
		 * is worth more here, because 1049 is the mode a full-screen
		 * program uses to avoid destroying the user's scrollback. A
		 * client told the terminal does not have it either gives up
		 * the alternate screen or -- worse -- falls back to clearing
		 * the primary one.
		 *
		 * Answered from the mirror this class already keeps for its
		 * own alternate_screen(), rather than by asking libvterm a
		 * second way: sec 7.1's rule is that libvterm owns the state
		 * of what it models, and this mirror is fed by the property
		 * callback it publishes.
		 */
		return self->alt_screen ? 1 : 2;
	default:
		return -1;
	}
}

/* What bssh_extra_cursors_csi() answers, put together. */
void gather(void *user, const char *bytes, size_t length) {
	static_cast<QByteArray *>(user)->append(bytes, int(length));
}

int on_unrecognised_csi(const char *leader, const long args[], int argcount,
                         const char *intermed, char command, void *user) {
	bssh_emulator_private *self = static_cast<bssh_emulator_private *>(user);

	const QByteArray lead = QByteArray(leader ? leader : "");
	const QByteArray inter = QByteArray(intermed ? intermed : "");

	/*
	 * DECRQM, for a DEC private mode libvterm does not model. Answered
	 * with DECRPM, which echoes the mode back so a client with several
	 * queries in flight can tell the answers apart.
	 *
	 * Declining leaves libvterm to answer, which for every mode it models
	 * it already does correctly.
	 */
	/*
	 * BDSM, ECMA-48's mode 8 (vterm-patch/0036 hands it here): set, the
	 * view draws right-to-left text in its order (the BiDi in Terminal
	 * Emulators recommendation's implicit mode, kitty 1.0's and WezTerm's);
	 * reset, the program has laid out its text itself, as qtty says with
	 * CSI 8 l. Reset unless a program sets it: a program that lays out its
	 * own text and never heard of this mode must not be reordered.
	 */
	if (lead.isEmpty() && argcount == 1 && args[0] == 8 && (command == 'h' || command == 'l') && inter.isEmpty()) {
		const bool implicit = command == 'h';
		if (implicit != self->bidi_implicit) {
			self->bidi_implicit = implicit;
			qCDebug(bssh_term_log, "BDSM: right-to-left text %s", implicit ? "reordered for display" : "left as written");
			self->notify_damaged();
		}
		return 1;
	}
	/* SCP, ECMA-48's select character path, as kitty reads it: 2 right to left, 0 or 1 left to right. */
	if (lead.isEmpty() && inter == " " && command == 'k') {
		const long path = argcount > 0 && args[0] >= 0 ? args[0] : 0;
		if (path <= 2) {
			self->paragraph_rtl = path == 2;
			self->notify_damaged();
		}
		return 1;
	}
	if (lead.isEmpty() && inter == "$" && command == 'p' && argcount == 1 && args[0] == 8) {
		self->reply(QByteArrayLiteral("\x1b[8;") + (self->bidi_implicit ? "1" : "2") + QByteArrayLiteral("$y"));
		return 1;
	}

	/* Dark or light now (DEC 2031's question). */
	if (command == 'n' && lead == "?" && inter.isEmpty() && argcount > 0 && args[0] == 996) {
		if (self->features.enabled(bssh_term_features_t::COLOUR_QUERY)) self->report_scheme();
		return 1;
	}

	/* The whole screen cleared, by which kitty's extra cursors go too. */
	if (command == 'J') {
		self->extra_changed(bssh_extra_cursors_clear(&self->extra));
		return 0;
	}

	/* kitty's multiple cursors (extra_cursors.h). */
	if (command == 'q' && lead == ">" && inter == " ") {
		if (!self->features.enabled(bssh_term_features_t::MULTIPLE_CURSORS)) return 0;
		VTermPos at = { 0, 0 };
		vterm_state_get_cursorpos(vterm_obtain_state(self->vt), &at);
		QByteArray answer;
		self->extra_changed(bssh_extra_cursors_csi(&self->extra, args, argcount, at.row, at.col, gather, &answer));
		if (!answer.isEmpty()) self->reply(answer);
		return 1;
	}

	/* xterm's stack of colours: push, pop, and how deep it is. */
	if (inter == "#" && lead.isEmpty() && (command == 'P' || command == 'Q' || command == 'R')) {
		if (!self->features.enabled(bssh_term_features_t::COLOUR_SET)) return 0;
		const int slot = argcount > 0 ? int(CSI_ARG_OR(args[0], 0)) : 0;
		if (command == 'P') bssh_program_colours_push(&self->colours, slot);
		else if (command == 'Q' && bssh_program_colours_pop(&self->colours, slot)) self->colours_set();
		else if (command == 'R')
			self->reply("\x1b[?" + QByteArray::number(self->colours.depth) + ';'
			            + QByteArray::number(self->colours.depth) + "#Q");
		return 1;
	}

	if (command == 'p' && inter == "$" && lead == "?") {
		const int mode = argcount > 0 ? int(args[0]) : 0;
		const int state = decrqm_state(self, mode);
		if (state < 0) return 0;

		self->reply(QByteArrayLiteral("\x1b[?")
		             + QByteArray::number(mode)
		             + QByteArrayLiteral(";")
		             + QByteArray::number(state)
		             + QByteArrayLiteral("$y"));
		return 1;
	}

	if (command == 'u') {
		/*
		 * Kitty keyboard protocol: push, pop, set, query -- and
		 * nothing at all when it is switched off. Declining every
		 * shape of it, the query included, is what a terminal without
		 * the protocol does: kitty's own probe is "ask, and if no
		 * answer comes back before a DA1 you sent after it, there is
		 * no support". Answering the query with zero flags would say
		 * something different and wrong -- that the protocol is
		 * spoken and currently at its lowest tier.
		 */
		if (!self->features.enabled(bssh_term_features_t::KITTY_KEYBOARD)) return 0;

		/*
		 * An argument left out reaches here as CSI_ARG_MISSING, which
		 * read as a number pushed 31, every flag, for a bare CSI > u,
		 * and popped the whole stack for a bare CSI < u. The defaults
		 * are 0 and 1.
		 */
		if (lead == ">") {
			const int flags = (argcount > 0 ? int(CSI_ARG_OR(args[0], 0)) : 0) & BSSH_KITTY_SUPPORTED_FLAGS;

			/*
			 * At the cap the entry ABOVE the base goes, not the base
			 * itself: the pop below refuses to remove the last one,
			 * so a program that pops its way back down must land on
			 * the zero it started from rather than on whatever
			 * eviction happened to leave. Dropping the oldest also
			 * keeps the entries a program is actually using, which
			 * are the ones nearest the top.
			 */
			if (self->kitty_stack_ref().size() >= BSSH_MAX_KITTY_STACK) {
				self->kitty_stack_ref().removeAt(1);
			}

			self->kitty_stack_ref().append(flags);
			return 1;
		}
		if (lead == "<") {
			const long asked = argcount > 0 ? CSI_ARG_OR(args[0], 1) : 1;
			const int count = asked > 0 ? int(asked > BSSH_MAX_KITTY_STACK ? BSSH_MAX_KITTY_STACK : asked) : 1;
			/*
			 * A pop that would empty the stack resets the flags, which
			 * is the specification's rule and not the same thing as
			 * stopping at the bottom: the bottom entry can have been SET
			 * with CSI = u, and "empties the stack" means back to none.
			 */
			QList<int> &stack = self->kitty_stack_ref();
			for (int i = 0; i < count; ++i) {
				if (stack.size() > 1) {
					stack.removeLast();
				} else {
					stack.last() = 0;
					break;
				}
			}
			return 1;
		}
		if (lead == "=") {
			const int flags = (argcount > 0 ? int(CSI_ARG_OR(args[0], 0)) : 0) & BSSH_KITTY_SUPPORTED_FLAGS;
			const int mode = argcount > 1 ? int(CSI_ARG_OR(args[1], 1)) : 1;
			int current = self->kitty_stack_ref().last();
			if (mode == 2) {
				current |= flags;
			} else if (mode == 3) {
				current &= ~flags;
			} else {
				current = flags;
			}
			self->kitty_stack_ref().last() = current;
			return 1;
		}
		if (lead == "?") {
			self->reply(QByteArrayLiteral("\x1b[?")
			             + QByteArray::number(self->kitty_flags())
			             + QByteArrayLiteral("u"));
			return 1;
		}
	}

	/*
	 * Primary DA. libvterm answers "?1;2c" -- a bare VT100 with advanced
	 * video -- because it has no way to know what is built on top of it,
	 * and that is the conventional place to advertise sixel as parameter
	 * 4. So a client probing for sixel the standard way was told there
	 * was none, while this terminal decodes it everywhere but Android.
	 *
	 * The sibling qtty TUI reads DA1 for exactly that parameter (see its
	 * `src/backend/ansi/term_caps.cpp`), so it was compositing images in
	 * half-blocks against a terminal that can draw them properly. Patch
	 * 0006 is what lets this be answered from here at all.
	 *
	 * Everything else in the reply is libvterm's own answer, repeated
	 * rather than re-derived: this adds a capability, it does not decide
	 * what kind of terminal this is.
	 */
	if (command == 'c' && lead.isEmpty() && inter.isEmpty()) {
		QByteArray more;
#ifndef BSSH_NO_SIXEL
		/*
		 * Not where there is no sixel decoder, which is the Android
		 * build: claiming 4 there would be the exact failure this fixes,
		 * pointed the other way.
		 */
		if (self->features.enabled(bssh_term_features_t::SIXEL)) more += ";4";
#endif
		/*
		 * 52 says OSC 52 sets the clipboard here, as kitty, foot and
		 * Ghostty say it. Neovim asks, and copies through the terminal
		 * by itself where it is told so. Only for a host allowed to:
		 * told yes by one that will be ignored, a yank goes nowhere.
		 */
		if (self->writes_clipboard()) more += ";52";
		if (more.isEmpty()) return 0;
		self->reply("\x1b[?1;2" + more + 'c');
		return 1;
	}

	/*
	 * XTVERSION. libvterm answers ">|libvterm(0.3)", so anything keying
	 * off it believes it is talking to the library rather than to the
	 * program the user ran -- which is precisely what XTVERSION exists
	 * to prevent. Also patch 0006.
	 */
	if (command == 'q' && lead == ">") {
		self->reply(QByteArrayLiteral("\x1bP>|BeerSSH(")
		             + QByteArray(BSSH_VERSION_STRING)
		             + QByteArrayLiteral(")\x1b\\"));
		return 1;
	}

	/*
	 * Window ops, and only the three that REPORT (sec 7.1). CSI 14 t is
	 * the text area in pixels, CSI 16 t one cell and CSI 18 t the grid in
	 * characters; the reply gives height before width, which is xterm's
	 * order and the reverse of how everything else here is written, so
	 * it is worth reading twice.
	 *
	 * Everything else under CSI t stays silent, deliberately and
	 * permanently. The rest of that family MOVES, RESIZES, RAISES and
	 * ICONIFIES the window, and a remote host is not something this
	 * terminal lets rearrange the user's desktop. Reporting a size and
	 * acting on one are different powers that happen to share a final
	 * byte.
	 *
	 * Asked for by the sibling qtty TUI, which needs the cell size to
	 * keep an image's aspect ratio: a half-block pixel is one cell wide
	 * and half a cell tall, so assuming 1:2 squashes every picture on a
	 * terminal whose cells are not that shape. Without an answer it has
	 * to guess, and a guess about the display is one nobody can check.
	 */
	/*
	 * DA3, the tertiary device attributes: the terminal's unit ID, which
	 * a VT420 answers as DCS ! | <8 hex digits> ST. Answered as xterm
	 * answers it, with zeros -- there is no unit, and a fixed number is
	 * no fingerprint. Unanswered, a program that asks waits for a reply
	 * that never comes (vttest's DA3 page does).
	 */
	if (command == 'c' && lead == "=" && inter.isEmpty() && (argcount == 0 || CSI_ARG_OR(args[0], 0) == 0)) {
		self->reply(QByteArrayLiteral("\x1bP!|00000000\x1b\\"));
		return 1;
	}

	/*
	 * The title stack, CSI 22 ; Ps t to push and CSI 23 ; Ps t to pop,
	 * which a full-screen program uses to give the tab back the title it
	 * found: qtty pushes on entry and pops on exit, so without it the tab
	 * kept the program's title after the program had gone. Ps 0 is both
	 * titles and 2 the window's; 1, the icon's alone, is a title this
	 * terminal does not keep (OSC 1 is ignored), so it is consumed and
	 * changes nothing. Not under the window-size switch: it changes no
	 * window, only a label the remote could set by OSC 2 anyway.
	 *
	 * Bounded as xterm's is, at ten, the oldest dropped: a remote pushing
	 * in a loop would otherwise decide how much memory this costs. A pop
	 * with nothing pushed does nothing, as in xterm.
	 */
	if (command == 't' && lead.isEmpty() && inter.isEmpty() && argcount > 0 &&
	    (args[0] == 22 || args[0] == 23)) {
		const long which = argcount > 1 ? CSI_ARG_OR(args[1], 0) : 0;
		if (which != 0 && which != 2) return 1;
		if (args[0] == 22) {
			self->title_stack.append(self->title);
			if (self->title_stack.size() > BSSH_MAX_TITLE_STACK) self->title_stack.removeFirst();
		} else if (!self->title_stack.isEmpty()) {
			self->title = self->title_stack.takeLast();
			emit self->owner->title_changed(self->title);
		}
		return 1;
	}

	if (command == 't' && lead.isEmpty() && inter.isEmpty() && argcount > 0) {
		if (!self->features.enabled(bssh_term_features_t::WINDOW_SIZE)) return 0;

		if (args[0] == 14) {
			self->reply(QByteArrayLiteral("\x1b[4;")
			             + QByteArray::number(self->screen.rows() * self->cell_height)
			             + QByteArrayLiteral(";")
			             + QByteArray::number(self->screen.cols() * self->cell_width)
			             + QByteArrayLiteral("t"));
			return 1;
		}
		/* CSI 18 t, the text area in characters, rows first: what a
		 * program asks when it cannot ask the kernel for TIOCGWINSZ --
		 * a serial line, or a shell script without stty. */
		if (args[0] == 18) {
			self->reply(QByteArrayLiteral("\x1b[8;")
			             + QByteArray::number(self->screen.rows())
			             + QByteArrayLiteral(";")
			             + QByteArray::number(self->screen.cols())
			             + QByteArrayLiteral("t"));
			return 1;
		}
		if (args[0] == 16) {
			self->reply(QByteArrayLiteral("\x1b[6;")
			             + QByteArray::number(self->cell_height)
			             + QByteArrayLiteral(";")
			             + QByteArray::number(self->cell_width)
			             + QByteArrayLiteral("t"));
			return 1;
		}

		return 0;
	}

	if (command == 'h' || command == 'l') {
		/*
		 * A switched-off mode is consumed and does nothing: libvterm
		 * never records it, so nothing downstream acts on it and
		 * DECRQM has nothing to report. Both halves matter -- see
		 * decrqm_state, which answers 0 for the same modes.
		 */
		if (argcount > 0 && lead == "?" && dec_mode_is_off(self, int(args[0]))) {
			return 1;
		}

		/* DEC 2501: a paragraph's direction from its first strong letter (bidi, step 3). */
		if (lead == "?" && argcount > 0 && args[0] == 2501) {
			self->paragraph_auto = command == 'h';
			self->notify_damaged();
			return 1;
		}

		/* DEC 1007: the wheel as arrows on the alternate screen. */
		if (lead == "?" && argcount > 0 && args[0] == 1007) {
			self->alternate_scroll = command == 'h';
			return 1;
		}

		/* DEC 2031: told when the terminal turns dark or light. Not at once:
		 * a program asks with CSI ? 996 n. */
		if (lead == "?" && argcount > 0 && args[0] == 2031) {
			if (!self->features.enabled(bssh_term_features_t::COLOUR_QUERY)) return 0;
			self->scheme_reports = command == 'h';
			return 1;
		}

		/* DEC 2048: in-band resize, reported at once when set. */
		if (lead == "?" && argcount > 0 && args[0] == 2048) {
			if (!self->features.enabled(bssh_term_features_t::WINDOW_SIZE)) return 0;
			self->in_band_resize = command == 'h';
			if (self->in_band_resize) self->report_size();
			return 1;
		}

		/* DEC 2026: synchronised output (sec 7.1). */
		if (lead == "?" && argcount > 0 && args[0] == 2026) {
			/*
			 * Off means unrecognised, all the way down: decrqm_state
			 * declines too, so libvterm answers DECRPM 0 -- "not
			 * recognised" -- which is the truth rather than the lie
			 * sec 7.1 records, where 0 was answered while the
			 * implementation existed and was simply never reached.
			 */
			if (!self->features.enabled(
			            bssh_term_features_t::SYNCHRONISED_OUTPUT)) {
				return 0;
			}
			if (command == 'h') {
				self->begin_sync();
			} else {
				self->finish_frame();
			}
			return 1;
		}
		return 0;
	}

	if (command == 'm') {
		/* xterm modifyOtherKeys: CSI > 4 ; n m sets, CSI ? 4 m queries. */
		if (!self->features.enabled(bssh_term_features_t::MODIFY_OTHER_KEYS)) return 0;

		if (lead == ">" && argcount > 0 && args[0] == 4) {
			int level = argcount > 1 ? int(args[1]) : 0;
			/*
			 * Level 3 is clamped to 2 rather than accepted (sec 7.1):
			 * XTQMODKEYS reports only the current value, so a client
			 * that asked for 3 and got 2 silently could not tell. It
			 * asks, it is told 2, it can decide.
			 */
			if (level > 2) level = 2;
			if (level < 0) level = 0;
			self->modify_other_keys = level;
			return 1;
		}
		if (lead == "?" && argcount > 0 && args[0] == 4) {
			self->reply(QByteArrayLiteral("\x1b[>4;")
			             + QByteArray::number(self->modify_other_keys)
			             + QByteArrayLiteral("m"));
			return 1;
		}
	}

	return 0;
}


/*
 * Kitty's graphics protocol arrives as APC. libvterm passes these through
 * untouched, which is all this needs -- unlike the private CSIs in sec
 * 7.1, no patch was required here.
 */
/*
 * Every remote-controlled string this terminal accumulates, bounded.
 *
 * on_selection_set has capped OSC 52 since it was written, and its
 * reasoning is general: libvterm hands a long string over in pieces as
 * its own buffer fills, so a consumer that appends them without a bound
 * of its own lets the REMOTE decide how much memory it costs. That
 * applied to four more buffers than it was used on -- the DCS payload for
 * sixel and for XTGETTCAP, the APC payload for kitty graphics, and the
 * OSC payload shared by hyperlinks, the palette, the colour queries and
 * iTerm2 images. None needs a terminator to keep arriving.
 *
 * Generous, because an inline image legitimately is large: the image
 * store's own budget is 32 MB of DECODED pixels per session, so an
 * encoded payload well under that is not a limit anybody meets by
 * accident.
 *
 * DROPPED WHOLE rather than truncated, which is the selection's rule and
 * right for the same reason: half a base64 image, half a hyperlink or
 * half a capability query is not a smaller version of the thing, it is a
 * different and invalid one. sec 8.3's title is the deliberate exception
 * -- a truncated label is still a label.
 */
const int BSSH_MAX_STRING_PAYLOAD = 8 * 1024 * 1024;

bool bssh_accumulate(QByteArray &buffer, bool &oversized, VTermStringFragment frag) {
	if (frag.initial) {
		buffer.clear();
		oversized = false;
	}

	if (buffer.size() + int(frag.len) > BSSH_MAX_STRING_PAYLOAD) {
		oversized = true;
		buffer.clear();
	}

	if (!oversized) buffer.append(frag.str, int(frag.len));

	/* True when the caller may act on a complete, in-budget payload. */
	return frag.final && !oversized;
}

int on_apc(VTermStringFragment frag, void *user) {
	bssh_emulator_private *self = static_cast<bssh_emulator_private *>(user);

	if (!bssh_accumulate(self->apc_buffer, self->apc_oversized, frag)) {
		/* Consumed either way: a half-arrived or oversized APC must not
		 * fall through and be printed as text. */
		return frag.final ? 1 : 1;
	}

	if (self->apc_buffer.startsWith("media;")) {
		/* Switched off: consumed, unanswered, as a terminal without it. */
		if (self->features.enabled(bssh_term_features_t::MEDIA)) self->media_command();
		return 1;
	}

	if (!self->apc_buffer.startsWith('G')) return 0;

	/*
	 * Switched off: the payload is dropped and nothing is drawn. Consumed
	 * rather than declined, so an APC full of base64 is not printed as
	 * text -- a terminal that does not speak this protocol still knows an
	 * APC is not for the screen.
	 */
	if (!self->features.enabled(bssh_term_features_t::KITTY_GRAPHICS)) return 1;

	self->graphics.allow_media = self->local_media;
	self->apply_graphics(bssh_parse_kitty(self->apc_buffer, self->graphics,
	                                       self->cell_width, self->cell_height, !self->replaying()));
	return 1;
}

/*
 * OSC 8 hyperlinks: "OSC 8 ; params ; URI ST" opens one, "OSC 8 ; ; ST"
 * closes it, and everything printed between belongs to it.
 */
int on_osc_link(const QByteArray &payload, bssh_emulator_private *self) {
	/*
	 * Switched off: the marks are not made, so the cells carry no link
	 * id and nothing is underlined or clickable. Consumed, for the same
	 * reason the APC above is -- the URI must not reach the screen as
	 * text.
	 */
	if (!self->features.enabled(bssh_term_features_t::HYPERLINKS)) return 1;

	/* payload is "params;URI", params ignored (id= is the only defined one). */
	const int semicolon = payload.indexOf(';');
	if (semicolon < 0) return 0;

	const QString uri = QString::fromUtf8(payload.mid(semicolon + 1));
	if (uri.isEmpty()) {
		self->end_link();
	} else {
		self->begin_link(uri);
	}
	return 1;
}

/*
 * OSC 10 and OSC 11 with a "?" payload: what colour is this terminal's
 * own foreground, and its background.
 *
 * Asked for by the sibling qtty TUI and ranked first by it, for a reason
 * worth keeping: every graphics tier below kitty composites an image's
 * alpha against the terminal background, and with no answer it has to
 * assume one. It assumed dark grey, which haloes every translucent edge
 * on a light theme -- a visible artefact caused entirely by a question
 * going unanswered.
 *
 * The reply is xterm's `rgb:RRRR/GGGG/BBBB`, each channel doubled to
 * sixteen bits. Doubled rather than shifted: 0xff must come back as
 * 0xffff and not 0xff00, or white is not quite white.
 *
 * Only the "?" form is answered. A payload that SETS the colour is a
 * different thing and is not honoured -- a remote host repainting the
 * terminal it was given is not a power this needs to grant, and sec 7.1
 * has the same line about window ops.
 */
/*
 * xterm's `rgb:RRRR/GGGG/BBBB`, with each channel DOUBLED to sixteen
 * bits rather than shifted: 0xff must come back 0xffff and not 0xff00,
 * or white is not quite white -- and the difference is invisible until
 * somebody composites against it.
 *
 * One formatter for OSC 4, 10 and 11, because a client reading all three
 * is entitled to have them mean the same thing.
 */
QByteArray rgb_reply(QRgb colour) {
	const auto channel = [](int eight) {
		return QByteArray::number((eight << 8) | eight, 16).rightJustified(4, '0');
	};

	return QByteArrayLiteral("rgb:") + channel(qRed(colour))
	        + QByteArrayLiteral("/") + channel(qGreen(colour))
	        + QByteArrayLiteral("/") + channel(qBlue(colour));
}

/*
 * The terminal's colours asked for and set: OSC 4, 10 to 12, 17, 19 and
 * their resets, and kitty's OSC 21 (program_colours.h reads them all).
 *
 * The question was asked for by the sibling qtty TUI and ranked first by it:
 * its colour model quantises into the 256-colour palette, and 0 to 15 are the
 * user's scheme (sec 10.2), so asking is the only way to know them. Answered
 * as the palette IS, before the brightness slider dims anything: the slider
 * is applied to each cell at paint time, and to a foreground but not to the
 * background, so there is no single dimmed value an index HAS.
 *
 * Setting was refused until 2026-12-20, when the holder asked for it. It
 * changes what is drawn and nothing else: the scheme is untouched under it,
 * the contrast floor still lifts what is drawn over what, and a reset, a new
 * connection or Reset Terminal takes it back.
 */
struct colour_question_t {
	const bssh_emulator_private *self;
	QByteArray kitty;       /* OSC 21's, one answer for all it asked */
	QByteArray others;
};

void answer_colour(void *user, int command, int which, const char *key, size_t key_length) {
	colour_question_t *asked = static_cast<colour_question_t *>(user);
	const bssh_emulator_private *self = asked->self;

	bool known = which >= 0;
	QRgb colour = 0;
	if (known && self->colours.now[which].state == BSSH_COLOUR_SET) colour = 0xff000000 | self->colours.now[which].rgb;
	else if (which >= 0 && which < 256) colour = bssh_palette_colour(self->ansi, which);
	else if (which == BSSH_COLOUR_FOREGROUND) colour = self->foreground_rgb;
	else if (which == BSSH_COLOUR_BACKGROUND) colour = self->background_rgb;
	else if (which == BSSH_COLOUR_CURSOR && self->colours.now[which].state == BSSH_COLOUR_DEFAULT) colour = self->cursor_rgb;
	else known = false;   /* no one colour: the desktop's selection, the text under a cursor */

	if (command == 21) {
		asked->kitty += ';';
		if (which < 0) {
			asked->kitty += "unknown=" + QByteArray(key, int(key_length)).toBase64(QByteArray::OmitTrailingEquals);
			return;
		}
		asked->kitty += QByteArray(key, int(key_length)) + '=';
		if (!known) return;
		const auto two = [](int value) { return QByteArray::number(value, 16).rightJustified(2, '0'); };
		asked->kitty += "rgb:" + two(qRed(colour)) + '/' + two(qGreen(colour)) + '/' + two(qBlue(colour));
		return;
	}
	if (!known) return;
	asked->others += "\x1b]" + QByteArray::number(command) + ';';
	if (command == 4) asked->others += QByteArray::number(which) + ';';
	asked->others += rgb_reply(colour) + "\x1b\\";
}

int on_osc_colours(int command, const QByteArray &payload, bssh_emulator_private *self) {
	const bool query = self->features.enabled(bssh_term_features_t::COLOUR_QUERY);
	const bool set = self->features.enabled(bssh_term_features_t::COLOUR_SET);
	if (!query && !set) return 1;

	colour_question_t asked = { self, {}, {} };
	/* With setting switched off, into a copy: the questions are the same. */
	bssh_program_colours_t unset;
	if (!set) unset = self->colours;
	const bool changed = bssh_program_colours_osc(set ? &self->colours : &unset, command, payload.constData(),
	                                              size_t(payload.size()), query ? answer_colour : nullptr, &asked);
	if (!asked.others.isEmpty()) self->reply(asked.others);
	if (!asked.kitty.isEmpty()) self->reply("\x1b]21" + asked.kitty + "\x1b\\");
	if (changed && set) self->colours_set();
	return 1;
}

/* iTerm2 inline images: OSC 1337. */
/*
 * A notification asked for (sec 7.0d). OSC 9 is iTerm2's, the whole
 * payload the message; but ConEmu put numbered commands under the same
 * number -- 9;4;... is its progress bar, which Windows Terminal speaks --
 * so a payload of digits and a semicolon is one of those and not a
 * message, as kitty and WezTerm read it. OSC 777 is urxvt's, whose
 * notify;TITLE;BODY VTE adopted; its other subcommands are not ours. The
 * text is a remote's and reaches the phone's notification shade, so it is
 * cut to a length a notification shows and its control characters go.
 */
QString notification_text(const QByteArray &bytes, int limit) {
	QString text = QString::fromUtf8(bytes);
	for (QChar &c : text) {
		const ushort u = c.unicode();
		if (u < 0x20 || u == 0x7f || (u >= 0x80 && u < 0xa0)) c = QLatin1Char(' ');
	}
	text = text.simplified();
	if (text.size() > limit) text = text.left(limit - 1) + QChar(0x2026);
	return text;
}

int on_osc_notify(int command, const QByteArray &payload, bssh_emulator_private *self) {
	if (!self->features.enabled(bssh_term_features_t::NOTIFICATIONS)) return 1;

	QByteArray title, body;
	/*
	 * 9;4;state;percent, ConEmu's progress bar: not a message, but the
	 * one numbered form worth taking. A state past 4 is not one; a
	 * percent outside 0 to 100 is clamped, an absent one keeps the last.
	 */
	if (command == 9 && payload.startsWith("4;")) {
		const QList<QByteArray> parts = payload.split(';');
		bool numeric = false;
		const int state = parts.value(1).toInt(&numeric);
		if (!numeric || state < 0 || state > 4) return 1;
		int percent = self->progress_percent;
		if (parts.size() > 2 && !parts.at(2).isEmpty()) percent = qBound(0, parts.at(2).toInt(), 100);
		if (state == 0) percent = 0;
		if (state == self->progress_state && percent == self->progress_percent) return 1;
		self->progress_state = state;
		self->progress_percent = percent;
		emit self->owner->progress_changed(state, percent);
		return 1;
	}

	if (command == 9) {
		int digits = 0;
		while (digits < payload.size() && payload.at(digits) >= '0' && payload.at(digits) <= '9') ++digits;
		if (digits > 0 && (digits == payload.size() || payload.at(digits) == ';')) return 1;
		body = payload;
	} else {
		if (!payload.startsWith("notify;")) return 1;
		const QByteArray rest = payload.mid(int(qstrlen("notify;")));
		const int split = rest.indexOf(';');
		title = split < 0 ? rest : rest.left(split);
		body = split < 0 ? QByteArray() : rest.mid(split + 1);
	}

	const QString shown_title = notification_text(title, 120);
	const QString shown_body = notification_text(body, 500);
	if (shown_title.isEmpty() && shown_body.isEmpty()) return 1;
	emit self->owner->notification_requested(shown_title, shown_body);
	return 1;
}

/*
 * OSC 99, kitty's notifications: "metadata ; payload", the metadata
 * colon-separated keys. p= says what the payload is (title, the default,
 * or body), e=1 that it is base64, d=0 that more of the same notification
 * (i=) follows; d=1, the default, shows it. The pieces of one are held
 * until then, a few notifications and a few kilobytes at most: a program
 * that never finishes one costs no more than that. The p=? query and the
 * actions, urgency and icons are not taken: what is shown is the title
 * and the body, as for OSC 9 and 777.
 */
const int BSSH_MAX_PENDING_NOTIFICATIONS = 8;
const int BSSH_MAX_NOTIFICATION_BYTES = 4096;

int on_osc_kitty_notify(const QByteArray &payload, bssh_emulator_private *self) {
	if (!self->features.enabled(bssh_term_features_t::NOTIFICATIONS)) return 1;

	const int split = payload.indexOf(';');
	const QByteArray metadata = split < 0 ? payload : payload.left(split);
	QByteArray data = split < 0 ? QByteArray() : payload.mid(split + 1);

	QHash<QByteArray, QByteArray> keys;
	for (const QByteArray &pair : metadata.split(':')) {
		const int equals = pair.indexOf('=');
		if (equals > 0) keys.insert(pair.left(equals), pair.mid(equals + 1));
	}
	const QByteArray kind = keys.value("p", "title");
	if (keys.value("e") == "1") data = QByteArray::fromBase64(data);
	const QByteArray id = keys.value("i").left(64);
	const QByteArray answer_id = id.isEmpty() ? QByteArrayLiteral("0") : id;

	/* Not pieces of one: answered or handed on at once. */
	if (kind == "?") {
		qCDebug(bssh_term_log, "OSC 99 asked what is supported: %s", self->notification_support.constData());
		self->reply("\x1b]99;i=" + answer_id + ":p=?;" + self->notification_support + "\x1b\\");
		return 1;
	}
	if (kind == "close") {
		emit self->owner->kitty_notification_close_requested(id);
		return 1;
	}
	if (kind == "alive") {
		emit self->owner->kitty_notifications_alive_asked(answer_id);
		return 1;
	}
	const int text_kind = kind == "title" ? 0 : kind == "body" ? 1 : kind == "buttons" ? 2 : -1;
	/* icon and what kitty adds later: unknown kinds are passed by, as the protocol asks. */
	if (text_kind < 0) return 1;

	auto found = self->pending_notifications.find(id);
	if (found == self->pending_notifications.end()) {
		if (self->pending_notifications.size() >= BSSH_MAX_PENDING_NOTIFICATIONS) {
			const QByteArray oldest = self->pending_notifications.begin().key();
			self->pending_notifications.remove(oldest);
			for (auto &texts : self->pending_notification_text) texts.remove(oldest);
		}
		bssh_kitty_notification_t fresh;
		fresh.id = id;
		found = self->pending_notifications.insert(id, fresh);
	}
	bssh_kitty_notification_t &building = *found;

	/* The keys as the latest piece gives them; absent ones keep theirs. */
	if (keys.contains("a")) {
		for (const QByteArray &action : keys.value("a").split(',')) {
			if (action == "focus") building.focus = true;
			else if (action == "-focus") building.focus = false;
			else if (action == "report") building.report = true;
			else if (action == "-report") building.report = false;
		}
	}
	if (keys.contains("c")) building.close_report = keys.value("c") == "1";
	if (keys.contains("u")) building.urgency = qBound(0, keys.value("u").toInt(), 2);
	if (keys.contains("w")) building.expire_ms = qMax(-1, keys.value("w").toInt());
	if (keys.contains("o")) {
		const QByteArray occasion = keys.value("o");
		if (occasion == "always" || occasion == "unfocused" || occasion == "invisible") building.occasion = occasion;
	}

	QByteArray &part = self->pending_notification_text[text_kind][id];
	part.append(data.left(qMax(0, BSSH_MAX_NOTIFICATION_BYTES - int(part.size()))));

	if (keys.value("d", "1") == "0") return 1;

	bssh_kitty_notification_t whole = *found;
	self->pending_notifications.erase(found);
	QByteArray texts[3];
	for (int i = 0; i < 3; ++i) texts[i] = self->pending_notification_text[i].take(id);
	whole.title = notification_text(texts[0], 120);
	whole.body = notification_text(texts[1], 500);
	/* Buttons apart by U+2028, at most eight of a sensible length. */
	for (const QString &button : QString::fromUtf8(texts[2]).split(QChar(0x2028), Qt::SkipEmptyParts)) {
		if (whole.buttons.size() >= 8) break;
		const QString shown = notification_text(button.toUtf8(), 40);
		if (!shown.isEmpty()) whole.buttons.append(shown);
	}
	if (whole.title.isEmpty() && whole.body.isEmpty()) return 1;
	qCDebug(bssh_term_log, "OSC 99 notification %s whole: report %d, close report %d, %lld buttons",
	        answer_id.constData(), whole.report, whole.close_report, static_cast<long long>(whole.buttons.size()));
	emit self->owner->kitty_notification_requested(whole);
	return 1;
}

/* kitty's text sizing, OSC 66 (sec 7.0f): term/sized_text.h, which the
 * session host's copy of the screen goes through too. */
int on_osc_text_size(const QByteArray &payload, bssh_emulator_private *self) {
	const bool read = bssh_sized_text_write(vterm_obtain_state(self->vt), payload.constData(), size_t(payload.size()),
	                                         &self->sized_run);
	qCDebug(bssh_term_log, "OSC 66, %lld bytes: %s", static_cast<long long>(payload.size()),
	        read ? "written" : "no text in it, dropped");
	return 1;
}

/*
 * OSC 22, the mouse pointer's shape (xterm; kitty's push and pop):
 * "name" or "=name" sets it, ">name" pushes it, "<" pops back to the one
 * before, and an empty name is the terminal's own. A program drawing a
 * text field, a link or a resizable split says so with the pointer, as a
 * desktop program does. kitty's "?" query asks which names are known:
 * answered for each name asked, 1 or 0.
 */
const int BSSH_MAX_POINTER_STACK = 16;

int on_osc_pointer(const QByteArray &payload, bssh_emulator_private *self) {
	if (payload.startsWith('?')) {
		QByteArray answer;
		for (const QByteArray &name : payload.mid(1).split(',')) {
			if (!answer.isEmpty()) answer += ',';
			answer += bssh_known_pointer(QString::fromLatin1(name)) ? '1' : '0';
		}
		self->reply(QByteArrayLiteral("\x1b]22;") + answer + QByteArrayLiteral("\x1b\\"));
		return 1;
	}

	QString name;
	if (payload.startsWith('<')) {
		if (!self->pointer_stack.isEmpty()) self->pointer_stack.removeLast();
		name = self->pointer_stack.isEmpty() ? QString() : self->pointer_stack.last();
	} else {
		const bool push = payload.startsWith('>');
		name = QString::fromLatin1(payload.startsWith('>') || payload.startsWith('=') ? payload.mid(1) : payload)
		               .section(QLatin1Char(','), 0, 0).trimmed();
		if (!name.isEmpty() && !bssh_known_pointer(name)) return 1;
		if (push) {
			if (self->pointer_stack.size() >= BSSH_MAX_POINTER_STACK) self->pointer_stack.removeFirst();
			self->pointer_stack.append(name);
		} else if (self->pointer_stack.isEmpty()) {
			self->pointer_stack.append(name);
		} else {
			self->pointer_stack.last() = name;
		}
	}
	if (name == self->pointer_shape) return 1;
	self->pointer_shape = name;
	emit self->owner->pointer_shape_changed(name);
	return 1;
}

int on_osc(int command, VTermStringFragment frag, void *user) {
	bssh_emulator_private *self = static_cast<bssh_emulator_private *>(user);
	if (command != 1337 && command != 8 && command != 5113 && command != 72
	    && !bssh_program_colours_takes(command) && command != 7
	    && command != 9 && command != 777 && command != 133 && command != 22 && command != 99
	    && command != 66) {
		return 0;
	}

	/*
	 * OSC 133, a shell marking its prompt (FinalTerm's, which bash, zsh
	 * and fish integrations send): A where the prompt starts, B where it
	 * ends and the command begins, C and D around the output. What is
	 * written between A and B is marked as prompt in its cells, so a
	 * jump to the previous prompt finds it wherever a reflow or the
	 * history has put it (sec 7.0e). kitty's P is a prompt start too.
	 * Acted on at the first fragment: the letter is all that matters.
	 */
	if (command == 133) {
		if (frag.initial && frag.len > 0) {
			const char kind = frag.str[0];
			if (kind == 'A' || kind == 'P')
				vterm_state_set_prompt(vterm_obtain_state(self->vt), 1);
			else if (kind == 'B' || kind == 'C' || kind == 'D')
				vterm_state_set_prompt(vterm_obtain_state(self->vt), 0);
		}
		if (bssh_accumulate(self->osc_buffer, self->osc_oversized, frag)) self->shell_mark(self->osc_buffer);
		return 1;
	}

	if (!bssh_accumulate(self->osc_buffer, self->osc_oversized, frag)) return 1;

	if (command == 9 || command == 777) return on_osc_notify(command, self->osc_buffer, self);
	if (command == 72) {
		if (self->features.enabled(bssh_term_features_t::DRAG_AND_DROP) && !self->replaying())
			emit self->owner->drag_command_received(self->osc_buffer);
		return 1;
	}
	/* A file transfer's command (model/tty_transfer.h), and never from a replay. */
	if (command == 5113) {
		if (self->features.enabled(bssh_term_features_t::FILE_TRANSFER) && !self->replaying())
			emit self->owner->file_transfer_received(self->osc_buffer);
		return 1;
	}
	if (command == 22) return on_osc_pointer(self->osc_buffer, self);
	if (command == 66) return on_osc_text_size(self->osc_buffer, self);
	if (command == 99) return on_osc_kitty_notify(self->osc_buffer, self);

	/*
	 * Where the shell is (sec 6.4): OSC 7, and iTerm2's CurrentDir for the
	 * shell integrations that send that instead -- caught before the 1337
	 * image parser below, which would drop it in silence.
	 */
	if (command == 7 || (command == 1337 && self->osc_buffer.startsWith("CurrentDir="))) {
		QString url = QString::fromUtf8(self->osc_buffer);
		if (command == 1337)
			url = QUrl::fromLocalFile(url.mid(int(qstrlen("CurrentDir=")))).toString();
		self->reported_directory = url;
		emit self->owner->working_directory_reported(url);
		return 1;
	}

	/*
	 * OSC 8 and OSC 1337 arrive through the same callback and are
	 * completely different things. Without this split the hyperlink
	 * payload was handed to the image parser, which rejected it in
	 * silence -- a whole feature doing nothing, with no error anywhere.
	 */
	if (command == 8) return on_osc_link(self->osc_buffer, self);
	if (bssh_program_colours_takes(command)) return on_osc_colours(command, self->osc_buffer, self);

	if (!self->features.enabled(bssh_term_features_t::ITERM2_IMAGES)) return 1;

	self->apply_graphics(bssh_parse_iterm2(self->osc_buffer,
	                                        self->cell_width, self->cell_height));
	return 1;
}

/*
 * OSC 52 -- the remote asking to put something on the user's clipboard, or
 * to read what is already there (project.md sec 7.1).
 *
 * Through libvterm's selection callbacks rather than the OSC fallback,
 * because libvterm handles OSC 52 itself and returns before the fallback
 * is consulted: the first version of this parsed the sequence by hand and
 * was never called at all. The library also does the base64 and the
 * chunking, which is work not worth repeating badly.
 *
 * THE READ IS ASKED ABOUT EACH TIME (the holder, 2026-12-23). A query asks
 * the terminal to send the local clipboard back down the wire, an
 * exfiltration channel for whatever the user last copied -- a password, a
 * token, someone else's message -- and a setting alone cannot make that
 * acceptable, the risk not being the user's to accept on behalf of
 * something they copied ten minutes ago. So a host allowed to ask only
 * gets the question put: the window shows what would go and sends it on a
 * yes to that query. Otherwise it hears silence, which is what a terminal
 * without the feature says.
 *
 * The write IS offered, per host and off by default (sec 7.1: "off by
 * default, if offered at all"). Yanking in vim over ssh is why the
 * sequence exists; the hazard is that a compromised host can replace what
 * the user thinks they copied and wait for them to paste it. So it is a
 * per-host trust decision -- which is what a preset is -- and the window
 * says so on the status line rather than letting it happen silently.
 */
const int BSSH_MAX_SELECTION_BYTES = bssh_emulator::MAX_CLIPBOARD_BYTES;

int on_selection_set(VTermSelectionMask mask, VTermStringFragment frag, void *user) {
	bssh_emulator_private *self = static_cast<bssh_emulator_private *>(user);
	Q_UNUSED(mask);

	if (frag.initial) {
		self->selection_buffer.clear();
		self->selection_oversized = false;
	}

	/*
	 * libvterm decodes into a fixed buffer and hands it over in pieces as
	 * that buffer fills, so a payload larger than the cap arrives as
	 * several fragments rather than being refused. Accumulating them
	 * without a bound of our own would put the cap back where it started:
	 * the remote decides how much memory this costs.
	 *
	 * An oversized payload is dropped WHOLE rather than truncated. Half a
	 * clipboard is not a smaller version of the thing the user asked for
	 * -- it is a different string, and pasting it somewhere is worse than
	 * pasting nothing.
	 */
	if (self->selection_buffer.size() + int(frag.len) > BSSH_MAX_SELECTION_BYTES) {
		self->selection_oversized = true;
		self->selection_buffer.clear();
	}

	if (!self->selection_oversized) {
		self->selection_buffer.append(frag.str, int(frag.len));
	}

	if (!frag.final) return 1;

	/*
	 * An empty final fragment is how libvterm reports input it could not
	 * decode. Nothing to put on a clipboard, and saying "the host set your
	 * clipboard to nothing" would be a notification about a malformed
	 * escape sequence.
	 */
	/*
	 * Two different questions, and both have to say yes. This one is
	 * "does this terminal speak OSC 52 at all", which is what the
	 * feature switch answers; the window then asks the other one, "is
	 * this host trusted to use it" (sec 7.1's per-host, off-by-default
	 * write half). A test terminal built without the feature must not
	 * emit at all, or the window's answer becomes the only thing
	 * standing between the remote and the clipboard.
	 */
	if (!self->features.enabled(bssh_term_features_t::CLIPBOARD_WRITE)) {
		self->selection_buffer.clear();
		self->selection_oversized = false;
		return 1;
	}

	if (!self->selection_oversized && !self->selection_buffer.isEmpty() && !self->replaying()) {
		emit self->owner->clipboard_write_requested(
		        QString::fromUtf8(self->selection_buffer));
	}

	self->selection_buffer.clear();
	self->selection_oversized = false;
	return 1;
}

int on_selection_query(VTermSelectionMask mask, void *user) {
	auto *self = static_cast<bssh_emulator_private *>(user);
	/*
	 * Only told to the window, which asks the person; never while a kept
	 * session's screen is replayed, whose queries were asked and answered
	 * (or not) long ago.
	 */
	if (!self->features.enabled(bssh_term_features_t::CLIPBOARD_WRITE) || self->replaying()) return 1;
	const char letters[] = "cpqs";
	char which = 'c';
	for (int bit = 0; bit < 4; ++bit) {
		if (mask & (1 << bit)) {
			which = letters[bit];
			break;
		}
	}
	emit self->owner->clipboard_read_requested(which);
	return 1;
}

const VTermSelectionCallbacks BSSH_SELECTION_CALLBACKS = {
	on_selection_set,
	on_selection_query
};

/*
 * What this terminal will tell a remote about itself (sec 7.1).
 *
 * Only things that are true of it whatever it is running on, and
 * everything else is answered as unknown rather than guessed. A
 * capability database is a promise: a client that is told "bce" will use
 * it, and a terminal that answered by pattern-matching what terminals
 * usually support has broken the program that believed it.
 */
/*
 * True if this terminal vouches for the capability, with its value in
 * `value` -- and an EMPTY value meaning a boolean flag, which is a
 * different answer from declining.
 *
 * It used to return the value alone and treat empty as "no", which made
 * a boolean capability unexpressible: the only two answers available
 * were a string and a refusal. That cost `Tc`, below.
 */
bool terminfo_capability(const QByteArray &name, const bssh_emulator_private *self,
                          QByteArray &value) {
	value.clear();

	if (name == "TN") {
		value = self->term_name.toUtf8();
		return true;
	}
	if (name == "Co" || name == "colors") {
		value = QByteArrayLiteral("256");
		return true;
	}
	if (name == "RGB") {
		value = QByteArrayLiteral("8/8/8");
		return true;
	}

	/*
	 * Tc is the same claim as RGB in the other spelling -- terminfo's
	 * boolean for direct colour, which is what tmux and a good deal else
	 * actually checks. Answering RGB and declining Tc told a client that
	 * asked the second way there was no truecolor, from a terminal that
	 * carries 24-bit colour per cell (sec 7).
	 *
	 * Found from the consumer end: qtty asks for RGB and Tc in one
	 * query and reported back what each answered. Same shape as the
	 * three probe defects above -- a capability this terminal HAS,
	 * reported absent -- and it survived because sec 7.1's rule is
	 * "answer only what is true", which this obeyed while quietly
	 * declining something equally true.
	 *
	 * A boolean, so the value is empty and the reply carries the name
	 * alone.
	 */
	if (name == "Tc") return true;

	/*
	 * REP, which this terminal does (vterm-patch/0019), as ncurses spells
	 * it for xterm: the character, then CSI count-1 b. Asked by a program
	 * that will repeat a run of one character only where the terminal
	 * says it can -- qtty, which wrote every cell of a run until it had a
	 * way to ask (2026-12-15).
	 */
	if (name == "rep") {
		value = QByteArrayLiteral("%p1%c\x1b[%p2%{1}%-%db");
		return true;
	}

	/*
	 * What terminfo has no entry for under an ssh server's copy of
	 * xterm-256color, or an editor will not trust it on: each in the
	 * spelling of ncurses' own xterm and tmux entries. Ms is what Neovim
	 * asks to learn that it may copy through OSC 52 -- answered by the
	 * host's permission, as in the primary device attributes.
	 */
	if (name == "Ms") {
		if (!self->writes_clipboard()) return false;
		value = QByteArrayLiteral("\x1b]52;%p1%s;%p2%s\x1b\\");
		return true;
	}
	static const QHash<QByteArray, QByteArray> sequences = {
		{ "Ss", "\x1b[%p1%d q" },       /* the cursor's shape, and back */
		{ "Se", "\x1b[2 q" },
		{ "Smulx", "\x1b[4:%p1%dm" },   /* an underline's style and colour */
		{ "Setulc", "\x1b[58:2:%p1%{65536}%/%d:%p1%{256}%/%{255}%&%d:%p1%{255}%&%d%;m" },
		{ "smxx", "\x1b[9m" },          /* struck through */
		{ "rmxx", "\x1b[29m" },
		{ "Smol", "\x1b[53m" },         /* overlined */
		{ "Rmol", "\x1b[55m" },
	};
	const auto found = sequences.constFind(name);
	if (found != sequences.constEnd()) {
		value = found.value();
		return true;
	}

	return false;
}

QByteArray to_hex(const QByteArray &raw) {
	return raw.toHex().toUpper();
}

/*
 * XTGETTCAP: DCS + q <hex name> ; <hex name> ... ST, answered per name
 * with DCS 1 + r <hex>=<hex> ST, or DCS 0 + r <hex> ST for one this
 * terminal will not vouch for.
 *
 * Answered one reply per name rather than one reply for all of them: a
 * single reply carrying a mix of known and unknown names has to pick one
 * status byte for the lot, and clients disagree about what that means.
 */
int on_xtgettcap(const QByteArray &payload, bssh_emulator_private *self) {
	/*
	 * Switched off means SILENCE, not "0 -- invalid" for every name. The
	 * two say different things: the invalid form says "I speak XTGETTCAP
	 * and do not have that capability", which would still advertise the
	 * protocol. A terminal without it answers nothing at all.
	 *
	 * Consumed rather than declined, and the difference is smaller than
	 * it looks: on_dcs has already chosen this branch over the sixel one
	 * by reading the introducer, so returning 0 would hand the sequence
	 * back to libvterm rather than to the sixel parser -- and libvterm
	 * ignores a DCS nobody claimed. Measured: a sabotage flipping this
	 * to 0 left the suite green, screen included.
	 *
	 * It stays 1 because that is what is true. This code recognised the
	 * sequence and decided not to answer it, which is a different fact
	 * from not recognising it, and the next reader of on_dcs should not
	 * have to re-derive that the two happen to look alike today.
	 */
	if (!self->features.enabled(bssh_term_features_t::XTGETTCAP)) return 1;

	const QList<QByteArray> names = payload.split(';');

	for (const QByteArray &hex : names) {
		const QByteArray name = QByteArray::fromHex(hex);

		QByteArray value;
		if (!terminfo_capability(name, self, value)) {
			self->reply(QByteArrayLiteral("\x1bP0+r") + to_hex(name)
			             + QByteArrayLiteral("\x1b\\"));
			continue;
		}

		/*
		 * A boolean carries the name and no "=value", which is how
		 * terminfo spells a flag and what xterm sends for one.
		 */
		if (value.isEmpty()) {
			self->reply(QByteArrayLiteral("\x1bP1+r") + to_hex(name)
			             + QByteArrayLiteral("\x1b\\"));
			continue;
		}

		self->reply(QByteArrayLiteral("\x1bP1+r") + to_hex(name)
		             + QByteArrayLiteral("=") + to_hex(value)
		             + QByteArrayLiteral("\x1b\\"));
	}
	return 1;
}

/* Sixel: DCS <params> q <data> ST. XTGETTCAP: DCS + q <names> ST. */
int on_dcs(const char *command, size_t commandlen, VTermStringFragment frag, void *user) {
	bssh_emulator_private *self = static_cast<bssh_emulator_private *>(user);

	if (commandlen < 1 || command[commandlen - 1] != 'q') return 0;

	/*
	 * Both of these end in 'q', which is why the introducer has to be
	 * looked at rather than just its last byte: an XTGETTCAP query was
	 * reaching the sixel parser, where it decoded to nothing and was
	 * answered with silence.
	 */
	if (commandlen >= 2 && command[commandlen - 2] == '+') {
		if (!bssh_accumulate(self->dcs_buffer, self->dcs_oversized, frag)) return 1;

		const int handled = on_xtgettcap(self->dcs_buffer, self);
		self->dcs_buffer.clear();
		return handled;
	}

	/*
	 * Reassembled with its introducer, because libsixel needs it: given
	 * only the body it reports success and returns a 1x1 image, which is
	 * the kind of failure that reaches a screenshot rather than a log.
	 */
	/*
	 * Nothing is accumulated when the feature is off, which is the half
	 * the switch did not cover: this checked features.enabled AFTER
	 * buffering the whole payload, so a host could still spend this
	 * terminal's memory on a protocol the user had turned off -- or on an
	 * Android build compiled without libsixel at all.
	 */
	if (!self->features.enabled(bssh_term_features_t::SIXEL)) {
		self->dcs_buffer.clear();
		self->dcs_oversized = false;
		return 1;
	}

	if (frag.initial) {
		self->dcs_buffer = QByteArrayLiteral("\x1bP") + QByteArray(command, int(commandlen));
		self->dcs_oversized = false;
	}
	if (self->dcs_buffer.size() + int(frag.len) > BSSH_MAX_STRING_PAYLOAD) {
		self->dcs_oversized = true;
		self->dcs_buffer.clear();
	}
	if (!self->dcs_oversized) self->dcs_buffer.append(frag.str, int(frag.len));
	if (!frag.final) return 1;
	if (self->dcs_oversized) {
		self->dcs_buffer.clear();
		return 1;
	}

	/*
	 * Switched off: the data is swallowed and no image appears -- the
	 * same shape the Android build has had all along through
	 * BSSH_NO_SIXEL, which is the one protocol here that could already
	 * be turned off and is the precedent this follows.
	 */
	self->apply_graphics(bssh_parse_sixel(self->dcs_buffer,
	                                       self->cell_width, self->cell_height));
	self->dcs_buffer.clear();
	return 1;
}

/*
 * A line has scrolled off the top. libvterm hands over the cells rather
 * than the text, so colours and attributes survive being scrolled back
 * to -- which is the whole reason the scrollback stores cells.
 *
 * Trailing blanks are dropped rather than stored. libvterm hands over a
 * full grid row every time, so a 58-character line of build output on a
 * 200-column grid arrived as 142 cells of nothing -- and it is the GRID
 * that decides that cost, not the output: the same log scrolling past a
 * wider window converted and kept proportionally more padding. Measured
 * on 20,000 lines at 200x50, 2.82 of 3.99 million converted cells were
 * trailing blanks, and at the default 5000-line cap the buffer they
 * filled was tens of megabytes, which on a phone is the whole reason
 * sec 7 caps it at all.
 *
 * Every reader already treats a short line as blank past its end (the
 * renderer, the selection, and the popline handler below all bound the
 * column against size()), so a trimmed line reads back identically.
 *
 * The store does the trimming, once the next line shows this one ended
 * (bssh_scrollback::push): a line that ran to the edge keeps its blanks.
 */
void push_top_line(bssh_emulator_private *self, int cols, bool continuation,
                   const VTermScreenCell *cells) {

	/*
	 * Taken from the MIRROR's row, not converted from libvterm's
	 * cells a second time.
	 *
	 * This callback arrives before moverect -- checked, not assumed -- so
	 * the row leaving the top of the screen is still where it was here,
	 * and the mirror already holds it converted. Converting it again cost
	 * a second pass over every cell of every scrolled line: with damage
	 * conversion it was the larger half of what plain scrolling spends on
	 * a wide grid.
	 *
	 * It also removes a duplicate. The wide-glyph continuation used to be
	 * synthesised here "exactly as the screen synthesises it" -- two
	 * places computing one thing, which is precisely how an undrawable
	 * character reached the scrollback while the live screen showed the
	 * glyph correctly. There is one synthesis now, and the scrollback
	 * gets whatever the screen decided.
	 *
	 * Reading the mirror means reading something only as current as the
	 * last damage flush, and damage is merged per ROW: a row stays
	 * pending until a different row is touched. So a row written and
	 * then scrolled away before anything else happened is still pending
	 * HERE, and the mirror has never been told about it -- measured, and
	 * the scrollback line came back EMPTY, not merely stale.
	 *
	 * This callback runs from the state layer's premove, which is before
	 * the screen layer's scrollrect and therefore before its flush. So
	 * ask for the flush now. The buffer has not moved yet, so the
	 * pending rectangle still describes what is in it -- the same
	 * ordering argument as vterm-patch/0003, one callback earlier.
	 */
	vterm_screen_flush_damage(self->vts);

	/*
	 * Except across a resize, where libvterm gives its own cells
	 * (vterm-patch/0009) and they are what is pushed: shrinking pushes
	 * several rows with nothing moved between them, and reflowing builds
	 * rows the mirror never held, so reading the mirror's row 0 there
	 * pushed one line over and over -- and the window showed it a dozen
	 * times when it grew again. convert_cell() makes a wide glyph's
	 * second cell the continuation the mirror would hold.
	 */
	QList<bssh_cell_t> converted;
	if (cells) {
		converted.reserve(cols);
		for (int col = 0; col < cols; ++col) converted.append(self->convert_cell(cells[col]));
	}

	/* Which row, asked rather than taken for the top one: CSI 5 S sends five
	 * before any has moved, and the history had the first of them five times
	 * and the others not at all (vterm-patch/0041). */
	const bssh_cell_t *row = cells ? converted.constData()
	                               : self->screen.row_data(vterm_screen_get_pushline_row(self->vts));
	int width = row ? qMin(cols, cells ? int(converted.size()) : self->screen.cols()) : 0;

	/* One copy of the row, not a cell() and an append per column (sec 9.5). */
	const QList<bssh_cell_t> line = width > 0 ? QList<bssh_cell_t>(row, row + width)
	                                          : QList<bssh_cell_t>();

	self->scrollback.push(line, continuation);

	/*
	 * The pictures already in the history go one line further back with
	 * it. The move that follows this push shifts only what is inside the
	 * scrolling region, and a picture wholly above the screen is not --
	 * so it stayed at the row it first left the screen at, and after a
	 * hundred more lines scrolling back found it beside the wrong text.
	 */
	if (!self->resizing && self->images.pushed_into_history(1))
		self->announce_images();

	emit self->owner->scrollback_changed();
}

/*
 * The pre-4 callback, kept because the table still names it: libvterm
 * uses this one unless the has_pushline4 opt-in below is made, and a
 * build that somehow skipped the opt-in should scroll correctly rather
 * than not at all. It simply cannot know about wrapping.
 */
int on_sb_pushline(int cols, const VTermScreenCell *cells, void *user) {
	push_top_line(static_cast<bssh_emulator_private *>(user), cols, false, cells);
	return 1;
}

/*
 * The same thing, plus the one bit that makes a copied line paste back as
 * what was typed: whether this line is the TAIL of the one above it
 * rather than a line of its own.
 */
int on_sb_pushline4(int cols, const VTermScreenCell *cells, bool continuation, void *user) {
	push_top_line(static_cast<bssh_emulator_private *>(user), cols, continuation, cells);
	return 1;
}

/*
 * CSI 3 J -- erase saved lines. This is what `clear` sends as its E3
 * capability, after homing the cursor and erasing the screen, and what
 * every terminal that has a scrollback empties it for.
 *
 * The callback was declared in the table and left null, so the sequence
 * arrived and nothing happened: `clear` wiped the screen and left the
 * whole history behind it, which is the one thing somebody running it
 * before pasting a password is relying on.
 *
 * bssh_scrollback::clear() advances the base by what it drops rather
 * than renumbering, so a selection anchored in the history that has just
 * been erased fails to find its line instead of finding a different one
 * under the same name.
 */
int on_sb_clear(void *user) {
	bssh_emulator_private *self = static_cast<bssh_emulator_private *>(user);

	/*
	 * Through the emulator's own method, so the remote's route and the
	 * user's are one implementation. The announcement below used to live
	 * here alone, and it is the half that is easy to leave out of a
	 * second copy.
	 */
	self->owner->clear_scrollback();
	return 1;
}

/*
 * libvterm wants a line back, because the screen is scrolling down again
 * -- leaving the alternate screen, or a resize pulling content back onto
 * the grid. Returning 0 tells it there is nothing, which it handles.
 */
int pop_line(bssh_emulator_private *self, int cols, VTermScreenCell *cells, bool *continuation) {
	QList<bssh_cell_t> line;
	if (!self->scrollback.pop(line, continuation)) return 0;

	/*
	 * The default colours, as libvterm marks them. A zeroed cell is not
	 * "default": its VTermColor is RGB black, for the text and the
	 * background alike, so every line brought back by making the window
	 * taller came back black on black -- the dark rows the holder saw,
	 * lifted to grey by the contrast boost.
	 */
	VTermColor default_fg;
	VTermColor default_bg;
	vterm_state_get_default_colors(vterm_obtain_state(self->vt), &default_fg, &default_bg);

	for (int col = 0; col < cols; ++col) {
		const bssh_cell_t source = col < line.size() ? line.at(col) : bssh_cell_t();

		/*
		 * Everything the cell was, because it is libvterm's copy that the
		 * mirror is rebuilt from after the resize (copy_rect over the
		 * whole screen): a line handed back as bare characters came back
		 * on screen uncoloured and unstyled -- the holder's colour lost
		 * on lines that had been scrolled out, measured for every SGR in
		 * conformance_test. The colours are rebuilt as the kind they were:
		 * default as libvterm's flagged default, a palette entry by its
		 * index, truecolour by its value.
		 */
		const auto colour = [](const bssh_color_t &from, const VTermColor &fallback) {
			VTermColor to = fallback;
			if (from.kind == bssh_color_t::INDEXED) vterm_color_indexed(&to, from.index);
			else if (from.kind == bssh_color_t::RGB)
				vterm_color_rgb(&to, qRed(from.rgb), qGreen(from.rgb), qBlue(from.rgb));
			return to;
		};

		/*
		 * Past the line's end, and a cell nothing wrote, go back as
		 * libvterm's empty cell rather than a space: its reflow counts a
		 * row's width to the last non-empty cell, so a short line handed
		 * back padded with spaces counted as the full width (UNWRITTEN).
		 * The far half of a wide glyph goes back as libvterm's marker.
		 */
		cells[col] = VTermScreenCell();
		if (col >= line.size() || (source.attrs & bssh_cell_t::UNWRITTEN))
			cells[col].chars[0] = 0;
		else if (source.width == 0 && !bssh_text_size_of(source.ch, nullptr))
			cells[col].chars[0] = static_cast<uint32_t>(-1);
		else {
			char32_t chars[VTERM_MAX_CHARS_PER_CELL];
			const int count = bssh_grapheme_chars(source.ch, chars, VTERM_MAX_CHARS_PER_CELL);
			for (int i = 0; i < count; ++i) cells[col].chars[i] = uint32_t(chars[i]);
		}
		cells[col].width = source.width ? source.width : 1;
		cells[col].fg = colour(source.fg, default_fg);
		cells[col].bg = colour(source.bg, default_bg);
		cells[col].attrs.bold = (source.attrs & bssh_cell_t::BOLD) ? 1 : 0;
		cells[col].attrs.italic = (source.attrs & bssh_cell_t::ITALIC) ? 1 : 0;
		cells[col].attrs.underline = (source.attrs & bssh_cell_t::UNDERLINE)
		                             ? (source.underline() ? source.underline() : 1) : 0;
		cells[col].attrs.conceal = (source.style & bssh_cell_t::CONCEAL) ? 1 : 0;
		cells[col].attrs.prompt = (source.style & bssh_cell_t::PROMPT) ? 1 : 0;
		cells[col].attrs.overline = (source.style & bssh_cell_t::OVERLINE) ? 1 : 0;
		cells[col].ul = colour(source.underline_colour(), default_fg);
		cells[col].attrs.reverse = (source.attrs & bssh_cell_t::INVERSE) ? 1 : 0;
		cells[col].attrs.blink = (source.attrs & bssh_cell_t::BLINK) ? 1 : 0;
		cells[col].attrs.strike = (source.attrs & bssh_cell_t::STRIKE) ? 1 : 0;
		cells[col].attrs.dim = (source.attrs & bssh_cell_t::DIM) ? 1 : 0;
	}

	emit self->owner->scrollback_changed();
	return 1;
}

int on_sb_popline(int cols, VTermScreenCell *cells, void *user) {
	return pop_line(static_cast<bssh_emulator_private *>(user), cols, cells, nullptr);
}

/*
 * The same, and whether the line continues the one above it
 * (vterm-patch/0010): a wrapped line brought back by a resize is marked
 * as one line again, so the next resize rewraps it whole instead of
 * leaving it cut where the narrower window cut it.
 */
int on_sb_popline4(int cols, VTermScreenCell *cells, bool *continuation, void *user) {
	return pop_line(static_cast<bssh_emulator_private *>(user), cols, cells, continuation);
}

int on_bell(void *user) {
	bssh_emulator_private *self = static_cast<bssh_emulator_private *>(user);
	if (!self->replaying()) emit self->owner->bell();
	return 1;
}

void on_output(const char *bytes, size_t len, void *user) {
	bssh_emulator_private *self = static_cast<bssh_emulator_private *>(user);
	if (self->capture) {
		self->capture->append(bytes, static_cast<int>(len));
		return;
	}
	/* A key pressed is never fed, so only an answer is dropped here. */
	if (self->replaying()) return;
	self->pending_output.append(bytes, static_cast<int>(len));
	emit self->owner->output_ready();
}

const VTermStateFallbacks unrecognised_fallbacks = {
	.control = nullptr,
	.csi     = on_unrecognised_csi,
	.osc     = on_osc,
	.dcs     = on_dcs,
	.apc     = on_apc,
	.pm      = nullptr,
	.sos     = nullptr
};

const VTermScreenCallbacks screen_callbacks = {
	.damage      = on_damage,
	.moverect    = on_move_rect,
	.movecursor  = on_move_cursor,
	.settermprop = on_set_term_prop,
	.bell        = on_bell,
	.resize      = nullptr, /* our own resize() drives the mirror */
	.sb_pushline = on_sb_pushline,
	.sb_popline  = on_sb_popline,
	.sb_clear    = on_sb_clear,
	/* Opt-in ABI extension; enabled by the has_pushline4 call at setup. */
	.sb_pushline4 = on_sb_pushline4,
	.sb_popline4 = on_sb_popline4
	/*
	 * Designated initialisers on purpose: libvterm has added callbacks
	 * before (sb_pushline4 is newer than this list), and a positional
	 * initialiser would silently shift every function pointer down one
	 * slot the next time that happens.
	 */
};

} /* namespace */

bssh_cell_t bssh_emulator_private::convert_cell(const VTermScreenCell &source) const {
	bssh_cell_t cell;
	/*
	 * chars[0] only: libvterm hands back the base character plus any
	 * combining marks that follow it. Composing them properly is a
	 * rendering question (sec 9.3 -- they belong in the base cell, not a
	 * new one), and taking just the base is the honest subset until the
	 * glyph pipeline at M9 can draw the rest.
	 */
	/*
	 * A continuation marker is not a character and must never reach a
	 * cell: it is not valid Unicode, so the renderer asks the font
	 * catalog which family covers it and draws the answer. Callers skip
	 * these -- the two that build cells both advance past the far half of
	 * a wide glyph -- but converting one has to fail safe rather than
	 * produce U+FFFFFFFF, because what it costs is a visible box.
	 */
	if (source.chars[0] == static_cast<uint32_t>(-1)) return continuation_of(cell);

	cell.ch = source.chars[0] ? char32_t(source.chars[0]) : U' ';

	/* The marks after it (sec 9.3), named as one with their base. */
	if (source.chars[0] && source.chars[1]) {
		char32_t chars[VTERM_MAX_CHARS_PER_CELL];
		int count = 0;
		while (count < VTERM_MAX_CHARS_PER_CELL && source.chars[count]) {
			chars[count] = char32_t(source.chars[count]);
			++count;
		}
		cell.ch = bssh_grapheme_intern(chars, count);
	}
	cell.width = static_cast<quint8>(source.width);
	/* A cell of a sized block past the ones holding its text is no more a
	 * character than a wide glyph's far half is (term/text_size.h). */
	bssh_text_size_t size;
	if (source.chars[1] && bssh_text_size_of(cell.ch, &size) && size.filler) cell.width = 0;
	cell.attrs = to_bssh_attrs(source.attrs);
	if (!source.chars[0]) cell.attrs |= bssh_cell_t::UNWRITTEN;
	cell.fg = to_bssh_color(source.fg, true);
	cell.bg = to_bssh_color(source.bg, false);
	/* The underline's colour only where there is an underline: libvterm
	 * leaves an erased cell's zeroed, which reads as black. */
	if (source.attrs.underline) {
		cell.style = quint8(qMin<unsigned>(source.attrs.underline, bssh_cell_t::UNDERLINE_DASHED));
		cell.set_underline_colour(to_bssh_color(source.ul, true));
	} else if (source.chars[0] == 0x10EEEE) {
		/* A kitty placeholder's placement id is its underline colour,
		 * underlined or not. */
		cell.set_underline_colour(to_bssh_color(source.ul, true));
	}
	if (source.attrs.conceal) cell.style |= bssh_cell_t::CONCEAL;
	if (source.attrs.prompt) cell.style |= bssh_cell_t::PROMPT;
	if (source.attrs.overline) cell.style |= bssh_cell_t::OVERLINE;
	/* DECDHL top, DECDHL bottom, DECDWL: see bssh_cell_t::LINE_SIZE. */
	if (source.attrs.dhl == 1) cell.style |= bssh_cell_t::LINE_TALL;
	else if (source.attrs.dhl == 2) cell.style |= bssh_cell_t::LINE_SIZE;
	else if (source.attrs.dwl) cell.style |= bssh_cell_t::LINE_WIDE;
	return cell;
}

int bssh_emulator_private::copy_cell(int row, int col) {
	VTermPos pos;
	pos.row = row;
	pos.col = col;

	VTermScreenCell source;
	if (!vterm_screen_get_cell(vts, pos, &source)) return 1;

	const bssh_cell_t cell = convert_cell(source);
	screen.set_cell(row, col, cell);

	/*
	 * The second half of a double-width glyph. libvterm reports width 2
	 * on the first cell and leaves the next one as filler; the renderer
	 * needs it marked so it draws nothing there rather than a stray
	 * space (sec 9.3).
	 */
	if (source.width == 2) {
		screen.set_cell(row, col + 1, continuation_of(cell));
		return 2;
	}

	return 1;
}

void bssh_emulator_private::copy_rect(const VTermRect &rect) {
	/*
	 * Advancing by the glyph's width, rather than one column at a time,
	 * is what keeps a double-width character's continuation cell intact:
	 * libvterm reports the second half as an ordinary width-1 blank, so
	 * copying it would overwrite the width-0 marker the renderer needs
	 * (sec 9.3) and the glyph would end up painted over by a space.
	 *
	 * Starting one column early when the rect begins mid-glyph handles
	 * the other half of the same problem -- a damage rect is free to
	 * start on a continuation column.
	 */
	int start_col = rect.start_col;
	if (start_col > 0 && screen.cell(rect.start_row, start_col).width == 0) --start_col;

	for (int row = rect.start_row; row < rect.end_row; ++row) {
		int col = start_col;
		while (col < rect.end_col) {
			col += copy_cell(row, col);
		}
	}
}

bssh_emulator::bssh_emulator(int cols, int rows, QObject *parent)
    : QObject(parent),
      m_private(new bssh_emulator_private(cols, rows, this)) {
	/* A picture read back from its spill is drawable now (sec 7.1). */
	m_private->images.set_restored_callback([this] { emit images_changed(); });
	m_private->animation_clock.start();

	m_private->vt = vterm_new(qMax(1, rows), qMax(1, cols));
	bssh_extra_cursors_resize(&m_private->extra, qMax(1, rows), qMax(1, cols));
	vterm_set_utf8(m_private->vt, 1);

	m_private->vts = vterm_obtain_screen(m_private->vt);
	vterm_screen_set_callbacks(m_private->vts, &screen_callbacks, m_private);

	/*
	 * Opt in to sb_pushline4, which is the same callback plus whether the
	 * line being pushed CONTINUES the one above it. Without this libvterm
	 * uses the older three-argument form and that bit is simply not
	 * offered -- so a wrapped line reached the scrollback as two lines
	 * with nothing to say they were one, and copying it put a newline in
	 * the middle of a command.
	 */
	vterm_screen_callbacks_has_pushline4(m_private->vts);

	/*
	 * Reflow on resize (project.md sec 9.5c): a narrower terminal rewraps
	 * a line that had wrapped at the edge onto more rows rather than
	 * cutting it at the new width, and a wider one joins the pieces again,
	 * as VTE, kitty, foot, WezTerm and the current Konsole do. It was off
	 * -- libvterm's default -- and the holder asked why a terminal made
	 * smaller loses what was on it. Only soft wraps are joined, so lines a
	 * program ended itself stay apart, and the alternate screen is not
	 * reflowed, so a full-screen program redraws for the new size itself.
	 */
	vterm_screen_enable_reflow(m_private->vts, true);

	/*
	 * And spare libvterm converting the departing row for us: push_top_line
	 * takes it from the mirror, so the cells libvterm built were thrown
	 * away -- 12.6% of plain scrolling at 200x50 (vterm-patch/0007). The
	 * callbacks get NULL for them now, which both already ignore.
	 */
	vterm_screen_callbacks_pushline_without_cells(m_private->vts);

	/*
	 * Damage merged per row rather than per cell (sec 9.5).
	 *
	 * libvterm's default is VTERM_DAMAGE_CELL, which reports every printed
	 * cell as its own rect: 20000 lines of ordinary build output through a
	 * 200x50 grid arrived as 1.19 MILLION damage callbacks, each of them
	 * paying for a copy_rect and a damaged() signal to report one
	 * character. Merging to the row coalesces a printed line into one
	 * rect, which is the granularity the mirror copies at anyway.
	 *
	 * The cost is that damage is no longer delivered synchronously -- a
	 * row is held until something flushes it -- so feed() must flush
	 * (below) or the last line of a write sits invisible until the next
	 * one. libvterm flushes on its own before moverect and erase, which is
	 * what keeps the mirror's rows correct when a scroll moves them.
	 */
	vterm_screen_set_damage_merge(m_private->vts, VTERM_DAMAGE_ROW);

	/*
	 * The alternate screen has to be asked for: libvterm does not
	 * allocate its buffer unless told, and without it DECSET 1049 does
	 * nothing at all. That is not merely a scrollback nicety -- it means
	 * vim and less would redraw over the primary buffer and destroy the
	 * shell output underneath them, with nothing to restore on exit.
	 * Found by a scrollback test noticing an editor's redraws in history.
	 */
	vterm_screen_enable_altscreen(m_private->vts, 1);
	vterm_screen_reset(m_private->vts, 1);

	vterm_screen_set_unrecognised_fallbacks(m_private->vts, &unrecognised_fallbacks, m_private);

	/*
	 * OSC 52 goes through here rather than through the OSC fallback:
	 * libvterm handles that command itself and returns before any
	 * fallback is consulted (sec 7.1).
	 */
	vterm_state_set_selection_callbacks(vterm_obtain_state(m_private->vt),
	                                     &BSSH_SELECTION_CALLBACKS, m_private,
	                                     m_private->selection_storage,
	                                     sizeof(m_private->selection_storage));
	vterm_output_set_callback(m_private->vt, on_output, m_private);
	m_private->constructed = true;
}

bssh_emulator::~bssh_emulator() {
	if (m_private->vt) vterm_free(m_private->vt);
	bssh_extra_cursors_reset(&m_private->extra);
	delete m_private;
}

void bssh_emulator::feed(const QByteArray &bytes) {
	if (bytes.isEmpty()) return;

	/*
	 * A frame waiting for its sound (a=at): everything after it waits
	 * too, in order. Past the bound the hold gives way rather than the
	 * input -- dropping bytes would tear the stream itself.
	 */
	if (m_private->holding || m_private->decoding) {
		m_private->held_input.append(bytes);
		if (m_private->holding && m_private->held_input.size() > BSSH_MEDIA_MAX_HELD_BYTES) m_private->release_hold();
		return;
	}

	QByteArray buffer = m_private->pending_input;
	buffer.append(bytes);
	m_private->pending_input.clear();

	int tail = incomplete_tail_length(buffer);

	/*
	 * A trailing ESC waits for the next read too: it may be the first half
	 * of an ST, and the split below can only see a terminator whose two
	 * bytes arrive together.
	 */
	if (tail == 0 && buffer.endsWith('\x1b')) tail = 1;

	if (tail > 0) {
		m_private->pending_input = buffer.right(tail);
		buffer.chop(tail);
	}

	if (buffer.isEmpty()) return;

	/*
	 * Written in pieces that end at each string terminator -- ST or BEL --
	 * so an image's owed cursor-down goes in the moment the string that
	 * placed it has ended, and not after the whole read.
	 *
	 * After the whole read was too late twice over, measured with five
	 * large kitty images in one `cat`. Text that followed an image in the
	 * same read was printed before the cursor moved, onto the rows the
	 * image covers, and hidden under it. And when the next image's APC
	 * had already begun in that read, the cursor-down's ESC landed inside
	 * it and ended it: the rest of that chunk was lost, the transmission
	 * decoded to nothing, and the image never appeared -- two of five on
	 * an emulator, one of five here.
	 */
	/*
	 * Announced once, at the end: a chunk of output is one repaint, and a
	 * view hears one scroll of every line it moved rather than one per
	 * line (sec 9.5a).
	 */
	m_private->in_feed = true;

	const char *data = buffer.constData();
	const qsizetype size = buffer.size();
	qsizetype at = 0;

	while (at < size) {
		qsizetype end = size;
		for (qsizetype i = at; i < size; ++i) {
			if (data[i] == '\x07' || (data[i] == '\\' && i > 0 && data[i - 1] == '\x1b')) {
				end = i + 1;
				break;
			}
			/* A timed frame's end: the hold must begin exactly there. */
			if (m_private->at_sample >= 0 && data[i] == 'l' && i >= at + 7 &&
			    memcmp(data + i - 7, "\x1b[?2026l", 8) == 0) {
				end = i + 1;
				break;
			}
		}

		vterm_input_write(m_private->vt, data + at, size_t(end - at));
		at = end;

		if (m_private->holding || m_private->decoding) {
			m_private->held_input = buffer.mid(at) + m_private->pending_input;
			m_private->pending_input.clear();
			break;
		}

		if (at < size) m_private->settle_cursor_advance();
	}

	/*
	 * Row-merged damage is owed, not delivered (see the constructor), and
	 * vterm_input_write does not settle it. Flushing here is what makes a
	 * write's last row reach the mirror, and it has to happen BEFORE the
	 * links below: copy_rect rewrites a damaged cell from libvterm's
	 * screen, which knows nothing about links, so a row flushed after the
	 * marking would quietly erase it.
	 */
	vterm_screen_flush_damage(m_private->vts);

	/*
	 * An image placed during that write leaves the cursor sitting on top
	 * of it. Move it down past the image the only way libvterm accepts --
	 * by parsing a cursor-down -- and do it here, after the write, rather
	 * than re-entering the parser from inside its own callback.
	 */
	m_private->apply_pending_links();
	m_private->settle_cursor_advance();

	m_private->in_feed = false;
	const bool owed = m_private->damaged_first <= m_private->damaged_last ||
	                  m_private->scroll_last >= m_private->scroll_first;
	if (owed && !m_private->sync_output) m_private->emit_damage();
}

/*
 * Only ever between pieces that end at a terminator, or at the end of a
 * read -- never inside a string, where its ESC would end the string. An
 * image is placed when its string's terminator is parsed, so an advance
 * is owed only at exactly those points.
 *
 * IND, one per row, not CUD. A cursor-down stops at the bottom margin, so
 * an image placed near the bottom -- which is where output puts every
 * image -- left the cursor inside its own rows, and the text after it was
 * printed there and hidden. Index scrolls at the margin, as a line feed
 * does, and keeps the column as CUD did.
 *
 * Damage and links are settled first, as at the end of a read: the
 * advance may scroll, and a link range is a row number.
 */
void bssh_emulator_private::settle_cursor_advance() {
	if (pending_cursor_advance <= 0) return;

	vterm_screen_flush_damage(vts);
	apply_pending_links();

	const QByteArray advance = QByteArrayLiteral("\x1b" "D").repeated(pending_cursor_advance);
	pending_cursor_advance = 0;
	vterm_input_write(vt, advance.constData(), advance.size());
	vterm_screen_flush_damage(vts);
}

void bssh_emulator::resize(int cols, int rows) {
	cols = qMax(1, cols);
	rows = qMax(1, rows);
	const bool changed = cols != m_private->screen.cols() || rows != m_private->screen.rows();

	/*
	 * Settle what the old geometry owes before the coordinates it was
	 * measured in stop being true (see the constructor).
	 */
	vterm_screen_flush_damage(m_private->vts);

	/*
	 * The history is rewrapped to the new width before libvterm pulls
	 * any of it back, so what comes back fits (project.md sec 9.5c), and
	 * again afterwards for the rows a shrink pushed at the old width.
	 * Without it a narrowed window showed every history line cut at its
	 * edge, and a widened one brought lines back at the width they left.
	 */
	const bool narrower_or_wider = cols != m_private->screen.cols();
	if (narrower_or_wider) m_private->scrollback.rewrap(cols, row_is_continuation(0));

	/*
	 * How far the buffer moves past the screen, measured rather than
	 * derived: a shrink pushes lines into the scrollback exactly as a
	 * scroll does, but libvterm reports that through sb_pushline and
	 * never emits the moverect that on_moverect turns into
	 * images.scrolled(). So the text moved and the images did not --
	 * an image drawn beside output five rows back sat on top of whatever
	 * had taken its place, which is the "terminal has come apart" this
	 * store's scroll handling exists to prevent.
	 *
	 * A grow runs the same arithmetic backwards: libvterm pops lines
	 * back off the scrollback, the count falls, and the images come down
	 * with the text.
	 */
	/*
	 * base() + count(), not count() alone.
	 *
	 * count() SATURATES: push() appends and then evicts from the front
	 * once the ring is at its cap, so a full scrollback answers a
	 * five-line push with the count unchanged and the base up by five.
	 * Measured on a ring of eight: the delta was zero, the images stayed
	 * put, and the text moved out from under them -- the very fault this
	 * shift was added to fix, surviving in the state a long session is
	 * always in.
	 *
	 * The sum is what advances, and it is the same quantity the absolute
	 * line numbering is built from, which is why the invariant the test
	 * asserts is stated in those terms.
	 */
	const qint64 passed_before =
	        m_private->scrollback.base() + m_private->scrollback.count();

	/*
	 * With the cells for every row pushed during it: the mirror is the
	 * old size and is not moved between those pushes (push_top_line).
	 */
	m_private->resizing = true;
	vterm_screen_callbacks_pushline_with_cells(m_private->vts);
	vterm_set_size(m_private->vt, rows, cols);
	/* Lines are counted again after a reflow: the marks would point elsewhere. */
	m_private->command_marks.clear();
	vterm_screen_callbacks_pushline_without_cells(m_private->vts);
	m_private->resizing = false;
	if (narrower_or_wider) m_private->scrollback.rewrap(cols, row_is_continuation(0));
	m_private->screen.resize(cols, rows);
	bssh_extra_cursors_resize(&m_private->extra, rows, cols);

	/*
	 * The cursor again, now the mirror is the new size. libvterm moves it
	 * during vterm_set_size, while the mirror is still the old size, and
	 * set_cursor() clamps to that: grown from 6 rows to 12 with the
	 * prompt at the bottom, the cursor stayed on row 5 while the prompt
	 * was drawn on row 11, and the shell's next erase-below wiped most of
	 * the screen (the holder, 2026-10-29: "almost everything
	 * disappeared").
	 */
	const VTermPos cursor = m_private->cursor_position();
	m_private->screen.set_cursor(cursor.row, cursor.col);

	const qint64 passed_after =
	        m_private->scrollback.base() + m_private->scrollback.count();
	m_private->images.shift_rows(int(passed_after - passed_before));
	m_private->images.forget_beyond(m_private->scrollback.count());

	/*
	 * Re-mirror everything: libvterm reflows on resize (enabled in the
	 * constructor) and does not damage every cell it moved, so copying
	 * only what it reports would leave the tail of a shrunk screen holding
	 * stale text.
	 */
	VTermRect all;
	all.start_row = 0;
	all.end_row = rows;
	all.start_col = 0;
	all.end_col = cols;
	m_private->copy_rect(all);
	m_private->images.trim_to(rows);

	m_private->notify_damaged();
	if (m_private->in_band_resize && changed) m_private->report_size();
}

const bssh_screen &bssh_emulator::screen() const {
	return m_private->screen;
}

void bssh_emulator_private::report_size() {
	reply(QByteArrayLiteral("\x1b[48;") + QByteArray::number(screen.rows()) + ';'
	      + QByteArray::number(screen.cols()) + ';' + QByteArray::number(screen.rows() * cell_height) + ';'
	      + QByteArray::number(screen.cols() * cell_width) + 't');
}

void bssh_emulator_private::reply(const QByteArray &bytes) {
	if (capture) {
		capture->append(bytes);
		return;
	}
	if (replaying()) return;
	pending_output.append(bytes);
	emit owner->output_ready();
}

/*
 * Encodes one key under whichever modern protocol is active, or returns
 * false to let libvterm's legacy encoder handle it.
 *
 * Only the cases legacy cannot express are taken: a plain character with
 * no modifiers still sends itself, because a protocol that re-encodes
 * ordinary typing would break every program that has not opted in. That
 * is the whole design of kitty's "disambiguate" tier.
 */
bool bssh_emulator_private::encode_modern_key(char32_t ch, quint8 modifiers) {
	const bool kitty = kitty_flags() != 0;
	if (!kitty && modify_other_keys < 2) return false;

	/* Nothing to disambiguate without ctrl or alt. */
	const bool interesting = modifiers & (bssh_emulator::MOD_CTRL | bssh_emulator::MOD_ALT);
	if (!interesting) return false;

	/*
	 * Both protocols number modifiers the same way, 1 + the bitmask, but
	 * only kitty's has a Super bit; modifyOtherKeys gets the three.
	 */
	const int encoded_mod = kitty ? 1 + kitty_modifier_bits(modifiers) : 1 + int(modifiers & 0x07);

	if (kitty) {
		reply(QByteArrayLiteral("\x1b[")
		       + QByteArray::number(uint(ch))
		       + QByteArrayLiteral(";")
		       + QByteArray::number(encoded_mod)
		       + QByteArrayLiteral("u"));
		return true;
	}

	reply(QByteArrayLiteral("\x1b[27;")
	       + QByteArray::number(encoded_mod)
	       + QByteArrayLiteral(";")
	       + QByteArray::number(uint(ch))
	       + QByteArrayLiteral("~"));
	return true;
}

void bssh_emulator_private::notify_damaged(int first_row, int last_row) {
	damaged_first = qMin(damaged_first, first_row);
	damaged_last = qMax(damaged_last, last_row);

	if (sync_output) {
		/*
		 * Held, not dropped: the repaint happens when the remote says
		 * the frame is complete. One flag rather than a queue -- what is
		 * owed is "repaint", and owing it twice is the same as owing it
		 * once.
		 */
		sync_damage_pending = true;
		return;
	}

	if (!in_feed) emit_damage();
}

/*
 * The colours and cursors a program has set, as the sequences that set them,
 * for a terminal moved to another process; and taken back in there. Read
 * here and not fed to libvterm, whose parser may stand part-way through a
 * sequence of the program's.
 */
void bssh_emulator_private::say_extras(QByteArray &out) const {
	bssh_program_colours_say(&colours, gather, &out);
	bssh_extra_cursors_say(&extra, gather, &out);
}

void bssh_emulator_private::take_extras(const QByteArray &said) {
	bssh_program_colours_reset(&colours);
	bssh_extra_cursors_reset(&extra);
	bssh_extra_cursors_resize(&extra, screen.rows(), screen.cols());
	if (said.isEmpty() || said.size() > 4 * 1024 * 1024) return;
	static const VTermStateFallbacks reading = [] {
		VTermStateFallbacks made = {};
		made.csi = on_unrecognised_csi;
		made.osc = on_osc;
		return made;
	}();
	VTerm *reader = vterm_new(qMax(1, screen.rows()), qMax(1, screen.cols()));
	if (!reader) return;
	vterm_set_utf8(reader, 1);
	vterm_state_set_unrecognised_fallbacks(vterm_obtain_state(reader), &reading, this);
	vterm_input_write(reader, said.constData(), size_t(said.size()));
	vterm_free(reader);
}

/* Every row: a default colour or a palette's may be in any cell. */
void bssh_emulator_private::colours_set() {
	emit owner->program_colours_changed();
	notify_damaged();
}

void bssh_emulator_private::extra_changed(bool changed) {
	if (changed) notify_damaged();
}

void bssh_emulator_private::note_scroll(int first, int last, int delta) {
	/* The extra cursors stay where they are as the text goes, so the rows
	 * cannot be moved as pixels while there are any. */
	if (extra.count > 0) {
		notify_damaged(first, last);
		return;
	}
	/* A scroll of other rows than the one pending: the pending one is
	 * repainted as damage instead, and this one is pending. */
	if (scroll_last >= scroll_first && (first != scroll_first || last != scroll_last)) {
		damaged_first = qMin(damaged_first, scroll_first);
		damaged_last = qMax(damaged_last, scroll_last);
		scroll_first = 0;
		scroll_last = -1;
		scroll_delta = 0;
	}

	/*
	 * Everything in these rows is to be repainted already -- a scroll
	 * further than they are tall, earlier in the same read -- so there is
	 * nothing left worth moving: the damage stands, and the scroll is not
	 * recorded, or the view would move pixels it then paints over.
	 */
	if (scroll_last < scroll_first && damaged_first <= first && damaged_last >= last) {
		if (!in_feed) emit_damage();
		return;
	}

	/*
	 * Damage gathered before this scroll moves with it, so that what is
	 * announced is all in the coordinates after every scroll: the view
	 * moves its pixels first and then repaints these rows. The part inside
	 * the scrolled rows shifts, clipped to them -- a row moved out of them
	 * has nothing left to repaint -- and the part outside stays. A range
	 * is kept, so the two are joined; repainting a row too many is safe.
	 */
	if (damaged_first <= damaged_last) {
		int lo = INT_MAX;
		int hi = -1;
		if (damaged_first < first) {
			lo = damaged_first;
			hi = qMin(damaged_last, first - 1);
		}
		if (damaged_last > last) {
			lo = qMin(lo, last + 1);
			hi = qMax(hi, damaged_last);
		}
		const int in_first = qMax(damaged_first, first) + delta;
		const int in_last = qMin(damaged_last, last) + delta;
		if (qMax(damaged_first, first) <= qMin(damaged_last, last) &&
		    qMax(in_first, first) <= qMin(in_last, last)) {
			lo = qMin(lo, qMax(in_first, first));
			hi = qMax(hi, qMin(in_last, last));
		}
		damaged_first = lo;
		damaged_last = hi;
	}

	scroll_first = first;
	scroll_last = last;
	scroll_delta += delta;

	/* Moved further than the rows are tall: nothing of the old pixels is
	 * left in them, so it is all repainted rather than moved. */
	if (qAbs(scroll_delta) > last - first) {
		damaged_first = qMin(damaged_first, first);
		damaged_last = qMax(damaged_last, last);
		scroll_first = 0;
		scroll_last = -1;
		scroll_delta = 0;
	}

	if (!in_feed) emit_damage();
}

void bssh_emulator_private::emit_damage() {
	if (scroll_last >= scroll_first && scroll_delta != 0)
		emit owner->rows_scrolled(scroll_first, scroll_last, scroll_delta);
	scroll_first = 0;
	scroll_last = -1;
	scroll_delta = 0;

	const int first = damaged_first;
	const int last = damaged_last;
	damaged_first = INT_MAX;
	damaged_last = -1;

	if (first <= last) emit owner->rows_damaged(first, last);
	emit owner->damaged();
}

/*
 * "media;<key=value,...>[;<payload>]". Stream numbers are 1 to 255, the
 * byte the socket's header gives them.
 */
void bssh_emulator_private::media_command() {
	const QByteArray body = apc_buffer.mid(6);
	const int semicolon = body.indexOf(';');
	const QByteArray control_text = semicolon >= 0 ? body.left(semicolon) : body;
	QHash<QByteArray, QByteArray> c;
	for (const QByteArray &pair : control_text.split(',')) {
		const int equals = pair.indexOf('=');
		if (equals > 0) c.insert(pair.left(equals), pair.mid(equals + 1));
	}
	const QByteArray action = c.value("a");
	const int stream = c.value("s").toInt();

	if (action == "q") {
		if (!media_answer.isEmpty())
			reply(QByteArrayLiteral("\x1b_media;a=q;") + media_answer + QByteArrayLiteral("\x1b\\"));
		return;
	}
	if (stream < 1 || stream > 255) return;

	/*
	 * A replay -- a kept shell's history sent again -- is the screen as
	 * it was, not the sound: playing it again would be a second
	 * performance nobody asked for.
	 */
	if (replaying()) return;

	if (action == "open") {
		const QByteArray format = c.value("fmt", "s16le");
		if (format != "s16le") return;
		emit owner->media_stream_opened(stream, c.value("rate").toInt(), c.value("ch", "2").toInt());
	} else if (action == "pcm") {
		if (semicolon < 0) return;
		const QByteArray pcm = QByteArray::fromBase64(body.mid(semicolon + 1));
		if (!pcm.isEmpty()) emit owner->media_pcm(stream, pcm);
	} else if (action == "close") {
		emit owner->media_stream_closed(stream);
	} else if (action == "at") {
		bool numeric = false;
		const qint64 sample = c.value("t").toLongLong(&numeric);
		if (!numeric || sample < 0) return;
		at_stream = stream;
		at_sample = sample;
	}
}

/*
 * ?2026l: the frame is complete. One that named a time (a=at) is held
 * until its sound is heard; late, unknown, or further off than the bound,
 * it is shown at once -- a picture shown early is a smaller fault than a
 * screen frozen on a clock that is not coming.
 */
void bssh_emulator_private::finish_frame() {
	const qint64 sample = at_sample;
	const int stream = at_stream;
	at_sample = -1;

	if (sample >= 0 && media_wait && sync_output && !replaying()) {
		const qint64 wait = media_wait(stream, sample);
		if (wait <= 0 || wait > BSSH_MEDIA_MAX_HOLD_MS) {
			qCDebug(bssh_media_hold_log).noquote()
			        << QCoreApplication::translate("bssh_emulator",
			                   "frame for stream %1 at sample %2 shown at once: %3")
			                   .arg(stream).arg(sample)
			                   .arg(wait == 0 ? QCoreApplication::translate("bssh_emulator", "already heard")
			                        : wait < 0 ? QCoreApplication::translate("bssh_emulator", "the stream is not playing there")
			                                   : QCoreApplication::translate("bssh_emulator", "%1 ms off, past the %2 ms bound")
			                                             .arg(wait).arg(BSSH_MEDIA_MAX_HOLD_MS));
		}
		if (wait > 0 && wait <= BSSH_MEDIA_MAX_HOLD_MS) {
			qCDebug(bssh_media_hold_log).noquote()
			        << QCoreApplication::translate("bssh_emulator", "frame held %1 ms for stream %2 to reach sample %3")
			                   .arg(wait).arg(stream).arg(sample);
			holding = true;
			hold_stream = stream;
			hold_sample = sample;
			hold_clock.start();
			if (!hold_timer) {
				hold_timer = new QTimer(owner);
				hold_timer->setSingleShot(true);
				QObject::connect(hold_timer, &QTimer::timeout, owner, [this] { release_hold(); });
			}
			hold_timer->start(int(wait));
			return;
		}
	}
	end_sync();
}

void bssh_emulator_private::release_hold() {
	if (!holding) return;

	/* A clock that moved slower than promised: wait the rest, in bound. */
	const qint64 left = media_wait ? media_wait(hold_stream, hold_sample) : 0;
	const qint64 spent = hold_clock.elapsed();
	if (left > 0 && spent + left <= BSSH_MEDIA_MAX_HOLD_MS &&
	    held_input.size() <= BSSH_MEDIA_MAX_HELD_BYTES) {
		hold_timer->start(int(left));
		return;
	}

	if (left > 0) {
		qCInfo(bssh_media_hold_log).noquote()
		        << QCoreApplication::translate("bssh_emulator",
		                   "frame let go %1 ms early: held %2 ms of %3, %4 bytes of input waiting")
		                   .arg(left).arg(spent).arg(BSSH_MEDIA_MAX_HOLD_MS).arg(held_input.size());
	}
	holding = false;
	if (hold_timer) hold_timer->stop();
	end_sync();
	feed_held();
}

/* What waited behind a hold, fed once nothing holds it any more. */
void bssh_emulator_private::feed_held() {
	if (holding || decoding) return;
	const QByteArray held = held_input;
	held_input.clear();
	if (!held.isEmpty()) owner->feed(held);
}

void bssh_emulator_private::decode_elsewhere(const bssh_graphics_result_t &result) {
	decoding = true;
	const quint64 generation = ++decode_generation;
	const QPointer<bssh_emulator> alive(owner);
	const QByteArray data = result.data;
	const QMap<QString, QString> controls = result.controls;
	qCDebug(bssh_media_hold_log).noquote()
	        << QCoreApplication::translate("bssh_emulator", "picture of %1 bytes of base64 decoded off the drawing thread")
	                   .arg(data.size());
	bssh_emulator_private *self = this;
	const bool allow_media = local_media;
	QThreadPool::globalInstance()->start([alive, self, generation, data, controls, allow_media] {
		const QImage image = bssh_decode_kitty_image(data, controls, allow_media);
		/* Back on the emulator's thread, and only if it is still there:
		 * its private part lives exactly as long as it does. */
		QMetaObject::invokeMethod(QCoreApplication::instance(), [alive, self, generation, image, controls] {
			if (alive) self->decoded(generation, image, controls);
		}, Qt::QueuedConnection);
	});
}

void bssh_emulator_private::decoded(quint64 generation, const QImage &image, const QMap<QString, QString> &controls) {
	if (generation != decode_generation || !decoding) return;
	decoding = false;

	/* Applied as the parser would have, at the point it stood. */
	in_feed = true;
	apply_graphics(bssh_kitty_decoded(image, true, controls, cell_width, cell_height));
	in_feed = false;
	settle_cursor_advance();
	vterm_screen_flush_damage(vts);
	const bool owed = damaged_first <= damaged_last || scroll_last >= scroll_first;
	if (owed && !sync_output) emit_damage();
	feed_held();
}

void bssh_emulator_private::begin_sync() {
	sync_output = true;

	/*
	 * A program that sets 2026 and then dies, or a connection that drops
	 * mid-frame, would otherwise freeze the display permanently. Every
	 * terminal that implements this carries a timeout for exactly that;
	 * ours releases the hold after 150ms, which is far longer than a
	 * frame and far shorter than a user noticing a stuck screen.
	 */
	if (!sync_timeout) {
		sync_timeout = new QTimer(owner);
		sync_timeout->setSingleShot(true);
		sync_timeout->setInterval(150);
		QObject::connect(sync_timeout, &QTimer::timeout, owner, [this] {
			/* A frame waiting for its sound has a bound of its own. */
			if (!holding) end_sync();
		});
	}
	sync_timeout->start();
}

void bssh_emulator_private::end_sync() {
	if (!sync_output) return;

	sync_output = false;
	if (sync_timeout) sync_timeout->stop();

	if (sync_damage_pending) {
		sync_damage_pending = false;
		emit_damage();
	}
	if (sync_images_pending) {
		sync_images_pending = false;
		emit owner->images_changed();
	}
}

/*
 * Pictures wait for the frame as text does. The view repaints from the
 * live screen and the live store, so a picture announced mid-frame drew
 * that frame half-done: qtty's raster example clears its pictures and
 * places the next inside one ?2026 bracket, and a repaint between the two
 * showed nothing at all -- a flicker per frame on a slow link, where the
 * bracket spans several reads.
 */
void bssh_emulator_private::announce_images() {
	if (sync_output) {
		sync_images_pending = true;
		return;
	}
	emit owner->images_changed();
}

void bssh_emulator_private::apply_pending_links() {
	if (pending_links.isEmpty()) return;

	for (const link_range_t &range : pending_links) {
		for (int col = range.from; col <= range.to; ++col) {
			bssh_cell_t cell = screen.cell(range.row, col);
			cell.link = range.id;
			screen.set_cell(range.row, col, cell);
		}
	}

	pending_links.clear();
	notify_damaged();
}

VTermPos bssh_emulator_private::cursor_position() const {
	VTermPos pos;
	pos.row = 0;
	pos.col = 0;

	if (vt) vterm_state_get_cursorpos(vterm_obtain_state(vt), &pos);
	return pos;
}

void bssh_emulator_private::begin_link(const QString &uri) {
	/*
	 * BOUNDED BY LENGTH as well as by count, and the two are different
	 * bounds. The wrap below caps how MANY links are held; it says
	 * nothing about how big one is, and `links` is never cleared -- so a
	 * host sending 65535 distinct URIs of a megabyte each had this map
	 * holding gigabytes while the comment beneath said the allocation was
	 * bounded. The OSC payload cap is the only thing that was limiting
	 * one of them, and 65535 times that is not a limit.
	 *
	 * Dropped rather than shortened, and dropped BEFORE an id is spent,
	 * so the cells carry no link and a Ctrl+click finds nothing. See
	 * BSSH_MAX_LINK_CHARS.
	 *
	 * Any link already open is CLOSED on the way out rather than left
	 * standing. Returning with open_link_id untouched would attribute
	 * everything printed afterwards to the PREVIOUS URI -- a refusal
	 * turned into a wrong destination, which is the one outcome dropping
	 * the URI whole exists to avoid.
	 */
	if (uri.size() > BSSH_MAX_LINK_CHARS) {
		end_link();
		return;
	}

	/*
	 * Ids wrap rather than grow without bound: a session left running on
	 * output full of links would otherwise allocate for ever. Wrapping
	 * can only ever mislabel a link that has already scrolled out of the
	 * bounded scrollback.
	 */
	if (++next_link_id == 0) next_link_id = 1;

	/*
	 * And the total, which the wrap does NOT bound: 65535 ids times one
	 * capped uri is about half a gigabyte, kept for the life of the
	 * session because nothing here ever dropped a link.
	 *
	 * Emptied wholesale rather than evicted one at a time. A QHash has no
	 * order to evict by, and the comment above already accepts what
	 * clearing costs -- an id that has wrapped "can only ever mislabel a
	 * link that has already scrolled out of the bounded scrollback", so a
	 * link this far back is unreliable either way. What it buys is that
	 * the ceiling is a number this program chose.
	 */
	link_bytes += qint64(uri.size()) * 2;
	if (link_bytes > BSSH_MAX_LINK_BYTES) {
		links.clear();
		link_bytes = qint64(uri.size()) * 2;
	}

	open_link_id = next_link_id;
	links.insert(open_link_id, uri);

	/*
	 * libvterm's own cursor, not the mirror's. Damage and cursor
	 * callbacks are flushed in batches, so at the moment an OSC is
	 * parsed the mirror can still be showing where the cursor WAS -- and
	 * a link anchored there covers the wrong cells, or none at all,
	 * which is exactly how the first version of this failed.
	 */
	VTermPos pos = cursor_position();
	link_start_row = pos.row;
	link_start_col = pos.col;
}

void bssh_emulator_private::end_link() {
	if (open_link_id == 0) return;

	/*
	 * The link covers everything printed since it opened, which may have
	 * wrapped across rows -- so this walks cells rather than a single
	 * span, and stops at the current cursor.
	 */
	const VTermPos pos = cursor_position();
	const int end_row = pos.row;
	const int end_col = pos.col;

	for (int row = link_start_row; row <= end_row && row < screen.rows(); ++row) {
		const int from = row == link_start_row ? link_start_col : 0;
		const int to = row == end_row ? end_col - 1 : screen.cols() - 1;

		/*
		 * Queued, not applied. libvterm flushes damage in a batch at the
		 * end of the write, and copy_rect rewrites every damaged cell
		 * from libvterm's own screen -- which knows nothing about links,
		 * so marking cells now means marking cells that are about to be
		 * overwritten. That is exactly how the first version of this
		 * silently did nothing.
		 *
		 * Applying afterwards is also self-correcting: if the remote
		 * later redraws those cells, the damage copy clears the link,
		 * which is right, because the text it decorated is gone.
		 */
		link_range_t range;
		range.row = row;
		range.from = from;
		range.to = qMin(to, screen.cols() - 1);
		range.id = open_link_id;
		if (range.to >= range.from) pending_links.append(range);
	}

	open_link_id = 0;
}

void bssh_emulator_private::place_image(bssh_image_placement_t placement, bool move_cursor) {
	/*
	 * Placed at the cursor, which is where every one of the three
	 * protocols puts an image, and the cursor then advances past it
	 * the way a wide glyph advances past its cells -- unless kitty's C=1
	 * asked it to stay, which a program drawing a whole screen of
	 * pictures does so that nothing scrolls under them.
	 */
	placement.row = screen.cursor_row();
	placement.col = screen.cursor_col();
	images.place(placement);
	if (move_cursor) pending_cursor_advance = qMax(pending_cursor_advance, placement.rows);

	announce_images();
	notify_damaged();
}

/*
 * kitty's answer to a transmission or a placement: only where the client
 * gave an id to answer to, and not where q= asked for quiet -- q=1 keeps
 * the errors, q=2 drops them too. The OK is what a sender paces itself
 * by (doc/terminal-standards.md, "Pace by the answers").
 */
void bssh_emulator_private::kitty_answer(const bssh_graphics_result_t &result,
                                         const QByteArray &error) {
	if (result.id <= 0) return;
	if (error.isEmpty() ? result.quiet >= 1 : result.quiet >= 2) return;

	QByteArray answer = QByteArrayLiteral("\x1b_Gi=") + QByteArray::number(result.id);
	const int placement_id = result.controls.value(QStringLiteral("p")).toInt();
	if (placement_id > 0) answer += ",p=" + QByteArray::number(placement_id);
	/*
	 * kitty names the frame in its answer to a=f and a=a, OK or not, and a
	 * program that asked for an edit of frame 1 reads `i=N,r=1;OK` as the
	 * yes: qtty sends no frame edits where the r= is missing.
	 */
	const int frame = result.controls.value(QStringLiteral("r")).toInt();
	if (frame > 0 && (result.action == bssh_graphics_result_t::FRAME
	                  || result.action == bssh_graphics_result_t::ANIMATE))
		answer += ",r=" + QByteArray::number(frame);
	reply(answer + ';' + (error.isEmpty() ? QByteArrayLiteral("OK") : error)
	      + QByteArrayLiteral("\x1b\\"));
}

/*
 * New data under an id kitty already has: "the existing image and all its
 * placements must be deleted" (the protocol's own note). The new data is
 * shown only where it is placed again -- by a=T at once, by a=p later.
 */
void bssh_emulator_private::retransmit(int id, const QImage &image) {
	if (images.remove_matching([id](const bssh_image_placement_t &p) { return p.id == id; }) > 0)
		announce_images();
	for (auto it = kitty_virtual.begin(); it != kitty_virtual.end();) {
		if (it.key().first == id) it = kitty_virtual.erase(it);
		else ++it;
	}
	kitty_kept.keep(id, image);
}

/*
 * kitty's animation frames (a=f, a=a, a=c), which are also how a program
 * changes part of a picture without sending it again: a=f,r=1 writes a
 * rectangle into the frame shown, and inside a ?2026 bracket nothing of
 * it is seen until the bracket closes (doc/terminal-standards.md, "Send
 * only what changed").
 */
namespace {

QImage paintable(const QImage &image) {
	return image.format() == QImage::Format_ARGB32_Premultiplied
	               ? image
	               : image.convertToFormat(QImage::Format_ARGB32_Premultiplied);
}

/* Y=: 0xRRGGBBAA, as kitty writes a colour. */
QColor kitty_colour(quint32 rgba) {
	return QColor(int(rgba >> 24), int((rgba >> 16) & 0xff), int((rgba >> 8) & 0xff), int(rgba & 0xff));
}

void paint_onto(QImage &canvas, const QImage &source, const QPoint &at, const QRect &from,
                bool overwrite) {
	QPainter painter(&canvas);
	painter.setCompositionMode(overwrite ? QPainter::CompositionMode_Source
	                                     : QPainter::CompositionMode_SourceOver);
	painter.drawImage(at, source, from);
}

} /* namespace */

void bssh_emulator_private::show_kitty_frame(int id) {
	const QImage frame = kitty_kept.find(id);
	if (frame.isNull()) return;
	const int changed = images.reimage(id, [&frame](const bssh_image_placement_t &p) {
		if (p.source.isNull() || p.source == frame.rect()) return frame;
		return frame.copy(p.source.intersected(frame.rect()));
	});
	if (changed > 0) {
		announce_images();
		notify_damaged();
	}
}

void bssh_emulator_private::kitty_frame(const bssh_graphics_result_t &result) {
	const QMap<QString, QString> &c = result.controls;
	bssh_kitty_animation_t *animation = kitty_kept.animation(result.id);
	if (!animation) {
		kitty_answer(result, QByteArrayLiteral("ENOENT:no image with that id"));
		return;
	}

	const int edit = c.value(QStringLiteral("r")).toInt();
	const int base = c.value(QStringLiteral("c")).toInt();
	if (edit > animation->frames.size() || base > animation->frames.size() || edit < 0 || base < 0) {
		kitty_answer(result, QByteArrayLiteral("ENOENT:no such frame"));
		return;
	}
	if (edit == 0 && animation->frames.size() >= BSSH_MAX_KITTY_FRAMES) {
		kitty_answer(result, QByteArrayLiteral("ENOSPC:too many frames"));
		return;
	}

	const QSize size = animation->frames.first().size();
	QImage canvas;
	if (edit > 0) {
		canvas = paintable(animation->frames.at(edit - 1));
	} else if (base > 0) {
		canvas = paintable(animation->frames.at(base - 1));
	} else {
		canvas = QImage(size, QImage::Format_ARGB32_Premultiplied);
		canvas.fill(kitty_colour(c.value(QStringLiteral("Y")).toUInt()));
	}
	if (canvas.isNull()) {
		kitty_answer(result, QByteArrayLiteral("ENOSPC:no memory for the frame"));
		return;
	}

	if (!result.kept.isNull()) {
		const QPoint at(c.value(QStringLiteral("x")).toInt(), c.value(QStringLiteral("y")).toInt());
		paint_onto(canvas, result.kept, at, result.kept.rect(),
		           c.value(QStringLiteral("X")) == QStringLiteral("1"));
	}

	if (edit == 0 && !kitty_kept.make_room(result.id, canvas.sizeInBytes())) {
		kitty_answer(result, QByteArrayLiteral("ENOSPC:no room for another frame"));
		return;
	}
	/* make_room may have dropped other images, never this one. */
	animation = kitty_kept.animation(result.id);

	const int gap = c.value(QStringLiteral("z")).toInt();
	if (edit > 0) {
		animation->frames[edit - 1] = canvas;
		if (gap != 0) animation->gaps[edit - 1] = gap;
		if (edit - 1 == animation->current) show_kitty_frame(result.id);
	} else {
		animation->frames.append(canvas);
		animation->gaps.append(gap != 0 ? gap : BSSH_KITTY_DEFAULT_GAP_MS);
		/* A loading animation waiting at its last frame goes on. */
		if (animation->state == 2 && animation->next_at < 0) {
			animation->next_at = animation_clock.elapsed();
			schedule_animation();
		}
	}
	kitty_answer(result, QByteArray());
}

void bssh_emulator_private::kitty_animate(const bssh_graphics_result_t &result) {
	const QMap<QString, QString> &c = result.controls;
	bssh_kitty_animation_t *animation = kitty_kept.animation(result.id);
	if (!animation) {
		if (result.quiet < 2) kitty_answer(result, QByteArrayLiteral("ENOENT:no image with that id"));
		return;
	}

	const int frame = c.value(QStringLiteral("r")).toInt();
	const int gap = c.value(QStringLiteral("z")).toInt();
	if (frame > 0 && frame <= animation->gaps.size() && gap != 0) animation->gaps[frame - 1] = gap;

	const int loops = c.value(QStringLiteral("v")).toInt();
	if (loops > 0) {
		animation->loops = loops;
		animation->loops_done = 0;
	}

	const int show = c.value(QStringLiteral("c")).toInt();
	if (show > 0 && show <= animation->frames.size() && show - 1 != animation->current) {
		animation->current = show - 1;
		show_kitty_frame(result.id);
	}

	const int state = c.value(QStringLiteral("s")).toInt();
	if (state >= 1 && state <= 3) {
		animation->state = state;
		if (state == 1) {
			animation->loops_done = 0;
			animation->next_at = -1;
		} else if (animation->next_at < 0) {
			animation->next_at = animation_clock.elapsed() + qMax(0, animation->gaps.value(animation->current));
		}
	}
	schedule_animation();
}

void bssh_emulator_private::kitty_compose(const bssh_graphics_result_t &result) {
	const QMap<QString, QString> &c = result.controls;
	bssh_kitty_animation_t *animation = kitty_kept.animation(result.id);
	if (!animation) {
		kitty_answer(result, QByteArrayLiteral("ENOENT:no image with that id"));
		return;
	}
	const int from = c.value(QStringLiteral("r")).toInt();
	const int to = c.value(QStringLiteral("c")).toInt();
	if (from < 1 || to < 1 || from > animation->frames.size() || to > animation->frames.size()) {
		kitty_answer(result, QByteArrayLiteral("ENOENT:no such frame"));
		return;
	}

	const QRect whole = animation->frames.first().rect();
	const int w = c.value(QStringLiteral("w")).toInt();
	const int h = c.value(QStringLiteral("h")).toInt();
	const QRect source(c.value(QStringLiteral("X")).toInt(), c.value(QStringLiteral("Y")).toInt(),
	                   w > 0 ? w : whole.width(), h > 0 ? h : whole.height());
	const QRect target(QPoint(c.value(QStringLiteral("x")).toInt(), c.value(QStringLiteral("y")).toInt()),
	                   source.size());
	if (!whole.contains(source) || !whole.contains(target) ||
	    (from == to && source.intersects(target))) {
		kitty_answer(result, QByteArrayLiteral("EINVAL:that rectangle does not fit"));
		return;
	}

	QImage canvas = paintable(animation->frames.at(to - 1));
	paint_onto(canvas, animation->frames.at(from - 1), target.topLeft(), source,
	           c.value(QStringLiteral("C")) == QStringLiteral("1"));
	animation->frames[to - 1] = canvas;
	if (to - 1 == animation->current) show_kitty_frame(result.id);
}

/*
 * One timer for every playing animation, set for the soonest frame due.
 * Not below 10 ms: a run of gapless or zero-gap frames would otherwise
 * spin the thread that draws everything else.
 */
void bssh_emulator_private::schedule_animation() {
	qint64 soonest = -1;
	for (int id : kitty_kept.ids()) {
		const bssh_kitty_animation_t *animation = kitty_kept.animation(id);
		if (!animation || animation->state < 2 || animation->next_at < 0 ||
		    animation->frames.size() < 2)
			continue;
		if (soonest < 0 || animation->next_at < soonest) soonest = animation->next_at;
	}
	if (soonest < 0) {
		if (animation_timer) animation_timer->stop();
		return;
	}
	if (!animation_timer) {
		animation_timer = new QTimer(owner);
		animation_timer->setSingleShot(true);
		QObject::connect(animation_timer, &QTimer::timeout, owner, [this] { step_animations(); });
	}
	animation_timer->start(int(qBound(qint64(10), soonest - animation_clock.elapsed(), qint64(60000))));
}

void bssh_emulator_private::step_animations() {
	const qint64 now = animation_clock.elapsed();
	for (int id : kitty_kept.ids()) {
		bssh_kitty_animation_t *animation = kitty_kept.animation(id);
		if (!animation || animation->state < 2 || animation->next_at < 0 || animation->next_at > now ||
		    animation->frames.size() < 2)
			continue;

		int next = animation->current + 1;
		if (next >= animation->frames.size()) {
			if (animation->state == 2) {
				/* Loading: wait at the last frame for the next to arrive. */
				animation->next_at = -1;
				continue;
			}
			if (animation->loops > 1 && ++animation->loops_done >= animation->loops - 1) {
				animation->state = 1;
				animation->next_at = -1;
				continue;
			}
			next = 0;
		}
		animation->current = next;
		animation->next_at = now + qMax(0, animation->gaps.value(next));
		show_kitty_frame(id);
	}
	schedule_animation();
}

void bssh_emulator_private::apply_graphics(const bssh_graphics_result_t &result) {
	switch (result.action) {
	case bssh_graphics_result_t::PLACE:
		if (result.id > 0 && !result.kept.isNull()) retransmit(result.id, result.kept);
		if (result.controls.value(QStringLiteral("U")) == QStringLiteral("1")) {
			if (result.id > 0) place_virtual(result.id, result.kept, result.controls);
			kitty_answer(result, QByteArray());
			break;
		}
		place_image(result.placement, result.move_cursor);
		kitty_answer(result, QByteArray());
		break;
	case bssh_graphics_result_t::TRANSMIT:
		if (result.id > 0) retransmit(result.id, result.kept);
		kitty_answer(result, QByteArray());
		break;
	case bssh_graphics_result_t::PLACE_STORED: {
		const QImage kept = kitty_kept.find(result.id);
		if (kept.isNull()) {
			kitty_answer(result, QByteArrayLiteral("ENOENT:no image with that id"));
			break;
		}
		if (result.controls.value(QStringLiteral("U")) == QStringLiteral("1")) {
			place_virtual(result.id, kept, result.controls);
			kitty_answer(result, QByteArray());
			break;
		}
		const bssh_image_placement_t placement =
		        bssh_kitty_placement(kept, result.controls, cell_width, cell_height);
		if (placement.image.isNull()) {
			kitty_answer(result, QByteArrayLiteral("EINVAL:that part of the image is empty"));
			break;
		}
		place_image(placement, result.move_cursor);
		kitty_answer(result, QByteArray());
		break;
	}
	case bssh_graphics_result_t::DELETE_IMAGES:
		delete_kitty_images(result);
		break;
	case bssh_graphics_result_t::FRAME:
		kitty_frame(result);
		break;
	case bssh_graphics_result_t::ANIMATE:
		kitty_animate(result);
		break;
	case bssh_graphics_result_t::COMPOSE:
		kitty_compose(result);
		break;
	case bssh_graphics_result_t::DECODE:
		decode_elsewhere(result);
		break;
	case bssh_graphics_result_t::ACKNOWLEDGE:
		/*
		 * kitty's "can you hear me": the answer is the whole point of
		 * the query, and it is the ONLY way a client can learn this
		 * protocol is available -- there is no terminfo capability for
		 * it and no DA parameter.
		 *
		 * The id is echoed so a client with more than one question in
		 * flight can match the answer, exactly as DECRPM echoes its
		 * mode. "OK" is kitty's own success word; a terminal that
		 * cannot honour the request answers an error code instead, and
		 * this one can, because the query is answered from the same
		 * parser that does the transmitting.
		 */
		if (result.error.isEmpty() ? result.quiet >= 1 : result.quiet >= 2) break;
		reply(QByteArrayLiteral("\x1b_Gi=") + QByteArray::number(result.id) + ';'
		  + (result.error.isEmpty() ? QByteArrayLiteral("OK") : result.error) + QByteArrayLiteral("\x1b\\"));
		break;
	case bssh_graphics_result_t::CONTINUE:
	case bssh_graphics_result_t::NOTHING:
		break;
	}
}

/*
 * kitty's a=d, by its d= selector (lower case removes placements, upper
 * case frees the image data with them). With no d= it means a -- every
 * placement on the screen -- except that an i= alone means that image,
 * which is what this did before it knew the selectors and what every
 * client sending a=d,i=N means.
 *
 * d=a removes only what is ON the screen, as kitty does: a picture in the
 * scrollback stays with its text. Lower case keeps the data, so the
 * a=d,d=a / a=p pair qtty sends for an unchanged frame shows it again.
 */
void bssh_emulator_private::delete_kitty_images(const bssh_graphics_result_t &result) {
	const QMap<QString, QString> &c = result.controls;
	QString what = c.value(QStringLiteral("d"));
	if (what.isEmpty()) what = result.id > 0 ? QStringLiteral("i") : QStringLiteral("a");
	const QChar selector = what.at(0).toLower();
	const bool free_data = what.at(0).isUpper();

	const int id = result.id;
	const int placement_id = c.value(QStringLiteral("p")).toInt();
	const int x = c.value(QStringLiteral("x")).toInt();
	const int y = c.value(QStringLiteral("y")).toInt();
	const int z = c.value(QStringLiteral("z")).toInt();
	const int rows = screen.rows();
	const int cursor_row = screen.cursor_row();
	const int cursor_col = screen.cursor_col();

	auto covers = [](const bssh_image_placement_t &p, int row, int col) {
		return row >= p.row && row < p.row + p.rows && col >= p.col && col < p.col + p.cols;
	};

	std::function<bool(const bssh_image_placement_t &)> match;
	switch (selector.unicode()) {
	case 'a':
		match = [rows](const bssh_image_placement_t &p) {
			return p.id >= 0 && p.row + p.rows > 0 && p.row < rows;
		};
		break;
	case 'i':
		if (id <= 0) return;
		match = [id, placement_id](const bssh_image_placement_t &p) {
			return p.id == id && (placement_id == 0 || p.placement_id == placement_id);
		};
		break;
	case 'p':
	case 'q':
		match = [&covers, x, y, z, selector](const bssh_image_placement_t &p) {
			return covers(p, y - 1, x - 1) && (selector != 'q' || p.z == z);
		};
		break;
	case 'c':
		match = [&covers, cursor_row, cursor_col](const bssh_image_placement_t &p) {
			return covers(p, cursor_row, cursor_col);
		};
		break;
	case 'x':
		match = [x](const bssh_image_placement_t &p) {
			return x - 1 >= p.col && x - 1 < p.col + p.cols;
		};
		break;
	case 'y':
		match = [y](const bssh_image_placement_t &p) {
			return y - 1 >= p.row && y - 1 < p.row + p.rows;
		};
		break;
	case 'z':
		match = [z](const bssh_image_placement_t &p) { return p.z == z; };
		break;
	case 'r':
		match = [x, y](const bssh_image_placement_t &p) {
			return p.id > 0 && p.id >= x && p.id <= y;
		};
		break;
	case 'f': {
		/* The animation frames of image i: back to the root alone. */
		bssh_kitty_animation_t *animation = kitty_kept.animation(id);
		if (!animation) return;
		animation->frames = animation->frames.mid(0, 1);
		animation->gaps = animation->gaps.mid(0, 1);
		animation->current = 0;
		animation->state = 1;
		animation->next_at = -1;
		show_kitty_frame(id);
		return;
	}
	default:
		return;
	}

	/*
	 * Which images lost placements, so upper case can free those no
	 * placement shows any more. Anonymous (sixel, iTerm2) pictures have
	 * no data kept apart from their placement.
	 */
	/*
	 * Virtual placements go with their image's id: i= (and p=), a range,
	 * or every one on a=d,d=A. Lower case d=a leaves them, as it leaves
	 * the data: what shows them is text, which d=a does not erase.
	 */
	const int virtual_before = kitty_virtual.size();
	for (auto it = kitty_virtual.begin(); it != kitty_virtual.end();) {
		const int vid = it.key().first;
		const bool gone = (selector == 'i' && vid == id && (placement_id == 0 || it.key().second == placement_id)) ||
		                  (selector == 'r' && vid >= x && vid <= y) || (selector == 'a' && free_data);
		if (gone) it = kitty_virtual.erase(it);
		else ++it;
	}
	if (kitty_virtual.size() != virtual_before) {
		announce_images();
		notify_damaged();
	}

	QSet<int> touched;
	for (const bssh_image_placement_t &p : images.placements()) {
		if (p.id > 0 && match(p)) touched.insert(p.id);
	}
	const int removed = images.remove_matching(match);

	if (free_data) {
		if (selector == 'i') touched.insert(id);
		if (selector == 'r') {
			for (int kept : kitty_kept.ids()) {
				if (kept >= x && kept <= y) touched.insert(kept);
			}
		}
		for (int gone : touched) {
			bool shown = false;
			for (const bssh_image_placement_t &p : images.placements()) {
				if (p.id == gone) shown = true;
			}
			if (!shown) kitty_kept.forget(gone);
		}
	}

	if (removed > 0) {
		announce_images();
		notify_damaged();
	}
}

void bssh_emulator::clear_scrollback() {
	m_private->scrollback.clear();

	/*
	 * And the pictures that were in it. An image scrolled off the top is
	 * placed at a negative row so that scrolling back brings it with its
	 * output (sec 7.1) -- so it is in the history as much as the text
	 * around it, and dropping the text alone left it decoded in memory,
	 * unreachable by any route and still charged to the budget. sec 6.4
	 * says why somebody runs this: "before pasting a password".
	 */
	const int pictures = m_private->images.count();
	m_private->images.drop_above_the_fold();
	if (m_private->images.count() != pictures) emit images_changed();

	/*
	 * Announced, for the reason on_sb_clear gives: a view holds a scroll
	 * offset measured against a history that has just gone, and the
	 * handler for this signal re-clamps rather than leaving the bar
	 * advertising lines that are not there.
	 */
	emit scrollback_changed();
}

const bssh_scrollback &bssh_emulator::scrollback() const {
	return m_private->scrollback;
}

void bssh_emulator::set_scrollback_lines(int lines) {
	m_private->scrollback.set_max_lines(lines);

	/* A shorter history reaches fewer pictures. */
	const int pictures = m_private->images.count();
	m_private->images.forget_beyond(m_private->scrollback.count());
	if (m_private->images.count() != pictures) emit images_changed();

	emit scrollback_changed();
}

bool bssh_emulator::row_is_continuation(int row) const {
	if (!m_private->vt || row < 0 || row >= m_private->screen.rows()) return false;

	/*
	 * Row 0 included: a line taller than the screen has its head in the
	 * scrollback and its tail at the top, and copying across the two must
	 * join them (vterm-patch/0010 keeps the mark through a resize).
	 */
	const VTermLineInfo *info =
	        vterm_state_get_lineinfo(vterm_obtain_state(m_private->vt), row);

	return info && info->continuation;
}

const bssh_image_store &bssh_emulator::images() const {
	return m_private->images;
}

void bssh_emulator::restore_history(const bssh_scrollback &kept) {
	for (int i = 0; i < kept.count(); ++i)
		m_private->scrollback.push(kept.line(i), kept.is_continuation(i));
}

void bssh_emulator::replace_history(const bssh_scrollback &kept) {
	const int limit = m_private->scrollback.max_lines();
	m_private->scrollback = kept;
	m_private->scrollback.set_max_lines(limit);
	m_private->scrollback.rewrap(m_private->screen.cols());

	const int pictures = m_private->images.count();
	m_private->images.drop_above_the_fold();
	if (m_private->images.count() != pictures) emit images_changed();
	emit scrollback_changed();
}

void bssh_emulator::push_history(const QList<bssh_cell_t> &line, bool continuation) {
	/*
	 * A host's line can be wider than this terminal: the host's history is
	 * not rewrapped when the terminal narrows, as this one's is. So it is
	 * cut into rows of this width, each after the first continuing the one
	 * above, and a wide glyph at the edge goes whole to the next row -- what
	 * the scrollback's own rewrap makes of a line.
	 */
	const int cols = m_private->screen.cols();
	int rows = 0;
	int at = 0;
	do {
		int end = cols > 0 ? qMin(at + cols, int(line.size())) : int(line.size());
		if (end < line.size() && end - at > 1 && line.at(end - 1).width == 2) --end;
		m_private->scrollback.push(line.mid(at, end - at), rows == 0 ? continuation : true);
		++rows;
		at = end;
	} while (at < line.size());

	/* What is already in the history goes as many lines further back. */
	if (m_private->images.pushed_into_history(rows)) emit images_changed();
	emit scrollback_changed();
}

void bssh_emulator::push_history(const bssh_screen_cell_t *cells, int count, bool continuation) {
	if (!m_private->vt) return;

	VTermColor default_fg, default_bg;
	vterm_state_get_default_colors(vterm_obtain_state(m_private->vt), &default_fg, &default_bg);

	QList<bssh_cell_t> line;
	line.reserve(count);
	for (int i = 0; i < count; ++i) {
		const bssh_screen_cell_t &from = cells[i];
		/* A wide glyph's far half: made below from the glyph, as the wire leaves it out. */
		if (from.chars[0] == 0xFFFFFFFFu) continue;
		VTermScreenCell source;
		memset(&source, 0, sizeof(source));
		/* With its marks: convert_cell names them as one (sec 9.3). */
		for (int c = 0; c < BSSH_SCREEN_CELL_CHARS && c < VTERM_MAX_CHARS_PER_CELL && from.chars[c]; ++c)
			source.chars[c] = from.chars[c];
		source.width = from.width == 2 ? 2 : 1;
		source.attrs.bold = !!(from.attrs & BSSH_SCREEN_BOLD);
		source.attrs.italic = !!(from.attrs & BSSH_SCREEN_ITALIC);
		source.attrs.underline = !!(from.attrs & BSSH_SCREEN_UNDERLINE);
		source.attrs.reverse = !!(from.attrs & BSSH_SCREEN_REVERSE);
		source.attrs.blink = !!(from.attrs & BSSH_SCREEN_BLINK);
		source.attrs.strike = !!(from.attrs & BSSH_SCREEN_STRIKE);
		source.attrs.dim = !!(from.attrs & BSSH_SCREEN_DIM);
		source.fg = default_fg;
		source.bg = default_bg;
		if (from.fg.kind == BSSH_SCREEN_COLOR_INDEXED) vterm_color_indexed(&source.fg, from.fg.index);
		else if (from.fg.kind == BSSH_SCREEN_COLOR_RGB)
			vterm_color_rgb(&source.fg, from.fg.red, from.fg.green, from.fg.blue);
		if (from.bg.kind == BSSH_SCREEN_COLOR_INDEXED) vterm_color_indexed(&source.bg, from.bg.index);
		else if (from.bg.kind == BSSH_SCREEN_COLOR_RGB)
			vterm_color_rgb(&source.bg, from.bg.red, from.bg.green, from.bg.blue);

		const bssh_cell_t cell = m_private->convert_cell(source);
		line.append(cell);
		if (source.width == 2) line.append(continuation_of(cell));
	}
	push_history(line, continuation);
}

void bssh_emulator::set_quiet(bool quiet) {
	m_private->quiet = quiet;
}

void bssh_emulator::set_image_budget(qint64 bytes) {
	m_private->images.set_memory_budget(bytes);
}

void bssh_emulator::set_features(const bssh_term_features_t &features) {
	m_private->features = features;
}

void bssh_emulator::set_clipboard_writable(bool writable) {
	m_private->clipboard_writable = writable;
}

void bssh_emulator::answer_clipboard_read(char which, const QString &text) {
	/*
	 * Written here rather than by vterm_state_send_selection, which shifts
	 * each byte in as a char: where char is signed (x86, not ARM) a byte
	 * above 0x7f, so any UTF-8 text but ASCII, is sign-extended into the
	 * bits before it and goes out as other characters.
	 */
	m_private->reply("\x1b]52;" + QByteArray(1, which) + ';' + text.toUtf8().toBase64() + "\x1b\\");
}

const bssh_term_features_t &bssh_emulator::features() const {
	return m_private->features;
}

void bssh_emulator::set_term_name(const QString &term) {
	if (!term.isEmpty()) m_private->term_name = term;
}

void bssh_emulator::set_palette(const QRgb *ansi) {
	if (!ansi) return;

	for (int i = 0; i < 16; ++i) m_private->ansi[i] = ansi[i];
}

void bssh_emulator::set_colours(QRgb foreground, QRgb background) {
	const bool changed = foreground != m_private->foreground_rgb || background != m_private->background_rgb;
	m_private->foreground_rgb = foreground;
	m_private->background_rgb = background;
	/* At any change of the scheme, dark to dark as well: a program that asks
	 * for the colours again at each report then has the new ones. */
	if (changed && m_private->scheme_reports) m_private->report_scheme();
}

const bssh_program_colours_t &bssh_emulator::program_colours() const {
	return m_private->colours;
}

const bssh_extra_cursors_t &bssh_emulator::extra_cursors() const {
	return m_private->extra;
}

void bssh_emulator::set_cursor_colour(QRgb cursor) {
	m_private->cursor_rgb = cursor;
}

void bssh_emulator::set_media_capabilities(const QByteArray &answer) {
	m_private->media_answer = answer;
}

void bssh_emulator::set_media_clock(const std::function<qint64(int, qint64)> &wait_ms) {
	m_private->media_wait = wait_ms;
}

bool bssh_emulator::holding_for_media() const {
	return m_private->holding;
}

bool bssh_emulator::decoding_picture() const {
	return m_private->decoding;
}

void bssh_emulator::set_cell_pixels(int width, int height) {
	if (m_private->cell_width == qMax(1, width) && m_private->cell_height == qMax(1, height)) return;
	m_private->cell_width = qMax(1, width);
	m_private->cell_height = qMax(1, height);
	emit cell_pixels_changed();
}

int bssh_emulator::cell_pixel_width() const {
	return m_private->cell_width;
}

int bssh_emulator::cell_pixel_height() const {
	return m_private->cell_height;
}

QString bssh_emulator::link_uri(quint16 id) const {
	return m_private->links.value(id);
}

bool bssh_emulator::synchronised_output() const {
	return m_private->sync_output;
}

QString bssh_emulator::reported_directory() const {
	return m_private->reported_directory;
}

bool bssh_emulator::mouse_reporting() const {
	return m_private->mouse_reporting;
}

bool bssh_emulator::mouse_wants_motion() const {
	return m_private->mouse_mode == VTERM_PROP_MOUSE_MOVE;
}

void bssh_emulator::reset_modes() {
	/*
	 * A soft reset, not a hard one: the hard branch homes the cursor and
	 * erases the screen, which is exactly the history a reconnect exists
	 * to keep (sec 5.3).
	 *
	 * What was cleared in silence is libvterm's now: vterm-patch/0005 makes
	 * the reset announce it, so the mouse, kitty and modifyOtherKeys
	 * shadows clear through on_set_term_prop and the remote's own RIS or
	 * DECSTR is handled by the same code as this call.
	 *
	 * The alternate screen is left first, by hand. A soft reset keeps it
	 * (vterm-patch/0022, as xterm does: a program that sends DECSTR goes on
	 * drawing there), and a new shell after a reconnect is not that program.
	 */
	if (alternate_screen()) vterm_input_write(m_private->vt, "\x1b[?1049l", 8);
	vterm_screen_reset(m_private->vts, 0);
	bssh_program_colours_reset(&m_private->colours);
	m_private->colours_set();

	/*
	 * And the half-sent image, which is ours rather than libvterm's and
	 * so was reached by none of the above. A chunked kitty transmission
	 * says m=1 for "another chunk follows", and the only things that
	 * emptied the buffer were the final chunk and the over-budget
	 * abandon -- neither of which a program killed mid-send will ever
	 * produce. graphics_internal.h names a reset as one of the things
	 * that empties it; nothing did.
	 *
	 * It is the case sec 6.4's Reset Terminal is FOR: a binary landing
	 * on the terminal can open a transmission and die, and the user's
	 * own cure left up to 32 MB held for a picture that is not coming,
	 * with the next transmission prepended to it.
	 *
	 * The whole struct, not just the buffer: `abandoned` and the
	 * controls are the same mid-stream state, and clearing the bytes
	 * alone would leave a reset terminal refusing the next image.
	 */
	m_private->graphics = bssh_graphics_transmission_t();
	m_private->kitty_kept.clear();
	m_private->command_marks.clear();
	m_private->prompt_clicks = false;
	m_private->bidi_implicit = false;
	m_private->kitty_virtual.clear();

	/* A frame held for its sound is let go: the reset is the cure for a stuck one. */
	m_private->at_sample = -1;
	if (m_private->decoding) {
		/* A picture still being decoded is dropped with the rest: its
		 * result finds decoding off, or a newer generation, and goes. */
		m_private->decoding = false;
		m_private->feed_held();
	}
	if (m_private->holding) {
		m_private->hold_sample = -1;
		m_private->release_hold();
	}
	m_private->schedule_animation();

	m_private->notify_damaged();
}

int bssh_emulator::progress_state() const {
	return m_private->progress_state;
}

int bssh_emulator::progress_percent() const {
	return m_private->progress_percent;
}

/*
 * Its size in cells from c= and r=, else from its pixels -- the same rule
 * as a placement at the cursor. Bounded like one.
 */
void bssh_emulator_private::place_virtual(int id, const QImage &image, const QMap<QString, QString> &controls) {
	if (image.isNull()) return;
	virtual_placement_t placement;
	const int cols = controls.value(QStringLiteral("c")).toInt();
	const int rows = controls.value(QStringLiteral("r")).toInt();
	placement.cols = qBound(1, cols > 0 ? cols : (image.width() + cell_width - 1) / qMax(1, cell_width), 10000);
	placement.rows = qBound(1, rows > 0 ? rows : (image.height() + cell_height - 1) / qMax(1, cell_height), 10000);
	kitty_virtual.insert(qMakePair(id, controls.value(QStringLiteral("p")).toInt()), placement);
	announce_images();
	notify_damaged();
}

bool bssh_emulator::kitty_virtual_placement(int image_id, int placement_id, QImage *image, int *cols, int *rows) const {
	const QImage kept = m_private->kitty_kept.find(image_id);
	if (kept.isNull()) return false;
	auto found = m_private->kitty_virtual.constFind(qMakePair(image_id, placement_id));
	if (found == m_private->kitty_virtual.constEnd() && placement_id == 0) {
		for (auto it = m_private->kitty_virtual.constBegin(); it != m_private->kitty_virtual.constEnd(); ++it) {
			if (it.key().first == image_id) {
				found = it;
				break;
			}
		}
	}
	if (found == m_private->kitty_virtual.constEnd()) return false;
	*image = kept;
	*cols = found->cols;
	*rows = found->rows;
	return true;
}

QString bssh_emulator::pointer_shape() const {
	return m_private->pointer_shape;
}

bool bssh_emulator::alternate_scroll() const {
	return m_private->alternate_scroll;
}

bool bssh_emulator::alternate_screen() const {
	return m_private->alt_screen;
}

void bssh_emulator::send_mouse_move(int row, int col, quint8 modifiers, QPoint pixel) {
	if (pixel.x() >= 0 && pixel.y() >= 0) {
		vterm_mouse_move_pixel(m_private->vt, row, col, pixel.x(), pixel.y(), static_cast<VTermModifier>(modifiers));
	} else {
		vterm_mouse_move(m_private->vt, row, col, static_cast<VTermModifier>(modifiers));
	}
}

void bssh_emulator::send_mouse_button(int button, bool pressed, quint8 modifiers) {
	vterm_mouse_button(m_private->vt, button, pressed, static_cast<VTermModifier>(modifiers));
}

void bssh_emulator::set_focused(bool focused) {
	VTermState *state = vterm_obtain_state(m_private->vt);
	if (!state) return;

	if (focused) {
		vterm_state_focus_in(state);
	} else {
		vterm_state_focus_out(state);
	}
}

qint64 bssh_emulator::pending_transmission_bytes() const {
	return m_private->graphics.data.size();
}

int bssh_emulator::link_count() const {
	return m_private->links.size();
}

int bssh_emulator::kitty_stack_depth() const {
	return m_private->kitty_stack_ref().size();
}

int bssh_emulator::kitty_keyboard_flags() const {
	return m_private->kitty_flags();
}

int bssh_emulator::modify_other_keys_level() const {
	return m_private->modify_other_keys;
}

void bssh_emulator::send_key(int key, quint8 modifiers) {
	/* libvterm knows shift, alt and ctrl; a Super bit would be misread. */
	const VTermModifier mod = static_cast<VTermModifier>(modifiers & 0x07);

	if (key >= KEY_FUNCTION_BASE) {
		/* The macro yields an int; C++ will not narrow that to the enum. */
		vterm_keyboard_key(m_private->vt,
		                    static_cast<VTermKey>(VTERM_KEY_FUNCTION(key - KEY_FUNCTION_BASE)),
		                    mod);
		return;
	}

	/*
	 * A bare Escape is THE ambiguous key: legacy cannot distinguish it
	 * from the start of any escape sequence, which is why terminal apps
	 * carry an ESC timeout at all. Under kitty's protocol it becomes
	 * unambiguous, and the timeout stops being needed.
	 */
	if (key == KEY_ESCAPE && m_private->kitty_flags() != 0) {
		m_private->reply(QByteArrayLiteral("\x1b[27")
		                  + (modifiers ? QByteArrayLiteral(";") + QByteArray::number(1 + kitty_modifier_bits(modifiers))
		                               : QByteArray())
		                  + QByteArrayLiteral("u"));
		return;
	}

	/*
	 * Shift or Ctrl on these four, with no keyboard protocol asked for.
	 * libvterm writes CSI 13;2u and the like whatever the mode, which only
	 * a program that turned a protocol on can read: a shell printed ";2u"
	 * for a Shift held a moment too long on Backspace, and every terminal
	 * sends the plain key here. Measured against xterm, which also swaps
	 * Backspace's two codes for Ctrl.
	 */
	const bool plain_key = key == KEY_ENTER || key == KEY_TAB || key == KEY_BACKSPACE || key == KEY_ESCAPE;
	if (plain_key && (modifiers & (MOD_SHIFT | MOD_CTRL)) && m_private->kitty_flags() == 0
	    && m_private->modify_other_keys == 0) {
		const VTermModifier alt = static_cast<VTermModifier>(mod & VTERM_MOD_ALT);
		if (key == KEY_TAB && (modifiers & MOD_SHIFT)) {
			m_private->reply(QByteArrayLiteral("\x1b[Z"));
		} else if (key == KEY_BACKSPACE && (modifiers & MOD_CTRL)) {
			m_private->reply((alt ? QByteArrayLiteral("\x1b") : QByteArray()) + '\x08');
		} else {
			const VTermKey plain = key == KEY_ENTER ? VTERM_KEY_ENTER
			                       : key == KEY_TAB ? VTERM_KEY_TAB
			                       : key == KEY_BACKSPACE ? VTERM_KEY_BACKSPACE
			                       : VTERM_KEY_ESCAPE;
			vterm_keyboard_key(m_private->vt, plain, alt);
		}
		return;
	}

	static const VTermKey mapping[] = {
		VTERM_KEY_NONE,
		VTERM_KEY_ENTER,
		VTERM_KEY_TAB,
		VTERM_KEY_BACKSPACE,
		VTERM_KEY_ESCAPE,
		VTERM_KEY_UP,
		VTERM_KEY_DOWN,
		VTERM_KEY_LEFT,
		VTERM_KEY_RIGHT,
		VTERM_KEY_INS,
		VTERM_KEY_DEL,
		VTERM_KEY_HOME,
		VTERM_KEY_END,
		VTERM_KEY_PAGEUP,
		VTERM_KEY_PAGEDOWN
	};

	if (key <= KEY_NONE || key >= int(sizeof(mapping) / sizeof(mapping[0]))) return;
	vterm_keyboard_key(m_private->vt, mapping[key], mod);
}

namespace {

/*
 * A functional key's number and final byte, from the protocol's
 * "Functional key definitions" table (sec 7.1). F3 is 13~ where F1, F2
 * and F4 take the letter form, and F6 is 17~ after F5's 15~: the table's
 * own gaps, kept rather than tidied.
 */
bool kitty_functional(int key, int &number, char &final) {
	switch (key) {
	case bssh_emulator::KEY_ESCAPE:    number = 27;  final = 'u'; return true;
	case bssh_emulator::KEY_ENTER:     number = 13;  final = 'u'; return true;
	case bssh_emulator::KEY_TAB:       number = 9;   final = 'u'; return true;
	case bssh_emulator::KEY_BACKSPACE: number = 127; final = 'u'; return true;
	case bssh_emulator::KEY_INSERT:    number = 2;   final = '~'; return true;
	case bssh_emulator::KEY_DELETE:    number = 3;   final = '~'; return true;
	case bssh_emulator::KEY_PAGE_UP:   number = 5;   final = '~'; return true;
	case bssh_emulator::KEY_PAGE_DOWN: number = 6;   final = '~'; return true;
	case bssh_emulator::KEY_UP:        number = 1;   final = 'A'; return true;
	case bssh_emulator::KEY_DOWN:      number = 1;   final = 'B'; return true;
	case bssh_emulator::KEY_RIGHT:     number = 1;   final = 'C'; return true;
	case bssh_emulator::KEY_LEFT:      number = 1;   final = 'D'; return true;
	case bssh_emulator::KEY_HOME:      number = 1;   final = 'H'; return true;
	case bssh_emulator::KEY_END:       number = 1;   final = 'F'; return true;
	default: break;
	}

	const int f = key - bssh_emulator::KEY_FUNCTION_BASE;
	static const struct { int number; char final; } low[] = {
		{ 1, 'P' }, { 1, 'Q' }, { 13, '~' }, { 1, 'S' }, { 15, '~' }, { 17, '~' },
		{ 18, '~' }, { 19, '~' }, { 20, '~' }, { 21, '~' }, { 23, '~' }, { 24, '~' }
	};
	if (f >= 1 && f <= 12) {
		number = low[f - 1].number;
		final = low[f - 1].final;
		return true;
	}
	if (f >= 13 && f <= 35) {
		number = 57376 + (f - 13);
		final = 'u';
		return true;
	}
	return false;
}

/*
 * CSI number[:alternates] ; modifiers[:type] ; text final -- leaving out
 * what the protocol lets go: the second field when there are no
 * modifiers and it is a press and no text follows, and for the letter
 * forms the "1;" as well, so an unmodified Up is CSI A as it always was.
 * With text but default modifiers the second field is present and empty,
 * which is the protocol's own "CSI 0 ; ; 229 u".
 */
QByteArray kitty_sequence(int number, char final, const QByteArray &alternates,
                          quint8 modifiers, int type, const QByteArray &text) {
	const int encoded = 1 + kitty_modifier_bits(modifiers);
	const bool second = encoded != 1 || type != bssh_emulator::EVENT_PRESS || !text.isEmpty();

	QByteArray out = QByteArrayLiteral("\x1b[");
	if (final != 'u' && final != '~' && !second) return out + final;

	out += QByteArray::number(number) + alternates;
	if (second) {
		out += ';';
		if (encoded != 1 || type != bssh_emulator::EVENT_PRESS) {
			out += QByteArray::number(encoded);
			if (type != bssh_emulator::EVENT_PRESS) out += ':' + QByteArray::number(type);
		}
	}
	if (!text.isEmpty()) out += ';' + text;
	return out + final;
}

} /* namespace */

bool bssh_emulator::wants_key_events() const {
	return (m_private->kitty_flags() & ~1) != 0;
}

bool bssh_emulator::send_key_event(const key_event_t &event) {
	const int flags = m_private->kitty_flags();
	if (flags == 0) return false;

	const bool types = flags & 2;
	const bool alternates = flags & 4;
	const bool all = flags & 8;
	const bool with_text = (flags & 16) && all;

	/*
	 * Without event types only presses exist: a repeat is another press,
	 * as it always was, and a release is simply not reported.
	 */
	int type = event.type;
	if (!types) {
		if (type == EVENT_RELEASE) return true;
		type = EVENT_PRESS;
	}

	/* A modifier on its own is a key only in report-all-keys mode. */
	if (event.modifier_key) {
		if (!all) return true;
		m_private->reply(kitty_sequence(event.modifier_key, 'u', QByteArray(),
		                                event.modifiers, type, QByteArray()));
		return true;
	}

	/*
	 * The keypad. A key that types nothing is its own key under any mode
	 * -- disambiguate's "all non text keypad keys will be reported as
	 * separate keys" -- and one that types a digit or an operator is a
	 * text key numbered as the keypad's, below with the rest.
	 */
	if (event.keypad && !event.keypad_text) {
		const bool begin = event.keypad == 57427;
		m_private->reply(kitty_sequence(begin ? 1 : event.keypad, begin ? 'E' : 'u', QByteArray(),
		                                event.modifiers, type, QByteArray()));
		return true;
	}

	if (event.key != KEY_NONE) {
		int number = 0;
		char final = 0;
		if (!kitty_functional(event.key, number, final)) return false;

		/*
		 * Enter, Tab and Backspace keep their legacy bytes and have no
		 * releases unless every key is an escape code -- the protocol's
		 * rule, so that `reset` can still be typed at a shell a program
		 * left in these modes.
		 */
		const bool trio = event.key == KEY_ENTER || event.key == KEY_TAB
		                  || event.key == KEY_BACKSPACE;
		if (trio && !all) return type == EVENT_RELEASE;

		/*
		 * With neither event types nor all keys, a press encodes the same
		 * as legacy for every functional key but Escape, and legacy is
		 * libvterm's, which also knows the cursor-key mode.
		 */
		if (!types && !all && event.key != KEY_ESCAPE) return false;

		m_private->reply(kitty_sequence(number, final, QByteArray(),
		                                event.modifiers, type, QByteArray()));
		return true;
	}

	if (event.code == 0 && event.text.isEmpty() && !event.keypad) return false;

	/*
	 * A key that produces text stays plain text, with no events, unless
	 * every key is an escape code -- or disambiguate applies, which is
	 * Ctrl or Alt held.
	 */
	const bool ctrl_or_alt = event.modifiers & (MOD_CTRL | MOD_ALT);
	if (!all && !((flags & 1) && ctrl_or_alt)) return type == EVENT_RELEASE;

	/*
	 * Flag 4's alternates: the shifted key, with Shift held, and the base
	 * layout key -- the same physical key on a US PC-101 layout, which a
	 * program binds by so a shortcut stays on its key under any layout.
	 * Each only when it says something the code does not; the base alone
	 * leaves the shifted field empty, code::base, as the protocol writes it.
	 */
	QByteArray alternate;
	if (alternates) {
		const bool shifted = (event.modifiers & MOD_SHIFT) && event.shifted && event.shifted != event.code;
		const bool base = event.base && event.base != event.code;
		if (shifted) alternate = ':' + QByteArray::number(uint(event.shifted));
		if (base) alternate = (shifted ? alternate : QByteArrayLiteral(":")) + ':' + QByteArray::number(uint(event.base));
	}

	/* Only what a press or repeat produced, and never a control code. */
	QByteArray text;
	if (with_text && type != EVENT_RELEASE) {
		for (uint c : event.text) {
			if (c < 0x20 || (c >= 0x7f && c < 0xa0)) continue;
			if (!text.isEmpty()) text += ':';
			text += QByteArray::number(c);
		}
	}

	const int number = event.keypad ? event.keypad : int(event.code);
	m_private->reply(kitty_sequence(number, 'u', alternate, event.modifiers, type, text));
	return true;
}

/* What Ctrl makes of a character on xterm, or -1 where it makes nothing. */
static int legacy_control_byte(char32_t ch) {
	if (ch >= U'@' && ch <= U'~') return int(ch & 0x1f);
	switch (ch) {
	case U' ': case U'2': return 0x00;
	case U'3': return 0x1b;
	case U'4': return 0x1c;
	case U'5': return 0x1d;
	case U'6': return 0x1e;
	case U'7': case U'/': return 0x1f;
	case U'8': case U'?': return 0x7f;
	default: return -1;
	}
}

void bssh_emulator::send_char(char32_t ch, quint8 modifiers) {
	if (m_private->encode_modern_key(ch, modifiers)) return;

	/*
	 * Legacy Ctrl is the classic control byte, and this is ours to decide
	 * rather than libvterm's to impose: libvterm emits CSI u unconditionally
	 * for the ambiguous ones (Ctrl+I, Ctrl+M, Ctrl+[), and for any non-letter
	 * carrying a modifier, which is right for an editor that always speaks
	 * the modern protocol and wrong for a terminal talking to whatever is out
	 * there. Ctrl+comma reached a plain shell as ESC [ 44 ; 5 u and landed on
	 * its command line as text.
	 *
	 * The table is xterm's, measured key by key (sec 7.0), and Alt prefixes
	 * ESC to it. This used to stop at @ to _, on the grounds that the rest
	 * were a keyboard's historical wiring and a decision: that left Ctrl+Space
	 * sending a space, which is set-mark in Emacs and a common tmux prefix,
	 * Ctrl+/ a slash where readline and Emacs undo, and Ctrl+Alt+a the M-a
	 * that C-M-a is not.
	 *
	 * A character with no control byte -- a comma, a 1 -- arrives as itself,
	 * which is what a VT100 did with a key it had no code for. Shift goes
	 * from Space for the same reason: nothing has asked for CSI 32;2u.
	 */
	modifiers &= 0x07;
	if (modifiers & MOD_CTRL) {
		const int control = legacy_control_byte(ch);
		if (control >= 0) {
			QByteArray bytes(1, char(control));
			if (modifiers & MOD_ALT) bytes.prepend('\x1b');
			m_private->reply(bytes);
			return;
		}
		modifiers &= ~MOD_CTRL;
	}
	if (ch == U' ') modifiers &= ~MOD_SHIFT;

	vterm_keyboard_unichar(m_private->vt, ch, static_cast<VTermModifier>(modifiers));
}

void bssh_emulator::send_paste(const QString &text) {
	if (text.isEmpty()) return;

	/*
	 * libvterm emits the bracketing markers itself, and only when the
	 * remote enabled the mode -- which is why this goes through the
	 * library rather than prepending the escape sequences by hand.
	 */
	vterm_keyboard_start_paste(m_private->vt);

	const QList<uint> codepoints = text.toUcs4();
	for (uint codepoint : codepoints) {
		if (codepoint == u'\r' || codepoint == u'\n') {
			vterm_keyboard_key(m_private->vt, VTERM_KEY_ENTER, VTERM_MOD_NONE);
			continue;
		}

		/*
		 * CONTROL CHARACTERS ARE DROPPED, and this is what stops a paste
		 * closing its own bracket.
		 *
		 * Bracketed paste is the protection sec 6.4 leans on and sec 7.1
		 * calls Done, but the marker that ends it travels in the same
		 * byte stream as the data it wraps. Pasted text containing
		 * ESC [ 2 0 1 ~ therefore ended the paste early, and everything
		 * after it arrived as TYPED input:
		 *
		 *     ESC[200~ safe ESC[201~ rm -rf ~ ESC[201~
		 *
		 * Somebody copies a line from a web page, and the shell reads
		 * the tail as something they typed. sec 6.4's newline prompt is
		 * no help either: it says "2 lines" while the reader believes
		 * bracketed paste has them covered.
		 *
		 * Dropped rather than escaped, because there is nothing to
		 * escape TO -- the remote's parser defines these bytes and a
		 * paste is text, not a command channel. Tab survives because it
		 * is text people genuinely paste; ESC and the rest of C0 are
		 * not, and neither is DEL. This is xterm's default
		 * (disallowedPasteControls) and what kitty does by stripping the
		 * terminator.
		 */
		if (codepoint == u'\t') {
			vterm_keyboard_unichar(m_private->vt, codepoint, VTERM_MOD_NONE);
			continue;
		}
		if (codepoint < 0x20 || codepoint == 0x7f) continue;

		/*
		 * C1 as well (U+0080..U+009F). libvterm sends them as UTF-8, so
		 * a parser in UTF-8 mode does not read them as controls -- but
		 * they are control codepoints, never legitimate text, and one
		 * fewer thing depending on which mode the far end is in.
		 */
		if (codepoint >= 0x80 && codepoint <= 0x9f) continue;

		vterm_keyboard_unichar(m_private->vt, codepoint, VTERM_MOD_NONE);
	}

	vterm_keyboard_end_paste(m_private->vt);
}

bool bssh_emulator::bracketed_paste() const {
	return bssh_vterm_bracketed_paste(m_private->vt) != 0;
}

QByteArray bssh_emulator::take_output() {
	QByteArray out;
	out.swap(m_private->pending_output);
	return out;
}

/* ---- moving a terminal to another process (sec 8.4) --------------------- */

namespace {

const char BSSH_EMULATOR_STATE_MAGIC[] = "bssh-emulator-state";
const quint32 BSSH_EMULATOR_STATE_FORMAT = 1;

void write_colour(QDataStream &out, const bssh_color_t &colour) {
	out << quint8(colour.kind) << colour.index << quint32(colour.rgb);
}

void read_colour(QDataStream &in, bssh_color_t &colour) {
	quint8 kind = 0;
	quint32 rgb = 0;
	in >> kind >> colour.index >> rgb;
	if (kind > bssh_color_t::RGB) in.setStatus(QDataStream::ReadCorruptData);
	colour.kind = bssh_color_t::kind_t(kind);
	colour.rgb = rgb;
}

void write_cell(QDataStream &out, const bssh_cell_t &cell) {
	bssh_grapheme_write(out, cell.ch);
	write_colour(out, cell.fg);
	write_colour(out, cell.bg);
	out << cell.attrs << cell.width << cell.link << cell.style << cell.underline_packed;
}

void read_cell(QDataStream &in, bssh_cell_t &cell) {
	cell.ch = bssh_grapheme_read(in);
	read_colour(in, cell.fg);
	read_colour(in, cell.bg);
	in >> cell.attrs >> cell.width >> cell.link >> cell.style >> cell.underline_packed;
}

/* A line of cells, length first. Bounded on the way in: a count is read
 * from the stream, and a damaged one must not become an allocation. */
void write_line(QDataStream &out, const QList<bssh_cell_t> &line) {
	out << qint32(line.size());
	for (const bssh_cell_t &cell : line) write_cell(out, cell);
}

void read_line(QDataStream &in, QList<bssh_cell_t> &line) {
	qint32 count = 0;
	in >> count;
	if (count < 0 || count > 100000) {
		in.setStatus(QDataStream::ReadCorruptData);
		return;
	}
	line.resize(count);
	for (bssh_cell_t &cell : line) read_cell(in, cell);
}

/*
 * A picture exactly as held: its format, size and pixels. QDataStream's
 * own QImage operator writes a PNG, which reads back in another format
 * (RGB888 came back RGB32), and the image store counts its budget by
 * the bytes a picture takes -- so the receiver would account the same
 * pictures differently.
 */
void write_image(QDataStream &out, const QImage &image) {
	out << qint32(image.format()) << qint32(image.width()) << qint32(image.height())
	    << image.colorTable() << qint32(image.bytesPerLine())
	    << QByteArray::fromRawData(reinterpret_cast<const char *>(image.constBits()),
	                               int(image.sizeInBytes()));
}

void read_image(QDataStream &in, QImage &image) {
	qint32 format = 0, width = 0, height = 0, stride = 0;
	QList<QRgb> colours;
	QByteArray bits;
	in >> format >> width >> height >> colours >> stride >> bits;
	if (in.status() != QDataStream::Ok || width < 0 || height < 0 ||
	    format <= QImage::Format_Invalid || format >= QImage::NImageFormats) {
		in.setStatus(QDataStream::ReadCorruptData);
		return;
	}
	if (width == 0 || height == 0) {
		image = QImage();
		return;
	}
	QImage made(width, height, QImage::Format(format));
	if (made.isNull() || stride < made.bytesPerLine() ||
	    qint64(bits.size()) < qint64(stride) * height) {
		in.setStatus(QDataStream::ReadCorruptData);
		return;
	}
	for (int row = 0; row < height; ++row)
		memcpy(made.scanLine(row), bits.constData() + qint64(row) * stride, size_t(made.bytesPerLine()));
	made.setColorTable(colours);
	image = made;
}

}  // namespace

namespace {

/* SGR for a cell's colour, as 30-37/90-97 (or 40-47/100-107), 38;5 or 38;2. */
QByteArray sgr_colour(const bssh_color_t &colour, bool background) {
	const int base = background ? 40 : 30;
	if (colour.kind == bssh_color_t::INDEXED) {
		if (colour.index < 8) return QByteArray::number(base + colour.index);
		if (colour.index < 16) return QByteArray::number(base + 60 + colour.index - 8);
		return QByteArray::number(base + 8) + ";5;" + QByteArray::number(colour.index);
	}
	if (colour.kind == bssh_color_t::RGB)
		return QByteArray::number(base + 8) + ";2;" + QByteArray::number(qRed(colour.rgb)) + ';'
		       + QByteArray::number(qGreen(colour.rgb)) + ';' + QByteArray::number(qBlue(colour.rgb));
	return QByteArray();
}

/* The whole pen a cell was written with, from SGR 0 up. */
QByteArray sgr_for(const bssh_cell_t &cell) {
	QByteArray sgr = "\x1b[0";
	if (cell.attrs & bssh_cell_t::BOLD) sgr += ";1";
	if (cell.attrs & bssh_cell_t::DIM) sgr += ";2";
	if (cell.attrs & bssh_cell_t::ITALIC) sgr += ";3";
	if (cell.attrs & bssh_cell_t::UNDERLINE) {
		const int style = cell.underline();
		sgr += style > bssh_cell_t::UNDERLINE_SINGLE ? ";4:" + QByteArray::number(style) : QByteArray(";4");
	}
	if (cell.attrs & bssh_cell_t::BLINK) sgr += ";5";
	if (cell.attrs & bssh_cell_t::INVERSE) sgr += ";7";
	if (cell.style & bssh_cell_t::CONCEAL) sgr += ";8";
	if (cell.attrs & bssh_cell_t::STRIKE) sgr += ";9";
	if (cell.style & bssh_cell_t::OVERLINE) sgr += ";53";
	const QByteArray fg = sgr_colour(cell.fg, false);
	const QByteArray bg = sgr_colour(cell.bg, true);
	if (!fg.isEmpty()) sgr += ';' + fg;
	if (!bg.isEmpty()) sgr += ';' + bg;
	return sgr + 'm';
}

/*
 * One line of cells as text, its pen changed only where a cell's differs.
 * Unwritten cells at its end are left out, as a line's end is not text;
 * a wide glyph's second half is its first's.
 */
template <typename cell_at_t>
void render_line(const QList<bssh_cell_t> &line, int row, bssh_text_blocks<int> &blocks, const cell_at_t &cell_at,
                 QByteArray &out, QByteArray &pen) {
	int end = line.size();
	while (end > 0 && (line.at(end - 1).attrs & bssh_cell_t::UNWRITTEN)) --end;
	for (int col = 0; col < end; ++col) {
		const bssh_cell_t &cell = line.at(col);
		/*
		 * Text at a size of its own is written whole from its first cell,
		 * and passed over in the rows it reaches down into.
		 */
		bssh_text_size_t size;
		QString text;
		const bool block = bssh_text_size_of(cell.ch, &size) && blocks.whole(row, col, size, cell_at, &text);
		if (block && (size.row > 0 || size.col > 0)) {
			const int rest = size.cols() - size.col;
			if (size.row > 0) out += "\x1b[" + QByteArray::number(rest) + 'C';
			col += rest - 1;
			continue;
		}
		if (cell.width == 0) continue;
		const QByteArray wanted = sgr_for(cell);
		if (wanted != pen) {
			out += wanted;
			pen = wanted;
		}
		if (block) {
			out += "\x1b]66;s=" + QByteArray::number(size.scale) + ":w=" + QByteArray::number(size.width)
			       + ":n=" + QByteArray::number(size.num) + ":d=" + QByteArray::number(size.den)
			       + ":v=" + QByteArray::number(size.valign) + ":h=" + QByteArray::number(size.halign)
			       + ';' + text.toUtf8() + "\x1b\\";
			continue;
		}
		/* A character with its marks is one value here (term/grapheme.h),
		 * which is no code point and reads as rubbish taken for one. */
		out += bssh_grapheme_text(cell.ch ? cell.ch : U' ').toUtf8();
	}
}

}  // namespace

QByteArray bssh_emulator::export_rendering() {
	bssh_emulator_private *p = m_private;
	const int cols = p->screen.cols(), rows = p->screen.rows();
	QByteArray out = "\x1b[0m";
	QByteArray pen = "\x1b[0m";

	/*
	 * The history first, then the screen, a line each: on a screen this
	 * size the first lines scroll up into the history as they did here.
	 * A soft-wrapped line is padded to the width and runs on, so it wraps
	 * there again rather than breaking.
	 */
	auto line_break = [&](bool next_continues, int length) {
		if (next_continues) {
			if (pen != QByteArrayLiteral("\x1b[0m")) {
				out += "\x1b[0m";
				pen = "\x1b[0m";
			}
			out += QByteArray(qMax(0, cols - length), ' ');
		} else {
			out += "\r\n";
		}
	};
	const int history = p->scrollback.count();
	/* The history's lines and then the screen's rows, as one run of rows. */
	const auto cell_at = [&](int at, int col) -> const bssh_cell_t & {
		static const bssh_cell_t blank;
		if (at < 0 || col < 0) return blank;
		if (at >= history) return p->screen.cell(at - history, col);
		const QList<bssh_cell_t> &line = p->scrollback.line(at);
		return col < line.size() ? line.at(col) : blank;
	};
	bssh_text_blocks<int> blocks;
	for (int i = 0; i < history; ++i) {
		const QList<bssh_cell_t> &line = p->scrollback.line(i);
		render_line(line, i, blocks, cell_at, out, pen);
		const bool next_continues = i + 1 < history ? p->scrollback.is_continuation(i + 1) : false;
		int length = line.size();
		while (length > 0 && (line.at(length - 1).attrs & bssh_cell_t::UNWRITTEN)) --length;
		line_break(next_continues && length <= cols, length);
	}
	if (p->alt_screen) {
		/* The program's screen over the history, as it was. */
		out += "\x1b[0m\x1b[?1049h\x1b[H";
		pen = "\x1b[0m";
	}
	for (int row = 0; row < rows; ++row) {
		QList<bssh_cell_t> line;
		line.reserve(cols);
		for (int col = 0; col < cols; ++col) line.append(p->screen.cell(row, col));
		if (p->alt_screen) out += "\x1b[" + QByteArray::number(row + 1) + "H";
		render_line(line, history + row, blocks, cell_at, out, pen);
		if (!p->alt_screen && row + 1 < rows) out += "\r\n";
	}
	out += "\x1b[0m";

	/*
	 * The modes, asked of libvterm the way DECRQM asks, both ways, since
	 * some are on by default: answers caught here, never sent. Before the
	 * cursor, which origin mode would send home.
	 */
	static const int dec_modes[] = { 1, 5, 7, 12, 25, 69, 9, 1000, 1002, 1003, 1004, 1005, 1006, 1007,
	                                  1015, 1016, 2004, 2027, 2031, 2048, 6 };
	QByteArray answers;
	p->capture = &answers;
	for (const int mode : dec_modes) {
		answers.clear();
		const QByteArray ask = "\x1b[?" + QByteArray::number(mode) + "$p";
		vterm_input_write(p->vt, ask.constData(), size_t(ask.size()));
		const QByteArray set = "\x1b[?" + QByteArray::number(mode) + ";1$y";
		const QByteArray reset = "\x1b[?" + QByteArray::number(mode) + ";2$y";
		/*
		 * The mouse's tracking and encoding modes are each one setting:
		 * resetting 1003 after setting 1002 turns the mouse off, so of
		 * those only the one set is sent.
		 */
		const bool one_of_several = (mode >= 1000 && mode <= 1003) || mode == 9 || mode == 1005
		                            || mode == 1006 || mode == 1015 || mode == 1016;
		if (answers.contains(set)) out += "\x1b[?" + QByteArray::number(mode) + 'h';
		else if (answers.contains(reset) && !one_of_several)
			out += "\x1b[?" + QByteArray::number(mode) + 'l';
	}
	for (const int mode : { 4, 20 }) {
		answers.clear();
		const QByteArray ask = "\x1b[" + QByteArray::number(mode) + "$p";
		vterm_input_write(p->vt, ask.constData(), size_t(ask.size()));
		if (answers.contains("\x1b[" + QByteArray::number(mode) + ";1$y"))
			out += "\x1b[" + QByteArray::number(mode) + 'h';
	}
	p->capture = nullptr;
	out += "\x1b[" + QByteArray::number(p->screen.cursor_row() + 1) + ';'
	       + QByteArray::number(p->screen.cursor_col() + 1) + 'H';

	if (p->bidi_implicit) out += "\x1b[8h";
	if (p->paragraph_rtl) out += "\x1b[2 k";
	if (p->paragraph_auto) out += "\x1b[?2501h";
	if (p->modify_other_keys > 0) out += "\x1b[>4;" + QByteArray::number(p->modify_other_keys) + 'm';
	if (p->kitty_flags() != 0) out += "\x1b[>" + QByteArray::number(p->kitty_flags()) + 'u';
	if (!p->title.isEmpty()) out += "\x1b]2;" + p->title.toUtf8() + "\x1b\\";
	p->say_extras(out);
	qCDebug(bssh_term_log, "rendered the terminal for another build: %d history lines, %lld bytes",
	        history, static_cast<long long>(out.size()));
	return out;
}

qint64 bssh_emulator_private::cursor_line() const {
	VTermPos cursor;
	vterm_state_get_cursorpos(vterm_obtain_state(vt), &cursor);
	return scrollback.base() + scrollback.count() + cursor.row;
}

/*
 * OSC 133 whole: A (or kitty's P) starts a command where the cursor is,
 * unless it is a continuation prompt (k=s, k=c), and D;status ends the
 * latest with its exit status. Kept per command so a failed one can be
 * shown (Ghostty marks it; kitty and Ghostty jump between them).
 */
void bssh_emulator_private::shell_mark(const QByteArray &text) {
	const QList<QByteArray> parts = text.split(';');
	const QByteArray kind = parts.value(0);
	if (kind == "C" || kind == "D") prompt_clicks = false;
	if (kind == "A" || kind == "P") {
		for (const QByteArray &part : parts.mid(1))
			if (part == "click_events=1" || part == "click_events=2") prompt_clicks = true;
		for (const QByteArray &part : parts.mid(1))
			if (part == "k=s" || part == "k=c") return;
		const qint64 line = cursor_line();
		if (!command_marks.isEmpty() && command_marks.last().line == line) return;
		command_marks.append({ line, -1 });
		while (command_marks.size() > BSSH_MAX_COMMAND_MARKS) command_marks.removeFirst();
		return;
	}
	if (kind == "D" && !command_marks.isEmpty() && command_marks.last().status < 0) {
		bool number = false;
		const int status = parts.value(1).toInt(&number);
		if (!number) return;
		command_marks.last().status = status;
		qCDebug(bssh_term_log, "a command ended with status %d", status);
		if (status != 0) notify_damaged();
	}
}

void bssh_emulator::answer_kitty_notification(const QByteArray &id, int button) {
	const QByteArray answer_id = id.isEmpty() ? QByteArrayLiteral("0") : id;
	m_private->reply("\x1b]99;i=" + answer_id + ';' + (button > 0 ? QByteArray::number(button) : QByteArray())
	                 + "\x1b\\");
}

void bssh_emulator::report_kitty_notification_closed(const QByteArray &id) {
	const QByteArray answer_id = id.isEmpty() ? QByteArrayLiteral("0") : id;
	m_private->reply("\x1b]99;i=" + answer_id + ":p=close;\x1b\\");
}

void bssh_emulator::answer_notifications_alive(const QByteArray &id, const QList<QByteArray> &alive) {
	QByteArray list;
	for (const QByteArray &one : alive) {
		if (!list.isEmpty()) list += ',';
		list += one;
	}
	m_private->reply("\x1b]99;i=" + id + ":p=alive;" + list + "\x1b\\");
}

void bssh_emulator::set_local_media(bool local) {
	m_private->local_media = local;
}

void bssh_emulator::set_kitty_notification_support(const QByteArray &keys) {
	m_private->notification_support = keys;
}

bool bssh_emulator::bidi_implicit() const {
	return m_private->bidi_implicit;
}

bssh_bidi_paragraph_t bssh_emulator::bidi_paragraph() const {
	if (m_private->paragraph_auto) return m_private->paragraph_rtl ? BSSH_BIDI_AUTO_RTL : BSSH_BIDI_AUTO_LTR;
	return m_private->paragraph_rtl ? BSSH_BIDI_RTL : BSSH_BIDI_LTR;
}

bool bssh_emulator::clicks_move_cursor() const {
	return m_private->prompt_clicks;
}

QList<bssh_emulator::command_mark_t> bssh_emulator::command_marks() const {
	return m_private->command_marks;
}

QByteArray bssh_emulator::export_state() {
	bssh_emulator_private *p = m_private;

	/* The mirror brought up to date first, so the cells written below are
	 * the ones libvterm's screen holds. */
	vterm_screen_flush_damage(p->vts);

	const size_t vterm_size = vterm_export_state(p->vt, nullptr, 0);
	QByteArray vterm(int(vterm_size), Qt::Uninitialized);
	vterm_export_state(p->vt, vterm.data(), vterm_size);

	QByteArray state;
	QDataStream out(&state, QIODevice::WriteOnly);
	out.setVersion(QDataStream::Qt_6_0);
	out << QByteArray(BSSH_EMULATOR_STATE_MAGIC) << BSSH_EMULATOR_STATE_FORMAT;
	out << qint32(p->screen.cols()) << qint32(p->screen.rows()) << vterm;

	/* The cells as shown, which carry the hyperlinks libvterm knows
	 * nothing of. */
	for (int row = 0; row < p->screen.rows(); ++row) {
		for (int col = 0; col < p->screen.cols(); ++col) write_cell(out, p->screen.cell(row, col));
	}
	out << qint32(p->screen.cursor_row()) << qint32(p->screen.cursor_col())
	    << p->screen.cursor_visible();

	out << qint64(p->scrollback.base()) << qint32(p->scrollback.count());
	for (int i = 0; i < p->scrollback.count(); ++i) {
		write_line(out, p->scrollback.line(i));
		out << p->scrollback.is_continuation(i);
	}

	out << p->pending_output << p->pending_input << p->title << p->title_stack;
	out << p->kitty_stacks[0] << p->kitty_stacks[1];
	out << qint32(p->modify_other_keys) << p->mouse_reporting << qint32(p->mouse_mode)
	    << p->alt_screen << p->sync_output << p->in_band_resize << p->alternate_scroll;
	out << p->graphics.data << p->graphics.controls << p->graphics.abandoned;
	out << p->apc_buffer << p->osc_buffer << p->apc_oversized << p->osc_oversized
	    << p->dcs_oversized << p->selection_buffer << p->selection_oversized << p->dcs_buffer;

	out << p->links << p->link_bytes << qint32(p->pending_links.size());
	for (const bssh_emulator_private::link_range_t &range : p->pending_links)
		out << qint32(range.row) << qint32(range.from) << qint32(range.to) << range.id;
	out << p->next_link_id << p->open_link_id << qint32(p->link_start_row)
	    << qint32(p->link_start_col);

	out << quint32(p->foreground_rgb) << quint32(p->background_rgb);
	for (QRgb colour : p->ansi) out << quint32(colour);
	out << qint32(p->pending_cursor_advance) << p->cursor_style << qint32(p->cursor_blink);

	/* The pictures, decoded: a spilled one is read back here, since its
	 * sealed file and key belong to this process. */
	const QList<bssh_image_placement_t> &placements = p->images.placements();
	out << qint32(placements.size());
	for (const bssh_image_placement_t &placement : placements) {
		out << qint32(placement.id) << qint32(placement.row) << qint32(placement.col)
		    << qint32(placement.cols) << qint32(placement.rows) << qint32(placement.z);
		write_image(out, p->images.image_now(placement));
	}

	/* Since 1.02-026, as a program would set them; read where they are there,
	 * so what came before it is taken as it was. */
	QByteArray said;
	p->say_extras(said);
	out << p->scheme_reports << said;
	return state;
}

bool bssh_emulator::import_state(const QByteArray &state) {
	bssh_emulator_private *p = m_private;
	QDataStream in(state);
	in.setVersion(QDataStream::Qt_6_0);

	QByteArray magic, vterm;
	quint32 format = 0;
	qint32 cols = 0, rows = 0;
	in >> magic >> format >> cols >> rows >> vterm;
	if (in.status() != QDataStream::Ok || magic != BSSH_EMULATOR_STATE_MAGIC ||
	    format != BSSH_EMULATOR_STATE_FORMAT || cols != p->screen.cols() ||
	    rows != p->screen.rows())
		return false;

	/* Everything is read into locals and checked before anything here
	 * changes, so a refusal leaves this terminal as it was. */
	bssh_screen mirror(cols, rows);
	for (int row = 0; row < rows; ++row) {
		for (int col = 0; col < cols; ++col) {
			bssh_cell_t cell;
			read_cell(in, cell);
			mirror.set_cell(row, col, cell);
		}
	}
	qint32 cursor_row = 0, cursor_col = 0;
	bool cursor_visible = true;
	in >> cursor_row >> cursor_col >> cursor_visible;
	mirror.set_cursor(cursor_row, cursor_col);
	mirror.set_cursor_visible(cursor_visible);

	qint64 base = 0;
	qint32 history = 0;
	in >> base >> history;
	if (history < 0 || history > 10000000) return false;
	QList<QList<bssh_cell_t> > lines;
	QList<bool> continuations;
	for (int i = 0; i < history && in.status() == QDataStream::Ok; ++i) {
		QList<bssh_cell_t> line;
		bool continuation = false;
		read_line(in, line);
		in >> continuation;
		lines.append(line);
		continuations.append(continuation);
	}

	QByteArray pending_output, pending_input, graphics_data;
	QByteArray apc_buffer, osc_buffer, selection_buffer, dcs_buffer;
	QString title, cursor_style;
	QList<int> kitty_stacks[2];
	qint32 modify_other_keys = 0, mouse_mode = 0, cursor_blink = -1, cursor_advance = 0;
	bool mouse_reporting = false, alt_screen = false, sync_output = false;
	bool graphics_abandoned = false, apc_oversized = false, osc_oversized = false;
	bool dcs_oversized = false, selection_oversized = false;
	QMap<QString, QString> graphics_controls;
	QStringList title_stack;
	in >> pending_output >> pending_input >> title >> title_stack >> kitty_stacks[0] >> kitty_stacks[1];
	if (title_stack.size() > BSSH_MAX_TITLE_STACK) return false;
	bool in_band_resize = false;
	bool alternate_scroll = true;
	in >> modify_other_keys >> mouse_reporting >> mouse_mode >> alt_screen >> sync_output >> in_band_resize
	   >> alternate_scroll;
	in >> graphics_data >> graphics_controls >> graphics_abandoned;
	in >> apc_buffer >> osc_buffer >> apc_oversized >> osc_oversized >> dcs_oversized
	   >> selection_buffer >> selection_oversized >> dcs_buffer;
	/* A keyboard stack is never empty: kitty_flags() reads its last. */
	if (kitty_stacks[0].isEmpty() || kitty_stacks[1].isEmpty()) return false;

	QHash<quint16, QString> links;
	qint64 link_bytes = 0;
	qint32 pending_count = 0;
	in >> links >> link_bytes >> pending_count;
	if (pending_count < 0 || pending_count > 1000000) return false;
	QList<bssh_emulator_private::link_range_t> pending_links;
	for (int i = 0; i < pending_count && in.status() == QDataStream::Ok; ++i) {
		qint32 row = 0, from = 0, to = 0;
		quint16 id = 0;
		in >> row >> from >> to >> id;
		pending_links.append({ row, from, to, id });
	}
	quint16 next_link_id = 0, open_link_id = 0;
	qint32 link_start_row = 0, link_start_col = 0;
	in >> next_link_id >> open_link_id >> link_start_row >> link_start_col;

	quint32 foreground = 0, background = 0;
	QRgb ansi[16];
	in >> foreground >> background;
	for (QRgb &colour : ansi) {
		quint32 value = 0;
		in >> value;
		colour = value;
	}
	in >> cursor_advance >> cursor_style >> cursor_blink;

	qint32 picture_count = 0;
	in >> picture_count;
	if (picture_count < 0 || picture_count > 100000) return false;
	QList<bssh_image_placement_t> pictures;
	for (int i = 0; i < picture_count && in.status() == QDataStream::Ok; ++i) {
		bssh_image_placement_t placement;
		qint32 id = 0, row = 0, col = 0, width = 0, height = 0, z = 0;
		in >> id >> row >> col >> width >> height >> z;
		read_image(in, placement.image);
		placement.id = id;
		placement.row = row;
		placement.col = col;
		placement.cols = width;
		placement.rows = height;
		placement.z = z;
		pictures.append(placement);
	}
	bool scheme_reports = false;
	QByteArray said;
	if (in.status() == QDataStream::Ok && !in.atEnd()) in >> scheme_reports >> said;
	if (in.status() != QDataStream::Ok || !in.atEnd()) return false;

	/* libvterm last of the checks: it commits when it accepts. */
	if (!vterm_import_state(p->vt, vterm.constData(), size_t(vterm.size()))) return false;

	p->screen = mirror;
	p->scrollback.clear();
	for (int i = 0; i < lines.size(); ++i) p->scrollback.push(lines.at(i), continuations.at(i));
	p->scrollback.set_base(base);

	p->pending_output = pending_output;
	p->pending_input = pending_input;
	p->title = title;
	p->title_stack = title_stack;
	p->kitty_stacks[0] = kitty_stacks[0];
	p->kitty_stacks[1] = kitty_stacks[1];
	p->modify_other_keys = modify_other_keys;
	p->mouse_reporting = mouse_reporting;
	p->mouse_mode = mouse_mode;
	p->alt_screen = alt_screen;
	p->graphics.data = graphics_data;
	p->graphics.controls = graphics_controls;
	p->graphics.abandoned = graphics_abandoned;
	p->apc_buffer = apc_buffer;
	p->osc_buffer = osc_buffer;
	p->apc_oversized = apc_oversized;
	p->osc_oversized = osc_oversized;
	p->dcs_oversized = dcs_oversized;
	p->selection_buffer = selection_buffer;
	p->selection_oversized = selection_oversized;
	p->dcs_buffer = dcs_buffer;
	p->links = links;
	p->link_bytes = link_bytes;
	p->pending_links = pending_links;
	p->next_link_id = next_link_id;
	p->open_link_id = open_link_id;
	p->link_start_row = link_start_row;
	p->link_start_col = link_start_col;
	p->foreground_rgb = foreground;
	p->background_rgb = background;
	for (int i = 0; i < 16; ++i) p->ansi[i] = ansi[i];
	p->pending_cursor_advance = cursor_advance;
	p->cursor_style = cursor_style;
	p->cursor_blink = cursor_blink;

	p->images.clear();
	for (const bssh_image_placement_t &placement : pictures) p->images.place(placement);

	/* A synchronised frame in progress keeps its hold, and its timeout. */
	p->in_band_resize = in_band_resize;
	p->alternate_scroll = alternate_scroll;
	p->scheme_reports = scheme_reports;
	p->take_extras(said);
	if (sync_output) p->begin_sync();
	else p->sync_output = false;

	/* And say it all again to whoever is watching. */
	if (!title.isEmpty()) emit title_changed(title);
	emit alternate_screen_changed(alt_screen);
	if (!cursor_style.isEmpty()) emit cursor_shape_changed(cursor_style);
	if (cursor_blink >= 0) emit cursor_blink_changed(cursor_blink != 0);
	emit scrollback_changed();
	emit images_changed();
	p->notify_damaged();
	return true;
}
