#include <QApplication>
#include <QStyle>
#include <QLoggingCategory>
#include <QFile>
#include <QIcon>
#include <QStandardPaths>
#include <QString>
#include <QStringList>
#include <QTextStream>
#include <QTimer>

#ifdef Q_OS_ANDROID
#endif
#include "platform/headless.h"
#include "model/app_settings.h"
#include "model/size_hold.h"
#include "ui/interface_scale.h"
#include "model/command_line.h"
#include "term/term_features.h"
#include "model/profile.h"
#include "model/profile_store.h"
#include "model/session_registry.h"
#include "model/handoff_point.h"
#include "model/program_watch.h"
#include "model/session.h"
#include "model/font_download.h"
#include "platform/platform.h"
#include "term/font_catalog.h"
#include "model/custom_font.h"
#include "term/picture_spill.h"
#include "crash_trace.h"
#include "hang_watchdog.h"
#include "ui/back_key.h"
#include "ui/main_window.h"
#include "ui/ordered_window.h"
#include "ui/store_view.h"
#include "ui/theme.h"
#include "qtkit/qtkit_activity.h"
#include "qtkit/qtkit_back_key.h"
#include "qtkit/qtkit_start.h"
#include "qtkit/qtkit_stop_signals.h"
#include "qtkit/qtkit_style.h"

#include <csignal>

Q_LOGGING_CATEGORY(bssh_stop_log, "bssh.stop", QtInfoMsg)
/* The style the windows are drawn with. */
Q_LOGGING_CATEGORY(bssh_style_log, "bssh.style", QtInfoMsg)

/*
 * BeerSSH -- SSH terminal for Android and desktop (project.md sec 0.1).
 *
 * The arguments are xterm's and konsole's, because opening a local shell
 * on desktop (sec 2) made this a terminal emulator as well as an SSH
 * client, and `beerssh -e htop` is a sentence people already know how to
 * say. bssh_parse_command_line is where they are read -- all of them, in
 * one place, which they were not: this function had a hand-rolled loop
 * and platform_desktop had a second scan of its own for a preset file.
 * See sec 8.6, and --help.
 *
 * --self-test constructs the window, pumps the event loop once and exits
 * 0. It is what CI runs under the offscreen QPA plugin (sec 12.4): a GUI
 * that cannot be launched headlessly is a GUI CI cannot check at all, and
 * this is the cheapest possible smoke test that the widget tree, the
 * platform implementation and the font metrics all come up.
 */
namespace {

/*
 * The saved session --load names (sec 8.6), or an invalid profile.
 *
 * Resolved here, before a window exists, so that a name that matches
 * nothing is a message on stderr and a non-zero exit rather than a dialog
 * over a window that should not have opened. A console program's errors
 * belong on the console.
 *
 * The store is read directly rather than through the window's, which is
 * built with the same (default) directory a moment later. Two readers of
 * one INI file is what it is designed for -- sec 10.6 expects the files
 * to be hand-edited while the app runs.
 */
bssh_profile_t saved_session_named(const QString &name, QString *error) {
	bssh_profile_store store;

	for (const bssh_profile_t &profile : store.profiles()) {
		if (profile.name.compare(name, Qt::CaseInsensitive) == 0) return profile;
	}

	*error = QStringLiteral("no saved session called \"%1\"").arg(name);
	return bssh_profile_t();
}

/*
 * --add, --remove and --list on an ordered window's list. True when that was
 * all there was to do, with the program's exit status; false when a window
 * is to be opened for it.
 */
bool ordered_window_answered(const bssh_command_line_t &line, QTextStream &out, QTextStream &err, int *status) {
	bssh_profile_store store;
	bssh_ordered_list list(store.directory(), line.ordered);
	const auto host_of = [&store](const bssh_ordered_entry_t &entry) {
		if (entry.profile_id == 0) return entry.target;
		const QString name = store.profile(entry.profile_id).name;
		return name.isEmpty() ? QStringLiteral("(a host deleted since)") : name;
	};

	if (line.ordered_list) {
		for (const bssh_ordered_entry_t &entry : list.state().entries)
			out << entry.written_name() << (entry.is_local() ? QString() : QLatin1Char('\t') + host_of(entry))
			    << Qt::endl;
		return true;
	}
	const bool adding = !line.ordered_add.isEmpty();
	if (!adding && line.ordered_remove.isEmpty()) return false;

	*status = 1;
	bssh_ordered_entry_t entry;
	QString why;
	bssh_ordered_entry_t::read_name(adding ? line.ordered_add : line.ordered_remove, entry, &why);
	entry.target = line.target;
	if (!line.saved_session.isEmpty()) {
		entry.profile_id = saved_session_named(line.saved_session, &why).id;
		if (entry.profile_id == 0) {
			err << "beerssh: " << why << Qt::endl;
			return true;
		}
	}

	if (adding) {
		if (!list.change([&entry](bssh_ordered_state_t &state) { state.add(entry); return true; }, &why)) {
			err << "beerssh: the list could not be written: " << why << Qt::endl;
			return true;
		}
		/* An open window shows it; otherwise one is opened on it. */
		*status = 0;
		return list.is_claimed_elsewhere();
	}

	/* By its name alone where only one host has it. */
	const bssh_ordered_state_t state = list.state();
	const QList<bssh_ordered_entry_t> named = state.named(entry.name);
	const bool host_given = !entry.is_local();
	QString key = entry.key();
	if (!host_given && state.index_of(key) < 0 && named.size() == 1) key = named.first().key();
	if (state.index_of(key) < 0) {
		err << "beerssh: " << (named.isEmpty() || host_given
		        ? QStringLiteral("no \"%1\" in the ordered window \"%2\"").arg(entry.name, line.ordered)
		        : QStringLiteral("\"%1\" is there on several hosts; say which").arg(entry.name)) << Qt::endl;
		return true;
	}
	if (list.change([&key](bssh_ordered_state_t &now) { return now.remove(key); }, &why)) *status = 0;
	else err << "beerssh: the list could not be written: " << why << Qt::endl;
	return true;
}

} /* namespace */

int main(int argc, char *argv[]) {
	/*
	 * Read BEFORE QApplication exists, and Qt is then handed nothing but
	 * the program's own name.
	 *
	 * Not a style choice -- measured. Qt's XCB plugin eats `--geometry`,
	 * `--title` and `--name` out of argv on the way past, and the Wayland
	 * and offscreen plugins leave them alone: `beerssh --title Logs` set
	 * a title on one desktop and vanished on another, and `--geometry
	 * 80x24` was twenty-four ROWS here and twenty-four PIXELS there. Qt
	 * has its own meanings for those spellings and is entitled to them;
	 * what it cannot have is this program's command line, whose whole
	 * value is that it is xterm's (sec 8.6).
	 *
	 * The cost is that Qt's toolkit options are no longer accepted on the
	 * command line. They all have environment variables -- QT_QPA_PLATFORM
	 * is what `make test` and tool/check-deb.sh already use -- and an
	 * option that works on one display server is worse than one that is
	 * not offered.
	 */
	QStringList raw;
	for (int i = 0; i < argc; ++i) raw.append(QString::fromLocal8Bit(argv[i]));

	bssh_command_line_t line = bssh_parse_command_line(raw);
	bssh_set_command_line(line);

	QTextStream out(stdout);
	QTextStream err(stderr);

	/*
	 * Everything that only prints is answered HERE, before QApplication
	 * exists -- because QApplication needs a display, and these are
	 * exactly the invocations that happen without one.
	 *
	 * Found by running it: with DISPLAY unset, `beerssh --help` died with
	 * "could not connect to display" and exit 141 rather than printing
	 * anything. That is `--help` over SSH, `--help` in a container, and
	 * `--man` in the package build that generates beerssh.1 -- three
	 * places a terminal emulator has no business needing a screen.
	 *
	 * The version comes from the build's own define rather than from
	 * QCoreApplication::applicationVersion(), which nothing has set yet;
	 * it is the same string, and setApplicationVersion below reads it too.
	 */
	if (!line.error.isEmpty()) {
		err << "beerssh: " << line.error << Qt::endl
		     << "Try 'beerssh --help'." << Qt::endl;
		return 2;
	}
	if (!line.listing.isEmpty()) {
		out << line.listing;
		return 0;
	}
	if (line.help) {
		out << bssh_command_line_usage();
		return 0;
	}
	if (line.version) {
		out << "beerssh " << BSSH_VERSION_STRING << Qt::endl
		     << BSSH_COPYRIGHT_LINE << Qt::endl;
		return 0;
	}
	if (line.man) {
		out << bssh_command_line_man_page(QStringLiteral(BSSH_VERSION_STRING));
		return 0;
	}
	if (line.completion) {
		out << bssh_command_line_completion();
		return 0;
	}

	/*
	 * `--load=?`, answered here with the others and for the same reason:
	 * a script asking what this program can open has no business needing
	 * a display, and the shell completion that calls it runs in every
	 * terminal somebody opens.
	 *
	 * The identity is set BEFORE the store is built, because the store's
	 * default directory is QStandardPaths::AppConfigLocation and that
	 * reads QCoreApplication's application name -- which is a static and
	 * answers with no instance, but answers "beerssh" only once it has
	 * been told. Without this the listing would read a different
	 * directory from the one the app uses, and would confidently print
	 * nothing.
	 *
	 * Setting them twice is harmless: the calls below are left where they
	 * are so the ordinary path still reads in one place.
	 */
	if (line.saved_session == QStringLiteral("?")) {
		QCoreApplication::setOrganizationDomain(QStringLiteral("vibes.se"));
		QCoreApplication::setApplicationName(QStringLiteral("beerssh"));

		out << bssh_saved_session_listing();
		return 0;
	}

	/*
	 * A store screenshot (ui/store_view.h): named on the command line, or
	 * on Android by the launching intent once there is an application to
	 * ask. Checked against the names here, so a misspelt view is a refused
	 * start rather than a real window photographed in its place.
	 */
	if (!line.store_view.isEmpty() && !bssh_store_view_names().contains(line.store_view)) {
		err << "beerssh: no store view named \"" << line.store_view << "\"; there are "
		     << bssh_store_view_names().join(QStringLiteral(", ")) << Qt::endl;
		return 2;
	}

	/*
	 * An ordered window's list changed or printed (sec 8.1a): a change to a
	 * file, which an open window follows, so it needs no display and works
	 * from an SSH login. Only one that has to be opened goes on from here.
	 */
	if (!line.ordered.isEmpty()) {
		QCoreApplication::setOrganizationDomain(QStringLiteral("vibes.se"));
		QCoreApplication::setApplicationName(QStringLiteral("beerssh"));
		int status = 0;
		if (ordered_window_answered(line, out, err, &status)) return status;
	}

	int qt_argc = 1;
	char *qt_argv[] = { argv[0], nullptr };
	bssh_drop_theme_when_offscreen();
	QApplication app(qt_argc, qt_argv);
#ifdef Q_OS_ANDROID
	/* Back and the Menu key ahead of Qt, which froze the app on them (sec 6.4). */
	new qtkit_back_key(app, bssh_back_step);
#endif

	QCoreApplication::setOrganizationDomain(QStringLiteral("vibes.se"));
	QCoreApplication::setApplicationName(QStringLiteral("beerssh"));
	/* Set by the build (see the Makefile's VERSION), so the app, the APK
	 * and the Debian package cannot disagree about what this is. */
	QCoreApplication::setApplicationVersion(QStringLiteral(BSSH_VERSION_STRING));
	/* Freedesktop app ID, so the window matches its .desktop entry (sec 0.1). */
	QGuiApplication::setDesktopFileName(QStringLiteral("se.vibes.beerssh"));

	/*
	 * A crash leaves a trace in the data directory (crash_trace.h): the
	 * holder's first one left nothing at all. Once the name is set, which
	 * the directory is found by.
	 */
	bssh_install_crash_trace(QFile::encodeName(
	        QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)));

	if (line.store_view.isEmpty()) {
		if (bssh_platform *platform = bssh_platform::instance())
			line.store_view = platform->launch_extra(QStringLiteral("store_view"));
	}

	/*
	 * Isolated before ANY store is opened -- the settings read just below
	 * included -- and refused outright if it cannot be: a store screenshot
	 * of the real data is the one outcome this must never produce.
	 */
	if (!line.store_view.isEmpty()) {
		if (!bssh_store_view_names().contains(line.store_view)) {
			qWarning("store view: no view named %s", qPrintable(line.store_view));
			return 2;
		}
		if (!bssh_store_view_isolate()) return 1;
	}

	/*
	 * And the icon explicitly. setDesktopFileName is enough on Wayland,
	 * where the compositor looks the entry up, and is NOT enough on X11:
	 * the window manager wants _NET_WM_ICON on the window itself, so
	 * without this the running window shows a generic placeholder while
	 * the launcher that started it has a perfectly good icon. Seen on a
	 * real X11 desktop, running the packaged build.
	 *
	 * From the icon theme first, where the packaging installs it
	 * (sec 12.2), and else compiled in: a build run from the tree, or a
	 * test under -platform offscreen, finds no theme icon and had no
	 * window icon at all. bssh_window_icon() says which file.
	 */
	QGuiApplication::setWindowIcon(bssh_window_icon());

	/*
	 * The curated font set (sec 9), before any widget is built: a view
	 * measures its cell the moment it is constructed, and a font that
	 * registers after that measurement is a font the grid was not sized
	 * for. Loading it here is also why nothing further down has to know
	 * where fonts come from.
	 *
	 * Silent when the directory is missing. On a developer's checkout
	 * before tool/fetch-fonts.sh has run, the catalog falls back to
	 * whatever monospace families the system already has (sec 9.4), and a
	 * warning on every start would be noise about a state that renders
	 * perfectly well.
	 */
	bssh_platform *platform = bssh_platform::instance();

	/*
	 * Scale the interface with the system font-size accessibility setting
	 * (sec 9.5), before any widget is built so chrome is measured at the
	 * right size from the first one. The terminal grid is untouched: it
	 * builds its own font with an explicit point size, so this moves the
	 * menus, forms and host list around it and never the column count.
	 *
	 * Only Android reports anything but 1.0. A font-size change does NOT
	 * recreate the activity -- the manifest handles fontScale itself -- so
	 * this is applied again each time the app comes back to the front,
	 * which is when a change made in Android's Settings can arrive. Off is
	 * honoured for the user who wants this app's chrome at its own size.
	 */
	bssh_follow_interface_scale();

	/*
	 * Pictures a crashed instance spilled (sec 7.1). Sealed under a key
	 * that died with it, so they are unreadable noise -- but they are
	 * still disk, and nothing else will ever remove them.
	 */
	bssh_picture_spill::sweep_abandoned(bssh_picture_spill::default_base());

	if (platform) {
		const QString font_dir = platform->font_directory();
		int faces = bssh_font_catalog::instance().load_bundled(font_dir);

		/*
		 * And whatever was downloaded on this device (sec 9.4), after the
		 * bundle so a bundled face is never shadowed by a fetched copy.
		 */
		faces += bssh_font_catalog::instance().load_bundled(bssh_downloaded_font_directory());

		/* And the user's own file, if one was imported (sec 9.4). */
		bssh_load_custom_font();

		/*
		 * One line, because "the terminal font looks wrong" and "no fonts
		 * were found" are the same bug report, and only this can tell them
		 * apart. It is worth it specifically on Android, where the fonts
		 * live behind the assets: scheme and a packaging mistake produces
		 * an app that renders in the system font and never says why.
		 */
		if (faces > 0) {
			qInfo("beerssh: %d font faces from %s", faces, qPrintable(font_dir));
		} else {
			qInfo("beerssh: no bundled fonts (%s) -- using system families",
			      font_dir.isEmpty() ? "no font directory" : qPrintable(font_dir));
		}
	}

	/*
	 * What the command line asked to open, as one profile (sec 8.6).
	 *
	 * A destination, a saved session by name, or a local shell dressed
	 * with whatever -e, --workdir and -T said. Assembled here rather than
	 * inside the window because every way of getting it wrong is a
	 * console error -- an unknown session name, a directory that is not
	 * one -- and those belong on stderr before a window appears.
	 */
	bssh_profile_t launch;

	if (!line.ordered.isEmpty()) {
		/* Its list says what it opens. */
	} else if (!line.saved_session.isEmpty()) {
		QString reason;
		launch = saved_session_named(line.saved_session, &reason);
		if (!launch.is_valid()) {
			err << "beerssh: " << reason << Qt::endl;
			return 2;
		}
	} else if (!line.target.isEmpty()) {
		launch = bssh_profile_t::from_target(line.target);
	} else if (line.opens_a_session()) {
		/*
		 * -e, --workdir, -T or --hold with no destination: a local
		 * shell, on either platform. The DEFAULT differs by device
		 * (sec 8.5) and an explicit request does not -- somebody who
		 * typed a command has said which they want.
		 */
		launch = bssh_profile_t::local_shell();
	}

	/* A grid of nothing named is a grid of local shells. */
	if (!launch.is_valid() && line.grid_cols > 0 && line.ordered.isEmpty()) launch = bssh_profile_t::local_shell();

	if (launch.is_valid()) {
		launch.command = line.command;
		launch.working_directory = line.working_directory;
		launch.hold = line.hold;
		if (!line.title.isEmpty()) {
			launch.name = line.title;
			launch.name_given = true;
		}
	}

	/*
	 * Before the first window, so nothing is painted in one theme and
	 * repainted in the other (sec 6.2). The default is to follow the
	 * desktop, and the detection behind that is bssh_platform's -- Qt's
	 * own hint is not enough on its own.
	 */
	bssh_theme::apply(bssh_theme::from_text(bssh_app_settings().theme()));

	/*
	 * qtkit's style over Qt's (the holder, 2026-12-17: qtkit takes the
	 * theme and touch_metrics, piece by piece): an unticked box seen on a
	 * dark ground, a held button a shade apart, and with a finger every
	 * control and what is pressed inside one 48 tall and wide -- a number
	 * field's minus and plus in place of arrows of 14 by 21. The theme
	 * sets palettes only, so once is enough.
	 */
	if (!qtkit_style::install(app)) qCWarning(bssh_style_log, "qtkit's style could not be put over this one: %s",
	                                           qPrintable(app.style()->name()));
	qtkit_set_touch(platform && platform->is_touch_primary());

	/*
	 * qtkit's mends of the whole program, after the theme and before the
	 * first window: the surface guard that was ours (one more fix in it),
	 * "Display size" and a monitor's scale (sec 8.2), the wait for a
	 * surface a stopped activity never gets (sec 5.6), a button tapped
	 * beside a field with the keyboard up taking the tap, lists' Copy and
	 * a still list. Left out, each for a reason of ours: menus drawn in the
	 * window (bssh_exec_menu turns that on around a menu under a screen
	 * reader alone, sec 6.4), the text size (bssh_follow_interface_scale
	 * carries the fonts, and both would multiply). Words are shown as
	 * written: a label or a tooltip with a name in it shows the name, and
	 * the few that are rich say so. Every list and read-only text scrolls
	 * by a finger, and a page of fields asks for it by name.
	 */
	qtkit_start(app, qtkit_mend_menus_in_window | qtkit_mend_follow_text_size);

	/*
	 * Every start at full brightness with the contrast floor on: those two
	 * last only as long as a run, and the values older versions stored --
	 * a 10 that kept bringing the dim back -- are taken out here, once.
	 */
	bssh_app_settings().forget_session_appearance();

	/* --self-test never opens anything: CI has no server and no shell to run. */

	/*
	 * --term-features, before any session exists (sec 7.1). Process-wide
	 * and ahead of every preset: a reduced terminal is an instruction
	 * about this run, so a stored preset must not restore a feature the
	 * person running the test asked to be without.
	 *
	 * The spec was already validated by the parser, so a bad name has
	 * exited long before here -- this cannot fail.
	 */
	if (!line.term_features.isEmpty()) {
		QString ignored;
		bssh_term_features_t::set_process_override(
		        bssh_term_features_t::from_spec(line.term_features, ignored));
	}

	/*
	 * The windows put back and the terminals a new version takes over all
	 * arrive before the event loop runs, and Qt lays them out once it does:
	 * one hold over all of it, let go at the loop, so each terminal is told
	 * the size it settles at once (bssh_size_hold).
	 */
	bssh_size_hold_t starting;
	bssh_main_window window(line.self_test ? bssh_profile_t() : launch);
	window.resize(900, 600);

	/*
	 * Last time's tabs, and then what this device opens with (sec 8.5) --
	 * both skipped when the command line already named a session, which
	 * would otherwise be buried under the restored ones.
	 *
	 * Here rather than in the window's constructor, for the reason
	 * open_default_session() gives: each creates sessions, and a window
	 * is a widget tree rather than a running program.
	 *
	 * Before show() and before the sizing below, which is what lets
	 * --geometry be measured against the terminal that will actually be
	 * on screen rather than against a guess.
	 */
#ifndef Q_OS_ANDROID
	/*
	 * A layout per window, because a window is a process here (sec 8.4)
	 * -- not for a store screenshot, whose hosts are made up, nor for the
	 * smoke test, which owns no window worth remembering.
	 */
	if (!line.self_test && line.store_view.isEmpty()) {
		bssh_profile_store::shared()->use_window_layouts();
	}

	/*
	 * Sent by another start to be one saved window. Somebody else being
	 * that window already, or the window having nothing left in it, is
	 * nothing to show and no shell to open.
	 */
	if (line.restore_window >= 0) {
		if (!bssh_profile_store::shared()->claim_layout(line.restore_window)) return 0;
		window.restore_layout();
		if (!window.has_sessions()) {
			bssh_profile_store::shared()->release_layout();
			return 0;
		}
	}
#endif

	if (!line.self_test && !launch.is_valid() && line.store_view.isEmpty() &&
	    line.adopt_from.isEmpty() && line.restore_window < 0 && line.ordered.isEmpty()) {
#ifdef Q_OS_ANDROID
		window.restore_layout();
#else
		if (!line.no_restore) window.restore_windows();
#endif
		window.open_default_session();
	}

	/*
	 * --geometry is in CELLS (sec 8.6), so the window is sized from what
	 * a grid that big measures rather than from a pixel count: the same
	 * 80x24 has to mean the same terminal in a large font as in a small
	 * one, which is the whole reason xterm counts this way.
	 */
	if (!line.ordered.isEmpty() && !line.self_test) {
		const QSize places = line.grid_cols > 0 ? QSize(line.grid_cols, line.grid_rows) : QSize();
		/* Open already, and asked to come to the front. */
		if (!window.open_ordered(line.ordered, places, !line.ordered_add.isEmpty())) return 0;
		if (line.cols > 0 && line.rows > 0) {
			const QSize grid = window.layout_manager()->places();
			window.resize(window.size_for_grid_of(grid.width(), grid.height(), QSize(line.cols, line.rows)));
		}
	} else if (line.grid_cols > 0 && !line.self_test) {
		/* --geometry is each terminal's size then, 80x24 when not given. */
		window.open_grid(line.grid_cols, line.grid_rows);
		const QSize each = line.cols > 0 && line.rows > 0 ? QSize(line.cols, line.rows)
		                                                  : QSize(80, 24);
		window.resize(window.size_for_grid_of(line.grid_cols, line.grid_rows, each));
	} else if (line.cols > 0 && line.rows > 0) {
		window.resize(window.size_for_grid(line.cols, line.rows));
	}
	if (line.has_position) window.move(line.x, line.y);

#if defined(Q_OS_ANDROID) && QT_VERSION >= QT_VERSION_CHECK(6, 9, 0)
	/*
	 * Edge to edge, with the content kept inside the safe area -- which is
	 * what lets the hidden status bar's height go to the terminal. A
	 * normal window measured the bars without asking whether they were
	 * showing: hidden, the status bar left a blank band of its own height
	 * at the top, the window's frame covering the screen and Qt's content
	 * starting below the band anyway (seen on the Fold, 2026-10-09). The
	 * safe area does follow visibility. Before show(): a window flag set
	 * afterwards re-creates the window.
	 */
	window.setWindowFlag(Qt::ExpandedClientAreaHint);
#endif
	window.show();

	/* After show(): the bar belongs to the window the app now has. */
	if (bssh_platform *platform = bssh_platform::instance()) platform->hide_status_bar();

	if (!line.store_view.isEmpty()) bssh_store_view_show(&window, line.store_view);

	if (line.self_test) {
		QTimer::singleShot(0, &app, &QCoreApplication::quit);
		return app.exec();
	}

	/*
	 * The hang watchdog (sec 5.1), after show() so there is a foreground
	 * window for it to speak about, and not under --self-test above, which
	 * has no run to watch. It arms only on Android.
	 */
	bssh_start_hang_watchdog();

	/*
	 * After show(), so a confirmation has a window to sit on, and never
	 * under --self-test, which has nobody to dismiss it.
	 */
	window.import_launch_document();
	if (!line.self_test && platform) {
		QObject::connect(platform, &bssh_platform::document_opened, &window, &bssh_main_window::open_document);
	}

	/*
	 * Kept scrollback is written when a session closes, and also at the
	 * two moments one can be lost without closing: the app quitting, and
	 * the app leaving the foreground -- on a phone the last moment it is
	 * certain to be running, since Android may end a backgrounded app
	 * without a word.
	 */
	bssh_session_registry *registry = bssh_session_registry::shared();

#ifndef Q_OS_ANDROID
	/*
	 * Where another BeerSSH asks this one for a live session (sec 8.4): a
	 * tab dropped on one of its windows, or a new version taking every
	 * session over. Desktop only -- on Android an app is one process, and
	 * an update or a process death ends all of it at once. Not for a
	 * store screenshot, whose sessions are made up and never connect.
	 */
	if (line.store_view.isEmpty()) {
		auto *handoff = new bssh_handoff_point([registry](const QString &id) -> bssh_session * {
			for (bssh_session *session : registry->sessions()) {
				if (session->handoff_id() == id &&
				    session->state() == bssh_ssh_session::CONNECTED)
					return session;
			}
			return nullptr;
		}, &app);
		handoff->set_lister([registry] {
			QStringList ids;
			for (bssh_session *session : registry->sessions()) {
				if (session->state() == bssh_ssh_session::CONNECTED)
					ids.append(session->handoff_id());
			}
			return ids;
		});
		handoff->set_cataloguer([registry] {
			QList<bssh_handoff_point::listed_t> entries;
			for (bssh_session *session : registry->sessions()) {
				if (session->state() == bssh_ssh_session::CONNECTED)
					entries.append({ session->handoff_id(), session->title() });
			}
			return entries;
		});
		handoff->set_arranger([] {
			const QString text = bssh_main_window::describe_arrangement().to_text();
			/* Only a new version asks: it takes the ordered windows' lists too. */
			bssh_ordered_window::let_go_all();
			return text;
		});
		QString why;
		if (!handoff->listen(&why)) qWarning("handoff: %s", qPrintable(why));
		QObject::connect(handoff, &bssh_handoff_point::session_given,
		                  registry, &bssh_session_registry::give_away);
		QObject::connect(handoff, &bssh_handoff_point::hovered, &app,
		                  [](const QPoint &global, bool active) {
			bssh_main_window::preview_arrival(global, active);
		});
		QObject::connect(handoff, &bssh_handoff_point::offered, &app,
		                  [](const QString &source, const QString &id, const QPoint &global,
		                     const QString &replaces) {
			bssh_main_window::take_from_another_process(source, id, global, replaces);
		});
		/* A new version has everything it could take. Anything it could
		 * not -- a session reconnecting, say, or one too busy to stop in
		 * time -- keeps this one running, rather than ending with the
		 * program. */
		QObject::connect(handoff, &bssh_handoff_point::quit_requested, &app, [registry] {
			if (registry->has_unfinished_sessions()) return;

			/*
			 * Its sessions live on in the program that asked, which keeps
			 * a layout of its own, so this window's would come back beside
			 * them at the next start.
			 */
			bssh_profile_store::shared()->release_layout();
			QCoreApplication::quit();
		});

		/*
		 * A new version installed over this one: the windows offer to
		 * restart into it, keeping every session (sec 8.4, upgrades).
		 * Only where this process can hand its sessions over.
		 */
		if (bssh_handoff_point::instance()) {
			auto *watch = new bssh_program_watch(QCoreApplication::applicationFilePath(), &app);
			QObject::connect(watch, &bssh_program_watch::program_replaced, &app,
			                  [] { bssh_main_window::offer_restart(); });
			/* Another window's Restart: this one too, if it is the old program. */
			QObject::connect(handoff, &bssh_handoff_point::restart_requested, &app, [watch] {
				if (watch->replaced()) bssh_main_window::restart_keeping_sessions();
			});
		}

		/*
		 * --adopt-from: this IS the new version. Every session the old one
		 * will give, taken and shown here, and then it is asked to go.
		 */
		if (!line.adopt_from.isEmpty() && !line.adopt_session.isEmpty()) {
			/*
			 * --adopt-session: a tab torn out of a window in another
			 * process, arriving in a process of its own (sec 8.4). Only
			 * that session, and the other program keeps running. A take
			 * that fails leaves the session where it was, so this window
			 * has nothing to be and goes.
			 */
			QString reason;
			bssh_session *session = bssh_handoff_point::take(line.adopt_from, line.adopt_session,
			                                                  registry, &reason);
			if (!session) {
				qWarning("handoff: could not take the session: %s", qPrintable(reason));
				return 1;
			}
			registry->adopt(session);
			window.adopt_session(session);
		} else if (!line.adopt_from.isEmpty()) {
			/*
			 * The windows as they were, where the other program can say
			 * (the holder, 2026-11-20): this process is the window it is
			 * told to be, by a terminal in it, the first unless told, and
			 * the first starts a program for each of the others -- a
			 * window is a process (sec 8.4). Each takes its own window's sessions, and asks
			 * the other to quit after; that one goes only once nothing
			 * connected is left in it, so the last to finish ends it.
			 */
			const bool first = line.adopt_window.isEmpty();
			const int arranged = window.take_arranged_from(line.adopt_from, line.adopt_window);
			if (arranged >= 0) {
				bssh_handoff_point::request_quit(line.adopt_from);
				if (arranged == 0 && !first) return 0;
				if (arranged == 0) window.open_default_session();
			} else if (!first) {
				return 0;
			} else {
				/* A BeerSSH from before arrangements: every session, as tabs. */
				QString reason;
				int taken = 0;
				const QStringList ids = bssh_handoff_point::list(line.adopt_from, &reason);
				for (const QString &id : ids) {
					bssh_session *session =
					        bssh_handoff_point::take(line.adopt_from, id, registry, &reason);
					if (!session) {
						qWarning("handoff: could not take a session: %s", qPrintable(reason));
						continue;
					}
					registry->adopt(session);
					window.adopt_session(session);
					++taken;
				}
				if (taken == 0) window.open_default_session();
				bssh_handoff_point::request_quit(line.adopt_from);
			}
		}
	}
#endif

	QObject::connect(&app, &QCoreApplication::aboutToQuit, registry,
	                  &bssh_session_registry::save_kept_scrollback);
	QObject::connect(&app, &QGuiApplication::applicationStateChanged, registry,
	                  [registry](Qt::ApplicationState state) {
		if (state != Qt::ApplicationActive) registry->save_kept_scrollback();
	});
#ifndef Q_OS_ANDROID
	/*
	 * A logout, a shutdown or kill ended the process where it stood, and the
	 * scrollback kept at quit was never written. It is written now, and then
	 * the signal ends the process as it did before: quitting through the
	 * windows would ask about live sessions, or go to the tray, with nobody
	 * there to answer. The kept shells are processes of their own and stay.
	 */
	qtkit_on_stop_signals([registry](int signal) {
		qCInfo(bssh_stop_log, "told to stop by signal %d: kept scrollback written, then ending", signal);
		registry->save_kept_scrollback();
		std::raise(signal);
	});
#endif

	starting.release();
	return app.exec();
}
