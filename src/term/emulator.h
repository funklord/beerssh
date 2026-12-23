#ifndef BSSH_EMULATOR_H
#define BSSH_EMULATOR_H

#include <QByteArray>
#include <QObject>
#include <QPoint>
#include <QRgb>
#include <QString>

#include <functional>

#include "term/extra_cursors.h"
#include "term/program_colours.h"
#include "term/term_features.h"

#include "term/image_store.h"
#include "term/screen.h"
#include "term/bidi.h"
#include "term/scrollback.h"

/*
 * A remote's URI as it should be SHOWN to somebody being asked whether to
 * open it -- which is not the same string as the one that gets opened.
 *
 * A URI is held up to 4096 characters (BSSH_MAX_LINK_CHARS), and the
 * convention's own document asks emulators to support at least 2083. Put
 * verbatim into a QMessageBox, 2083 characters is a dialog 14,211 pixels
 * wide -- measured, against an 800-pixel screen. The dialog exists so the
 * user can read where they are about to go, and one that cannot fit on
 * the screen has stopped doing that. Nothing hostile is needed: a signed
 * download link runs to hundreds of characters on an ordinary day.
 *
 * Elided in the MIDDLE, for the reason bssh_host_list gives and which is
 * sharper here than anywhere else: the two ends are what identify an
 * address. The scheme and host say who is being talked to and the tail
 * says what is being fetched, while the middle of a long query string is
 * the part nobody can read anyway. Eliding at the END would hide the tail
 * and eliding at the START would hide the HOST, which is the single most
 * important thing on the screen at that moment.
 *
 * Pure and here rather than inline in the dialog, so it can be tested
 * without showing a modal one.
 */
/*
 * How much of one to show. MEASURED rather than picked: with the same
 * 2083-character address, this dialog asks for 485px at 64 characters,
 * 700 at 96, 807 at 112 and 1130 at 160. 96 is the widest tried that
 * still sits inside an 800-pixel screen with margin, and an ordinary
 * address is shorter than it and so is shown untouched.
 */
const int BSSH_URI_PROMPT_CHARS = 96;
/*
 * And how much of one fits a MENU entry, which is a narrower question.
 *
 * The prompt above is a dialog that may be as wide as the screen; a
 * context menu opens where the press was and a phone gives it 360dp
 * total, so the same 96 would push the menu off the edge or elide it
 * again at a width nobody chose. 48 keeps an ordinary address whole --
 * `https://example.com/some/page' is 29 -- and cuts only the ones that
 * were never going to fit anywhere.
 */
const int BSSH_URI_MENU_CHARS = 48;
/*
 * How deep the kitty keyboard flags stack may go.
 *
 * The push had no bound: five bytes on the wire per entry, cleared only
 * by a reset, and the remote deciding how many. Same rule as the title
 * cap and the string payloads above it -- a buffer a remote can grow
 * needs a bound of this program's own, or the cap is back where it
 * started.
 *
 * Generous on purpose. A program nests these to save and restore its
 * keyboard mode around a subprocess; anything past a handful is not a
 * program keeping track of itself.
 */
const int BSSH_MAX_KITTY_STACK = 64;

/*
 * The kitty keyboard flags this terminal implements: 1, "disambiguate
 * escape codes", and none of the four above it (event types, alternate
 * keys, all keys as escapes, associated text). A program's flags are
 * masked to this as they are pushed or set, so the query reports what is
 * in force rather than what was asked for -- a program that pushed all
 * five and read them back was told it had event types it would never be
 * sent.
 */
const int BSSH_KITTY_SUPPORTED_FLAGS = 31;

/*
 * How much hyperlink text this terminal will hold at once, across all of
 * them.
 *
 * BSSH_MAX_LINK_CHARS bounds ONE uri and the id wrap bounds the COUNT at
 * 65535 -- and the product of two bounds is not a bound anybody would
 * choose: 65535 uris of 4096 QChars is about 536 MB, held for the life of
 * the session because `links` was never cleared. The commit that added
 * the per-uri cap said as much about the cap it replaced ("65535 times
 * that is not a limit") and then left the aggregate where it was.
 *
 * 8 MB, which sits beside the image store's 32 MB budget rather than
 * dwarfing it, and is far past what an ordinary session reaches: `ls
 * --hyperlink` over a large tree is file:// uris of a hundred characters
 * or so, tens of thousands of which still fit.
 */
const qint64 BSSH_MAX_LINK_BYTES = 8 * 1024 * 1024;

inline QString bssh_uri_for_prompt(const QString &uri, int max_chars) {
	if (max_chars <= 0 || uri.size() <= max_chars) return uri;

	/* The ellipsis is one of the characters, so the two halves share what
	 * is left rather than overrunning the budget by one. */
	const int keep = max_chars - 1;
	const int head = keep - keep / 2;

	return uri.left(head) + QString::fromUtf8("\xe2\x80\xa6") + uri.right(keep / 2);
}

struct bssh_emulator_private;

/*
 * bssh_emulator -- bytes from the SSH channel in, a screen out
 * (project.md sec 7).
 *
 * The parser is vendored libvterm, and no libvterm type appears in this
 * header -- the implementation is behind an opaque pointer for the same
 * reason bssh_ssh_session hides libssh: sec 16 lists the emulator choice
 * as an open decision, and it stays reversible only while nothing outside
 * emulator_vterm.cpp includes vterm.h.
 *
 * There is no PTY under this. The byte stream comes from the SSH channel
 * and nowhere else, on both platforms (sec 3, core principle 1).
 */
/*
 * A kitty desktop notification (OSC 99) as the program asked for it, its
 * text bounded and stripped. id is the program's i=, empty where it gave
 * none (answered as i=0). The rest are kitty's keys: a= (focus, report),
 * c= (report the close), u= (urgency 0 to 2), w= (expire after ms, -1
 * never), o= (always, unfocused, invisible) and the buttons.
 */
struct bssh_kitty_notification_t {
	QByteArray id;
	QString title;
	QString body;
	QStringList buttons;
	bool focus = true;
	bool report = false;
	bool close_report = false;
	int urgency = 1;
	int expire_ms = -1;
	QByteArray occasion = "always";
};
Q_DECLARE_METATYPE(bssh_kitty_notification_t)

class bssh_emulator : public QObject {
	Q_OBJECT

public:
	bssh_emulator(int cols, int rows, QObject *parent = nullptr);
	~bssh_emulator() override;

	/*
	 * Key entry points. The escape sequences a key produces depend on the
	 * terminal's current modes -- application cursor keys, application
	 * keypad, bracketed paste -- which only the emulator knows, so the
	 * translation belongs here and the bytes come out through the same
	 * output path as the emulator's own replies (sec 6.3).
	 *
	 * The tables behind this are libvterm's, not ours. Hand-writing an
	 * escape-sequence table for every key x modifier x mode combination
	 * is exactly the kind of thing the vendored library already gets
	 * right, and getting it subtly wrong is invisible until someone
	 * presses Shift-F7 in a full-screen editor.
	 */
	enum key_t {
		KEY_NONE,
		KEY_ENTER,
		KEY_TAB,
		KEY_BACKSPACE,
		KEY_ESCAPE,
		KEY_UP,
		KEY_DOWN,
		KEY_LEFT,
		KEY_RIGHT,
		KEY_INSERT,
		KEY_DELETE,
		KEY_HOME,
		KEY_END,
		KEY_PAGE_UP,
		KEY_PAGE_DOWN,
		/* Function keys are KEY_FUNCTION_BASE + n, for F1..Fn. */
		KEY_FUNCTION_BASE = 256
	};

	enum modifier_t {
		MOD_NONE  = 0x00,
		MOD_SHIFT = 0x01,
		MOD_ALT   = 0x02,
		MOD_CTRL  = 0x04,

		/*
		 * 0x10, not the kitty protocol's 8: the input router already
		 * keeps AltGr at 0x08 in the same byte. The kitty encoders
		 * translate it; everything else -- libvterm, modifyOtherKeys --
		 * never sees it, since neither has a Super.
		 */
		MOD_SUPER = 0x10
	};

	/*
	 * Keyboard-protocol state (sec 7.1, tier 2). Legacy terminal input
	 * cannot distinguish Ctrl+I from Tab, or Alt+x from Escape then x --
	 * these are the two protocols that fix that, and a remote program
	 * turns on whichever it prefers.
	 */
	/*
	 * Synchronised output, DEC 2026 (sec 7.1, tier 3). While a remote has
	 * it set, the screen is being rewritten and must not be painted
	 * half-done -- the tearing it removes is the flicker every full-screen
	 * app shows on a slow link.
	 */
	bool synchronised_output() const;

	/*
	 * The URI behind a cell's link id, or empty. Looked up rather than
	 * stored per cell, so a wrapped link costs two bytes a cell instead
	 * of a copy of the URL.
	 */
	QString link_uri(quint16 id) const;

	int kitty_keyboard_flags() const;

	/*
	 * How deep the kitty flags stack is. Exposed for the same reason
	 * scrollback().count() and images().count() are: a bound nothing can
	 * observe is a bound nothing can test.
	 */
	int kitty_stack_depth() const;

	/* How many hyperlink uris are held; see BSSH_MAX_LINK_BYTES. */
	int link_count() const;

	/*
	 * Base64 held for a kitty transmission still in flight; see
	 * BSSH_MAX_TRANSMISSION_BYTES.
	 *
	 * The third bound in this class to need an accessor before it could
	 * be tested at all. The difference between a bounded buffer and an
	 * unbounded one is not visible in what the terminal DRAWS -- both
	 * place no image -- it is only visible in what is being held.
	 */
	qint64 pending_transmission_bytes() const;
	int modify_other_keys_level() const;

	void send_key(int key, quint8 modifiers);
	void send_char(char32_t ch, quint8 modifiers);

	/*
	 * One key event carried whole, for the kitty keyboard protocol's modes
	 * above disambiguate (sec 7.1, tier 2): event types, alternate keys,
	 * every key as an escape code, and the text a key produced. send_key
	 * and send_char cannot express those -- a release, a repeat, a
	 * modifier key pressed on its own, the unshifted key behind a shifted
	 * character.
	 */
	enum event_type_t { EVENT_PRESS = 1, EVENT_REPEAT = 2, EVENT_RELEASE = 3 };

	/* The protocol's own numbers for the modifier keys themselves. */
	enum { KITTY_LEFT_SHIFT = 57441, KITTY_LEFT_CONTROL = 57442,
	       KITTY_LEFT_ALT = 57443, KITTY_LEFT_SUPER = 57444 };

	struct key_event_t {
		int key = KEY_NONE;             /* a functional key, or KEY_NONE */
		char32_t code = 0;              /* the UNSHIFTED key, for a text key */
		char32_t shifted = 0;           /* what shift made of it, when held */
		char32_t base = 0;              /* the key on a US PC-101 layout, 0 unknown */
		QList<uint> text;               /* the text the key produced */
		quint8 modifiers = 0;
		int type = EVENT_PRESS;
		int modifier_key = 0;           /* KITTY_LEFT_*, for a modifier alone */

		/*
		 * A keypad key's own kitty number (KP_0 57399 ... KP_BEGIN 57427),
		 * and whether it typed text. The protocol tells the keypad from
		 * the main block: its non-text keys are their own keys under any
		 * mode, its text keys only once every key is an escape.
		 */
		int keypad = 0;
		bool keypad_text = false;
	};

	/*
	 * Encodes the event under the kitty modes in force. True when it was
	 * sent, or deliberately not reported (a release nobody asked for);
	 * false leaves a press to send_key/send_char's legacy encoding, which
	 * is byte for byte what these modes keep for the keys they leave
	 * alone.
	 */
	bool send_key_event(const key_event_t &event);

	/*
	 * Whether a mode beyond disambiguate is in force, so the caller has to
	 * build whole events and send releases. With disambiguate alone, or
	 * nothing, send_key and send_char are the whole of it.
	 */
	bool wants_key_events() const;

	/*
	 * Wraps a paste in the bracketed-paste markers when the remote has
	 * asked for them. Bypassing this and writing the text straight to the
	 * channel is what makes a paste into vim indent itself to death.
	 */
	void send_paste(const QString &text);

	/*
	 * Whether the remote has asked for bracketed paste (DEC 2004) and
	 * this terminal let it -- libvterm's own record, so a reset or a
	 * switched-off feature reads as off. While it is on, a newline in a
	 * paste is text the shell holds until Enter rather than Enter itself
	 * (sec 6.4).
	 */
	bool bracketed_paste() const;

	/*
	 * Mouse, forwarded to the remote when it has asked for it (sec 7.1,
	 * tier 1). The encoding -- X10, SGR 1006, which buttons, whether
	 * motion counts -- is libvterm's, and it tracks which modes the
	 * remote enabled, so this is a pass-through rather than a second
	 * implementation.
	 */
	bool mouse_reporting() const;

	/* Mode 1003: the remote wants the pointer with no button held as well. */
	bool mouse_wants_motion() const;

	/* The last OSC 7 the shell sent, as it sent it; empty if none. */
	QString reported_directory() const;
	/*
	 * `pixel`, where the view knows it, is the pointer from the grid's
	 * top left: what DECSET 1016 reports in place of the cell.
	 */
	void send_mouse_move(int row, int col, quint8 modifiers, QPoint pixel = QPoint(-1, -1));
	void send_mouse_button(int button, bool pressed, quint8 modifiers);

	/*
	 * Whether the remote is on the ALTERNATE screen -- vim, less, htop
	 * (sec 7). Nothing scrolls off it, so while it is up the scrollback
	 * holds the SHELL's output rather than the program's, and a view
	 * that scrolls back into it draws two programs at once.
	 */
	bool alternate_screen() const;

	/* DEC 1007: whether the wheel is arrow keys on the alternate screen. */
	bool alternate_scroll() const;

	/* OSC 22's current pointer name; empty for the terminal's own. */
	QString pointer_shape() const;

	/*
	 * kitty's Unicode placeholders: the picture a virtual placement
	 * (a=p,U=1) shows, and the cells it is laid over. A placement id of 0
	 * takes any of the image's. False when there is none.
	 */
	bool kitty_virtual_placement(int image_id, int placement_id, QImage *image, int *cols, int *rows) const;

	/*
	 * Each command a shell marked with OSC 133 (sec 7.0e): the line its
	 * prompt started on, counted as the view counts lines (the history's
	 * base, then the history, then the screen), and the exit status its
	 * D reported, -1 where none came. Oldest first, at most
	 * BSSH_MAX_COMMAND_MARKS; forgotten when the terminal is resized,
	 * since lines are counted again then, and on a reset.
	 */
	struct command_mark_t {
		qint64 line;
		int status;
	};
	QList<command_mark_t> command_marks() const;

	/*
	 * OSC 99's answers back to the program, in kitty's words: a
	 * notification activated (button 0) or one of its buttons pressed,
	 * one closed, and which are still up. And what p=? says is supported,
	 * set by whoever shows them; without it the answer names title and
	 * body only.
	 */
	void answer_kitty_notification(const QByteArray &id, int button);
	void report_kitty_notification_closed(const QByteArray &id);
	void answer_notifications_alive(const QByteArray &id, const QList<QByteArray> &alive);
	void set_kitty_notification_support(const QByteArray &keys);

	/*
	 * Whether the program runs on this machine, so kitty graphics may name
	 * a file or shared memory to read (t=f, t=t, t=s), as kitty, Ghostty
	 * and WezTerm allow. Off by default and over SSH, where a path would
	 * name a file here, not on the server.
	 */
	void set_local_media(bool local);

	/*
	 * Whether the shell's prompt now waiting asked for a click on it to
	 * move the cursor there (OSC 133 A with kitty's click_events=1 or 2),
	 * as kitty and Ghostty do it: by arrow keys. Off once the command
	 * starts (C) or ends (D).
	 */
	bool clicks_move_cursor() const;

	/* BDSM set (CSI 8 h): right-to-left text is reordered where it is drawn. */
	bool bidi_implicit() const;
	/* The direction of a paragraph as SCP and DEC 2501 set it. */
	bssh_bidi_paragraph_t bidi_paragraph() const;

	/* OSC 9;4's state and percent, as progress_changed() last said. */
	int progress_state() const;
	int progress_percent() const;

	/*
	 * Focus reporting, DEC mode 1004 (sec 7.1, tier 1).
	 *
	 * The remote asks to be told when the terminal gains and loses focus,
	 * and an editor uses it to reload a file changed underneath it -- vim
	 * with autoread, and every editor with a "check for external changes"
	 * behaviour. libvterm parses the mode and emits the reports; nothing
	 * was telling it, so the mode could be enabled and no report ever
	 * followed, which looks to the remote exactly like a terminal that
	 * does not support it.
	 *
	 * Silent unless the remote asked: libvterm writes nothing when the
	 * mode is off, so callers say what happened and never check first.
	 */
	void set_focused(bool focused);

	/*
	 * Put every MODE back the way a terminal starts, and leave the screen
	 * and the scrollback alone (sec 5.3).
	 *
	 * A reconnect keeps this emulator on purpose, so the user keeps their
	 * history across a drop -- but the shell that comes back is genuinely
	 * new and set none of the modes the old one's programs did. Left
	 * alone they carry over: mouse reporting, so every click writes a
	 * report onto a command line that never asked; bracketed paste, so a
	 * paste arrives wrapped in markers the new shell prints; application
	 * cursor keys, so the arrows send bytes it does not know; and the
	 * alternate screen, so a link that dropped while an editor was up
	 * comes back with the shell drawing into the editor's buffer and the
	 * history hidden behind it.
	 */
	void reset_modes();

	void feed(const QByteArray &bytes);

	/*
	 * Bytes fed while quiet are a replay of what a program wrote while
	 * nobody watched (sec 5.6): drawn, but what they ask is not answered --
	 * the answer would be typed into whatever runs now -- their bell does
	 * not ring, and their clipboard write is not made. Keys pressed are
	 * never fed, so they still go.
	 */
	void set_quiet(bool quiet);
	void resize(int cols, int rows);

	const bssh_screen &screen() const;

	/*
	 * Images placed on the grid (sec 7.1, tier 4). The store is the
	 * emulator's, like the screen: the view renders it and owns none of
	 * it, so a view can be destroyed and rebuilt without losing images.
	 */
	const bssh_image_store &images() const;

	/*
	 * How many bytes of decoded image this terminal keeps once pictures
	 * have scrolled off (bssh_image_store::set_memory_budget). The user's,
	 * from the settings page: "a settable static amount per terminal",
	 * the holder's answer of 2026-09-26.
	 */
	void set_image_budget(qint64 bytes);

	/*
	 * Lines that have scrolled off the top (sec 7). The view reads this
	 * to render a scrolled-back position; nothing else writes it.
	 */
	const bssh_scrollback &scrollback() const;

	/*
	 * Puts a kept history in front of whatever this terminal has scrolled
	 * off so far (bssh_kept_scrollback), for a host that keeps it. Called
	 * as the session is made, before any output.
	 */
	void restore_history(const bssh_scrollback &kept);

	/*
	 * One line onto the bottom of the history, as though it had scrolled
	 * off the top: what a kept session's host sends of the lines a client
	 * missed (sec 5.6). The second takes the host's cells, converted by the
	 * rule this terminal's own are.
	 */
	void push_history(const QList<bssh_cell_t> &line, bool continuation);

	/*
	 * The history as it was, `kept`, in place of what it is now, rewrapped
	 * to this terminal's width: for a history this terminal's own resize
	 * changed while the host was not there to agree (sec 5.6). Pictures
	 * scrolled off go, having been placed against the history replaced.
	 */
	void replace_history(const bssh_scrollback &kept);
	void push_history(const struct bssh_screen_cell *cells, int count, bool continuation);

	/*
	 * Drop the history, announcing it (sec 6.4). The REMOTE can already
	 * ask for this -- ED 3 is what `clear` sends -- and nothing local
	 * could, so a user who wanted their scrollback gone had to hope the
	 * far end cooperated.
	 *
	 * One implementation with two callers rather than two clears: the
	 * announcement is the half that is easy to forget, and a view holding
	 * a scroll offset into a history that has just gone is the defect
	 * on_sb_clear's own comment describes.
	 */
	void clear_scrollback();

	/*
	 * Whether a LIVE SCREEN row is the tail of the row above it -- one
	 * logical line that ran past the right edge, not two lines.
	 *
	 * Asked of libvterm rather than mirrored: it already tracks this per
	 * row and answers from its own state, so a copy of it here would be
	 * a second thing to keep in step for no gain. The scrollback's half
	 * of the same question is bssh_scrollback::is_continuation, which
	 * must be stored because those rows have left libvterm's screen.
	 */
	bool row_is_continuation(int row) const;
	void set_scrollback_lines(int lines);

	/*
	 * Cell size in pixels, which the emulator cannot work out for itself
	 * and needs in order to turn an image's pixel dimensions into a cell
	 * footprint. The view is the only thing that knows it, so the view
	 * tells it -- and must, or images land with a zero-cell footprint.
	 */
	void set_cell_pixels(int width, int height);
	int cell_pixel_width() const;
	int cell_pixel_height() const;

	/*
	 * The media APC (doc/terminal-standards.md, "Proposed: video and
	 * audio"). What a=q answers after "a=q;" -- empty for no answer, the
	 * terminal then looking like one that has never heard of it -- and
	 * how long until a stream is heard up to a sample (ms; 0 now, -1
	 * unknown), which is what a=at waits on. The session supplies both:
	 * the sound is its to play.
	 */
	void set_media_capabilities(const QByteArray &answer);
	void set_media_clock(const std::function<qint64(int stream, qint64 sample)> &wait_ms);

	/* Whether input is held for an a=at frame now. */
	bool holding_for_media() const;

	/* Whether a large picture is being decoded elsewhere, input waiting behind it. */
	bool decoding_picture() const;

	/*
	 * The colours this terminal is actually painted in, so it can answer
	 * OSC 10 and OSC 11 truthfully (sec 7.1).
	 *
	 * Told rather than looked up, for the same reason set_cell_pixels is:
	 * the scheme belongs to the view, and an emulator that reached for a
	 * widget to answer a question would be a model reaching into a view.
	 * Told on the same events, too -- appearance changes and rebuilds --
	 * so the answer moves with the theme.
	 */
	void set_colours(QRgb foreground, QRgb background);

	/* The cursor's, for OSC 12's query, told the same way. */
	void set_cursor_colour(QRgb cursor);

	/*
	 * The host's low sixteen, so OSC 4 can say what an index means
	 * (sec 7.1). Everything from 16 up is a formula shared with the
	 * renderer rather than a copy kept here.
	 *
	 * This is the half of the palette a client cannot guess. 16 to 255
	 * are identical on every terminal; 0 to 15 are the user's scheme,
	 * and a client that quantises its own colours against xterm's
	 * defaults gets a plausible-looking wrong answer for every one of
	 * them -- the failure nobody reports because it just looks a bit
	 * off.
	 */
	void set_palette(const QRgb *ansi);

	/* What the program has set over those, and said at each change by
	 * program_colours_changed(); and the cursors it has added. */
	const bssh_program_colours_t &program_colours() const;
	const bssh_extra_cursors_t &extra_cursors() const;

	/*
	 * The TERM the app is telling the remote (sec 10.2). Mirrored here
	 * only so XTGETTCAP's TN answers with the same string: a terminal
	 * that names itself one thing in the environment and another when
	 * asked directly is worse than one that will not say.
	 */
	void set_term_name(const QString &term);

	/*
	 * Which of sec 7.1's extensions this terminal speaks. Everything on
	 * by default; this exists to turn things OFF, so that a TUI can be
	 * run against a terminal that really lacks a feature rather than
	 * against its own idea of one.
	 *
	 * Switching one off silences what the terminal ANSWERS about it as
	 * well as what it does -- an extension that is off but still
	 * advertised is the failure sec 7.1 records for DEC 2026, where a
	 * client was told the mode existed and the implementation behind it
	 * was never reached.
	 */
	void set_features(const bssh_term_features_t &features);
	const bssh_term_features_t &features() const;

	/*
	 * Whether this host may set the clipboard (OSC 52), so that a program
	 * asking is told so. The asking for permission itself is the window's,
	 * where the write is made; a terminal never told says it may not.
	 */
	void set_clipboard_writable(bool writable);

	/*
	 * Sends `text` as the answer to a clipboard_read_requested() for
	 * `which`, as OSC 52 with the text in base64. The window calls it
	 * only once the person has said yes to that one query.
	 */
	void answer_clipboard_read(char which, const QString &text);

	/* The most an OSC 52 write may carry, and a read may be sent; bytes of UTF-8. */
	static const int MAX_CLIPBOARD_BYTES = 64 * 1024;

	/*
	 * Bytes the terminal owes the remote: answers to device-status and
	 * primary-attribute queries, and later the mouse and bracketed-paste
	 * reports. A caller that never drains this hangs any program that
	 * asks the terminal a question and waits for the reply -- which is
	 * most full-screen editors, at startup.
	 */
	QByteArray take_output();

	/*
	 * The whole terminal as bytes, for moving a session to another
	 * process (project.md sec 8.4): libvterm's parser, state and both
	 * screens (vterm-patch/0008), and this layer's own -- the cells as
	 * shown with their hyperlinks, the scrollback, the pictures (decoded,
	 * spilled ones read back), the modes it tracks, the colours the remote
	 * set, and any sequence split across reads.
	 *
	 * The receiving emulator must be the same size and the same build:
	 * import_state() refuses anything else and changes nothing when it
	 * does. Settings the receiver applies itself -- the terminal name,
	 * the features, the cell size, the scrollback length -- are not
	 * carried. On success it repaints and repeats the title, the screen
	 * in use and the cursor the remote asked for.
	 */
	QByteArray export_state();
	bool import_state(const QByteArray &state);

	/*
	 * The terminal as sequences any terminal reads: the history and the
	 * screen as text with its colours and attributes, the screen in use,
	 * the cursor, the modes a program set (asked of libvterm as DECRQM
	 * asks), the keyboard protocols and the title. What a taker feeds to
	 * a fresh emulator when export_state() came from a build it cannot
	 * read -- an older or newer libvterm layout -- so a session moved
	 * across versions keeps its screen (the holder, 2026-12-15). Not
	 * carried: pictures, links, scroll margins, the saved cursor, and the
	 * shell's screen under a program's own, which libvterm alone holds.
	 */
	QByteArray export_rendering();

signals:
	/* The screen changed; repaint. Coalesced by the view, not here. */
	void damaged();

	/*
	 * Which rows changed, emitted just before each damaged(): a view
	 * repaints those rather than everything (sec 9.5a). Anything that
	 * is not a run of rows -- a resize, a reset, a picture -- reports
	 * them all.
	 */
	void rows_damaged(int first_row, int last_row);

	/*
	 * Rows first..last moved by delta, every column, emitted before the
	 * rows_damaged() of the same change, whose rows are already in the
	 * coordinates after it. A view moves the pixels it has and repaints
	 * only the damaged rows (sec 9.5a). Never inside a synchronised frame.
	 */
	void rows_scrolled(int first_row, int last_row, int delta);

	/* One command of a file transfer, the payload of an OSC 5113. */
	void file_transfer_received(const QByteArray &payload);

	/* One command of kitty's drag and drop, the payload of an OSC 72. */
	void drag_command_received(const QByteArray &payload);

	/* See program_colours(). The rows are damaged after it. */
	void program_colours_changed();

	/* OSC 0/2. Feeds the tab label and, on desktop, the window title. */
	void title_changed(const QString &title);

	/*
	 * OSC 7 -- "file://host/path", the shell saying where it is -- or
	 * iTerm2's OSC 1337 CurrentDir, given here in the same form. Kept as
	 * reported_directory(); what a file dropped on the terminal is copied
	 * to where nothing better is known (sec 6.4).
	 */
	void working_directory_reported(const QString &url);

	void bell();

	/*
	 * OSC 9 (iTerm2's) or OSC 777;notify (urxvt's and VTE's): a program
	 * asking for a desktop notification, typically that a job is done.
	 * `title` is empty for OSC 9, which has none. A REQUEST, as the
	 * clipboard's is: bounded and stripped of control characters here,
	 * and whether and when it is shown is decided where the session and
	 * the screen are known (sec 7.0d).
	 */
	void notification_requested(const QString &title, const QString &body);

	/*
	 * OSC 99, kitty's notifications, whole: a request (shown or not where
	 * the session decides), a close of one shown before, and a question
	 * which of them are still up, answered by answer_notifications_alive().
	 */
	void kitty_notification_requested(const bssh_kitty_notification_t &notification);
	void kitty_notification_close_requested(const QByteArray &id);
	void kitty_notifications_alive_asked(const QByteArray &id);

	/*
	 * OSC 9;4, a program's progress (ConEmu's, which Windows Terminal,
	 * winget, cargo and systemd send): state 0 none, 1 going, 2 failed,
	 * 3 going with no measure, 4 paused; percent 0 to 100.
	 */
	void progress_changed(int state, int percent);

	/* The media APC's sound, for whoever plays it. */
	void media_stream_opened(int stream, int rate, int channels);
	void media_pcm(int stream, const QByteArray &pcm);
	void media_stream_closed(int stream);

	/*
	 * The remote asked to put text on the user's clipboard (OSC 52, sec
	 * 7.1). A REQUEST, not an instruction: whether it is honoured is the
	 * host's per-host setting, and the decision is made where the setting
	 * is known rather than here. The emulator's job is to parse the
	 * sequence and say what it asked for.
	 *
	 * The read half is clipboard_read_requested, below.
	 */
	void clipboard_write_requested(const QString &text);

	/*
	 * A program asked to be SENT a clipboard (OSC 52 with "?"): `which`
	 * is its letter, c for the clipboard, p or s for the primary
	 * selection. An exfiltration channel for whatever was last copied,
	 * so nothing is sent from here: the window answers through
	 * answer_clipboard_read() only where the host may ask and the person
	 * says yes to this query, having seen what would go (sec 7.1, *OSC
	 * 52, reviewed*). Unanswered, the program hears nothing, which is
	 * what a terminal without the feature says.
	 */
	void clipboard_read_requested(char which);
	void output_ready();

	/* An image arrived or was removed; the view repaints. */
	void images_changed();

	/* The view gave a new size of a cell in pixels, for the program to be told. */
	void cell_pixels_changed();

	/* A line entered or left the scrollback. */
	void scrollback_changed();

	/*
	 * The remote moved between the primary and the alternate screen.
	 * A signal rather than something to notice on the next damage: what
	 * depends on it is the view's scroll position, and a program that
	 * takes the screen and has not drawn yet gives no damage to notice
	 * it on.
	 */
	void alternate_screen_changed(bool alternate);

	/*
	 * The remote changed the cursor's shape or blink with DECSCUSR (sec
	 * 6.4). A signal rather than a screen property, because the shape is a
	 * choice about how the cursor is DRAWN rather than a cell that damage
	 * would carry -- vim asks for a bar in insert mode and a block in
	 * normal, and the view paints it. The style is "block", "underline" or
	 * "bar", matching the preset's own vocabulary.
	 */
	void cursor_shape_changed(const QString &style);
	void cursor_blink_changed(bool blink);

	/*
	 * The remote turned reverse video on or off with DECSCNM (CSI ?5h/l),
	 * which flips the whole screen's foreground and background (sec 6.4).
	 * A signal because it is a rendering choice for the view, not a cell
	 * the damage machinery would carry -- the screen contents do not
	 * change, only how they are painted.
	 */
	void reverse_video_changed(bool reverse);

	/*
	 * OSC 22: the mouse pointer a program asks for over its screen, by
	 * name (CSS's names, and the X11 cursor-font names xterm takes).
	 * Empty: the terminal's own.
	 */
	void pointer_shape_changed(const QString &name);

private:
	bssh_emulator_private *m_private;
};

#endif /* BSSH_EMULATOR_H */
