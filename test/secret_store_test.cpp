#include <QFile>
#include <QStandardPaths>
#include <QTemporaryDir>

#include <memory>
#include <QAbstractButton>
#include <QLabel>
#include <QFileInfo>
#include <QtTest>

#include "platform/secret_store.h"
#include <QCheckBox>
#include <QComboBox>
#include "ui/app_settings_view.h"
#include "ui/main_window.h"
#include "ui/password_prompt.h"
#include "secret_store_test.h"
#include "store_writers.h"
#include "model/store_lock.h"

#ifdef Q_OS_LINUX
#include <QElapsedTimer>
#include <QThread>
#include <csignal>
#include <sys/wait.h>
#include <unistd.h>
#endif
#include "phone_metrics.h"

/*
 * These exercise the FILE backend by name rather than through
 * instance(), which picks whatever this machine happens to be running --
 * a test that goes through the selector asserts the tester's session, not
 * the code.
 *
 * The store writes under AppDataLocation, so the tests redirect that to a
 * temporary directory rather than touching the developer's real
 * credentials -- a test that can destroy the thing it is testing is a test
 * nobody dares run twice.
 */
/*
 * And puts it back when the test ends. Left pointing at the test's
 * directory, every later class in the suite wrote its secrets into a
 * directory that QTemporaryDir had already deleted -- the store's
 * mkpath() made it again, nothing removed it, and one
 * `beerssh_test-XXXXXX/beerssh_test/secrets.enc` was left in /tmp per
 * run: 2215 of them when it was found, 2026-11-03. profile_store_test
 * had met the same file from the inside, as a store "another test had
 * created". Declared after the QTemporaryDir, so it is undone first.
 */
class app_data_redirect {
public:
	explicit app_data_redirect(const QTemporaryDir &dir)
	        : m_had(qEnvironmentVariableIsSet("XDG_DATA_HOME")), m_old(qgetenv("XDG_DATA_HOME")),
	          m_test_mode(QStandardPaths::isTestModeEnabled()) {
#if defined(Q_OS_MACOS) || defined(Q_OS_WIN)
		/*
		 * Windows reads no XDG_DATA_HOME either: its first suite run put
		 * one store in the runner's own AppData for every test, so each
		 * after the first met another's passphrase (2026-11-17).
		 *
		 * macOS reads no XDG_DATA_HOME, so this pointed at the account's
		 * real ~/Library/Application Support, and the first test made a
		 * store there with its own passphrase. Test mode moves it under
		 * qttest instead; one directory for every test, so the
		 * destructor removes the files by name and the next test starts
		 * without a store, as on Linux.
		 */
		Q_UNUSED(dir);
		QStandardPaths::setTestModeEnabled(true);
#else
		QStandardPaths::setTestModeEnabled(false);
		qputenv("XDG_DATA_HOME", dir.path().toUtf8());
#endif
		path = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)
		       + QStringLiteral("/secrets.enc");
	}

	~app_data_redirect() {
#if defined(Q_OS_MACOS) || defined(Q_OS_WIN)
		QFile::remove(path);
		QFile::remove(path + QStringLiteral(".lock"));
		/* As found: on Windows the whole suite runs in test mode (main.cpp). */
		QStandardPaths::setTestModeEnabled(m_test_mode);
#endif
		if (m_had) qputenv("XDG_DATA_HOME", m_old);
		else qunsetenv("XDG_DATA_HOME");
	}

	app_data_redirect(const app_data_redirect &) = delete;
	app_data_redirect &operator=(const app_data_redirect &) = delete;

	QString path;

private:
	bool m_had;
	QByteArray m_old;
	bool m_test_mode;
};

void secret_store_test::initTestCase() {
	m_data_home = qgetenv("XDG_DATA_HOME");
}

void secret_store_test::cleanupTestCase() {
	QCOMPARE(qgetenv("XDG_DATA_HOME"), m_data_home);
}

void secret_store_test::stores_and_loads_a_secret() {
	QTemporaryDir dir;
	const app_data_redirect redirect(dir);

	bssh_secret_store *store = bssh_make_file_secret_store();
	store->lock();

	QVERIFY(!store->is_unlocked());
	QVERIFY(store->unlock(QStringLiteral("correct horse")));
	QVERIFY(store->is_unlocked());

	QVERIFY(store->store(QStringLiteral("profile:1"), QStringLiteral("hunter2")));
	QCOMPARE(store->load(QStringLiteral("profile:1")), QStringLiteral("hunter2"));

	/* Reopening with the same passphrase reads it back. */
	store->lock();
	QVERIFY(store->unlock(QStringLiteral("correct horse")));
	QCOMPARE(store->load(QStringLiteral("profile:1")), QStringLiteral("hunter2"));
}

void secret_store_test::the_wrong_passphrase_is_rejected_not_guessed_at() {
	QTemporaryDir dir;
	const app_data_redirect redirect(dir);

	bssh_secret_store *store = bssh_make_file_secret_store();
	store->lock();
	QVERIFY(store->unlock(QStringLiteral("right")));
	store->store(QStringLiteral("id"), QStringLiteral("secret"));
	store->lock();

	/*
	 * The AEAD tag is what makes this a detectable failure rather than a
	 * silent one: without it a wrong passphrase decrypts to garbage that
	 * a caller would go on to use as a password.
	 */
	QVERIFY(!store->unlock(QStringLiteral("wrong")));
	QVERIFY(!store->is_unlocked());
	QCOMPARE(store->load(QStringLiteral("id")), QString());

	/* The right one still works afterwards -- a failed attempt must not
	 * damage the store. */
	QVERIFY(store->unlock(QStringLiteral("right")));
	QCOMPARE(store->load(QStringLiteral("id")), QStringLiteral("secret"));
}

void secret_store_test::the_file_does_not_contain_the_secret() {
	QTemporaryDir dir;
	const app_data_redirect redirect(dir);
	const QString &path = redirect.path;

	bssh_secret_store *store = bssh_make_file_secret_store();
	store->lock();
	QVERIFY(store->unlock(QStringLiteral("passphrase")));
	QVERIFY(store->store(QStringLiteral("profile:7"), QStringLiteral("s3kr3t-value")));

	QFile file(path);
	QVERIFY(file.open(QIODevice::ReadOnly));
	const QByteArray blob = file.readAll();
	file.close();

	/*
	 * The whole point, asserted directly. It is embarrassingly easy to
	 * ship a "secret store" that writes JSON with an encryption step that
	 * silently did nothing.
	 */
	QVERIFY(!blob.contains("s3kr3t-value"));
	QVERIFY(!blob.contains("profile:7"));
	QVERIFY(blob.startsWith("BSSH"));
}

void secret_store_test::tampering_is_detected() {
	QTemporaryDir dir;
	const app_data_redirect redirect(dir);
	const QString &path = redirect.path;

	bssh_secret_store *store = bssh_make_file_secret_store();
	store->lock();
	QVERIFY(store->unlock(QStringLiteral("passphrase")));
	store->store(QStringLiteral("id"), QStringLiteral("value"));
	store->lock();

	/* Flip a byte in the ciphertext. */
	QFile file(path);
	QVERIFY(file.open(QIODevice::ReadWrite));
	QByteArray blob = file.readAll();
	blob[blob.size() - 20] = char(blob.at(blob.size() - 20) ^ 0x40);
	file.seek(0);
	file.write(blob);
	file.close();

	/* A modified store must fail to open rather than yield something. */
	QVERIFY(!store->unlock(QStringLiteral("passphrase")));
}

void secret_store_test::a_locked_store_yields_nothing() {
	QTemporaryDir dir;
	const app_data_redirect redirect(dir);

	bssh_secret_store *store = bssh_make_file_secret_store();
	store->lock();
	QVERIFY(store->unlock(QStringLiteral("p")));
	store->store(QStringLiteral("id"), QStringLiteral("value"));

	store->lock();

	/* Locking is not cosmetic: nothing readable, nothing writable. */
	QCOMPARE(store->load(QStringLiteral("id")), QString());
	QVERIFY(!store->store(QStringLiteral("id2"), QStringLiteral("v")));
	QVERIFY(!store->erase(QStringLiteral("id")));
}

void secret_store_test::an_unlock_that_could_not_be_written_is_not_unlocked() {
	/*
	 * The same self-contradiction as the erase below, one function up and
	 * gating everything else. On first use unlock() sets m_unlocked and
	 * THEN returns flush(), so a failed write returns false while
	 * is_unlocked() answers true: the store denies being open and claims
	 * to be open at once.
	 *
	 * That is the worse place for it. Anything that asks is_unlocked()
	 * before prompting skips the passphrase, believing the store is
	 * already open -- and load() then answers empty, which reads as "no
	 * secret saved" rather than "the store never opened".
	 *
	 * The write is made to fail by putting a regular FILE where the data
	 * DIRECTORY goes: mkpath then cannot create it, QSaveFile cannot
	 * create the target underneath it, and QFile::exists() on the target
	 * is still false -- which is what keeps this on the first-use branch.
	 * A directory at the target path would not do: exists() answers true
	 * for one, and unlock() would take the read branch instead.
	 */
	QTemporaryDir dir;
	const app_data_redirect redirect(dir);
	const QString &path = redirect.path;
	const QString data_dir = QFileInfo(path).absolutePath();

	QDir(data_dir).removeRecursively();
	QFile blocker(data_dir);
	QVERIFY2(blocker.open(QIODevice::WriteOnly), "a file where the directory goes");
	blocker.close();

	bssh_secret_store *store = bssh_make_file_secret_store();
	store->lock();
	QVERIFY(!store->is_unlocked());

	QVERIFY2(!store->unlock(QStringLiteral("correct horse")),
	          "the store could not be written, so unlocking it failed");
	QVERIFY2(!store->is_unlocked(),
	          "unlock() said it failed, so is_unlocked() must not say otherwise "
	          "-- a store that answers both ways sends the caller past the "
	          "passphrase prompt into a store that was never opened");

	QFile::remove(data_dir);
	store->lock();
}

void secret_store_test::an_erase_that_cannot_be_written_keeps_the_secret_readable() {
	/*
	 * store() and erase() both change m_secrets and THEN flush, and
	 * return what the flush said. So a failed write leaves memory and
	 * disk disagreeing, and the caller is told it failed while the
	 * process behaves for the rest of its life as though it had not.
	 *
	 * For an erase that is the dangerous direction. The user asks to
	 * forget a password, is told it could not be done, and the secret is
	 * gone from memory anyway -- so the app cannot use it, and the next
	 * successful write for any OTHER id persists the erasure that was
	 * reported as failed. The store either forgot it or did not, and the
	 * answer must be the same one it gave.
	 *
	 * Same shape as the profile store's delete, one store over: there the
	 * credential was erased before the write that could fail.
	 *
	 * The write is made to fail by putting a DIRECTORY where the file
	 * goes. Removing the directory would not do it -- store_path() calls
	 * mkpath every time -- and making it read-only would not either,
	 * because the container this suite gates in runs as root and root
	 * ignores the mode. That cost a test earlier in this project's life.
	 */
	QTemporaryDir dir;
	const app_data_redirect redirect(dir);
	const QString &path = redirect.path;

	bssh_secret_store *store = bssh_make_file_secret_store();
	store->lock();
	QVERIFY(store->unlock(QStringLiteral("correct horse")));

	QVERIFY(store->store(QStringLiteral("profile:9"), QStringLiteral("keep-me")));
	QCOMPARE(store->load(QStringLiteral("profile:9")), QStringLiteral("keep-me"));

	QVERIFY(QFile::remove(path));
	QVERIFY2(QDir().mkpath(path), "a directory where the file goes makes the write fail");

	QVERIFY2(!store->erase(QStringLiteral("profile:9")),
	          "an erase that could not be written must report that it failed");

	QVERIFY2(store->load(QStringLiteral("profile:9")) == QStringLiteral("keep-me"),
	          "the erase was reported as failed, so the secret has to still be "
	          "there -- otherwise the store forgot it and said it had not");

	/* And the same in the other direction: a save that failed saved nothing. */
	QVERIFY2(!store->store(QStringLiteral("profile:10"), QStringLiteral("never-written")),
	          "a store that could not be written must report that it failed");
	QVERIFY2(store->load(QStringLiteral("profile:10")).isEmpty(),
	          "the save was reported as failed, so nothing may be readable back "
	          "-- a later successful write would otherwise persist it");

	QDir().rmdir(path);
}

void secret_store_test::erasing_removes_it_from_the_file() {
	QTemporaryDir dir;
	const app_data_redirect redirect(dir);

	bssh_secret_store *store = bssh_make_file_secret_store();
	store->lock();
	QVERIFY(store->unlock(QStringLiteral("p")));
	store->store(QStringLiteral("gone"), QStringLiteral("value"));
	QVERIFY(store->erase(QStringLiteral("gone")));

	QCOMPARE(store->load(QStringLiteral("gone")), QString());

	/* And it is gone from the file, not just from memory. */
	store->lock();
	QVERIFY(store->unlock(QStringLiteral("p")));
	QCOMPARE(store->load(QStringLiteral("gone")), QString());
}

void secret_store_test::the_backend_describes_itself_honestly() {
	bssh_secret_store *store = bssh_make_file_secret_store();

	/*
	 * sec 11 asks the UI to say which backend answered. A passphrase file
	 * and a hardware keystore are not equivalent security, and a name
	 * that hides the difference invites trusting the weaker one.
	 */
	QVERIFY(!store->is_hardware_backed());
	QVERIFY(store->needs_passphrase());
	QVERIFY(store->backend_name().contains(QStringLiteral("passphrase")));
}

void secret_store_test::the_selector_always_returns_a_working_store() {
	bssh_secret_store *selected = bssh_secret_store::instance();

	/*
	 * Whichever backend answered, there must BE one: a machine with no
	 * keyring falls back to the file rather than to nothing, because the
	 * alternative is an app that silently cannot save a credential.
	 */
	QVERIFY(selected != nullptr);
	QVERIFY(!selected->backend_name().isEmpty());

	/* And the choice is stable -- re-probing could answer from the
	 * keyring before the session bus appeared and from the file after,
	 * leaving secrets written to one invisible in the other. */
	QCOMPARE(bssh_secret_store::instance(), selected);

	/* The keyring needs no passphrase; the file does. Whichever this is,
	 * the two answers must agree with each other. */
	if (selected->needs_passphrase()) {
		QVERIFY(selected->backend_name().contains(QStringLiteral("passphrase")));
	} else {
		QVERIFY(selected->is_unlocked());
	}
}

void secret_store_test::a_second_settings_page_does_not_write_back_a_stale_snapshot()
{
	/*
	 * There is one of these pages per WINDOW, and each snapshots app.ini
	 * into its widgets when it is built. commit() then wrote EVERY widget
	 * back, so the older snapshot won: set the theme in one window, touch
	 * any single control in the other, and that other window's idea of
	 * the theme -- as it stood when it opened -- was written over the
	 * choice just made. Nothing subscribes to app.ini, so neither page
	 * ever learns.
	 *
	 * Two views here stand for two windows. The second is built FIRST so
	 * its snapshot is the stale one, which is the case that bites.
	 */
	bssh_app_settings().set_theme(QStringLiteral("light"));

	bssh_app_settings_view stale;      /* opened while the theme was light */
	bssh_app_settings_view current;

	QComboBox *stale_theme = stale.findChild<QComboBox *>(QStringLiteral("theme"));
	QCheckBox *stale_caps = stale.findChild<QCheckBox *>(QStringLiteral("caps_as_ctrl"));
	QComboBox *live_theme = current.findChild<QComboBox *>(QStringLiteral("theme"));

	if (!stale_theme || !stale_caps || !live_theme) {
		QSKIP("this build's settings page does not name its controls");
	}

	/* The other window chooses a theme. */
	const int dark = live_theme->findData(QStringLiteral("dark"));
	QVERIFY(dark >= 0);
	live_theme->setCurrentIndex(dark);
	QCOMPARE(bssh_app_settings().theme(), QStringLiteral("dark"));

	/*
	 * And now the stale page touches something else entirely. Its theme
	 * combo still says "light", because nothing told it otherwise.
	 */
	const bool before = stale_caps->isChecked();
	stale_caps->setChecked(!before);

	/* The choice the user actually made has to survive... */
	QCOMPARE(bssh_app_settings().theme(), QStringLiteral("dark"));

	/*
	 * ...and the control they actually touched has to have been written,
	 * or a commit() that wrote nothing at all would satisfy the line
	 * above.
	 */
	QCOMPARE(bssh_app_settings().caps_as_ctrl(), !before);
}

void secret_store_test::the_settings_page_names_the_secret_backend()
{
	const bssh_secret_store *store = bssh_secret_store::instance();
	QVERIFY(store);

	bssh_app_settings_view view;

	/* Filled when the page is first shown, not when it is built. */
	view.show();
	QVERIFY(QTest::qWaitForWindowExposed(&view));

	/*
	 * The name VERBATIM. Asserting on a substring, or on "some label
	 * mentions a keyring", would pass a page that softened the wording --
	 * which is the failure sec 11 actually warns about, not a missing
	 * label.
	 */
	bool named = false;
	bool explained = false;
	for (const QLabel *label : view.findChildren<QLabel *>()) {
		if (label->text() == store->backend_name()) named = true;

		/*
		 * And what it MEANS. A passphrase-derived store that says only
		 * its own name reads like reassurance to anyone who does not
		 * already know what it implies.
		 */
		if (store->needs_passphrase() && label->text().contains(QStringLiteral("passphrase"))
		     && label->text().contains(QStringLiteral("machine"))) {
			explained = true;
		}
		if (!store->needs_passphrase() && label->text().contains(QStringLiteral("hardware"))) {
			explained = true;
		}
	}

	QVERIFY2(named, "the settings page must show the backend's own name, unsoftened");
	QVERIFY2(explained, "and say what that means for the passwords in it");
}

void secret_store_test::building_the_window_does_not_ask_for_the_store()
{
	/*
	 * The first question about the store probes for a keyring, and it was
	 * asked while the main window was being built -- by the settings page
	 * naming the backend -- so on a display with no session bus the first
	 * window took 27 seconds to appear (sec 11, measured 2026-10-09). The
	 * relation that has to hold: building and showing the window asks
	 * nothing of the store; showing the page that names it does.
	 */
	const int before = bssh_secret_store::lookups();
	{
		bssh_main_window window;
		window.show();
		QVERIFY(QTest::qWaitForWindowExposed(&window));
		QCoreApplication::processEvents();
		QCOMPARE(bssh_secret_store::lookups(), before);
	}

	bssh_app_settings_view page;
	QCOMPARE(bssh_secret_store::lookups(), before);
	page.show();
	QVERIFY(QTest::qWaitForWindowExposed(&page));
	QVERIFY2(bssh_secret_store::lookups() > before, "showing the page is what names the store");
}

void secret_store_test::no_setting_is_cut_off_at_a_phone_width()
{
	bssh_app_settings_view view;
	view.resize(BSSH_PHONE_DP, BSSH_PHONE_TALL_DP);
	view.show();
	QVERIFY(QTest::qWaitForWindowExposed(&view));

	/*
	 * Asked of every wrapped label rather than of the one that was
	 * wrong: they are all explanatory text on a narrow screen, and the
	 * next one added would fail the same way for the same reason.
	 */
	for (QLabel *label : view.findChildren<QLabel *>()) {
		if (!label->isVisible() || !label->wordWrap() || label->text().isEmpty()) continue;

		const int needed = label->heightForWidth(label->width());
		QVERIFY2(label->height() >= needed,
		          qPrintable(QStringLiteral("cut off: \"%1\" has %2px for %3px of text")
		                             .arg(label->text().left(40))
		                             .arg(label->height()).arg(needed)));
	}
}

void secret_store_test::the_password_prompt_fits_a_phone()
{
	/*
	 * A destination of the length people really have: a user, a host and
	 * a non-default port. The old layout was fine for "box" and broke for
	 * this, which is why a short one would prove nothing.
	 */
	bssh_password_prompt prompt(QStringLiteral("nabbe@build.internal.example.com:2299"),
	                             true);
	prompt.show();
	QVERIFY(QTest::qWaitForWindowExposed(&prompt));

	/*
	 * Asked of the MINIMUM size hint: that is what a window manager
	 * cannot go below, so anything wider than the screen is content the
	 * user cannot reach.
	 *
	 * The width comes from phone_metrics.h rather than from a number
	 * here. It said 360 until 2026-09-08, citing a section that had
	 * moved to 320 a day earlier -- a local copy of a shared rule, which
	 * is the case that header exists for.
	 */
	const int phone = BSSH_PHONE_DP;
	QVERIFY2(prompt.minimumSizeHint().width() <= phone,
	          qPrintable(QStringLiteral("the prompt demands %1px on a %2px screen")
	                             .arg(prompt.minimumSizeHint().width()).arg(phone)));

	/* And the buttons are inside it, not off the edge. */
	prompt.resize(phone, prompt.sizeHint().height());
	for (const QAbstractButton *button : prompt.findChildren<QAbstractButton *>()) {
		if (!button->isVisible()) continue;
		QVERIFY2(button->geometry().right() <= phone,
		          qPrintable(QStringLiteral("\"%1\" ends at %2px on a %3px screen")
		                             .arg(button->text()).arg(button->geometry().right())
		                             .arg(phone)));
	}
}

void secret_store_test::the_store_is_replaced_atomically_and_stays_owner_only() {
	/*
	 * flush() used to open the real file with Truncate, so the existing
	 * store was destroyed BEFORE the replacement was written. An
	 * interrupted or failed write then left a truncated blob -- and
	 * unlock() rejects a short blob, so what is lost is not the secret
	 * being saved but EVERY credential in the file. The UI reports that as
	 * "either it is wrong, or the store has been modified", which sends
	 * somebody looking for an attacker.
	 *
	 * It is a QSaveFile now: a temporary beside it, renamed over the
	 * target on commit.
	 *
	 * THE MODE IS THE HALF A TEMP-AND-RENAME BREAKS. A temporary created
	 * with the default mode and renamed into place would leave the
	 * credential file world-readable, and nothing else in the tree would
	 * notice -- the secrets stay encrypted, so no test of their content
	 * would fail. This asserts the permissions rather than trusting that
	 * setPermissions survives the rename.
	 */
	QTemporaryDir dir;
	const app_data_redirect redirect(dir);

	bssh_secret_store *store = bssh_make_file_secret_store();
	store->lock();
	QVERIFY(store->unlock(QStringLiteral("correct horse")));
	QVERIFY(store->store(QStringLiteral("profile:1:password"), QStringLiteral("hunter2")));

	const QString path = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)
	                      + QStringLiteral("/secrets.enc");
	QVERIFY2(QFile::exists(path), qPrintable(QStringLiteral("no store at ") + path));

	const QFileDevice::Permissions mode = QFile::permissions(path);
	QVERIFY2(mode.testFlag(QFileDevice::ReadOwner), "the owner has to be able to read it");
#ifndef Q_OS_WIN
	/*
	 * POSIX mode bits. Windows has none to read: Qt reports group and
	 * other as readable for any readable file there, unless it is asked
	 * to walk the ACL, and what keeps the file the owner's is the
	 * profile folder's ACL, not a mode this could check.
	 */
	QVERIFY2(!mode.testFlag(QFileDevice::ReadGroup) && !mode.testFlag(QFileDevice::ReadOther),
	          qPrintable(QStringLiteral("a credential file must not be readable by anybody "
	                                     "else; ReadGroup=%1 ReadOther=%2")
	                      .arg(mode.testFlag(QFileDevice::ReadGroup))
	                      .arg(mode.testFlag(QFileDevice::ReadOther))));
#endif

	/*
	 * And a second write, which is the one that goes through the rename
	 * path with the target already present -- the case the old code
	 * truncated.
	 */
	QVERIFY(store->store(QStringLiteral("profile:2:password"), QStringLiteral("second")));

#ifndef Q_OS_WIN
	const QFileDevice::Permissions after = QFile::permissions(path);
	QVERIFY2(!after.testFlag(QFileDevice::ReadGroup) && !after.testFlag(QFileDevice::ReadOther),
	          "replacing the store must not widen its permissions");
#endif

	/* And it is still the store it was: both secrets readable after a reopen. */
	store->lock();
	QVERIFY(store->unlock(QStringLiteral("correct horse")));
	QCOMPARE(store->load(QStringLiteral("profile:1:password")), QStringLiteral("hunter2"));
	QCOMPARE(store->load(QStringLiteral("profile:2:password")), QStringLiteral("second"));
}

/*
 * Two windows are two processes, each with its file store unlocked (sec
 * 8.4). A password saved through one must survive a save through the
 * other, and be read by it -- each wrote back the map it had unlocked.
 */
void secret_store_test::two_open_stores_keep_each_others_secrets() {
	QTemporaryDir dir;
	const app_data_redirect redirect(dir);

	std::unique_ptr<bssh_secret_store> first(bssh_make_separate_file_secret_store());
	std::unique_ptr<bssh_secret_store> second(bssh_make_separate_file_secret_store());
	QVERIFY(first->unlock(QStringLiteral("correct horse")));
	QVERIFY(second->unlock(QStringLiteral("correct horse")));

	QVERIFY(first->store(QStringLiteral("profile:1:password"), QStringLiteral("one")));
	QVERIFY(second->store(QStringLiteral("profile:2:password"), QStringLiteral("two")));
	QCOMPARE(second->load(QStringLiteral("profile:1:password")), QStringLiteral("one"));
	QCOMPARE(first->load(QStringLiteral("profile:2:password")), QStringLiteral("two"));

	QVERIFY(first->erase(QStringLiteral("profile:1:password")));
	std::unique_ptr<bssh_secret_store> reader(bssh_make_separate_file_secret_store());
	QVERIFY(reader->unlock(QStringLiteral("correct horse")));
	QCOMPARE(reader->load(QStringLiteral("profile:1:password")), QString());
	QCOMPARE(reader->load(QStringLiteral("profile:2:password")), QStringLiteral("two"));
}

/*
 * Three real processes, first use included: each unlocks a store that may
 * not exist yet and saves its own secrets (sec 8.4, sec 11). A process
 * that made a store of its own would fail here on the passphrase's salt;
 * one that wrote a stale map back would leave a secret missing.
 */
void secret_store_test::two_processes_saving_at_once_lose_no_secret() {
	QTemporaryDir dir;
	app_data_redirect redirect(dir);
	const int each = 30;
	QString said;
	const QString failed = bssh_run_store_writers(QStringLiteral("secrets"), dir.path(), each, &said);
	QVERIFY2(failed.isEmpty(), qPrintable(failed));

	std::unique_ptr<bssh_secret_store> reader(bssh_make_separate_file_secret_store());
	QVERIFY(reader->unlock(QStringLiteral("correct horse")));
	for (const QString &prefix : { QStringLiteral("a"), QStringLiteral("b"), QStringLiteral("c") }) {
		for (int i = 0; i < each; ++i) {
			const QString name = QStringLiteral("%1-%2").arg(prefix).arg(i);
			const QString got = reader->load(name);
			QVERIFY2(got == name,
			         qPrintable(QStringLiteral("%1 read back as \"%2\"; the writers said:\n%3")
			                            .arg(name, got, said.isEmpty() ? QStringLiteral("nothing") : said)));
		}
	}
}

#ifdef Q_OS_LINUX
void secret_store_test::a_store_lock_waits_for_a_slow_holder() {
	/*
	 * The lock gave up after five seconds and the save went on unlocked;
	 * under load a holder that was only slow lost a peer's secret that
	 * way, 25 runs in 144 (2026-11-24). A holder that is running is waited
	 * for: here it lets go after six seconds, past the old give-up, and
	 * the lock is then held, not skipped.
	 */
	QTemporaryDir dir;
	const QString path = dir.filePath(QStringLiteral("store.lock"));
	QLockFile holder(path);
	QVERIFY(holder.tryLock(0));
	QThread *release = QThread::create([&holder] {
		QThread::msleep(6000);
		holder.unlock();
	});
	release->start();
	QElapsedTimer waited;
	waited.start();
	{
		const bssh_store_lock lock(path, "test");
		QVERIFY2(lock.held(), "gave up on a holder that was only slow");
		QVERIFY2(waited.elapsed() >= 5500, qPrintable(QString::number(waited.elapsed())));
	}
	release->wait();
	delete release;
}

/*
 * An error rather than a holder -- on Windows, a lock file a peer is
 * deleting cannot be made for a moment -- is tried again for a while, not
 * taken at once as "no lock to be had", which lost saves there. One that
 * lasts, here a lock in a folder that is not there, is given up on.
 */
void secret_store_test::a_store_lock_error_is_tried_again_for_a_while() {
	QTemporaryDir dir;
	const QString path = dir.filePath(QStringLiteral("absent/store.lock"));
	QElapsedTimer waited;
	waited.start();
	const bssh_store_lock lock(path, "test");
	QVERIFY(!lock.held());
	QVERIFY2(waited.elapsed() >= bssh_store_lock::failing_ms - 100, qPrintable(QString::number(waited.elapsed())));
	QVERIFY2(waited.elapsed() < bssh_store_lock::ceiling_ms, qPrintable(QString::number(waited.elapsed())));
}

void secret_store_test::a_store_lock_goes_on_past_a_stopped_holder() {
	/*
	 * And a holder that cannot finish -- stopped, as under a debugger --
	 * is waited for five seconds and then gone past, as before, rather
	 * than blocking every save for a minute.
	 */
	QTemporaryDir dir;
	const QString path = dir.filePath(QStringLiteral("store.lock"));
	int ready[2];
	QVERIFY(pipe(ready) == 0);
	const pid_t child = fork();
	QVERIFY(child >= 0);
	if (child == 0) {
		close(ready[0]);
		QLockFile held(path);
		const char ok = held.tryLock(0) ? 'y' : 'n';
		if (write(ready[1], &ok, 1) != 1) _exit(1);
		raise(SIGSTOP);
		_exit(0);
	}
	close(ready[1]);
	char ok = 0;
	QVERIFY(read(ready[0], &ok, 1) == 1 && ok == 'y');
	close(ready[0]);
	int status = 0;
	QVERIFY(waitpid(child, &status, WUNTRACED) == child && WIFSTOPPED(status));
	const auto finish = qScopeGuard([child] {
		kill(child, SIGKILL);
		waitpid(child, nullptr, 0);
	});
	QVERIFY(bssh_store_lock::process_is_stopped(child));
	QVERIFY(!bssh_store_lock::process_is_stopped(getpid()));

	QElapsedTimer waited;
	waited.start();
	const bssh_store_lock lock(path, "test");
	QVERIFY2(!lock.held(), "took a lock a stopped process holds");
	QVERIFY2(waited.elapsed() >= 4500 && waited.elapsed() < 20000,
	         qPrintable(QString::number(waited.elapsed())));
}
#endif
