#include "model/profile_store.h"
#include "model/store_lock.h"
#include "model/kept_scrollback.h"

#include <QSet>

#include "platform/platform.h"
#include "platform/secret_store.h"
#include "model/app_settings.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QFileSystemWatcher>
#include <QLockFile>
#include <QSettings>
#include <QStandardPaths>
#include <QThread>
#include <QVariant>

#include <sys/stat.h>

#include <algorithm>
#include <functional>

/*
 * A write that failed, tried again a few times before it is reported.
 *
 * QSettings commits through a temporary renamed over the file, and on
 * Windows that rename fails while another process has the file open for
 * a moment -- a virus scanner, the indexer. The Windows CI job saw a
 * host's save fail three times in two runs, in different tests, and
 * pass on a rerun (2026-11-17); for a user that is an edit lost. Five
 * attempts, 375 ms of waiting at most, and only when a write has already
 * failed: a write that cannot happen still fails, a little later.
 */
static bool written_with_retries(const std::function<bool()> &write) {
	for (int attempt = 0;; ++attempt) {
		if (write()) return true;
		if (attempt == 4) return false;
		QThread::msleep(25UL << attempt);
	}
}

namespace {

/*
 * Everything a host section holds that is NOT a per-field override of its
 * preset. Anything else in the section is one, which is what lets an
 * override be added by typing it into the file (sec 10.1) rather than by
 * knowing some nested syntax.
 */
const char *const BSSH_HOST_KEYS[] = {
	"name", "host", "user", "port", "preset", "has_password", "identity_file",
	"proxy_jump", "fuzznet", "session_helper"
};

QString slug_for(const QString &name) {
	QString slug;
	slug.reserve(name.size());

	for (const QChar c : name) {
		if (c.isLetterOrNumber()) {
			slug.append(c.toLower());
		} else if (!slug.isEmpty() && !slug.endsWith(QLatin1Char('-'))) {
			slug.append(QLatin1Char('-'));
		}
	}

	while (slug.endsWith(QLatin1Char('-'))) slug.chop(1);

	/*
	 * A name made entirely of punctuation still has to be addressable:
	 * "preset=" pointing at nothing is worse than an ugly slug.
	 */
	return slug.isEmpty() ? QStringLiteral("preset") : slug;
}

/*
 * INI holds strings; a preset field has a type. The reference types come
 * from a default preset's own JSON, so this cannot drift from the struct:
 * a field added there is coerced correctly here without this being touched.
 */
QJsonValue typed_value(const QString &key, const QString &raw) {
	static const QJsonObject shape = bssh_preset_t().to_json();
	const QJsonValue reference = shape.value(key);

	if (reference.isBool()) {
		return raw.compare(QStringLiteral("true"), Qt::CaseInsensitive) == 0 ||
		       raw == QStringLiteral("1");
	}
	if (reference.isDouble()) return raw.toInt();

	return raw;
}

QString raw_value(const QJsonValue &value) {
	if (value.isBool()) return value.toBool() ? QStringLiteral("true") : QStringLiteral("false");
	if (value.isDouble()) return QString::number(value.toInt());
	return value.toString();
}

} /* namespace */

bssh_profile_store::bssh_profile_store(const QString &path, QObject *parent)
    : QObject(parent),
      m_open(false),
      m_next_id(1) {
	QString dir = path;

	/*
	 * Whether this store is the app's own or one somebody pointed at a
	 * directory. Only the app's own may put its host list in ~/.ssh: a
	 * store constructed WITH a path was told where to live, and reaching
	 * outside it makes every test in the suite -- and every caller with a
	 * throwaway directory -- write into the real ~/.ssh instead. Which is
	 * exactly what happened the first time this was written.
	 */
	m_uses_default_location = dir.isEmpty();

	if (dir.isEmpty()) {
		/*
		 * AppConfigLocation, not AppDataLocation: this is configuration,
		 * and on a desktop that means ~/.config/beerssh rather than a
		 * data directory nobody thinks to look in. On Android both land
		 * inside the app's private storage.
		 */
		dir = QStandardPaths::writableLocation(QStandardPaths::AppConfigLocation);
	} else if (QFileInfo(dir).suffix() == QStringLiteral("db")) {
		/*
		 * A caller still naming the old database file gets its directory.
		 * Writing config next to where someone pointed beats refusing to
		 * open at all.
		 */
		dir = QFileInfo(dir).absolutePath();
	}

	m_open = open(dir);
}

bssh_profile_store::~bssh_profile_store() = default;

bool bssh_profile_store::open(const QString &directory) {
	m_directory = directory;

	if (!QDir().mkpath(m_directory)) {
		m_last_error = QStringLiteral("cannot create %1").arg(m_directory);
		return false;
	}

	migrate_hosts_if_needed();
	keep_hosts_private();
	load();
	watch();
	return true;
}

/*
 * Another window's change, shown here without waiting for this window's
 * own next one: every desktop window is a process (sec 8.4), and a host
 * added in one is otherwise missing from every other host list until it
 * restarts. The directories are watched as well as the files, because
 * QSettings saves by replacing the file, and a watched path that is
 * replaced stops being watched -- so the files are added back each time.
 * This store's own writes come back here too and are let go by the
 * stamps refresh() compares.
 */
void bssh_profile_store::watch() {
	/* Read once by a command line that prints and stops: nobody to tell. */
	if (!QCoreApplication::instance()) return;
	if (!m_watcher) {
		m_watcher = new QFileSystemWatcher(this);
		auto changed_on_disk = [this] {
			rewatch();
			if (refresh()) emit changed();
		};
		connect(m_watcher, &QFileSystemWatcher::fileChanged, this, changed_on_disk);
		connect(m_watcher, &QFileSystemWatcher::directoryChanged, this, changed_on_disk);
	}
	rewatch();
}

void bssh_profile_store::rewatch() {
	for (const QString &path : {hosts_path(), presets_path()}) {
		const QString directory = QFileInfo(path).absolutePath();
		if (!m_watcher->directories().contains(directory)) m_watcher->addPath(directory);
		if (QFileInfo(path).isFile() && !m_watcher->files().contains(path)) m_watcher->addPath(path);
	}
}

/*
 * Moves an existing hosts.ini to ~/.ssh/beerssh_hosts the first time this
 * runs on a machine that has one.
 *
 * Renamed rather than copied. Two files that both claim to be the host
 * list is precisely the drift this tree keeps getting caught by: the next
 * reader cannot tell which one is authoritative, and edits land in
 * whichever the code happened to pick. If the rename fails, nothing is
 * lost -- hosts_path() will simply keep answering with the old location.
 */
void bssh_profile_store::migrate_hosts_if_needed() {
	const QString target = hosts_path();
	const QString legacy = m_directory + QStringLiteral("/hosts.ini");

	if (target == legacy) return;
	if (QFileInfo(legacy).size() <= 0) return;

	/*
	 * An EMPTY target counts as absent, not as "already migrated".
	 * hosts_path() proves the location is writable by opening it, which
	 * creates the file -- so by the time this runs the target always
	 * exists, and testing existence would skip every migration there was
	 * ever going to be. Nothing is lost by the looser test: a zero-byte
	 * host list holds nothing to overwrite.
	 */
	if (QFileInfo(target).size() > 0) return;
	QFile::remove(target);

	QFile::rename(legacy, target);
}

/*
 * The host list, in ~/.ssh where the rest of someone's SSH setup lives
 * (sec 10.6) -- and in this app's own config directory anywhere that is
 * not an ordinary desktop.
 *
 * Only the HOSTS move. They are SSH material: a name, a host, a user, a
 * port and a key path, which is what ssh_config's Host blocks hold and
 * what someone backing up ~/.ssh expects to take with them. Presets,
 * layout and device settings stay put, because a font size, a colour
 * scheme and which tabs were open are terminal furniture and have no
 * business in ~/.ssh.
 *
 * Named beerssh_hosts rather than beerssh_config, which was the obvious
 * choice and the wrong one: a file called *_config sitting beside
 * OpenSSH's `config` promises ssh_config's grammar, and this is INI
 * (sec 10.6). beerssh_hosts mirrors known_hosts, says what is in it, and
 * promises nothing it does not deliver.
 *
 * Where ~/.ssh is not a real place -- Android, or a sandbox that cannot
 * reach it -- bssh_platform says so and this stays in the config
 * directory.
 */
QString bssh_profile_store::hosts_path() const {
	if (!m_uses_default_location) return m_directory + QStringLiteral("/hosts.ini");

	/*
	 * Nor under Qt's test mode, which is how the store screenshots keep
	 * the user's data out of the picture (ui/store_view.h): it moves every
	 * QStandardPaths location and NOT ~/.ssh, so the shared host list
	 * would have been the one real file left in reach -- read into the
	 * listing, and written with the demo hosts. Found by running it in a
	 * throwaway HOME, where the file appeared.
	 */
	if (QStandardPaths::isTestModeEnabled()) return m_directory + QStringLiteral("/hosts.ini");

	const bssh_platform *platform = bssh_platform::instance();
	const QString ssh_dir = platform ? platform->openssh_directory() : QString();

	if (!ssh_dir.isEmpty() && QDir().mkpath(ssh_dir)) {
		const QString shared = ssh_dir + QStringLiteral("/beerssh_hosts");

		/*
		 * Nothing is written to a file that is there, its mode included:
		 * this is asked on every look at the disk, and the store watches
		 * the file. Setting the mode each time was a change the watch
		 * reported, whose answer asked again, so every BeerSSH kept a
		 * core busy for as long as it was open (2026-12-16).
		 */
		const QFileInfo present(shared);
		if (present.exists()) {
			if (present.isWritable()) return shared;
		} else {
			QFile probe(shared);
			if (probe.open(QIODevice::Append | QIODevice::WriteOnly)) {
				probe.close();
				QFile::setPermissions(shared, QFile::ReadOwner | QFile::WriteOwner);
				return shared;
			}
		}
	}

	return m_directory + QStringLiteral("/hosts.ini");
}

/*
 * The host list in ~/.ssh is its owner's alone, as the files beside it
 * are. Once, as the store opens, and before the watch starts: a list
 * moved here from the config directory, or edited by a program that
 * wrote it anew, can be readable by others.
 */
void bssh_profile_store::keep_hosts_private() {
	if (!m_uses_default_location) return;
	const QString path = hosts_path();
	const QFileDevice::Permissions others = QFile::ReadGroup | QFile::WriteGroup | QFile::ExeGroup
	                                        | QFile::ReadOther | QFile::WriteOther | QFile::ExeOther;
	if (!(QFile::permissions(path) & others)) return;
	if (!QFile::setPermissions(path, QFile::ReadOwner | QFile::WriteOwner)) {
		qWarning("could not make the host list %s private to its owner", qPrintable(path));
	}
}

QString bssh_profile_store::presets_path() const {
	return m_directory + QStringLiteral("/presets.ini");
}

QString bssh_profile_store::layout_path() const {
	return layout_path(m_layout_number);
}

QString bssh_profile_store::layout_path(int number) const {
	if (number == 0) return m_directory + QStringLiteral("/layout.ini");
	return m_directory + QStringLiteral("/layout-%1.ini").arg(number);
}

void bssh_profile_store::load() {
	m_presets.clear();
	m_profiles.clear();
	m_slugs.clear();

	load_presets();
	load_profiles();
	remember_stamps();
}

/*
 * One change at a time across every BeerSSH on this account, from the
 * re-read to the write. refresh() alone is a check and then an act: two
 * windows saving at once each read the list, each added their host and
 * each wrote the list back, and measured with three real processes
 * adding hosts together, 200 of 300 were gone. A window's save is rare
 * and short, so a queue costs nothing; how long it waits, and when it
 * goes on without, is bssh_store_lock's.
 */
namespace {
class store_change {
public:
	explicit store_change(const QString &directory)
	        : m_lock(directory + QStringLiteral("/.store.lock"), "hosts") {}

private:
	bssh_store_lock m_lock;
};
}

/*
 * What is on disk, read again before every change. Every desktop window
 * is a process of its own now (sec 8.4), so shared() joins the windows of
 * one process and no more: another BeerSSH may have written the files
 * since this one read them, and a change made to the list as this
 * process last saw it would write that list back whole -- erasing a host
 * the other added, and minting an id the other had already used, which
 * keys a secret (sec 11). The failure shared() was made for, met again
 * across processes and measured: two stores over one file gave the same
 * id to two hosts.
 */
bool bssh_profile_store::refresh() {
	if (!m_open) return false;
	/*
	 * Only when a file has changed since this process last read or wrote
	 * it, and only one that can be read: a file that cannot be read is
	 * not news from another process, and reloading from it would empty
	 * the store in memory -- found by the tests that make presets.ini
	 * unreadable to see a write refused.
	 */
	const QString hosts = file_stamp(hosts_path());
	const QString presets = file_stamp(presets_path());
	if (hosts.isEmpty() && QFileInfo::exists(hosts_path())) return false;
	if (presets.isEmpty() && QFileInfo::exists(presets_path())) return false;
	if (hosts == m_hosts_stamp && presets == m_presets_stamp) return false;
	load();
	return true;
}

QString bssh_profile_store::file_stamp(const QString &path) {
	const QFileInfo info(path);
	if (!info.isFile() || !info.isReadable()) return QString();

	/*
	 * And which file: QSettings saves by replacing it, so a new inode says
	 * "written" where a clock ticking every few milliseconds and a row of
	 * the same length would not.
	 */
	struct stat status;
	const qulonglong inode = ::stat(QFile::encodeName(path).constData(), &status) == 0
	                                 ? qulonglong(status.st_ino) : 0;
	return QStringLiteral("%1:%2:%3").arg(info.size())
	        .arg(info.lastModified().toMSecsSinceEpoch()).arg(inode);
}

void bssh_profile_store::remember_stamps() {
	m_hosts_stamp = file_stamp(hosts_path());
	m_presets_stamp = file_stamp(presets_path());
}

void bssh_profile_store::load_presets() {
	QSettings file(presets_path(), QSettings::IniFormat);
	file.sync();   /* another process's write, not this process's cached copy */
	const QStringList sections = file.childGroups();

	/*
	 * Seeded once, into a config directory that has never had a presets
	 * file. Re-seeding on every start would resurrect presets the user
	 * deleted, and one that comes back after being removed is worse than
	 * one that was never shipped (sec 10.4).
	 */
	if (sections.isEmpty() && !QFile::exists(presets_path())) {
		for (const bssh_preset_t &builtin : bssh_preset_t::builtins()) {
			bssh_preset_t seeded = builtin;
			seeded.is_builtin = true;
			m_presets.append(seeded);
		}

		sort_presets();

		int id = 0;
		for (bssh_preset_t &seeded : m_presets) {
			seeded.id = ++id;
			m_slugs.insert(seeded.id, unique_slug(slug_for(seeded.name), seeded.id));
		}

		write_presets();
		return;
	}

	/*
	 * The id is stored, not derived from position. It was derived once, and
	 * the ids then changed between one run and the next -- sections load in
	 * a different order from the one they were seeded in, so a caller
	 * holding a preset id across a reopen was pointed at a different
	 * preset. The slug is what a HUMAN references; the id is what the UI
	 * holds, and it has to mean the same thing tomorrow.
	 */
	int highest = 0;
	for (const QString &section : sections) {
		file.beginGroup(section);
		highest = qMax(highest, file.value(QStringLiteral("id"), 0).toInt());
		file.endGroup();
	}

	for (const QString &section : sections) {
		file.beginGroup(section);

		int assigned = file.value(QStringLiteral("id"), 0).toInt();
		if (assigned == 0) assigned = ++highest;   /* a hand-added section */

		const bool builtin = file.value(QStringLiteral("builtin"), false).toBool();

		/*
		 * Only what the file sets: those are what the preset chose, and
		 * from_json() gives every other field its default. Read on top of
		 * a default preset, as this was until 2026-11-09, every field
		 * read as chosen. A file written before then holds every field,
		 * so its presets still choose them all -- nothing in it says
		 * which were picked (working-practice, a config records choices).
		 */
		QJsonObject json;
		json.insert(QStringLiteral("name"), section);

		for (const QString &key : file.childKeys()) {
			if (key == QStringLiteral("builtin") || key == QStringLiteral("id")) continue;
			json.insert(key, typed_value(key, file.value(key).toString()));
		}

		bssh_preset_t preset = bssh_preset_t::from_json(json);

		/*
		 * A shipped preset is this build's, not the file's: it cannot be
		 * edited, so what the file holds of it is only what some earlier
		 * build shipped. Taken from the build, a change to a shipped
		 * preset reaches the hosts following it (working-practice: a
		 * config records choices, not values).
		 */
		if (builtin) {
			for (const bssh_preset_t &shipped : bssh_preset_t::builtins()) {
				if (shipped.name == preset.name) preset = shipped;
			}
		}
		preset.id = assigned;
		preset.is_builtin = builtin;

		file.endGroup();

		m_presets.append(preset);
		m_slugs.insert(preset.id, section);
	}

	/*
	 * The shipped set changed (2026-11-02): those no longer shipped go, and
	 * one newly shipped comes in. A shipped preset cannot be edited or
	 * deleted, so one retired here holds nothing of the user's -- a copy
	 * the user made is not marked shipped and stays -- and a host that
	 * followed it follows none, which is this device's defaults.
	 */
	bool changed = false;
	bool seeded_by_us = false;
	for (const bssh_preset_t &preset : m_presets) seeded_by_us = seeded_by_us || preset.is_builtin;
	const QStringList retired = bssh_preset_t::retired_builtin_names();
	for (int i = m_presets.size() - 1; i >= 0; --i) {
		if (!m_presets.at(i).is_builtin || !retired.contains(m_presets.at(i).name)) continue;
		m_slugs.remove(m_presets.at(i).id);
		m_presets.removeAt(i);
		changed = true;
	}
	/*
	 * Only into a file this program seeded: one written by hand, with no
	 * shipped preset in it, is somebody's chosen set and stays as written
	 * -- the reason the first seeding happens once (sec 10.4).
	 */
	for (const bssh_preset_t &builtin : bssh_preset_t::builtins()) {
		if (!seeded_by_us) break;
		bool present = false;
		for (const bssh_preset_t &preset : m_presets)
			present = present || (preset.is_builtin && preset.name == builtin.name);
		if (present) continue;
		bssh_preset_t added = builtin;
		added.is_builtin = true;
		added.id = ++highest;
		m_slugs.insert(added.id, unique_slug(slug_for(added.name), added.id));
		m_presets.append(added);
		changed = true;
	}

	sort_presets();
	if (changed) write_presets();
}

void bssh_profile_store::load_profiles() {
	QSettings file(hosts_path(), QSettings::IniFormat);
	file.sync();   /* as in load_presets */

	/*
	 * A root-level key, so the loop below -- which walks GROUPS -- never
	 * sees it as a host. See m_next_id for why an id is never reissued.
	 */
	m_next_id = qMax(1, file.value(QStringLiteral("next_id"), 1).toInt());

	for (const QString &section : file.childGroups()) {
		file.beginGroup(section);

		bssh_profile_t profile;
		profile.id = section.mid(section.lastIndexOf(QLatin1Char('-')) + 1).toInt();
		profile.name = file.value(QStringLiteral("name")).toString();
		profile.host = file.value(QStringLiteral("host")).toString();
		profile.user = file.value(QStringLiteral("user")).toString();
		/*
		 * Through the shared rule, not a cast. hosts.ini is a text file
		 * people edit, and a plain static_cast<quint16> of 65538 is 2 --
		 * a silent connection to a port nobody named, on a host whose
		 * row still reads 65538. Out of range, zero and not-a-number all
		 * fall back to 22 instead, which is the answer to_port() and
		 * from_target() already give for the same string.
		 */
		profile.port = bssh_port_from_string(
		        file.value(QStringLiteral("port")).toString(), 22);
		profile.identity_file = file.value(QStringLiteral("identity_file")).toString();
		profile.proxy_jump = file.value(QStringLiteral("proxy_jump")).toString();
		profile.session_helper = file.value(QStringLiteral("session_helper")).toString();
		profile.has_stored_password =
		        file.value(QStringLiteral("has_password"), false).toBool();
		profile.fuzznet = file.value(QStringLiteral("fuzznet"), false).toBool();
		profile.require_biometric =
		        file.value(QStringLiteral("require_biometric"), false).toBool();
		profile.font_zoom = file.value(QStringLiteral("font_zoom"), 0).toInt();
		profile.keep_scrollback =
		        file.value(QStringLiteral("keep_scrollback"), false).toBool();
		profile.keep_awake = file.value(QStringLiteral("keep_awake"), false).toBool();
		profile.old_algorithms = file.value(QStringLiteral("old_algorithms"), false).toBool();
		profile.forward_agent = file.value(QStringLiteral("forward_agent"), false).toBool();
		if (file.contains(QStringLiteral("resume_session"))) {
			profile.resume_choice = file.value(QStringLiteral("resume_session")).toBool()
			                                ? bssh_profile_t::RESUME_ALWAYS
			                                : bssh_profile_t::RESUME_NEVER;
		}
		profile.folder = file.value(QStringLiteral("folder")).toString().trimmed();
		profile.preset_id = id_for_slug(file.value(QStringLiteral("preset")).toString());

		/*
		 * Every key that is not one of the host's own is a per-field
		 * override of the preset (sec 10.1), typed against the preset
		 * schema -- so "scrollback_lines=99999" typed in by hand arrives
		 * as a number rather than as the string "99999".
		 */
		QJsonObject overrides;
		for (const QString &key : file.childKeys()) {
			bool is_host_key = false;
			for (const char *known : BSSH_HOST_KEYS) {
				if (key == QLatin1String(known)) is_host_key = true;
			}
			if (is_host_key) continue;

			overrides.insert(key, typed_value(key, file.value(key).toString()));
		}
		profile.overrides = overrides;

		file.endGroup();

		if (profile.is_valid()) m_profiles.append(profile);
	}

	/*
	 * Never below what the file already uses. A hosts.ini written before
	 * the counter existed has no key at all, and one hand-edited to add a
	 * host could name an id past it -- both arrive here as a counter that
	 * would collide on the next save.
	 */
	for (const bssh_profile_t &existing : m_profiles) {
		m_next_id = qMax(m_next_id, existing.id + 1);
	}

	sort_profiles();
}

void bssh_profile_store::sort_profiles() {
	std::sort(m_profiles.begin(), m_profiles.end(),
	          [](const bssh_profile_t &a, const bssh_profile_t &b) {
		return a.name.compare(b.name, Qt::CaseInsensitive) < 0;
	});
}

void bssh_profile_store::sort_presets() {
	std::sort(m_presets.begin(), m_presets.end(),
	          [](const bssh_preset_t &a, const bssh_preset_t &b) {
		return a.name.compare(b.name, Qt::CaseInsensitive) < 0;
	});
}

namespace {

/*
 * "name", then "name (imported)", then "name (imported 2)" -- as many as
 * it takes. The suffix says how the entry got here, which is the useful
 * thing to know when two rows would otherwise look identical.
 */
QString unique_among(const QStringList &taken, const QString &wanted) {
	if (!taken.contains(wanted, Qt::CaseInsensitive)) return wanted;

	const QString base = wanted + QStringLiteral(" (imported");
	QString candidate = base + QLatin1Char(')');

	int suffix = 1;
	while (taken.contains(candidate, Qt::CaseInsensitive)) {
		candidate = base + QLatin1Char(' ') + QString::number(++suffix) + QLatin1Char(')');
	}
	return candidate;
}

} /* namespace */

QString bssh_profile_store::unique_preset_name(const QString &wanted) const {
	QStringList taken;
	for (const bssh_preset_t &preset : m_presets) taken.append(preset.name);
	return unique_among(taken, wanted);
}

QString bssh_profile_store::unique_profile_name(const QString &wanted) const {
	QStringList taken;
	for (const bssh_profile_t &profile : m_profiles) taken.append(profile.name);
	return unique_among(taken, wanted);
}

QString bssh_profile_store::unique_slug(const QString &base, int except_id) const {
	QString candidate = base;
	int suffix = 1;

	for (;;) {
		bool taken = false;
		for (auto it = m_slugs.constBegin(); it != m_slugs.constEnd(); ++it) {
			if (it.key() != except_id && it.value() == candidate) taken = true;
		}
		if (!taken) return candidate;

		candidate = base + QLatin1Char('-') + QString::number(++suffix);
	}
}

int bssh_profile_store::id_for_slug(const QString &slug) const {
	if (slug.isEmpty()) return 0;

	for (auto it = m_slugs.constBegin(); it != m_slugs.constEnd(); ++it) {
		if (it.value() == slug) return it.key();
	}

	/*
	 * A host naming a preset that is not there follows nothing rather than
	 * following something arbitrary. sec 10.1 resolves that to the app
	 * defaults, which is the honest answer to "the preset this host wanted
	 * has been deleted".
	 */
	return 0;
}

bool bssh_profile_store::write_presets() {
	return written_with_retries([this] { return write_presets_once(); });
}

bool bssh_profile_store::write_presets_once() {
	QSettings file(presets_path(), QSettings::IniFormat);
	file.clear();

	for (const bssh_preset_t &preset : m_presets) {
		file.beginGroup(m_slugs.value(preset.id, slug_for(preset.name)));

		/*
		 * A shipped preset by name only: its values are the build's, read
		 * from bssh_preset_t::builtins() at load, and written here they
		 * would hold every host following it to the build that seeded the
		 * file. Its values went in until 2026-11-09, and a file that has
		 * them is read the same way.
		 */
		QJsonObject json = preset.chosen_json();
		if (preset.is_builtin) {
			QJsonObject named;
			named.insert(QStringLiteral("name"), preset.name);
			json = named;
		}
		for (auto it = json.constBegin(); it != json.constEnd(); ++it) {
			/*
			 * The schema version belongs to the export format (sec 10.5),
			 * where a file arrives from somewhere else and its age
			 * matters. Here the file IS the store and its shape is this
			 * build's.
			 */
			if (it.key() == QStringLiteral("schema")) continue;
			file.setValue(it.key(), raw_value(it.value()));
		}

		/*
		 * Written so it survives a reopen. Ugly next to the readable
		 * keys, and the alternative was ids that silently change meaning
		 * when a preset is added above them in the sort order.
		 */
		file.setValue(QStringLiteral("id"), preset.id);

		if (preset.is_builtin) file.setValue(QStringLiteral("builtin"), true);

		file.endGroup();
	}

	file.sync();

	/*
	 * The half nobody asked for. QSettings swallows a failed write and
	 * says nothing, so an unwritable config directory -- a read-only
	 * home, a full disk, permissions somebody changed -- left the row in
	 * memory, the id returned and changed() emitted, and the host gone at
	 * the next start. With one store shared by every window (sec 8.4), an
	 * unwritten change is shown as saved in all of them.
	 */
	if (file.status() != QSettings::NoError) {
		m_last_error = QStringLiteral("could not write %1").arg(file.fileName());
		return false;
	}
	remember_stamps();
	return true;
}

bool bssh_profile_store::write_profiles() {
	return written_with_retries([this] { return write_profiles_once(); });
}

bool bssh_profile_store::write_profiles_once() {
	QSettings file(hosts_path(), QSettings::IniFormat);
	file.clear();

	/*
	 * Before the groups and outside all of them: clear() has just removed
	 * it along with everything else, and losing it would put the counter
	 * back to "one past what exists" at the next load -- which is the
	 * behaviour this replaced.
	 */
	file.setValue(QStringLiteral("next_id"), m_next_id);

	for (const bssh_profile_t &profile : m_profiles) {
		file.beginGroup(QStringLiteral("host-%1").arg(profile.id));

		file.setValue(QStringLiteral("name"), profile.name);
		file.setValue(QStringLiteral("host"), profile.host);
		file.setValue(QStringLiteral("user"), profile.user);
		file.setValue(QStringLiteral("port"), profile.port);
		if (!profile.identity_file.isEmpty()) {
			file.setValue(QStringLiteral("identity_file"), profile.identity_file);
		}
		if (!profile.session_helper.isEmpty())
			file.setValue(QStringLiteral("session_helper"), profile.session_helper);
		if (!profile.proxy_jump.isEmpty()) {
			file.setValue(QStringLiteral("proxy_jump"), profile.proxy_jump);
		}

		/*
		 * Written only when true, and it is a FLAG, not a secret: it says
		 * a credential exists in the platform store, never what it is
		 * (sec 11). That is what keeps this file safe to copy to another
		 * machine -- where the flag will be true and the keyring empty,
		 * and the app will simply ask.
		 */
		if (profile.has_stored_password) {
			file.setValue(QStringLiteral("has_password"), true);
		}
		/* The same kind of flag: the image itself is in the secret store. */
		if (profile.fuzznet) {
			file.setValue(QStringLiteral("fuzznet"), true);
		}
		if (profile.require_biometric) {
			file.setValue(QStringLiteral("require_biometric"), true);
		}
		if (profile.font_zoom != 0) {
			file.setValue(QStringLiteral("font_zoom"), profile.font_zoom);
		}
		if (profile.keep_scrollback) {
			file.setValue(QStringLiteral("keep_scrollback"), true);
		}
		if (profile.resume_choice == bssh_profile_t::RESUME_FOLLOW_DEFAULT) {
			file.remove(QStringLiteral("resume_session"));
		} else {
			file.setValue(QStringLiteral("resume_session"),
			              profile.resume_choice == bssh_profile_t::RESUME_ALWAYS);
		}
		if (profile.keep_awake) {
			file.setValue(QStringLiteral("keep_awake"), true);
		}
		if (profile.old_algorithms) {
			file.setValue(QStringLiteral("old_algorithms"), true);
		}
		if (profile.forward_agent) {
			file.setValue(QStringLiteral("forward_agent"), true);
		}
		if (!profile.folder.trimmed().isEmpty()) {
			file.setValue(QStringLiteral("folder"), profile.folder.trimmed());
		}
		if (profile.preset_id != 0) {
			file.setValue(QStringLiteral("preset"), m_slugs.value(profile.preset_id));
		}

		for (auto it = profile.overrides.constBegin();
		     it != profile.overrides.constEnd(); ++it) {
			file.setValue(it.key(), raw_value(it.value()));
		}

		file.endGroup();
	}

	file.sync();

	/*
	 * The half nobody asked for. QSettings swallows a failed write and
	 * says nothing, so an unwritable config directory -- a read-only
	 * home, a full disk, permissions somebody changed -- left the row in
	 * memory, the id returned and changed() emitted, and the host gone at
	 * the next start. With one store shared by every window (sec 8.4), an
	 * unwritten change is shown as saved in all of them.
	 */
	if (file.status() != QSettings::NoError) {
		m_last_error = QStringLiteral("could not write %1").arg(file.fileName());
		return false;
	}
	remember_stamps();
	return true;
}

QList<bssh_profile_t> bssh_profile_store::profiles() const {
	return m_profiles;
}

bssh_profile_t bssh_profile_store::profile(int id) const {
	for (const bssh_profile_t &profile : m_profiles) {
		if (profile.id == id) return profile;
	}
	return bssh_profile_t();
}

bssh_profile_store *bssh_profile_store::shared() {
	static bssh_profile_store *store = new bssh_profile_store;
	return store;
}

int bssh_profile_store::save(const bssh_profile_t &profile) {
	if (!m_open || !profile.is_valid()) return 0;
	const store_change change(m_directory);
	refresh();

	const QList<bssh_profile_t> before_write = m_profiles;

	bssh_profile_t stored = profile;
	if (stored.name.isEmpty()) stored.name = stored.host;

	if (stored.id == 0) {
		/*
		 * From the counter, not from the hosts that happen to exist:
		 * see m_next_id. Deleting the highest-numbered host used to
		 * hand its id -- and so its secret's key -- to the next one.
		 */
		stored.id = m_next_id++;
		m_profiles.append(stored);
	} else {
		bool replaced = false;
		for (bssh_profile_t &existing : m_profiles) {
			if (existing.id != stored.id) continue;
			existing = stored;
			replaced = true;
		}
		if (!replaced) m_profiles.append(stored);
	}

	sort_profiles();
	if (!write_profiles()) {
		/*
	 * Restored rather than reloaded, and the difference is not
	 * stylistic: QSettings shares one cached QConfFile per path, so a
	 * write that failed still leaves its values in that cache and a
	 * fresh QSettings on the same file reads them back. load() therefore
	 * returns the row that never reached the disk. Measured, after a
	 * test that expected reloading to undo it and got "doomed" back.
	 *
	 * Memory must not outlive the disk, because one store is shared by
	 * every window (sec 8.4): a change that never reached the file would
	 * otherwise be shown as saved in all of them and be gone at the next
	 * start.
	 */
		/*
	 * Memory must not outlive the disk. The row is dropped again by
	 * reloading, because one store is shared by every window (sec 8.4)
	 * and a change that never reached the file would otherwise be shown
	 * as saved in all of them -- and be gone at the next start.
	 */
		m_profiles = before_write;
		emit changed();
		return 0;
	}

	/*
	 * A host that does not keep its scrollback has none on disk: turning
	 * the option off is a request to stop keeping it, and what was kept
	 * goes with it rather than lying there until the option comes back.
	 */
	if (!stored.keep_scrollback) bssh_erase_kept_scrollback(stored.id, m_directory);

	emit changed();
	return stored.id;
}

bool bssh_profile_store::remove(int id) {
	if (!m_open || id == 0) return false;
	const store_change change(m_directory);
	refresh();

	/*
	 * Cleared on entry, or a caller that checks it after a SUCCESSFUL
	 * removal reads whatever the last failure left there.
	 */
	m_last_error.clear();

	const QList<bssh_profile_t> before_write = m_profiles;

	/* Read while the row still exists; see the erase below. */
	const bool had_password = profile(id).has_stored_password;
	const bool had_device = profile(id).fuzznet;

	const qsizetype before = m_profiles.size();
	m_profiles.erase(std::remove_if(m_profiles.begin(), m_profiles.end(),
	                                 [id](const bssh_profile_t &p) { return p.id == id; }),
	                  m_profiles.end());

	if (m_profiles.size() == before) return false;


	/*
	 * And the credential with it (sec 11). The row held only a FLAG
	 * saying one existed; the secret lives in bssh_secret_store under a
	 * key derived from this id, and nothing joined the two ends -- so a
	 * password for a host the user deliberately deleted stayed in their
	 * keyring, or in the encrypted file sec 11 calls safe to copy between
	 * machines, for good. bssh_secret_store::erase() had NO CALLER
	 * anywhere in the tree, which is how half an interface goes unused
	 * without anybody noticing.
	 *
	 * The flag is read before the row goes, because it is the cheap way
	 * to know a secret exists at all: asking the store would mean
	 * unlocking it on every deletion, including the many with nothing to
	 * erase.
	 *
	 * The erase is not required to succeed and the deletion does not
	 * depend on it. A libsecret store erases whether or not this app has
	 * unlocked anything; the passphrase-derived file cannot, since it
	 * re-encrypts the whole blob and returns false while locked. What to
	 * do about that -- prompt on delete, or record the orphan and sweep
	 * it at the next unlock -- is a question sec 11 does not answer, and
	 * this does not invent one: a locked store is left exactly as it was
	 * before this change, no worse and no better.
	 */
	if (!write_profiles()) {
		/* See save(): restored, not reloaded. */
		m_profiles = before_write;
		emit changed();
		return false;
	}

	/* And its kept scrollback, which is the host's as much as its row was. */
	bssh_erase_kept_scrollback(id, m_directory);

	/*
	 * AFTER the write, and that ordering is the point.
	 *
	 * This ran before it, so a write that failed put the row back --
	 * `before_write` is captured above, with the flag still set -- while
	 * the secret it names had already gone from the keyring. The host
	 * returned to the list saying it had a saved password, and the next
	 * connection asked for one the user believed they had stored. A
	 * failed write now leaves BOTH halves as they were.
	 */
	if (had_password) {
		const QString key = bssh_profile_password_key(id);
		bssh_secret_store *secrets = bssh_secret_store::instance();
		if ((!secrets || !secrets->erase(key)) && !bssh_note_orphaned_secret(key)) {
			/*
			 * Neither erased nor written down, so nothing will come
			 * back for it. Recorded rather than swallowed: the row is
			 * gone as asked, and this says the credential outlived it.
			 */
			m_last_error = QStringLiteral(
			        "removed the host, but could not remove or schedule its "
			        "saved password");
		}
	}
	/* Its fuzznet device's keys the same way, and for the same reason after. */
	if (had_device) {
		const QString key = bssh_profile_fuzznet_key(id);
		bssh_secret_store *secrets = bssh_secret_store::instance();
		if ((!secrets || !secrets->erase(key)) && !bssh_note_orphaned_secret(key)) {
			m_last_error = QStringLiteral(
			        "removed the host, but could not remove or schedule its "
			        "fuzznet device's keys");
		}
	}

	emit changed();
	return true;
}

QList<bssh_preset_t> bssh_profile_store::presets() const {
	return m_presets;
}

bssh_preset_t bssh_profile_store::preset(int id) const {
	for (const bssh_preset_t &preset : m_presets) {
		if (preset.id == id) return preset;
	}
	return bssh_preset_t();
}

int bssh_profile_store::save_preset(const bssh_preset_t &preset) {
	if (!m_open) return 0;
	const store_change change(m_directory);
	refresh();
	const QList<bssh_preset_t> presets_before = m_presets;
	const QHash<int, QString> slugs_before = m_slugs;

	/*
	 * Cleared on entry, as remove() does, and every refusal below gives
	 * its reason. The editor used to return in silence on a 0 from here,
	 * so Save, Clone and Import could do nothing at all and look exactly
	 * like a button that worked; a caller can only say why if this does.
	 */
	m_last_error.clear();

	if (preset.name.isEmpty()) {
		m_last_error = QStringLiteral("A preset needs a name.");
		return 0;
	}

	/* Shipped presets are cloned, not edited (sec 10.4). */
	if (preset.id != 0 && this->preset(preset.id).is_builtin) {
		m_last_error = QStringLiteral("\"%1\" ships with BeerSSH and cannot be "
		                               "changed; clone it instead.")
		                       .arg(this->preset(preset.id).name);
		return 0;
	}

	bssh_preset_t stored = preset;
	bool renamed = false;

	if (stored.id == 0) {
		int highest = 0;
		for (const bssh_preset_t &existing : m_presets) {
			highest = qMax(highest, existing.id);
		}
		stored.id = highest + 1;
		stored.is_builtin = false;

		m_slugs.insert(stored.id, unique_slug(slug_for(stored.name), stored.id));
		m_presets.append(stored);
	} else {
		/*
		 * A rename moves the section, so every host pointing at the old
		 * slug is rewritten with it. In a file keyed by name, renaming is
		 * the operation that breaks references, and leaving seven hosts
		 * pointing at a section that no longer exists would drop all
		 * seven back to the app defaults without saying so.
		 */
		const QString wanted = unique_slug(slug_for(stored.name), stored.id);
		renamed = m_slugs.value(stored.id) != wanted;
		if (renamed) m_slugs.insert(stored.id, wanted);

		for (bssh_preset_t &existing : m_presets) {
			if (existing.id == stored.id) existing = stored;
		}

		/*
		 * Read, not discarded. hosts.ini names a preset by its slug, so a
		 * rename whose host rewrite failed went on to write presets.ini
		 * under the NEW section while every following host still named
		 * the old one -- and dropped to app defaults at the next start.
		 */
		if (renamed && !write_profiles()) {
			m_presets = presets_before;
			m_slugs = slugs_before;
			emit changed();
			return 0;
		}
	}

	sort_presets();
	if (!write_presets()) {
		/* See save(): restored, not reloaded. */
		m_presets = presets_before;
		m_slugs = slugs_before;

		/*
		 * And after a rename, hosts.ini has already moved to the new
		 * slug; put it back so the two files agree again. Best effort,
		 * and its status is not allowed to replace the reason above --
		 * the presets file is what failed.
		 */
		if (renamed) {
			const QString reason = m_last_error;
			write_profiles();
			m_last_error = reason;
		}
		emit changed();
		return 0;
	}

	emit changed();
	return stored.id;
}

bool bssh_profile_store::remove_preset(int id) {
	if (!m_open || id == 0) return false;
	const store_change change(m_directory);
	refresh();
	const QList<bssh_preset_t> presets_before = m_presets;
	const QHash<int, QString> slugs_before = m_slugs;

	/* Cleared on entry and given a reason; see save_preset(). */
	m_last_error.clear();

	if (preset(id).is_builtin) {
		m_last_error = QStringLiteral("\"%1\" ships with BeerSSH and cannot be "
		                               "deleted.").arg(preset(id).name);
		return false;
	}

	/*
	 * Refused while hosts still follow it. They would silently fall back
	 * to app defaults, which is a change to every one of them made by
	 * deleting something else.
	 */
	const int users = hosts_using(id);
	if (users > 0) {
		m_last_error = users == 1
		        ? QStringLiteral("1 host still follows it.")
		        : QStringLiteral("%1 hosts still follow it.").arg(users);
		return false;
	}

	const qsizetype before = m_presets.size();
	m_presets.erase(std::remove_if(m_presets.begin(), m_presets.end(),
	                                [id](const bssh_preset_t &p) { return p.id == id; }),
	                 m_presets.end());

	if (m_presets.size() == before) {
		m_last_error = QStringLiteral("It is no longer in your configuration.");
		return false;
	}

	m_slugs.remove(id);
	if (!write_presets()) {
		/* See save(): restored, not reloaded. */
		m_presets = presets_before;
		m_slugs = slugs_before;
		emit changed();
		return false;
	}

	emit changed();
	return true;
}

int bssh_profile_store::hosts_using(int preset_id) const {
	if (preset_id == 0) return 0;

	int count = 0;
	for (const bssh_profile_t &profile : m_profiles) {
		if (profile.preset_id == preset_id) ++count;
	}
	return count;
}

/*
 * Not <file>.lock: that is QSettings' own lock around a write, and a
 * window holding it for its whole life waited on itself at the first save.
 */
QString bssh_profile_store::layout_held_path(int number) const {
	return layout_path(number) + QStringLiteral(".held");
}

QList<int> bssh_profile_store::free_layouts() const {
	QList<int> found;
	if (!m_open) return found;

	for (int number = 0; number < max_window_layouts; ++number) {
		if (m_layout_lock && number == m_layout_number) continue;
		if (!QFile::exists(layout_path(number))) continue;

		QLockFile probe(layout_held_path(number));
		probe.setStaleLockTime(0);
		if (probe.tryLock(0)) found.append(number);
	}
	return found;
}

bool bssh_profile_store::claim_layout(int number) {
	if (!m_open || number < 0 || number >= max_window_layouts) return false;

	/*
	 * No age limit: a window holds this for as long as it is open, and a
	 * lock file whose process has died is stale whatever its age, which
	 * is the only staleness there is here.
	 */
	std::unique_ptr<QLockFile> lock(new QLockFile(layout_held_path(number)));
	lock->setStaleLockTime(0);
	if (!lock->tryLock(0)) return false;

	m_layout_lock = std::move(lock);
	m_layout_number = number;
	return true;
}

void bssh_profile_store::release_layout() {
	if (!m_layout_lock) return;
	QFile::remove(layout_path());
	m_layout_lock.reset();
	m_layout_number = 0;
}

/*
 * A window that restored nothing has no layout yet, and takes one the
 * first time it has something to save. In order of preference:
 *
 * The one already saved for these same hosts. A window opened by
 * `--load prod` every morning and closed every evening would otherwise
 * leave a layout a day, and the next plain start would open them all.
 *
 * Then the first number with nothing saved under it, and failing that the
 * oldest saved, so that what is remembered stays bounded and what falls
 * off the end is what has been closed longest.
 */
bool bssh_profile_store::claim_layout_for(const QString &hosts) {
	const QList<int> saved = free_layouts();

	for (int number : saved) {
		QSettings file(layout_path(number), QSettings::IniFormat);
		if (file.value(QStringLiteral("layout/hosts")).toString() == hosts && claim_layout(number)) {
			return true;
		}
	}

	for (int number = 0; number < max_window_layouts; ++number) {
		if (!QFile::exists(layout_path(number)) && claim_layout(number)) return true;
	}

	QList<int> oldest = saved;
	std::sort(oldest.begin(), oldest.end(), [this](int a, int b) {
		return QFileInfo(layout_path(a)).lastModified() < QFileInfo(layout_path(b)).lastModified();
	});
	for (int number : oldest) {
		if (claim_layout(number)) return true;
	}
	return false;
}

bool bssh_profile_store::save_layout(const layout_state_t &layout) {
	if (!m_open) return false;

	QStringList ids;
	for (int id : layout.profile_ids) ids.append(QString::number(id));

	if (m_window_layouts) {
		/*
		 * A window with no host in it is not worth a window at the next
		 * start: what it held has gone, so what was saved for it goes.
		 */
		if (layout.is_empty()) {
			if (m_layout_lock) QFile::remove(layout_path());
			return true;
		}
		if (!m_layout_lock && !claim_layout_for(ids.join(QLatin1Char(',')))) {
			m_last_error = QStringLiteral("every remembered window is open");
			return false;
		}
	}

	return written_with_retries([this, &layout, &ids] {
		QSettings file(layout_path(), QSettings::IniFormat);
		file.clear();

		file.beginGroup(QStringLiteral("layout"));
		file.setValue(QStringLiteral("hosts"), ids.join(QLatin1Char(',')));
		if (!layout.kept_names.join(QString()).isEmpty())
			file.setValue(QStringLiteral("kept"), layout.kept_names.join(QLatin1Char(',')));
		if (!layout.multiplexers.join(QString()).isEmpty())
			file.setValue(QStringLiteral("multiplexers"), layout.multiplexers);
		file.setValue(QStringLiteral("panes"), layout.pane_count);
		file.setValue(QStringLiteral("active"), layout.active_index);
		if (!layout.shape.isEmpty()) file.setValue(QStringLiteral("shape"), layout.shape);
		if (layout.workspaces.size() > 1) {
			file.setValue(QStringLiteral("workspaces"), layout.workspaces);
			file.setValue(QStringLiteral("workspace"), layout.workspace);
		}
		if (!layout.geometry.isNull()) file.setValue(QStringLiteral("geometry"), layout.geometry);
		file.endGroup();
		file.sync();

		/* Same silence as the two writers above; see write_profiles. */
		if (file.status() != QSettings::NoError) {
			m_last_error = QStringLiteral("could not write %1").arg(file.fileName());
			return false;
		}

		return true;
	});
}

bssh_profile_store::layout_state_t bssh_profile_store::layout() const {
	layout_state_t state;
	if (!m_open) return state;

	QSettings file(layout_path(), QSettings::IniFormat);
	file.beginGroup(QStringLiteral("layout"));

	const QStringList ids = file.value(QStringLiteral("hosts")).toString()
	                                .split(QLatin1Char(','), Qt::SkipEmptyParts);
	const QStringList kept = file.value(QStringLiteral("kept")).toString().split(QLatin1Char(','));
	const QStringList multiplexers = file.value(QStringLiteral("multiplexers")).toStringList();
	const int panes = file.value(QStringLiteral("panes"), 1).toInt();
	const int active = file.value(QStringLiteral("active"), 0).toInt();
	state.shape = file.value(QStringLiteral("shape")).toString();
	state.workspaces = file.value(QStringLiteral("workspaces")).toStringList();
	state.workspace = file.value(QStringLiteral("workspace"), 0).toInt();
	state.geometry = file.value(QStringLiteral("geometry")).toRect();
	file.endGroup();

	/*
	 * Ids that no longer exist are dropped, so a tab is never restored for
	 * a host the user deleted -- that would be the store second-guessing
	 * them.
	 */
	for (int i = 0; i < ids.size(); ++i) {
		const int id = ids.at(i).toInt();
		if (!profile(id).is_valid()) continue;
		state.profile_ids.append(id);
		state.kept_names.append(kept.value(i));
		state.multiplexers.append(multiplexers.value(i));
	}

	state.pane_count = qBound(1, panes, qMax(1, int(state.profile_ids.size())));
	state.active_index = qBound(0, active, qMax(0, int(state.profile_ids.size()) - 1));

	return state;
}

QStringList bssh_profile_store::folders() const {
	QStringList found;
	for (const bssh_profile_t &profile : m_profiles) {
		const QString folder = profile.folder.trimmed();
		if (!folder.isEmpty() && !found.contains(folder, Qt::CaseInsensitive)) found.append(folder);
	}
	std::sort(found.begin(), found.end(), [](const QString &a, const QString &b) {
		return a.compare(b, Qt::CaseInsensitive) < 0;
	});
	return found;
}

bool bssh_host_matches(const bssh_profile_t &profile, const QString &text) {
	const QString where = profile.name + QLatin1Char('\n') + profile.target() + QLatin1Char('\n') + profile.folder;
	for (const QString &word : text.simplified().split(QLatin1Char(' '), Qt::SkipEmptyParts))
		if (!where.contains(word, Qt::CaseInsensitive)) return false;
	return true;
}

QList<bssh_folder_group_t> bssh_group_by_folder(const QList<bssh_profile_t> &profiles) {
	/*
	 * Hosts in no folder first -- a list that is mostly unfiled should not
	 * open on a folder -- then each folder by name, the hosts inside it in
	 * the order they came, which is the store's own. Case-insensitive, so
	 * "Work" and "work" typed on two days are one folder.
	 */
	QList<bssh_folder_group_t> groups;
	bssh_folder_group_t loose;

	for (const bssh_profile_t &profile : profiles) {
		const QString folder = profile.folder.trimmed();
		if (folder.isEmpty()) {
			loose.hosts.append(profile);
			continue;
		}

		bool placed = false;
		for (bssh_folder_group_t &group : groups) {
			if (group.folder.compare(folder, Qt::CaseInsensitive) == 0) {
				group.hosts.append(profile);
				placed = true;
				break;
			}
		}
		if (!placed) {
			bssh_folder_group_t group;
			group.folder = folder;
			group.hosts.append(profile);
			groups.append(group);
		}
	}

	std::sort(groups.begin(), groups.end(),
	          [](const bssh_folder_group_t &a, const bssh_folder_group_t &b) {
		return a.folder.compare(b.folder, Qt::CaseInsensitive) < 0;
	});
	if (!loose.hosts.isEmpty()) groups.prepend(loose);
	return groups;
}

QString bssh_saved_session_listing(const bssh_profile_store *store) {
	/*
	 * Sorted, because the order a store happens to return is the order
	 * ids were minted in, and a person scanning for a name wants it
	 * where they would look for it. Case-insensitively, for the same
	 * reason the lookup that consumes these names is.
	 *
	 * The store is an argument with a default, like the orphan sweep
	 * above and for the same reason: a caller that has one says so, and
	 * a test can hand over its own rather than writing into whatever
	 * the default location resolves to.
	 */
	const bssh_profile_store *owner = store ? store : bssh_profile_store::shared();
	if (!owner) return QString();

	QStringList names;
	for (const bssh_profile_t &profile : owner->profiles()) {
		if (!profile.name.isEmpty()) names.append(profile.name);
	}
	names.sort(Qt::CaseInsensitive);

	QString out;
	for (const QString &name : names) out += name + QLatin1Char('\n');
	return out;
}

bool bssh_note_orphaned_secret(const QString &key) {
	if (key.isEmpty()) return false;

	bssh_app_settings settings;
	QStringList pending = settings.orphaned_secrets();
	if (pending.contains(key)) return true;

	pending << key;
	return settings.set_orphaned_secrets(pending);
}

void bssh_sweep_orphaned_secrets(const bssh_profile_store *store) {
	bssh_app_settings settings;
	const QStringList pending = settings.orphaned_secrets();
	if (pending.isEmpty()) return;

	bssh_secret_store *secrets = bssh_secret_store::instance();
	if (!secrets) return;

	/*
	 * The keys some host currently owns, which must survive whatever this
	 * list says.
	 *
	 * An id is minted as `highest + 1` over the profiles that EXIST, so
	 * deleting the highest-numbered host frees its id for the next one --
	 * and the key is derived from the id. A deletion the locked store
	 * could not carry out therefore writes down a key that a later host
	 * can come to own, and erasing it then destroys a password its owner
	 * had just saved. Reported as "I saved my password and it
	 * disappeared".
	 *
	 * sec 11 records the mirror of this collision, where a reused id let
	 * a host INHERIT a credential nobody gave it. Same cause, other
	 * direction.
	 */
	const bssh_profile_store *owner = store ? store : bssh_profile_store::shared();
	if (!owner) return;

	QSet<QString> live;
	for (const bssh_profile_t &profile : owner->profiles()) {
		live.insert(bssh_profile_password_key(profile.id));
		live.insert(bssh_profile_fuzznet_key(profile.id));
	}

	/*
	 * Kept when the erase fails, dropped when it succeeds. A store that
	 * is still locked leaves the list exactly as it was, so the sweep is
	 * safe to call from anywhere and costs nothing when it cannot act.
	 */
	QStringList still_pending;
	for (const QString &key : pending) {
		/*
		 * Dropped rather than kept: the id has been re-issued, so
		 * whatever the deleted host left under this key is gone
		 * already -- overwritten by its new owner. Keeping it would
		 * mean sweeping it for ever, and sweeping it would mean
		 * deleting the new owner's password every time.
		 */
		if (live.contains(key)) continue;

		if (!secrets->erase(key)) still_pending << key;
	}

	if (still_pending != pending) settings.set_orphaned_secrets(still_pending);
}

namespace {

/* A secret written and the flag that says so set, for one of the two keys a host owns. */
bssh_remember_result_t remember_secret(int profile_id, const QString &password,
                                       bssh_profile_store *store, const QString &key,
                                       bool bssh_profile_t::*flag) {
	/*
	 * A session with no host behind it, and an empty password, share an
	 * answer with the row that went away: nothing was written, and there
	 * is nothing to tell the user about. Callers act on the difference
	 * between "nothing happened" and "something half happened", which is
	 * the line this enum draws.
	 */
	if (profile_id == 0 || password.isEmpty()) return BSSH_REMEMBER_NO_HOST;

	bssh_profile_store *owner = store ? store : bssh_profile_store::shared();
	if (!owner) return BSSH_REMEMBER_NO_HOST;

	bssh_secret_store *secrets = bssh_secret_store::instance();
	if (!secrets) return BSSH_REMEMBER_NO_STORE;

	/*
	 * Read the row back out of the STORE rather than trusting a caller's
	 * copy of it. This writes a whole row back, so taking it from
	 * anywhere else means an edit made in between is silently reverted --
	 * a hostname corrected while connected, undone by storing a password.
	 * Only the one flag this function owns is changed.
	 */
	const bssh_profile_t row = owner->profile(profile_id);
	if (row.id != profile_id) return BSSH_REMEMBER_NO_HOST;

	if (!secrets->store(key, password)) return BSSH_REMEMBER_NOT_STORED;

	bssh_profile_t updated = row;
	updated.*flag = true;
	if (owner->save(updated) == profile_id) return BSSH_REMEMBER_SAVED;

	/*
	 * The flag did not land, so nothing will ever read what was just
	 * written -- and remove() will not erase it either, since it erases
	 * only for a row that claims to have a password. Taken back here
	 * rather than left for the orphan sweep, which skips any key a live
	 * profile owns and would keep this one for ever.
	 */
	return secrets->erase(key) ? BSSH_REMEMBER_NOT_FLAGGED : BSSH_REMEMBER_STRAY;
}

} /* namespace */

bssh_remember_result_t bssh_remember_profile_password(int profile_id, const QString &password,
                                                       bssh_profile_store *store) {
	return remember_secret(profile_id, password, store, bssh_profile_password_key(profile_id),
	                       &bssh_profile_t::has_stored_password);
}

bssh_remember_result_t bssh_remember_fuzznet_device(int profile_id, const QString &image,
                                                    bssh_profile_store *store) {
	return remember_secret(profile_id, image, store, bssh_profile_fuzznet_key(profile_id),
	                       &bssh_profile_t::fuzznet);
}
