#ifndef BSSH_PLATFORM_H
#define BSSH_PLATFORM_H

#include <QObject>
#include <QPalette>
#include <QSize>
#include <Qt>
#include <QString>
#include <QStringList>
#include <functional>

class QWidget;

/*
 * bssh_platform -- everything that differs between Android and desktop,
 * per project.md sec 3, core principle 3. One implementation per platform
 * in its own file, selected by a scope in beerssh.pro; no #ifdef for
 * platform differences anywhere outside src/platform/.
 *
 * M0 declares only what the skeleton actually uses. The rest is listed
 * here rather than stubbed out, so the intended shape is visible without
 * pretending the methods exist yet:
 *
 *   M4  keep_process_alive(bool)  foreground service / desktop tray residency
 *   M4  set_session_count(int)    notification text, from the registry count
 *   M5  network_changed()         signal; QNetworkInformation on both, whose
 *                                 Android backend is ConnectivityManager
 *   M6  secret_store()            bssh_secret_store, per project.md sec 11
 */
/*
 * Light or dark, as this project's own type (project.md sec 6.2).
 *
 * Deliberately NOT Qt::ColorScheme, which arrived in Qt 6.5 and is
 * therefore absent from the Qt the CI runner ships -- Ubuntu 24.04 is on
 * 6.4.2. The same rule the SSH layer follows applies here: a library type
 * in an interface pins every caller to that library's version, and this
 * one silently pinned the whole app to a Qt newer than the one it is
 * built against.
 *
 * Named for appearance rather than "colour scheme" because a terminal
 * colour scheme (sec 10.2) is an unrelated thing and having two of them
 * under one name is how they get confused.
 */
enum bssh_appearance_t {
	BSSH_APPEARANCE_UNKNOWN,
	BSSH_APPEARANCE_LIGHT,
	BSSH_APPEARANCE_DARK
};

/* A notification bssh_platform::notify_rich() shows: see there. */
struct bssh_rich_notification_t {
	QString title;
	QString body;
	QStringList buttons;
	int urgency = 1;
	int expire_ms = -1;
};

class bssh_platform : public QObject {
	Q_OBJECT

public:
	explicit bssh_platform(QObject *parent = nullptr);
	~bssh_platform() override;

	/* The single instance, of whichever implementation was built in. */
	static bssh_platform *instance();

	/* Short identifier for the about screen and the M0 status line. */
	virtual QString name() const = 0;

	/*
	 * Whether touch is the primary input, which is what gates the
	 * on-screen key row (project.md sec 6.2). Deliberately a capability
	 * question rather than an OS question: "is this Android" gets a
	 * convertible laptop in tablet mode and a phone with a Bluetooth
	 * keyboard wrong in opposite directions.
	 */
	bool is_touch_primary() const;

	/*
	 * Whether a screen reader here can read a widget's text interface. Qt's
	 * Android bridge passes on a control's name and description and nothing
	 * else, so there the terminal's screen has to be its description.
	 */
	virtual bool screen_reader_reads_text() const { return true; }

	/* Whether Qt raises a context menu for the Menu key here by itself. */
	virtual bool menu_key_opens_menus() const { return true; }

	/*
	 * Forces the answer, or -1 to go back to asking the platform.
	 *
	 * A testing seam, in the same spirit as bssh_ssh_session::set_factory,
	 * and it earns its place: fourteen widgets decide their arrangement
	 * from this one question, and a desktop build could not render or
	 * test any of their touch forms. `make shots` was labelling a picture
	 * "touch-licences" while showing the DESKTOP arrangement squeezed
	 * into 360px -- a tool whose whole purpose is that you can trust what
	 * you see, showing something the app never does.
	 *
	 * Never called by the app. Threading an explicit arrangement through
	 * fourteen constructors would be a large change made entirely for the
	 * benefit of a renderer.
	 */
	static void force_touch_primary(int touch);

	/*
	 * The device's screen in dp, for arrangements that follow how the
	 * device is held (sec 8.7): landscape or portrait, folded or open.
	 * The SCREEN and never the window, because opening the on-screen
	 * keyboard shrinks the window's height, and a rule keyed on the
	 * window would change the arrangement every time it opened.
	 *
	 * Invalid where there is no such thing to follow -- a desktop's
	 * windows are the user's to size -- and callers keep their older
	 * answer there. force_screen_size() is the same seam
	 * force_touch_primary() is, invalid to go back to asking.
	 */
	QSize screen_size() const;
	static void force_screen_size(const QSize &size_dp);

	/*
	 * Whether this application is the one in front -- one of its windows
	 * has the focus, rather than a browser or another program. What sec
	 * 8.3's "away" rule reads beside visibility: a window that can be seen
	 * behind another program is not being watched (the holder,
	 * 2026-09-29). An application-wide answer on purpose, so a BeerSSH
	 * dialog in front of the terminal does not count as away.
	 *
	 * Forced the same way as force_touch_primary(), because the offscreen
	 * platform the suite runs on never activates anything. Forcing it
	 * emits application_active_changed, as a real change does.
	 */
	bool is_application_active() const;
	static void force_application_active(int active);

	/*
	 * Whether this platform can ask the user to prove it is them --
	 * BiometricPrompt on Android, and nothing on the desktops this
	 * targets. sec 11 asks for the platform equivalent where one exists
	 * and for it to be **absent rather than faked** where one does not,
	 * so this gates whether the option is offered at all: a checkbox that
	 * promises a prompt the device cannot show is worse than no checkbox.
	 */
	bool has_biometric() const;

	/* The same seam, and it earns its place for the same reason: the
	 * whole decision path is unreachable on a desktop otherwise. */
	static void force_biometric(int available);

	/* What a forced prompt answers; no, until a test says otherwise. */
	static void force_biometric_answer(bool given);
	static bool forced_biometric_answer();

	/*
	 * Whether a window put out of sight can be brought back (sec 5.5):
	 * the tray icon on a desktop, the launcher on Android. False on a
	 * desktop with no notification area -- where a hidden window is a
	 * process nobody can reach, so "keep running" is not offered.
	 */
	bool has_way_back() const;

	/*
	 * Whether a window of BeerSSH's own can be opened beside this one: a
	 * desktop's new window, grid or detached pane. Not on Android, where
	 * the app is one window the system places. Entries that need one are
	 * still in the menus there, greyed (sec 8.7a): the menus are the same
	 * everywhere, what cannot work here is switched off.
	 */
	virtual bool has_windows() const { return true; }
	static void force_way_back(int available);

	/*
	 * Ask, and hear the answer later.
	 *
	 * Asynchronous because every platform that has this shows a system
	 * dialog: there is no version of the question that returns a bool.
	 * `done` is called exactly once, with false where the user failed,
	 * cancelled, or the platform cannot ask at all.
	 */
	virtual void authenticate(const QString &reason,
	                           std::function<void(bool)> done) = 0;

protected:
	virtual bool platform_is_touch_primary() const = 0;
	virtual QSize platform_screen_size() const = 0;

	/* What terminfo_directory() answers when nothing is forcing it. */
	virtual QString platform_terminfo_directory() const = 0;
	virtual bool platform_has_biometric() const = 0;
	virtual bool platform_has_way_back() const { return true; }
	virtual void platform_notify(const QString &title, const QString &body) = 0;
	virtual quint32 platform_notify_rich(const bssh_rich_notification_t &notification) {
		platform_notify(notification.title, notification.body);
		return 0;
	}
	virtual void platform_close_notification(quint32 handle) { Q_UNUSED(handle); }
	virtual void platform_set_sleep_inhibited(bool inhibit) = 0;

private:
	bool m_sleep_inhibited = false;

protected:

public:

	/*
	 * Keep the process alive with no window on screen (sec 5.1 / 5.5).
	 *
	 * The same call, two entirely different mechanisms: on Android it
	 * starts and stops the foreground service, because a backgrounded app
	 * cannot hold a socket open; on desktop the process simply keeps
	 * running, and the work is stopping Qt from quitting on the last
	 * window and putting an icon in the tray so the user can get back.
	 * Callers state the intent and never learn which happened.
	 */
	virtual void set_keep_alive(bool keep_alive) = 0;

	/*
	 * Put the app out of sight without ending it (sec 5.5), and answer
	 * whether the PLATFORM did it.
	 *
	 * The two are not the same operation, which is the whole reason this
	 * is here. On desktop, out of sight means the window hides and the
	 * tray icon is the way back -- that is the caller's own window to
	 * hide, so this answers false and the caller hides it. On Android it
	 * means the TASK moves to the back, exactly as the Home button does,
	 * and the window goes with it intact.
	 *
	 * Hiding the window on Android instead is what this replaces, and it
	 * did not survive contact with a device: a hidden top-level widget
	 * leaves the Activity showing nothing, and the launcher then RESUMES
	 * that Activity rather than starting it, so nothing ever calls show()
	 * again. Choosing "keep running" left a blank white screen that no
	 * amount of relaunching recovered -- only a force-stop, which is
	 * precisely the thing sec 5.5 is trying to avoid asking of anyone.
	 *
	 * A bool rather than two methods because the caller states one intent
	 * and only needs to know whether there is anything left for it to do.
	 */
	virtual bool send_to_background() = 0;

	/*
	 * Whether this platform can keep the window out of the operating
	 * system's screenshot and recents-thumbnail path (sec 11).
	 *
	 * Asked separately from doing it, because sec 11 is explicit that
	 * there is no portable desktop equivalent and that one must not be
	 * promised in the UI. A checkbox offering to hide a terminal from
	 * screenshots, on a platform where nothing can, is worse than no
	 * checkbox: it is a security control that reports success and does
	 * nothing.
	 */
	/*
	 * Whether the platform may pause the app to save battery, and the way
	 * to ask it not to (sec 5.4). Nothing to ask on the desktop.
	 */
	virtual bool battery_restricted() const { return false; }
	virtual void request_battery_exemption() {}

	virtual bool can_hide_from_screenshots() const = 0;

	/*
	 * Applies it. A no-op where the platform cannot -- callers state the
	 * intent and ask the question above to decide whether to offer it.
	 */
	virtual void set_hide_from_screenshots(bool hide) = 0;

	/*
	 * Hide the system's status bar -- the clock and the icons above the
	 * window -- where there is one, for good: a swipe down from the top
	 * shows it for a few seconds and it goes again by itself. Asked for by
	 * the holder 2026-10-09; height is what a phone's terminal is short of,
	 * in landscape most of all. The navigation bar stays, since Back and
	 * Home are used. Nothing on a desktop, whose window manager owns its
	 * own bars.
	 */
	virtual void hide_status_bar() {}

	/*
	 * How many sessions are connected, how many are on their way there,
	 * how many are out of attempts and waiting for the network to change,
	 * and how many are stopped on a question -- notification text on Android, the tray tooltip on desktop.
	 * Taken from the session registry, never from the view state: panes
	 * and tabs come and go, sessions are what matter (sec 5.2).
	 */
	virtual void set_session_count(int connected, int connecting, int waiting, int asking) = 0;

	/* The words for those counts, the same on every platform. */
	static QString session_status(int connected, int connecting, int waiting, int asking = 0);

	/*
	 * Reports, through `changed`, each time the app's window comes in front
	 * of the user or goes away -- from the platform's own lifecycle, on
	 * whatever thread the platform reports it, and never through Qt's event
	 * loop. For the hang watchdog (sec 5.1), which has to know the answer
	 * precisely when that loop is the thing that has stopped.
	 *
	 * False where the platform has no such signal, and `changed` is then
	 * never called. Called once; a second call is not supported.
	 */
	virtual bool watch_foreground(std::function<void(bool foreground)> changed) = 0;

	/*
	 * The main loop has gone silent: if the window is stopped, free the
	 * main thread from waiting for a surface (sec 5.6). From the hang
	 * watchdog's thread. Only Android has such a wait.
	 */
	virtual void free_surface_wait() {}

	/*
	 * Reconnecting, reconnect failed, a bell in an unfocused pane.
	 *
	 * Split public-from-virtual the way has_biometric() and
	 * is_touch_primary() already are, and for a reason this one paid for:
	 * it was a bare pure virtual, implemented on both platforms, and
	 * called by NOTHING for as long as it existed. Reading the interface
	 * found nothing wrong because nothing was -- the declarations are
	 * exactly what is not missing. What finds it is asking each method
	 * who calls it, and what keeps it found is `notified', which a test
	 * can hear.
	 */
	void notify(const QString &title, const QString &body);

	/*
	 * A notification that can be told apart afterwards (kitty's OSC 99):
	 * buttons, an urgency (0 to 2), an expiry in ms (-1 none). Returns a
	 * handle the signals below name, or 0 where the platform shows only
	 * plain ones -- it is then shown as notify() shows it, and nothing
	 * comes back. close_notification() takes one down early.
	 * notification_support() is OSC 99's p=? answer for what this
	 * platform does.
	 */
	using rich_notification_t = bssh_rich_notification_t;
	quint32 notify_rich(const rich_notification_t &notification);
	void close_notification(quint32 handle);
	static QByteArray plain_notification_support() { return "p=title,body,?:o=always,unfocused,invisible"; }
	virtual QByteArray notification_support() const { return plain_notification_support(); }

	/*
	 * Asks for attention to `window` the way the desktop does it: the
	 * urgency hint (QApplication::alert, xterm's bellIsUrgent), shown on the
	 * taskbar and cleared by the desktop when the window is raised. Nothing
	 * where there is no such thing, as on Android. For the bell (sec 5.5).
	 *
	 * Emits attention_requested first, as notify() emits notified, so a
	 * test can hear the request: offscreen, the hint itself shows nowhere.
	 */
	void request_attention(QWidget *window);

	/*
	 * Keeps the computer from sleeping while `inhibit` holds (sec 5.5): for a
	 * host whose "keep the computer awake while connected" is on, the long
	 * remote build a lid close would otherwise drop. The holder's answer of
	 * 2026-09-26 -- a per-host toggle, off by default.
	 *
	 * Split public-from-virtual as notify() is, so a test can hear the
	 * decision without the machine acting on it, and the platform is asked
	 * only when the answer changes. can_inhibit_sleep() says whether there is
	 * anything to ask: false where there is no such mechanism, and the option
	 * is then not offered.
	 */
	void set_sleep_inhibited(bool inhibit);
	bool sleep_inhibited() const { return m_sleep_inhibited; }
	virtual bool can_inhibit_sleep() const = 0;

signals:
	/* Emitted for every notify(), before the platform shows anything. */
	void notified(const QString &title, const QString &body);

	/*
	 * A notification from notify_rich() clicked (button 0) or one of its
	 * buttons pressed (1 on), and one gone, by whatever closed it.
	 */
	void notification_activated(quint32 handle, int button);
	void notification_closed(quint32 handle);

	/* Emitted for every request_attention(), before the window is marked. */
	void attention_requested(QWidget *window);

	/* Emitted when set_sleep_inhibited() changes its answer. */
	void sleep_inhibition_changed(bool inhibited);

	/*
	 * The user asked for the windows put out of sight back -- the tray
	 * icon clicked, or its Show entry (sec 5.5). The way back the tray
	 * was always said to be, and for a long time was not: its menu held
	 * Quit and nothing else.
	 */
	void show_requested();

public:

	/*
	 * Where the curated font set lives (sec 9.4).
	 *
	 * The two platforms answer this from genuinely different places -- an
	 * installed share directory or a source checkout on desktop, the
	 * packaged assets on Android, with the rest of the set downloaded
	 * later (sec 9.4) -- and sec 3 says a difference like that
	 * belongs behind this interface rather than in an #ifdef inside the
	 * renderer. bssh_font_catalog asks once at startup and never learns
	 * which kind of path it got.
	 *
	 * May be empty when nothing is bundled, which is not an error: the
	 * catalog then falls back to system-installed families and, failing
	 * that, down sec 9.3's chain.
	 */
	virtual QString font_directory() const = 0;

	/*
	 * A directory holding a compiled terminfo database, or empty where
	 * the system already has one (project.md sec 12.3p).
	 *
	 * Empty is the ordinary answer and is not an error, exactly as
	 * font_directory()'s is: a desktop has /usr/share/terminfo and
	 * anything the app shipped would be a worse copy of it.
	 *
	 * Android is why this exists. It has no terminfo database at all,
	 * so a local shell there is handed TERM=xterm-256color naming an
	 * entry nothing on the device can look up -- and every program that
	 * asks the library what the terminal can do gets no answer.
	 *
	 * A REAL path, never a Qt virtual one. font_directory() may return
	 * "assets:/fonts" because only Qt reads it; this is read by ncurses
	 * and by whatever the user runs, through open(2), which knows
	 * nothing about Qt's file engine. An implementation that bundles
	 * the database in the package therefore has to unpack it before
	 * answering.
	 */
	QString terminfo_directory() const;

	/*
	 * The same seam force_touch_primary() is, and it closes a gap this
	 * tree had written down: `create_local()` asks the platform for this
	 * directory, and on a desktop the answer is empty BY DESIGN -- so a
	 * factory that asks correctly and one that never asks produce the
	 * same session, and sec 12.3q recorded that as untestable for want
	 * of "a platform test double, which this tree does not have". It
	 * needed one answer forced, not a whole double.
	 *
	 * A NULL string stops forcing; an EMPTY one forces the desktop's own
	 * answer. The two are different here -- empty means "say nothing, let
	 * the library look where it always looks" -- which is why this takes
	 * a QString and tests isNull() rather than isEmpty().
	 */
	static void force_terminfo_directory(const QString &directory);

	/*
	 * For a test: notify_rich() answers with `handle` and records what it
	 * would show, and close_notification() records the handle, instead of
	 * asking the desktop -- whose service a test has no bus to reach, and
	 * whose notifications would land on the screen of whoever runs it.
	 * 0 stops forcing.
	 */
	static void force_rich_notifications(quint32 handle);
	static bssh_rich_notification_t last_forced_notification();
	static QList<quint32> forced_closes();

	/*
	 * The user's OpenSSH directory (~/.ssh), or empty where that is not a
	 * meaningful place (project.md sec 10.6, sec 11).
	 *
	 * A platform question rather than a path question, which is why it is
	 * asked here rather than derived from HomeLocation. Android HAS a
	 * writable home -- the app's own sandbox -- so probing whether ~/.ssh
	 * can be created succeeds there and produces a .ssh directory inside
	 * the APK's private storage that no ssh client will ever read. Empty
	 * means "this platform does not have one", and every caller falls
	 * back to the app's own storage.
	 */
	virtual QString openssh_directory() const = 0;

	/*
	 * A document this app was ASKED to open, or empty (project.md sec
	 * 10.5). A preset file, in practice -- the only file type BeerSSH
	 * knows how to be handed.
	 *
	 * The two platforms are handed one in genuinely different ways: a
	 * path on the command line from a desktop file manager, an intent
	 * carrying a content:// URI on Android. That is the difference sec 3
	 * says belongs behind this interface, and it is also the answer to a
	 * problem the other direction could not solve -- picking a file from
	 * inside the app does not work on Android, while being GIVEN one
	 * does, and being given one is how Android expects this to work
	 * anyway.
	 */
	virtual QString launch_document() const = 0;

	/*
	 * A string extra from the launching intent, or empty -- what the
	 * store screenshots name their view with (ui/store_view.h). Android
	 * only; a desktop is launched with a command line, which says the
	 * same thing as --store-view.
	 */
	virtual QString launch_extra(const QString &key) const {
		Q_UNUSED(key);
		return QString();
	}

	/*
	 * Whether the system is asking for a light or dark interface, or
	 * Unknown when nothing will say (project.md sec 6.2).
	 *
	 * A platform question, and a surprisingly awkward one: Qt's own
	 * QStyleHints::colorScheme() is authoritative where a platform theme
	 * is wired up and returns Unknown where it is not -- which is a plain
	 * Linux session with no platform-theme plugin engaged, where the
	 * desktop's preference is still perfectly readable from the XDG
	 * portal. Answering "Unknown" there and drawing a light window on a
	 * dark desktop is the failure this method exists to avoid, so each
	 * platform is allowed more than one way to find out.
	 *
	 * Qt's setColorScheme() is deliberately NOT used to apply the answer:
	 * measured on this tree's own Qt 6.8.2, it is ignored on Linux under
	 * both offscreen and xcb, with and without a platform theme -- no
	 * signal, no palette change. The palette is set by bssh_theme
	 * instead, which works the same everywhere.
	 */
	virtual bssh_appearance_t system_appearance() const = 0;

	/*
	 * The system's font-scale accessibility setting, 1.0 being the
	 * default (sec 9.5). It scales the interface -- menus, forms, the host
	 * list -- and deliberately NOT the terminal grid, which sets its own
	 * point size and whose column count must not move under a font
	 * setting; the caller applies it to the application font only.
	 *
	 * Only Android returns anything but 1.0. Qt applies the desktop's own
	 * font size to the default font already, so a desktop has nothing to
	 * add; Android's fontScale Qt ignores, measured on a Note 9, so the
	 * Android backend reads it and hands it back for the caller to apply.
	 *
	 * Read fresh on every call, and asked again whenever the app becomes
	 * active (bssh_follow_interface_scale): the manifest declares fontScale
	 * among the configuration changes it handles, so Android does NOT
	 * recreate the activity on a change, and a value read once at start
	 * stayed until the next start -- measured on the Fold.
	 *
	 * Forced the way force_screen_size() is, 0 to go back to asking: the
	 * desktop only ever answers 1.0, and the suite needs another answer.
	 */
	double system_font_scale() const;
	static void force_system_font_scale(double scale);

protected:
	virtual double platform_system_font_scale() const = 0;

public:

	/*
	 * Tier 4 of the shared dark-desktop rule (claude-guidelines
	 * harmonization.md): the scheme the desktop wrote down, for a
	 * desktop that tells Qt nothing.
	 *
	 * The three sources above do not fail VISIBLY on a Trinity or KDE 3
	 * session, which is what makes this worth its own rung. That desktop
	 * exposes no Qt 6 platform theme and runs no XDG portal, so the hint
	 * answers Unknown and the portal cannot be asked -- and with nothing
	 * integrated Qt hands the program its DEFAULT LIGHT PALETTE, so the
	 * palette rung finds no dark palette and reports light while working
	 * correctly. A false sense of coverage rather than a gap.
	 *
	 * `sources` are files to consult in order, so the parsing is
	 * testable without a desktop; bssh_kdeglobals_sources() is the real
	 * list. Returns UNKNOWN when no file can be read or parsed --
	 * ABSTAIN RATHER THAN GUESS, because the errors are not symmetric: a
	 * wrong light answer is merely plain, a wrong dark one is unreadable
	 * text on a pale background.
	 */

protected:
	/*
	 * The palette the PLATFORM handed us, captured at construction --
	 * before bssh_theme has applied one of its own.
	 *
	 * The last-resort half of the detection above reads a palette's
	 * lightness, and reading the CURRENT one is a trap: the app
	 * overwrites it with its own choice, so "what is the system asking
	 * for" would answer with what the app last decided. Force the theme
	 * to Light once and the fallback reports Light as the system
	 * preference for the rest of the session.
	 */
	QPalette startup_palette() const { return m_startup_palette; }

public:

private:
	QPalette m_startup_palette;

public:

signals:
	/*
	 * The system's light/dark preference changed while running. Following
	 * it live is most of what "follows the system" means to a user: a
	 * theme that is only right at startup is one they will call broken.
	 */
	void appearance_changed();

	/*
	 * Connectivity changed and any live session should re-check itself:
	 * ConnectivityManager callbacks on Android, QNetworkInformation on
	 * desktop -- where the case that matters is a laptop waking up, which
	 * kills every TCP connection while looking exactly like a flap.
	 *
	 * The reconnection machine that consumes this is bssh_conn_manager at
	 * M5; this is the platform half of it, and it is emitted whether or
	 * not anything is listening yet.
	 */
	void network_changed();

	/* is_application_active() may have a new answer. */
	void application_active_changed();

	/*
	 * The system handed a running app something to open: what
	 * launch_document() would have said had it not been running yet.
	 * Android only -- a desktop start is always a new process.
	 */
	void document_opened(const QString &document);
};


/*
 * The colour-scheme files the desktops here write, most authoritative
 * first. Separate from the parser so a test can supply its own.
 *
 * Two dialects, because a desktop with no dark-mode status is the normal
 * case and each spells the same statement differently: TDE and KDE 3 use
 * [General] with decimal triples, LXQt uses [Palette] with #rrggbb. The
 * LXQt writes the APPLIED palette into its own config under [Palette],
 * so it is a fixed path like the rest.
 */
QStringList bssh_scheme_sources();


/*
 * The appearance those files state, or UNKNOWN. See the comment on
 * system_appearance() above for why this rung exists.
 *
 * THE COLOURS DECIDE, NEVER THE SCHEME NAME. `colorScheme=DarkBlue.kcsrc`
 * contains "Dark" by luck; plenty of dark schemes do not, and a name is
 * not a predicate about luminance.
 */
bssh_appearance_t bssh_appearance_from_scheme_files(const QStringList &sources);

#endif /* BSSH_PLATFORM_H */
