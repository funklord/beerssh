#ifndef BSSH_MAIN_WINDOW_H
#define BSSH_MAIN_WINDOW_H

#include <QDeadlineTimer>
#include <QHash>
#include <QJsonObject>
#include <QPoint>
#include <QSizePolicy>
#include <QString>
#include <QPointer>
#include <QWidget>

#include <functional>

#include "ssh/working_directory.h"
#include "model/app_settings.h"
#include "ui/layout_manager.h"
#include "model/arrangement.h"
#include "model/tty_transfer.h"
#include "ui/input_mode.h"
#include "ui/long_press.h"
#include "ui/terminals_panel.h"

#include "input/input_router.h"
#include "softkeys/focus_target.h"
#include "ssh/ssh_session.h"

class QAction;
class QDialog;
class QLabel;
class QMenuBar;
class QTabBar;
class QBoxLayout;
class QHBoxLayout;
class QVBoxLayout;
class QListWidget;
class QStackedWidget;
class QKeyEvent;
class QDragEnterEvent;
class QShowEvent;
class QScreen;
class QDropEvent;
class QMimeData;
class bssh_host_editor;
class bssh_preset_editor;
class bssh_host_list;
class bssh_layout_manager;
class bssh_ordered_window;
class bssh_pane_container;
class bssh_tab_drop;
class bssh_pane_bar;
class bssh_pointer_focus;
class qtkit_find_bar;
class sk_key_row;
class sk_keyboard;
class sk_keyboard_switch;
class bssh_profile_store;
class bssh_session_dialog;
class bssh_password_prompt;
class bssh_session;
class bssh_workspace_drop;
class bssh_session_registry;
class bssh_terminal_view;

#include "model/profile.h"

/*
 * bssh_main_window -- the top-level window.
 *
 * A plain QWidget, deliberately, not a QMainWindow: the menubar/toolbar/
 * statusbar/dock scaffolding QMainWindow brings is desktop furniture that
 * has to be fought on a phone, and this window has to be the same widget
 * on both (project.md sec 1). The sibling fuzzypickles GUI made the same
 * call for the same reason.
 *
 * At M1 it holds one terminal view, one session and a status line. The
 * tab bar and the pane tree arrive at M7/M8, at which point sessions move
 * into bssh_session_registry and this window stops owning one -- the
 * pointer below is M1 scaffolding, not the design (sec 3, core principle
 * 2).
 */
/* Where a window of `size` let go at `at` goes: there, moved onto the screen. */
QPoint bssh_fit_on_screen(const QPoint &at, const QSize &size);

class bssh_main_window : public QWidget {
	Q_OBJECT

public:
	/*
	 * launch is the session the command line asked for (sec 8.6), already
	 * assembled by main(): a destination, a saved session, or a local
	 * shell carrying a command, a working directory and a title.
	 *
	 * A default-constructed profile means it asked for none, and the
	 * window comes up on the front door (sec 8.5). It used to be a bare
	 * [user@]host[:port] string that this window parsed itself; a profile
	 * carries the other five things -e and --title and --hold have to say,
	 * and the parsing moved to bssh_profile_t::from_target where both
	 * readers of a destination can share it.
	 */
	explicit bssh_main_window(const bssh_profile_t &launch = bssh_profile_t(),
	                           QWidget *parent = nullptr);
	~bssh_main_window() override;

	/*
	 * The sessions this window is a view onto (sec 8.4). Process-wide and
	 * shared with every other window; a window never owns it.
	 *
	 * Exposed because a test drives sessions through the window it is
	 * asserting on, and because this is what a second window will be
	 * handed. Reaching for it with findChild() worked only while the
	 * window owned one, which is the arrangement being undone here.
	 */
	bssh_session_registry *registry() const { return m_registry; }

	/*
	 * The host and preset rows this window reads and writes. Process-wide
	 * and shared with every other window, exactly like the registry above
	 * -- the window owns neither.
	 *
	 * It DID own one, and that was the bug: two stores over one hosts.ini
	 * are two full-file writers with no reader between them, so a host
	 * saved in one window was erased by the next save in another, and
	 * both windows minted the same id for a new host (sec 8.4).
	 *
	 * Exposed for the same reason: an edit to a row has to reach the
	 * sessions already open on it, and that wiring cannot be asserted on
	 * without the store the window actually listens to. A second store
	 * pointing at the same file is a different object and emits nothing
	 * this window hears, so the test would pass against no wiring at all.
	 */
	bssh_profile_store *profile_store() const { return m_profile_store; }

	/*
	 * The panes this window is showing. Exposed for the same reason the
	 * two above are: the invariant worth asserting after a session closes
	 * is that no VIEW is left attached to it, and "the app did not crash"
	 * cannot express that -- reading freed memory usually returns stale
	 * bytes rather than faulting, so a survival test passes against the
	 * bug it was written for.
	 */
	bssh_pane_container *panes() const { return m_panes; }

	/* What the panes are built from: the tree, each pane's tabs (sec 8.3). */
	bssh_layout_manager *layout_manager() const { return m_layout; }

	/*
	 * The terminals this window HOLDS, in tab order -- panes and tabs
	 * together. Exposed for the same reason as the three above, and for
	 * one of its own: since a pane and a tab became different states
	 * (sec 8.3), counting the tab bar no longer answers "how many
	 * terminals does this window have", and several tests were asking
	 * it that way. A proxy that stops being a proxy is worse than no
	 * accessor, because the tests go on passing while measuring
	 * something else.
	 */
	QList<bssh_session *> shown_sessions() const { return m_shown; }

	/*
	 * The status line's text, before eliding.
	 *
	 * Exposed for the same reason as the four above, and it had none at
	 * all until a defect needed one: this line composes what it says from
	 * the CURRENT session and an error string set from anywhere, so
	 * whether a message belongs to the session it is printed beside is a
	 * question only the composed text can answer. The label is elided to
	 * the window width, so reading the widget would assert about layout
	 * rather than about attribution.
	 */
	QString status_text() const { return m_status_text; }

	/*
	 * What closing the window should do when sessions are still
	 * connected. A pure decision, separated from the dialog that asks it,
	 * so the policy can be tested without a message box on screen -- and
	 * so the Android back-button path can reuse it later.
	 */
	enum close_action_t {
		CLOSE_AND_QUIT,      /* nothing live; ordinary close */
		CLOSE_TO_BACKGROUND, /* keep sessions running, no window */
		ASK_FIRST            /* live sessions and no remembered answer */
	};

	/*
	 * way_back false -- no tray to come back from -- never answers
	 * CLOSE_TO_BACKGROUND: a hidden window there is a process nobody can
	 * reach, so it asks, and the prompt does not offer it.
	 *
	 * keep_sessions false -- the setting off, the desktop default -- closes
	 * and does not ask: closing a window closes what it shows.
	 */
	static close_action_t close_action(bool sessions_live, bool remembered_background,
	                                   bool way_back = true, bool keep_sessions = true);

	/* Put out of sight by "Keep running", waiting for the way back (sec 5.5). */
	bool is_in_background() const { return m_in_background; }

	/* The tray's way back: a window put out of sight comes back. */
	void come_back();

	/*
	 * Which front door to show (sec 8.5). A capability question, like the
	 * key row's: a convertible in tablet mode wants the touch list, and a
	 * phone docked with a keyboard and a monitor does not.
	 */
	enum front_door_t {
		FRONT_DOOR_SESSION_DIALOG, /* PuTTY-shaped, for pointer + keyboard */
		FRONT_DOOR_HOST_LIST       /* full-bleed list, for a thumb */
	};

	static front_door_t front_door_for(bool touch_primary);

	/*
	 * Whether this device opens a local shell at startup rather than its
	 * configuration (sec 2). Desktop does; touch does not, because an
	 * Android app sandbox has no userland worth driving a shell from.
	 *
	 * Static and beside front_door_for() for the same reason: it is a
	 * decision about the device, testable without building a window.
	 */
	static bool opens_a_local_shell(bool touch_primary);

	/*
	 * Whether this paste should be asked about first (sec 6.4).
	 *
	 * A pure decision, separated from the dialog that asks it, the same
	 * way close_action() is -- so the rule can be tested without a
	 * message box on screen, and so there is one rule rather than one per
	 * place a paste can start.
	 *
	 * More than one LINE, not merely a trailing newline: copying a
	 * command with its line ending is the ordinary case, and a warning
	 * that fires on it is a warning people turn off -- after which it
	 * protects nobody from the case that matters, which is several
	 * commands arriving at once.
	 *
	 * And not while the remote has bracketed paste on: the shell then
	 * holds every line for Enter, so nothing runs unread and the
	 * question only stands between the user and an ordinary paste --
	 * which is what Konsole does, and what the holder met (2026-11-20).
	 */
	static bool paste_needs_confirming(const QString &text, bool warn_enabled,
	                                   bool bracketed);

	/*
	 * Whether the front door is what is on screen. Exists because its
	 * absence was not caught by anything: the widgets were tested and
	 * screenshotted on their own, so a window that never built them
	 * looked fine everywhere except on a device.
	 */
	bool showing_front_door() const;

	/*
	 * Android's Back with nothing open over the window (sec 8.5): the forms'
	 * keyboard put away, a search on the host list cleared, the page left
	 * for the one it was opened from, the terminal for the host list. False
	 * where there is nothing to leave, which leaves the app. qtkit's Back
	 * asks it (ui/back_key.h), and so does a Back sent to the window.
	 */
	bool back_step();

	/*
	 * Brings up whichever front door this device built (sec 8.5). The
	 * configuration must be reachable from a terminal on both platforms,
	 * and on desktop the terminal is now where the app starts.
	 *
	 * Public because it is a window ACTION rather than an internal step:
	 * the terminal's context menu raises it, and so must anything else
	 * that offers the settings.
	 */
	void show_front_door();

	/* Puts it away without touching whatever is behind it. */
	void hide_front_door();

	/*
	 * One page of the touch front door's settings, by the name its row
	 * shows -- as a tap on that row would. False where there is no such
	 * row, which includes a desktop's front door, which has none.
	 */
	bool open_settings_section(const QString &name);

	/*
	 * Adds a session to the visible panes rather than replacing them
	 * (sec 8.3's "move to split"). Separate from show_session because a
	 * tab click that silently split the window would be one click doing
	 * two things. Public because it is the tab menu's Show beside current,
	 * a window action -- and the store screenshots' split view is that
	 * action, taken the way the phone takes it.
	 */
	void split_with(bssh_session *session);

	/*
	 * The on-screen keyboard's own hide key: put away, and remembered as
	 * the user's choice so the next settings pass does not bring it back.
	 * Public for the store screenshots' split view, which is two panes
	 * on a phone only with the keyboard down.
	 */
	void hide_keyboard();

	/*
	 * Imports the preset file this app was launched to open, if any
	 * (sec 10.5). Called by main() rather than from the constructor, and
	 * deliberately: it can put a modal dialog on screen, and --self-test
	 * runs with nobody to dismiss one. Constructing a window that may
	 * block forever is a window CI cannot check -- which is exactly what
	 * happened the first time this ran from the constructor.
	 */
	void import_launch_document();
	void open_document(const QString &document);

	/*
	 * Opens what this device starts with: a local shell on desktop, and
	 * nothing on touch (sec 2).
	 *
	 * Called by main() rather than from the constructor, for the same
	 * reason import_launch_document() is -- and the reason was learned
	 * here the hard way. Opening it in the constructor forked a real
	 * shell for every bssh_main_window anything built, including the
	 * fifteen the test suite constructs and the one --self-test makes;
	 * and since a live session asks the platform to stay resident,
	 * quitOnLastWindowClosed went false and the smoke test never
	 * returned. A window is a widget tree, not a running program.
	 */
	void open_default_session();

	/*
	 * Makes the window a grid of `cols` by `rows` terminals of the
	 * profile its first session was opened on (--grid, and New Window
	 * Grid): that one and as many more, each connecting, laid out as
	 * rows of panes. What the window is too small to show becomes tabs,
	 * as any layout does (sec 8.2).
	 */
	void open_grid(int cols, int rows);

	/*
	 * Makes this an ordered window (sec 8.1a): the list `name` in a grid of
	 * `places`, or of the list's own where that is not valid. False when
	 * another window is showing it, which comes to the front instead.
	 */
	bool open_ordered(const QString &name, const QSize &places, bool last_asked = false,
	                  const QHash<QString, bssh_session *> &taken = {});
	bssh_ordered_window *ordered() const { return m_ordered; }
	/* Asks for a name and a grid, and opens a window of them. */
	void open_ordered_window();
	void open_ordered_window(const QString &name, const QSize &places);

	/*
	 * The settings of the saved host behind `session`, opened to change:
	 * the host page on a phone, the configuration window loaded with it
	 * on a desktop. Nothing for a session with no saved host.
	 */
	void show_host_settings(bssh_session *session);

	/*
	 * The window size that gives each of a `cols` by `rows` grid of
	 * terminals `each` cells, kept on the screen this window is on.
	 */
	QSize size_for_grid_of(int cols, int rows, const QSize &each);

	/*
	 * Reopens the hosts a previous run left open (sec 8.4), unconnected.
	 *
	 * Called by main() and not by the constructor, and it joins the other
	 * two above for the reason they give: it creates sessions, and the
	 * fifteen windows the test suite builds have no business reopening
	 * whatever the person running them last had on screen. main() also
	 * knows the one thing this cannot: whether the command line already
	 * named a session, in which case a restore would bury it under the
	 * tabs from last time.
	 */
	void restore_layout();

	/* Every saved window: this one here, the rest in programs of their own. */
	void restore_windows();

	/* Whether this window has anything to show. */
	bool has_sessions() const { return !m_shown.isEmpty(); }

	/*
	 * How big this window has to be for a terminal of cols x rows
	 * (sec 8.6's --geometry).
	 *
	 * Cells, because that is what a terminal is measured in: xterm has
	 * counted its geometry this way since 1984, and a pixel size means a
	 * different grid on every font and every display scale. The cell
	 * comes from the focused view where there is one, so the answer
	 * follows the font that view actually resolved (sec 9.5), and from a
	 * throwaway view of the same class where there is not -- rather than
	 * from a second copy of the metrics arithmetic, which would be free
	 * to disagree with the one that draws.
	 *
	 * The chrome around the grid -- tab bar, status line, key row, the
	 * pane's own border -- is whatever this window is currently wrapping
	 * around its terminal, measured rather than enumerated: it is the
	 * difference between the window and the view inside it, which needs
	 * no list of the widgets in between and cannot go stale when one is
	 * added. Only what is SHOWING counts, which is the point -- a window
	 * with one tab hides its tab bar (sec 8.3), and reserving a strip for
	 * one would make every --geometry a row short.
	 *
	 * Not const: it activates the layout, because main() asks before the
	 * window has ever been shown and an unlaid-out window has no idea how
	 * big anything in it is.
	 */
	QSize size_for_grid(int cols, int rows);

protected:
	void changeEvent(QEvent *event) override;
	void keyPressEvent(QKeyEvent *event) override;

	/*
	 * Watches the tab bar for sec 8.3's middle-click close, which QTabBar
	 * raises no signal for -- tabCloseRequested comes from its own close
	 * button and from nothing else.
	 */
	bool eventFilter(QObject *watched, QEvent *event) override;
	void closeEvent(QCloseEvent *event) override;

	/*
	 * The window's width in dp is what decides how many panes fit
	 * (sec 8.2), so a resize is a layout question rather than only a
	 * geometry one -- folding a foldable or tiling a window into a
	 * half-screen column collapses the splits to tabs and remembers them.
	 */
	void resizeEvent(QResizeEvent *event) override;
	void moveEvent(QMoveEvent *event) override;

	/*
	 * Where the screen watch is armed (sec 9.5). The window handle does
	 * not exist until the window is shown, and QWindow::screenChanged is
	 * the only public signal that says a window has moved to a different
	 * display -- QEvent::DevicePixelRatioChange would be tidier and
	 * arrived in Qt 6.6, above the 6.4 the CI runner carries (sec 12.4).
	 */
	void showEvent(QShowEvent *event) override;

	/*
	 * A tab dragged out of another window (sec 8.3, sec 8.4).
	 *
	 * Qt's own drag-and-drop is what carries it, and that is the point
	 * rather than a convenience: the source window never touches this one.
	 * It offers a payload, this window decides whether it wants it, and
	 * the session is resolved out of the shared registry here -- which is
	 * the "windows behave as though they were separate processes" rule
	 * (sec 8.4) holding for the one gesture most likely to break it.
	 */
	void dragEnterEvent(QDragEnterEvent *event) override;
	void dropEvent(QDropEvent *event) override;

private slots:
	void open_profile(const bssh_profile_t &profile);
	void on_add_host();
	void on_registry_changed();
	void on_grid_resized(int cols, int rows);
	void on_failed(const QString &reason);

private:
	/*
	 * A host's preset with its own overrides applied (sec 10.1). One place,
	 * because "which settings does this host actually have" is a question
	 * that must have exactly one answer -- two call sites resolving it
	 * their own way is how a host ends up with one font in a tab and
	 * another in a split.
	 */
	QJsonObject resolved_settings(const bssh_profile_t &profile) const;

	/* Re-applies a changed preset to the open sessions that follow it. */
	void reresolve_sessions(int preset_id);

	/*
	 * Every live session takes its host row from the store again, and
	 * re-resolves against it. Wired once to the store's own `changed()`
	 * rather than to each of the four places that write a row -- the
	 * desktop dialog, the touch editor, the ssh_config import and the
	 * password write-back -- because four call sites are four chances to
	 * forget, and sec 6.4 already records what that costs.
	 */
	void refresh_sessions_from_store();

	/*
	 * Everything this window listens to on one session. Called when a
	 * session is created and again when one is ADOPTED from another
	 * window, which is the road that used to wire nothing at all.
	 */
	/*
	 * The typed-password prompt. Two roads reach it: a host with nothing
	 * stored, and one whose stored password was not unlocked (sec 11).
	 */
	void ask_for_password(bssh_session *session);

	/* The server's own questions, one prompt after another (sec 11). */
	void ask_questions(bssh_session *session, const QString &note, const QStringList &prompts,
	                   const QList<bool> &echo);

	/* The same of the jump host it goes through, named as the one asking. */
	void ask_for_jump_host(bssh_session *session, const QString &who, const QString &note,
	                       const QStringList &prompts, const QList<bool> &echo);

	/* One prompt per question under the asker's name; false when one was
	 * cancelled or the session went. */
	bool put_questions(bssh_session *session, const QString &who, const QString &note,
	                   const QStringList &prompts, const QList<bool> &echo, QStringList &answers);

	/* Opens a login prompt with the window's keyboards out of its way;
	 * whether it was answered. */
	bool ask_who_to_be(bssh_profile_t &profile);
	bool run_login_prompt(bssh_password_prompt &dialog);

	void wire_session(bssh_session *session);
	bool asks_for(bssh_session *session) const;

	/* The chords, acting on whichever session this window is showing. */
	void handle_shortcut(bssh_input_router::shortcut_t shortcut);
	void on_pane_focus_changed(bssh_session *session);

	/*
	 * Lets only the page on screen set this window's minimum size
	 * (sec 8.5, sec 8.6).
	 *
	 * A QStackedWidget asks EVERY page how small it may be and takes the
	 * largest answer, so the front door's category tree and form were
	 * setting a floor of 520x460 on a window showing a terminal --
	 * which meant a desktop user could not drag a terminal window small,
	 * and --geometry below about 57 by 21 came out bigger than it was
	 * asked for. The pages that are not on screen have nothing to say
	 * about it: their size policy goes to Ignored, which is exactly the
	 * "this widget's hint does not count" that qSmartMinSize reads, and
	 * comes back when the page is shown again.
	 *
	 * Kept per page rather than assumed, because a page that had a policy
	 * of its own would otherwise silently acquire the default on its
	 * first hiding.
	 */
	void keep_the_minimum_to_the_shown_page();
	QHash<QWidget *, QSizePolicy> m_page_policies;

	/* Reads sec 6.2's three-state setting and applies it to the key row. */
	void apply_key_row_visibility();

	/*
	 * Which on-screen keyboard is showing (sec 6.2). Exactly one of them,
	 * or the modifiers appear twice and the two copies disagree about
	 * what is armed.
	 */
	void apply_keyboard_choice();
	void apply_keyboard_style();
	void place_status_line();

	/*
	 * Set by the keyboard's own Hide key and cleared by a tap in the
	 * terminal. Not persisted: it is about this session's screen, not a
	 * preference, and a keyboard that stayed hidden across a restart
	 * would look like the setting had changed itself.
	 */
	bool m_keyboard_hidden_by_user;
	/*
	 * The terminal's keyboard is put aside: a file panel is open, or a
	 * field on the terminal's page -- the panel's, the find bar's -- has
	 * the focus and the forms' keyboard instead.
	 */
	bool m_terminal_keyboard_aside = false;
	QWidget *m_device_settings;

	/*
	 * The settings index's rows, kept so their separator can be redrawn
	 * when the palette changes (sec 8.5). A fixed grey that reads as a
	 * hairline on the light theme is invisible on the dark one, which is
	 * the reason the host list rebuilds its own.
	 */
	QListWidget *m_settings_sections;
	void style_settings_index();

	/*
	 * Pushes the window's mode to every pane (sec 8.7). Called when the
	 * user changes it and after a rebuild, because a freshly built view
	 * starts from its own default and would otherwise ignore a mode set
	 * before it existed -- the same shape as the device settings above.
	 */
	void apply_input_mode();

	/*
	 * Find in the scrollback (sec 6.4): open the bar and focus it, run the
	 * focused pane's search as the query changes or a step is asked for,
	 * and put the count back on the bar. The search lives in the view; the
	 * window only routes the bar to whichever pane has focus.
	 */
	/*
	 * Zoom the focused session's text (sec 9.5). The window names the
	 * session; the session owns the number; the pane redraws.
	 */
	void zoom_current(int steps);
	void reset_zoom_current();

	/*
	 * The pane showing `front` over the others in this window, or every
	 * pane back if it already is (sec 8.3). The layout holds the state.
	 */
	void toggle_maximised(bssh_session *front);

	/* View > Tile All: the panes as an even grid, at equal sizes. */
	void tile_all();
	bool can_tile_all() const;


	/* Drop the focused session's history (sec 6.4). */
	void clear_scrollback();

	/* Clear the modes a dead program left behind (sec 6.4, sec 5.3). */
	void reset_terminal_state();

	void open_find();
	void run_find(const QString &query);
	void step_find(int direction);
	void close_find();
	void update_find_status();




	/*
	 * The credential flow (sec 11). Split out because it is a sequence of
	 * decisions -- is one stored, is the store unlocked, should this one
	 * be kept -- and burying that in a lambda is how it stops being
	 * reviewable.
	 */
	QString stored_password_for(const bssh_profile_t &profile);
	void offer_to_remember(bssh_session *session, const QString &password);
	bool unlock_secret_store();

	/* Connects, with the credential store open if the host's key needs it. */
	void connect_session(bssh_session *session);

	/*
	 * What this window is called (sec 8.3), from the format the device
	 * setting carries and whatever session is on screen.
	 */
	void update_window_title();

	/*
	 * Another session, in a tab or in a window of its own (sec 6.1's
	 * new-tab and new-window chords).
	 */
	void open_another_session(bool in_a_window);

	/* Asks how many terminals, and of what, and opens a window of them. */
	void open_grid_window();
	void open_grid_window(int cols, int rows, int profile_id);

	/*
	 * Every paste goes through here: the shortcut, the context menu and
	 * the middle button. Three call sites asking the router directly is
	 * three places for sec 6.4's warning to be forgotten, and it was
	 * missing from all three.
	 */
	void paste_into_current(const QString &text);

	void save_layout();
	void note_arrangement_changed();
	QByteArray m_kept_names;

	/* Shells on servers, by host, that no session has claimed since a restart. */
	QList<QPair<int, QByteArray>> m_unclaimed_kept;
	/* The same for the tmux or screen session a tab was attached to. */
	QList<QPair<int, QString>> m_unclaimed_multiplexers;
	QTimer *m_layout_timer = nullptr;
	bool m_closing = false;

	/* Which window this is, in the order they were made: the order an
	 * arrangement lists them in, which the toolkit's own list is not. */
	quint64 m_made_as = next_made_as();
	static quint64 next_made_as() {
		static quint64 made = 0;
		return ++made;
	}

	/*
	 * How many of the sessions THIS window shows are live. Closing a
	 * window is a question about the window, not about the process
	 * (sec 8.4), and the registry's own live_count() answers the other
	 * one.
	 */
	int live_shown_count() const;

	/*
	 * Stay resident, and keep the tray icon: while anything is live, and
	 * while any window is out of sight waiting for the icon to bring it
	 * back. On live sessions alone, the last one dropping in a hidden
	 * window took the icon away and left a process with no way back.
	 */
	void update_residency();

	/*
	 * The bars per pane (sec 8.3) brought up to date: their labels and
	 * dots, or the panes rebuilt when which tabs a bar holds has moved.
	 */
	void refresh_tab_bar();

	/*
	 * Every session this window shows is in exactly one pane's stack
	 * (sec 8.3). One the window has taken and the tree does not hold
	 * joins the focused pane's stack, in front -- what New Tab means --
	 * and one the window let go leaves the tree.
	 */
	void sync_tree_with_shown();

	/* The pane bar the container asks for, wired to this window. */
	QWidget *make_pane_bar(bssh_session *front, QWidget *parent);
	void show_session(bssh_session *session);
	void copy_selection();
	void detach_session();
	void update_status();

	/*
	 * The terminal's own context menu (sec 6.4). Public so a test can
	 * build it without synthesising a right-click, and static because it
	 * depends on nothing but the layout asked for.
	 */
public:
	static bssh_app_settings::context_menu_t context_menu_layout(
	        bssh_app_settings::context_menu_t setting, bool touch_primary);

private:
	void show_terminal_menu(const QPoint &at);

	/*
	 * Open a URL the remote chose, after asking. One method because there
	 * are two ways in -- Ctrl+click and the long-press menu -- and a
	 * second copy of the prompt is a second place for it to be forgotten.
	 */
	void open_remote_link(const QString &uri);
	void show_tab_menu(bssh_session *session, const QPoint &global);

	/*
	 * The desktop menu bar (sec 8.3). Built once and kept, so that
	 * refresh_menu_bar() can re-label the shortcuts when a chord is
	 * rebound and enable or disable the items as the session changes.
	 */
	void build_menu_bar();
	void refresh_menu_bar();

	/*
	 * When each edit verb is available. ONE answer each, because this
	 * window offers both of them from two menus -- the menu bar and the
	 * right-click menu -- and the two disagreed: the bar enabled Paste
	 * whenever a session existed, while the context menu also required
	 * something on the clipboard. Same verb, same instant, greyed in one
	 * place and offered in the other.
	 */
	bool can_copy() const;
	bool can_paste() const;


public:
	/*
	 * Moves a session into this window, taking it out of whichever window
	 * was showing it (sec 8.4).
	 *
	 * The SESSION does not move: it stays in the registry, connected,
	 * with its scrollback and whatever is running. What moves is which
	 * view shows it -- which is why a torn-out tab is a new window and
	 * not a new process, and why this same call becomes a message when
	 * the client/server split arrives.
	 */
	void adopt_session(bssh_session *session);
	/*
	 * Workspaces (sec 8.1): whole-window tabs, each its own arrangement of
	 * panes, one shown. The bar above the panes switches them and shows
	 * only with two or more. A new one opens what New Tab opens.
	 */
	void new_workspace();
	void show_workspace(int index);
	void move_to_new_workspace(bssh_session *session);

	/*
	 * The Terminals sidebar (the holder, 2026-11-20): every terminal this
	 * user has open, here, in another window, or in another BeerSSH, and
	 * one picked opens HERE -- taken from wherever it was, which is the
	 * easy hand-off a window needs now that closing it closes its
	 * terminals. View > Terminals, Ctrl+Shift+L, or a pane's tmux/screen
	 * button; desktop, where windows are processes. A panel over the
	 * focused pane since 2026-11-23, no longer a sidebar, and so neither
	 * saved with the window nor carried across a restart: it closes when
	 * focus leaves its terminal.
	 *
	 * terminal_entries() is what the list holds, in its order: this
	 * window's, then this process's other windows', then other processes'
	 * that they would give (connected ones; bssh_handoff_point::terminals).
	 * open_terminal_entry() is what picking one does.
	 */
	void set_terminals_panel_shown(bool shown);
	bool terminals_panel_shown() const;
	bssh_terminals_panel *terminals_panel() const { return m_terminals_panel; }
	QList<bssh_terminal_entry_t> terminal_entries() const;
	void open_terminal_entry(const bssh_terminal_entry_t &entry);
	void refresh_terminals_panel();
	/* The list shown again from what is known, asking nobody. */
	void show_terminal_entries();

	/*
	 * Takes a tab out into a window of its own (sec 8.3's drag, sec 8.4's
	 * multiple windows). Returns the new window, or null when there is
	 * nothing to tear out -- a window will not empty itself, because a
	 * window with no tabs and no front door showing is one nobody can do
	 * anything with.
	 */
	bssh_main_window *tear_out_tab(bssh_session *session) { return tear_out(session); }

	/* Every pane's bar, and the one of the pane showing `front`. */
	QList<bssh_pane_bar *> pane_bars() const;
	bssh_pane_bar *bar_for(bssh_session *front) const;

	/*
	 * A session dropped on the bar of the pane showing `front`, at `slot`
	 * among its tabs (sec 8.3, 8.4): the only drop that makes a tab, at
	 * the place it was let go; -1 for after the last. A pane of this
	 * window becomes a tab there (the un-split), a tab moves there, and
	 * one from elsewhere arrives there -- into a window showing nothing,
	 * it is simply shown. Public so the model can be driven without a drag.
	 */
	void drop_session_as_tab(bssh_session *session, bssh_session *front, int slot);

	/*
	 * A session dropped on a workspace's own tab (sec 8.1): into that
	 * workspace, beside the last of its panes, or a tab there where there is
	 * no room for a pane. It is shown. On the one it is in already, nothing.
	 */
	void drop_session_on_workspace(bssh_session *session, int index);

	/*
	 * A session carried over a workspace's tab opens it after a moment, so
	 * the drop can be aimed at a terminal in it (the holder, 2026-12-17).
	 * `at` is on screen; over no tab, nothing is waited for any more.
	 */
	static void open_workspace_under(const QPoint &at);

	/*
	 * That drag is over. Each window goes back to the workspace it showed,
	 * but for the one `carried` was put into; all of them where it was put
	 * nowhere, as when the drag was cancelled.
	 */
	static void drag_over_workspaces_ended(bssh_session *carried);

	/*
	 * Where on the bar of the pane showing `front` a drop of `session` at
	 * `at` (in that pane's drop overlay's coordinates) would go: the slot,
	 * and in `mark` where it is drawn; -1 where the drop would do nothing.
	 * Same answer for the drawing and the drop, as drop_zone_for is for
	 * the panes.
	 */
	int tab_drop_slot(bssh_session *session, bssh_session *front, const QPoint &at,
	                  int *mark) const;

	/*
	 * A session drag has started or ended somewhere in this process: the
	 * tab row becomes a visible target for its length -- the bar marked
	 * where a tab would go, or a strip where the bar would appear.
	 */
	void set_session_drag_active(bool active);

	/* The drop overlay over the bar of the pane showing `front`; public for tests. */
	QWidget *tab_drop_target(bssh_session *front) const;

	/*
	 * How many session drags have started in this process -- a test seam:
	 * a drag cancelled or refused leaves nothing else behind to count.
	 */
	static int session_drags_started();

	/*
	 * Takes a session another BeerSSH process let go over this one, from
	 * the handoff point at path, and puts it where it landed (sec 8.4).
	 */
	/*
	 * Another BeerSSH's drag is over this process at global, or has left
	 * (active false): this process's windows draw the zone a drop would
	 * land in, as they do for a drag of their own (sec 8.7a).
	 */
	static void preview_arrival(const QPoint &global, bool active);

	/* With `replaces`, the other half of a swap this process began by
	 * giving that session away: see fill_vacancy(). */
	static void take_from_another_process(const QString &path, const QString &handoff_id,
	                                      const QPoint &global,
	                                      const QString &replaces = QString());

	/*
	 * Starts this program again with --adopt-from, so the new one takes
	 * every live session from this one; this one quits once it has given
	 * them, or keeps running for any it could not give (sec 8.4).
	 */
	static bool restart_keeping_sessions(QString *why = nullptr);

	/*
	 * A new version installed over this one (bssh_program_watch): every
	 * window of this process offers Restart, Keeping Sessions in a bar
	 * over its terminals, and so does a window made after. False takes
	 * the offer back, for a test.
	 */
	static void offer_restart(bool offered = true);
	QWidget *update_bar() const { return m_update_bar; }

	/*
	 * Every window of this process as an arrangement, its terminals named
	 * by hand-off id: what a new version asks for, to build the same
	 * windows from the sessions it takes. Only connected terminals, the
	 * ones that can be given.
	 */
	static bssh_arrangement_t describe_arrangement();
	bssh_arrangement_t::window_t describe_window() const;

	/*
	 * Shows the sessions taken for one window of an arrangement as it
	 * was: in its order, its panes' shape, its geometry and state, the
	 * same terminal current. `taken` maps the arrangement's names to the
	 * sessions; one it lacks closes up, as a deleted host does in a
	 * restored layout.
	 */
	void arrange(const bssh_arrangement_t::window_t &window,
	             const QHash<QString, bssh_session *> &taken);

	/*
	 * Be a window of the arrangement of the BeerSSH listening at path --
	 * the one holding the terminal `holding` names, or with it empty the
	 * first -- taking its sessions and arrange()-ing them here. The first
	 * also starts a program for each of the others, named by a terminal
	 * of theirs -- a window is a process (sec 8.4) -- and takes any it
	 * cannot start as tabs. Named by a terminal, not a number, because the
	 * other program's list shrinks as its windows are taken. How many were
	 * taken, or -1 when that BeerSSH has no arrangement to give (one from
	 * before it) or no such window.
	 */
	int take_arranged_from(const QString &path, const QString &holding = QString());

	/*
	 * A session dropped on the pane showing `target`, at `edge` (a
	 * bssh_layout_manager::drop_edge_t) -- sec 8.3's placing drop, doing
	 * exactly what drop_zone_for() says it will. Public for the reason
	 * drop_session is: the model can be driven without a drag.
	 */
	void drop_session_on(bssh_session *session, bssh_session *target, int edge);

	/*
	 * What a drop of `session` on the pane showing `target`, in the zone
	 * `edge`, would do here (sec 8.4's picture, decided by the holder
	 * 2026-10-09): the edge itself where that split fits; the middle --
	 * a swap -- where it does not, which is an arrival into a window at
	 * its pane cap and left or right in the portrait column; the middle
	 * as the middle; BSSH_DROP_CANCEL on the pane being carried; and
	 * BSSH_DROP_REFUSED for a payload that names no session here.
	 *
	 * The ONE answer: the pane draws it and drop_session_on() does it,
	 * so what is shown before the release is what the release does.
	 */
	int drop_zone_for(bssh_session *session, bssh_session *target, int edge) const;

	/* The same for a session arriving from another process, which this
	 * window does not hold yet: what take_from_another_process() will do. */
	int arrival_zone_for(bssh_session *target, int edge) const;

	/*
	 * The payload a drag of `session` carries, built in one place so that
	 * a drag and a test cannot disagree about it. The caller owns it;
	 * null for a session the registry does not hold.
	 */
	QMimeData *session_drag_mime(bssh_session *session) const;

	/*
	 * Whether a point in this window's coordinates is on the tab ROW.
	 *
	 * The row, not the widget, and that distinction was a bug: a QTabBar
	 * is only as wide as its tabs, so with one tab open it covers about
	 * 123 pixels of a 1000-pixel window. Asking the widget meant a drop
	 * at x=60 un-split correctly while the identical drop at x=340 --
	 * the same row, visually the same strip -- did nothing at all.
	 * Nobody aiming at "the tab bar" is aiming at a widget.
	 *
	 * Public because it is the decision, and a synthesised QDropEvent
	 * does not reach dropEvent() -- Qt's drop delivery wants a real
	 * drag -- so the geometry is what a test can hold.
	 */
	/*
	 * Retargeted to the bar per pane (sec 8.3): the front of the pane
	 * whose bar ROW -- or, with no bar, the strip where it would be --
	 * holds the window point `at`, or null.
	 */
	bssh_session *tab_row_at(const QPoint &at) const;

	/* Whether any other window of ours is still up. */
	bool other_windows_exist() const;

	/*
	 * What the pointer carries during a session drag.
	 *
	 * Public so it can be RENDERED. The drag itself runs QDrag::exec(),
	 * a nested loop waiting on a real pointer, so nothing headless can
	 * drive it -- and a pixmap nobody has looked at is the same kind of
	 * claim as a keycap nobody has looked at.
	 */
	QPixmap session_drag_pixmap(bssh_session *session) const;

	/*
	 * What the Split menu items mean: a NEW terminal beside the current
	 * one. They used to pass m_current to split_with(), which always
	 * declines it, so the action did nothing at all (sec 8.3).
	 *
	 * Reachable from a test for the same reason drop_session is: the
	 * defect was the ARGUMENT the menus passed, so a test that called
	 * split_with() with something sensible would have passed throughout.
	 */
	void split_beside_current();

	/*
	 * Takes a pane off the screen and puts its tabs in the bar of the pane
	 * beside it -- the un-split, and the other direction of "Show beside
	 * current" (sec 8.3's bar per pane). Public because it is a plain
	 * command with two front doors: the terminal menu's verb, and a pane
	 * dropped on another pane's bar.
	 */
	void show_as_tab(bssh_session *session);

	/*
	 * Picks a session up as a drag, wherever the gesture came from -- a
	 * tab pulled clear of the bar, or Alt+drag on a pane. One function,
	 * because what a drop MEANS must not depend on which half of the
	 * window the drag started in.
	 */
	void start_session_drag(bssh_session *session);

	/*
	 * Where a session drag that ended at `global` goes: a window's tab
	 * row makes a tab, a pane places it by zone (drop_session_on), the
	 * rest of a window makes a pane beside, and anywhere outside every
	 * window of ours tears it out into its own window at that point.
	 *
	 * The end of the desktop's own session drag on X11, which does not
	 * go through the platform's drag and drop (see run_own_session_drag),
	 * and public so a test can end one: the drag itself holds a real
	 * pointer grab that nothing headless can drive.
	 */
	void finish_session_drag(bssh_session *session, const QPoint &global);


	/*
	 * The session into a window of its own; nullptr if it will not go, or
	 * if it went to a window in another process. `at` places the window.
	 */
	bssh_main_window *tear_out(bssh_session *session, const QPoint &at = QPoint(),
	                           bool placed = false);

	/*
	 * How a window in a process of its own is started (sec 8.4), and the
	 * way a test sees what would have been started without starting it.
	 * Answers whether it started. An empty starter is the real one.
	 */
	using process_starter_t = std::function<bool(const QString &program, const QStringList &arguments)>;
	static void set_process_starter(process_starter_t starter);

	/* Starts this program again with arguments; false, with why, if not. */
	static bool start_this_program(const QStringList &arguments, QString *why = nullptr);

	/*
	 * Move a pane one place earlier or later in the arrangement.
	 *
	 * The touch route to REORDERING, and the reason it is a method
	 * rather than a drag: dragging a pane by its grip works with a
	 * pointer and cannot work by touch. QDrag hands the gesture to the
	 * platform, Android makes the whole window the payload, and this
	 * device's window manager claims it as drag-to-split-screen -- the
	 * app is halved, an app picker appears, and dropEvent never runs.
	 * Measured on a Fold at two drag distances and confirmed by hand.
	 *
	 * So the arrangement is reordered through the menu, which nothing
	 * can intercept, and the desktop keeps the drag it already had.
	 * Direction is negative for earlier and positive for later; a move
	 * off either end does nothing rather than wrapping, since a wrap
	 * makes "left" mean "far right" at exactly the moment a user is
	 * looking at the leftmost pane.
	 */
	void move_pane(bssh_session *session, int direction);

	/*
	 * Move a tab one place along THIS window's bar.
	 *
	 * The window's own order, not the registry's, for the reason the
	 * drag handler gives: which order a window shows its tabs in is that
	 * window's business, and moving them in the registry rearranges
	 * every other window's tabs as a side effect (sec 8.4).
	 *
	 * It also has to be the tab order rather than the registry because a
	 * registry step can be INVISIBLE: the sessions on screen as panes sit
	 * in the same registry and are not in the bar, so moving a tab past
	 * one of those changes nothing a user can see. Measured on a phone --
	 * the menu item fired, the session moved from registry index 0 to 1,
	 * and the bar did not move.
	 */
	void move_tab(bssh_session *session, int direction);

private:
	/*
	 * The ownership half of adopting, without deciding how it is shown.
	 *
	 * adopt_session() is this plus show_session(), and show_session()
	 * REPLACES the intent with the one session -- right for a tab, wrong
	 * for a tile, because split_with() then finds the session already in
	 * the intent and declines. Separating the two is what lets a drop on
	 * the panes append instead.
	 */
	/*
	 * Opens a host as far as showing it, and stops short of connecting.
	 * open_profile() is this plus connect_to_host(); a restore is this
	 * alone (sec 8.4).
	 */
	bssh_session *prepare_profile(const bssh_profile_t &profile);

	void take_session(bssh_session *session);

	/*
	 * The window moved to another display, so every pane re-measures its
	 * cell against the new one (sec 9.5). Connected once, on first show.
	 */
	void on_screen_changed();
	bool m_screen_watched = false;

	/*
	 * Starts the drag a tab pulled clear of the bar becomes (sec 8.3).
	 *
	 * Blocks in Qt's nested drag loop until the pointer is released, and
	 * tears the tab out into its own window only when nobody accepted it
	 * -- so the gesture keeps its old meaning where there is nothing to
	 * drop onto, and gains a second one where there is.
	 */

	/*
	 * The session drag on X11, where the platform's drag and drop cannot
	 * be used: it is offered to every program under the pointer, and
	 * TDE's desktop accepts any payload -- so a pane dropped outside the
	 * window asked for a filename instead of tearing out. This one is run
	 * by the app and nothing outside it sees a drag.
	 */
	void run_own_session_drag(bssh_session *session);

	/*
	 * The arrangement, how many terminals a column shows, and whether the
	 * selector offers Move -- all from the setting and the device's screen
	 * (sec 8.7). True when the arrangement itself changed.
	 */
	bool apply_arrangement();
	QSize m_arranged_for;

	/*
	 * Moves the tab row to a side of the panes (a
	 * bssh_app_settings::tab_position_t): the top and bottom of the page,
	 * or the left and right of the row the panes are in.
	 */
	void apply_tab_position(int position);
	int m_tab_position = 0;
	/* The tab position setting as last seen, to tell a change of it
	 * from the passes that merely re-read it; -1 before the first. */
	int m_tab_setting_seen = -1;

	/* The app defaults as last applied, to tell a change from a re-read. */
	QJsonObject m_defaults_applied;
	QVBoxLayout *m_page_layout = nullptr;
	QWidget *m_update_bar = nullptr;
	void show_update_bar();
	QHBoxLayout *m_body = nullptr;

	/* What lies under a point on screen, for the drag above. */
	struct drop_spot_t {
		bssh_main_window *window = nullptr;
		bssh_session *target = nullptr;
		int edge = 0;
		bool on_tab_row = false;
		bssh_session *front = nullptr;   /* whose bar, when on_tab_row */
		int slot = -1;
		int mark = -1;
		int workspace = -1;              /* whose tab, when on that bar */
	};
	static drop_spot_t drop_spot_at(const QPoint &global, bssh_session *session = nullptr);

	/* The window of ours whose list holds `session`, or null. */
	static bssh_main_window *window_showing(bssh_session *session);

	/*
	 * `in` takes `out`'s place in this window, pane for pane or tab for
	 * tab, without the space closing up first.
	 */
	void exchange_session(bssh_session *out, bssh_session *in);

	/* The middle of a pane: `session` and `target` trade places. */
	void swap_sessions(bssh_session *session, bssh_session *target);

public:
	/*
	 * The drag payload's format, and the session it names.
	 *
	 * A session has no id of its own, so what travels is its index in the
	 * process-wide registry, resolved at drop time rather than trusted: a
	 * stale index names nothing and is declined. Exposed so a test can
	 * build a drop without a window manager, since QDrag::exec() needs a
	 * real pointer grab and the offscreen platform has none.
	 */
	static QString session_mime_type();
	bssh_session *session_from_mime(const QMimeData *mime) const;
	friend class bssh_workspace_drop;
	friend class bssh_ordered_window;
	friend class bssh_session_lister;

public:
	/*
	 * The menu, built but not shown. Separated from showing it because
	 * exec() blocks until somebody clicks, which no test can do -- and
	 * the part worth testing is the contents: which verbs, in what order,
	 * which of them are available, and how big the rows are.
	 */
	QMenu *build_terminal_menu(QWidget *parent, const QString &link = QString()) const;

	/*
	 * Files dropped on a terminal (sec 6.4; the holder, 2026-10-31): a menu
	 * at the drop -- "Copy here", naming where, and "Paste the path" --
	 * once the session has said where its shell is. Built and acted on
	 * apart from showing it, for the reason build_terminal_menu() is.
	 */
	void offer_file_drop(const QStringList &paths, const QString &as_text, const QPoint &global);
	QMenu *build_drop_menu(QWidget *parent, bssh_session *session,
	                       const bssh_working_directory_t &found, int count) const;
	void act_on_drop_menu(QMenu *menu, const QAction *chosen, bssh_session *session,
	                      const QStringList &paths, const QString &as_text,
	                      const bssh_working_directory_t &found);
	/* Where a copy goes, as the menu and the notices say it. */
	QString drop_destination(bssh_session *session, const QString &directory) const;

	/*
	 * What choosing one of that menu's entries does. Public and separate
	 * from show_terminal_menu so the suite can drive it: QMenu::exec runs
	 * its own event loop, so a headless test can build the menu and find
	 * an entry but can never choose one.
	 */
	void act_on_terminal_menu(QMenu *menu, const QAction *chosen,
	                           const QString &link = QString());

	/*
	 * Re-read the device settings and apply what changed. Public for the
	 * reason above in its own form: the only callers are signals from the
	 * settings surfaces, so a suite could reach this code only by
	 * building one of those pages and driving it -- and a setting that
	 * takes effect at the next start but not in the window somebody
	 * changed it in is a defect no startup test can see.
	 */
	void apply_device_settings();

	/*
	 * The tab menu, likewise built but not shown, and for the same reason
	 * -- it was a menu nothing could inspect, so which verbs it carried
	 * and which of them were available went untested while the terminal's
	 * next door had both pinned. Returns null for an index with no
	 * session behind it.
	 */
	QMenu *build_tab_menu(bssh_session *session, QWidget *parent);

	/*
	 * The touch metrics, applied to any of this window's context menus.
	 * Static and public for the same reason as context_menu_layout(): it
	 * depends on nothing but the menu and the layout asked for, so a test
	 * can hand it a menu of its own.
	 */
	static void apply_menu_layout(QMenu *menu, bssh_app_settings::context_menu_t layout);

private:
	void elide_status();

	QStackedWidget *m_pages;

	/*
	 * Where Back goes from the page now showing, and nullptr on the
	 * pages Back does not leave.
	 *
	 * Every sub-page used to return to the host list whatever it was
	 * opened from, so reaching the settings from a live session's
	 * keyboard and pressing Back put the session out of sight -- the
	 * page it came from is the only answer that is right from both
	 * doors.
	 *
	 * A STACK, not one page: with one, opening a section from the
	 * settings index replaced "the terminal" with "the index", and the
	 * second Back fell through to the host list -- on the Fold, where
	 * the only way back from there was to open another session.
	 */
	QList<QPointer<QWidget>> m_back_stack;

	/* Show a sub-page, remembering what to return to. */
	void show_page(QWidget *page);

	/* Leave the page now showing. False when there is nothing to leave. */
	bool go_back();
	bool m_front_door_up;
	QMenuBar *m_menu_bar;
	/*
	 * Whether the menu bar is put in the window. The touch front door
	 * builds the same menus and never shows them as a bar: they are
	 * reached from the corner (sec 8.7a), so its Show Menu Bar is greyed.
	 */
	bool m_bar_placed = false;
	/* New Window, New Window Grid, Detach: greyed where there are no
	 * other windows (bssh_platform::has_windows). */
	QList<QAction *> m_window_actions;
	/* One drop overlay per pane while a session drag is up (sec 8.3, 8.4). */
	QList<QPointer<bssh_tab_drop>> m_tab_drops;
	QList<QAction *> m_session_actions;

	/*
	 * The bar's menus as they were built, and which of their entries act
	 * on one terminal rather than on the window (sec 8.7a): with several
	 * terminals in the window those are in each one's corner instead.
	 */
	struct bar_menu_t {
		QMenu *menu;
		QList<QAction *> entries;
	};
	QList<bar_menu_t> m_bar_menus;
	QList<QAction *> m_terminal_entries;
	bool m_terminals_have_entries = false;
	void place_terminal_entries(bool in_terminals);
	QAction *m_copy_action;
	QAction *m_paste_action;
	QAction *m_split_action;
	QAction *m_detach_action;
	QAction *m_maximise_action = nullptr;
	QAction *m_tile_action = nullptr;
	QTabBar *m_workspace_bar = nullptr;
	void refresh_workspace_bar();
	bssh_ordered_window *m_ordered = nullptr;
	QWidget *m_terminal_page;
	bssh_profile_store *m_profile_store;

	/*
	 * The sessions this window has already wired. Qt::UniqueConnection
	 * cannot do this job -- it is refused with a lambda, which sec 6.4
	 * records costing this project a feature twice.
	 */
	QSet<bssh_session *> m_wired_sessions;

	/*
	 * Where the session last given to another program was (sec 8.4, *A
	 * swap between two programs*): the panes as they were with it, for a
	 * moment, in case the other program sends back the terminal it was
	 * dropped on. `left` is only compared, never followed: it is deleted.
	 */
	struct vacancy_t {
		QString id;
		bssh_session *left = nullptr;
		bssh_pane_node tree;
		int at = -1;
		QDeadlineTimer until{ 0 };
	};
	vacancy_t m_vacancy;
	bool fill_vacancy(bssh_session *session);

	/*
	 * A password the user asked to remember, held until the server takes
	 * it (sec 11). Saved on the way in it would have stored a mistyped
	 * one, which the next connection then offered without asking.
	 */
	QHash<bssh_session *, QString> m_remember_once_in;
	bssh_session_dialog *m_session_dialog;
	bssh_host_list *m_host_list;
	bssh_host_editor *m_host_editor;
	bssh_preset_editor *m_preset_editor;
	/*
	 * The FOCUSED pane's view, owned by the container rather than by this
	 * window, and null while no pane exists. Everything acting on "the
	 * terminal" means the focused one.
	 *
	 * A QPointer because the container deletes its views while it
	 * rebuilds, before it says which one has focus: a raw pointer read
	 * in between was a use-after-free, found under ASan while a pane was
	 * being closed (on_grid_resized).
	 */
	QPointer<bssh_terminal_view> m_terminal_view;
	bssh_pane_container *m_panes;
	bssh_pointer_focus *m_pointer_focus = nullptr;

	/*
	 * The window's one input mode (sec 8.7), shown in the focused pane's
	 * corner (sec 8.7a) and pushed to every pane; and whether the column
	 * modes are on offer, which only a column arrangement has.
	 */
	bssh_input_mode_t m_input_mode;
	bool m_column_available = false;
	void set_input_mode(bssh_input_mode_t mode);

	/*
	 * The bars that can be hidden, and their stand-ins in the focused
	 * pane's corner (sec 8.7a): a pane's tabs while the tab bar is hidden,
	 * the menu bar's menus while it is.
	 */
	bool m_tabs_hidden = false;

	/*
	 * Each session's trouble, written over its own pane rather than on a
	 * status line (sec 8.7a): connecting, disconnected, reconnecting, gave
	 * up, ended. Empty for a session that is fine, and for a local shell
	 * whatever its state, but for one that has ended and is held.
	 */
	QHash<bssh_session *, QString> m_notes;
	QSet<bssh_session *> m_ended;
	void set_session_note(bssh_session *session, const QString &text);
	void flash_session_notice(bssh_session *session, const QString &text);
	void apply_menu_bar();
	void sync_corner_buttons();
	/* The corner's maximise for the pane showing `front`, a bssh_pane_corner::maximise_t. */
	int maximise_state(bssh_session *front) const;
	void show_corner_tabs(bssh_session *front, const QPoint &global);
	/*
	 * `terminal` false for a view with none -- the host list's corner:
	 * the same menus, with what acts on a terminal greyed (sec 8.7a).
	 */
	void show_corner_menu(const QPoint &global, bool terminal = true);

	/* A pairing over fuzznet answered: a host beside `asked` that reaches it so (sec 5.6). */
	/* beerssh-session put on a host that has none (sec 5.6): asked, and the answer. */
	void offer_session_helper(bssh_session *session);
	/* A program wants files put here or fetched from here: asked, and the answer. */
	void ask_about_transfer(bssh_session *session, const bssh_tty_transfer::request_t &request);
	QHash<QString, QPointer<QDialog>> m_transfer_questions;
	void session_helper_answered(bssh_session *session, const QString &path, const QString &why);
	void add_fuzznet_twin(bssh_session *asked, const QString &image, const QString &why);
	QAction *m_menu_bar_action = nullptr;
	QAction *m_terminals_action = nullptr;
	QPointer<bssh_terminals_panel> m_terminals_panel;
	/* Other processes are asked, not told: the list is re-read while shown. */
	QTimer *m_terminals_timer = nullptr;

	/*
	 * Other processes' terminals, asked on a thread of their own and kept
	 * until the next answer: asked on this one, a process slow to answer
	 * held the window for up to half a second each, every three seconds.
	 */
	class QThread *m_terminals_thread = nullptr;
	QObject *m_terminals_asker = nullptr;
	bool m_terminals_asking = false;
	QList<bssh_terminal_entry_t> m_other_processes;
	void ask_other_processes();

	/*
	 * The tab bar's handle dragged (sec 8.7a): the side of the bar's own
	 * pane the pointer is nearest is lit on that pane, and letting go puts
	 * every bar there -- the tabs-side-by-side setting, moved by hand.
	 * Over another pane, or outside, nothing is lit and nothing moves.
	 */
	bool bar_side_in_own_pane(bssh_session *front, const QPoint &global, Qt::Edge *side) const;
	void preview_bar_side(bssh_session *front, const QPoint &global);
	void finish_bar_side(bssh_session *front, const QPoint &global);
	bool m_bar_side_previewed = false;

	void queue_room();
	bool m_room_queued = false;
	qtkit_find_bar *m_find_bar;

	/*
	 * The terminal the open find bar searches: the one focused when it
	 * opened, not whichever has focus at each keystroke. With focus
	 * following the pointer, reaching the bar under the panes crossed
	 * another pane and moved the search there (the holder's report of
	 * the same shape about the tmux list, 2026-11-23). See find_view().
	 */
	QPointer<bssh_session> m_find_session;
	bssh_terminal_view *find_view() const;

	QLabel *m_status_label;

	/* The status line's row; see place_status_line. */
	QHBoxLayout *m_status_row = nullptr;
	bssh_session_registry *m_registry;

	/*
	 * The sessions THIS window shows, in tab order (sec 8.4).
	 *
	 * The registry holds every session in the process; a window is a view
	 * onto some of them, and with more than one window a session appears
	 * in exactly one. The tab bar was built from the whole registry,
	 * which was indistinguishable from correct while there could only be
	 * one window and wrong the moment there could be two -- both would
	 * have shown every tab, and closing one anywhere would have closed it
	 * everywhere.
	 *
	 * Tab ORDER lives here too, for the same reason: which order a window
	 * shows its tabs in is that window's business, not a fact about the
	 * process. Dragging one to reorder used to move it in the registry,
	 * which was right while a window was the only view and would have
	 * rearranged the other window's tabs as a side effect.
	 */
	QList<bssh_session *> m_shown;
	bssh_layout_manager *m_layout;
	bssh_session *m_current;
	sk_key_row *m_key_row;
	sk_keyboard *m_keyboard;

	/*
	 * The forms' keyboard (sec 6.2): softkeys in place of the system
	 * keyboard on every page but the terminal's, once the switch over the
	 * system keyboard is pressed. Touch front door only; null elsewhere.
	 * Typed into whatever has focus, through m_form_target.
	 */
	sk_keyboard *m_form_keyboard = nullptr;
	sk_keyboard_switch *m_keyboard_switch = nullptr;
	sk_focus_target m_form_target;

	/*
	 * Which keyboard the forms and the password prompt use: the settings'
	 * choice, then the switch for this run (use_softkeys_in_forms), reset
	 * to the setting when the setting changes.
	 */
	bool m_forms_use_softkeys = false;
	int m_forms_keyboard_setting = -1;
	/* The layout and custom-table version this window's keys were built
	 * for (apply_keyboard_style). */
	QString m_keys_built_for;
	void use_softkeys_in_forms(bool use);
	void update_form_keyboard();
	QString m_error;

	/*
	 * The status line's text before it is shortened to fit. Kept because
	 * the shortening depends on the width, so it has to be redone on
	 * every resize from the original rather than from what is on screen.
	 */
	QString m_status_text;

	/*
	 * sec 9.4's substitution note, and the font id it was computed for.
	 *
	 * Cached against the id because answering it costs a
	 * QFontDatabase::families() scan, and update_status() runs on every
	 * state change, every resize and every keystroke that scrolls -- the
	 * same argument the status-line setting is read elsewhere for, and
	 * the same paint path.
	 */
	QString m_font_note;
	QString m_font_note_id;

	/* Remembered answer to the close prompt; unset until asked once. */
	/*
	 * Read once by apply_device_settings and kept: update_status runs on
	 * every state change and every resize, and an INI read there is a
	 * file opened in the paint path.
	 */
	bssh_app_settings::status_line_t m_status_line;
	QString m_window_title_format;

	bool m_asked_about_closing;
	bool m_background_on_close;
	bool m_in_background = false;
};

#endif /* BSSH_MAIN_WINDOW_H */
