#include "model/ordered_list.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QFileSystemWatcher>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLockFile>
#include <QLoggingCategory>
#include <QSaveFile>
#include <QTimer>
#include <QUrl>

#include "model/store_lock.h"

Q_LOGGING_CATEGORY(bssh_ordered_list_log, "bssh.ordered.list", QtInfoMsg)

namespace {

/* screen takes no longer one; also what tells a name from a paste. */
const int MAX_NAME = 80;

const char *const KINDS[] = { "any", "screen", "tmux" };

bool usable(const QString &name) {
	if (name.isEmpty() || name.size() > MAX_NAME || name.startsWith(QLatin1Char('-'))) return false;
	for (const QChar each : name)
		if (each.isSpace() || !each.isPrint()) return false;
	return true;
}

/* A file name for any name a window can have: "/" and the rest escaped. */
QString file_name(const QString &name) {
	return QString::fromLatin1(QUrl::toPercentEncoding(name)) + QStringLiteral(".json");
}

bssh_ordered_state_t read_state(const QString &path) {
	bssh_ordered_state_t state;
	QFile file(path);
	if (!file.open(QIODevice::ReadOnly)) return state;
	QJsonParseError error;
	const QJsonObject root = QJsonDocument::fromJson(file.readAll(), &error).object();
	if (error.error != QJsonParseError::NoError)
		qCWarning(bssh_ordered_list_log, "%s does not read as a list of terminals, so it is taken as empty: %s",
		          qPrintable(path), qPrintable(error.errorString()));

	const int most = bssh_ordered_list::BSSH_MAX_PLACES;
	state.places = QSize(qBound(1, root.value(QStringLiteral("columns")).toInt(3), most),
	                     qBound(1, root.value(QStringLiteral("rows")).toInt(3), most));
	for (const QJsonValue &value : root.value(QStringLiteral("terminals")).toArray()) {
		const QJsonObject object = value.toObject();
		bssh_ordered_entry_t entry;
		entry.name = object.value(QStringLiteral("name")).toString();
		entry.profile_id = qMax(0, object.value(QStringLiteral("profile")).toInt());
		entry.target = object.value(QStringLiteral("host")).toString();
		const QString kind = object.value(QStringLiteral("kind")).toString();
		for (int i = 0; i < 3; ++i)
			if (kind == QLatin1String(KINDS[i])) entry.kind = bssh_ordered_entry_t::kind_t(i);
		/* Edited by hand, perhaps: a name goes into a shell's command. */
		if (usable(entry.name) && state.index_of(entry.key()) < 0) state.entries.append(entry);
	}
	const QJsonArray at = root.value(QStringLiteral("geometry")).toArray();
	if (at.size() == 4) state.geometry = QRect(at.at(0).toInt(), at.at(1).toInt(), at.at(2).toInt(), at.at(3).toInt());
	state.show_key = root.value(QStringLiteral("show")).toString();
	state.shows = root.value(QStringLiteral("shows")).toInt();
	return state;
}

bool write_state(const QString &path, const bssh_ordered_state_t &state, QString *why) {
	QJsonArray terminals;
	for (const bssh_ordered_entry_t &entry : state.entries) {
		QJsonObject object{ { QStringLiteral("name"), entry.name } };
		if (entry.kind != bssh_ordered_entry_t::ANY)
			object.insert(QStringLiteral("kind"), QLatin1String(KINDS[entry.kind]));
		if (entry.profile_id > 0) object.insert(QStringLiteral("profile"), entry.profile_id);
		else if (!entry.target.isEmpty()) object.insert(QStringLiteral("host"), entry.target);
		terminals.append(object);
	}
	QJsonObject root{ { QStringLiteral("columns"), state.places.width() },
		          { QStringLiteral("rows"), state.places.height() },
		          { QStringLiteral("terminals"), terminals },
		          { QStringLiteral("show"), state.show_key },
		          { QStringLiteral("shows"), state.shows } };
	if (state.geometry.isValid())
		root.insert(QStringLiteral("geometry"), QJsonArray{ state.geometry.x(), state.geometry.y(),
		                                                    state.geometry.width(), state.geometry.height() });

	QSaveFile file(path);
	const bool written = file.open(QIODevice::WriteOnly)
	                     && file.write(QJsonDocument(root).toJson()) >= 0 && file.commit();
	if (!written) {
		qCWarning(bssh_ordered_list_log, "the list of terminals could not be written to %s: %s",
		          qPrintable(path), qPrintable(file.errorString()));
		if (why) *why = file.errorString();
	}
	return written;
}

} /* namespace */

QString bssh_ordered_entry_t::host_key() const {
	return profile_id > 0 ? QStringLiteral("#%1").arg(profile_id) : target;
}

QString bssh_ordered_entry_t::key() const {
	return name + QLatin1Char('\n') + host_key();
}

bool bssh_ordered_entry_t::read_name(const QString &text, bssh_ordered_entry_t &entry, QString *why) {
	QString name = text.trimmed();
	entry.kind = ANY;
	if (name.startsWith(QLatin1String("tmux:"))) {
		entry.kind = TMUX;
		name.remove(0, 5);
	} else if (name.startsWith(QLatin1String("screen:"))) {
		entry.kind = SCREEN;
		name.remove(0, 7);
	}
	if (!usable(name)) {
		if (why) *why = QCoreApplication::translate("bssh_ordered_list",
		        "a session's name is one word of at most 80 characters, not starting with a dash");
		return false;
	}
	entry.name = name;
	return true;
}

QString bssh_ordered_entry_t::written_name() const {
	return kind == ANY ? name : QLatin1String(KINDS[kind]) + QLatin1Char(':') + name;
}

int bssh_ordered_state_t::index_of(const QString &key) const {
	for (int i = 0; i < entries.size(); ++i)
		if (entries.at(i).key() == key) return i;
	return -1;
}

void bssh_ordered_state_t::add(const bssh_ordered_entry_t &entry) {
	if (index_of(entry.key()) < 0) entries.append(entry);
	show_key = entry.key();
	++shows;
}

bool bssh_ordered_state_t::remove(const QString &key) {
	const int at = index_of(key);
	if (at >= 0) entries.removeAt(at);
	return at >= 0;
}

QList<bssh_ordered_entry_t> bssh_ordered_state_t::named(const QString &name) const {
	QList<bssh_ordered_entry_t> found;
	for (const bssh_ordered_entry_t &entry : entries)
		if (entry.name == name) found.append(entry);
	return found;
}

bssh_ordered_list::bssh_ordered_list(const QString &directory, const QString &name, QObject *parent)
    : QObject(parent), m_directory(directory + QStringLiteral("/ordered")), m_name(name) {}

bssh_ordered_list::~bssh_ordered_list() = default;

QStringList bssh_ordered_list::names(const QString &directory) {
	QStringList found;
	const QStringList files = QDir(directory + QStringLiteral("/ordered"))
	                                  .entryList({ QStringLiteral("*.json") }, QDir::Files, QDir::Name);
	for (const QString &file : files) found.append(QUrl::fromPercentEncoding(file.chopped(5).toLatin1()));
	return found;
}

QString bssh_ordered_list::path() const {
	return m_directory + QLatin1Char('/') + file_name(m_name);
}

bool bssh_ordered_list::exists() const {
	return QFile::exists(path());
}

bssh_ordered_state_t bssh_ordered_list::state() const {
	return read_state(path());
}

bool bssh_ordered_list::change(const std::function<bool(bssh_ordered_state_t &)> &what, QString *why) {
	if (!QDir().mkpath(m_directory)) {
		if (why) *why = m_directory;
		qCWarning(bssh_ordered_list_log, "no directory could be made for the lists of terminals: %s",
		          qPrintable(m_directory));
		return false;
	}
	const bssh_store_lock lock(m_directory + QStringLiteral("/lock"), "ordered windows");
	bssh_ordered_state_t state = read_state(path());
	return !what(state) || write_state(path(), state, why);
}

void bssh_ordered_list::forget() {
	QFile::remove(path());
}

bool bssh_ordered_list::claim(int wait_ms) {
	if (m_held) return true;
	if (!QDir().mkpath(m_directory)) return false;
	auto lock = std::make_unique<QLockFile>(path() + QStringLiteral(".held"));
	/* Held for as long as the window is up, so never stale by age. */
	lock->setStaleLockTime(0);
	if (!lock->tryLock(wait_ms)) return false;
	m_held = std::move(lock);
	return true;
}

void bssh_ordered_list::release() {
	m_held.reset();
}

bool bssh_ordered_list::is_claimed_elsewhere() const {
	if (m_held || !QDir(m_directory).exists()) return false;
	QLockFile probe(path() + QStringLiteral(".held"));
	probe.setStaleLockTime(0);
	return !probe.tryLock(0) && probe.error() == QLockFile::LockFailedError;
}

void bssh_ordered_list::watch() {
	if (m_watcher) return;
	QDir().mkpath(m_directory);
	m_settle = new QTimer(this);
	m_settle->setSingleShot(true);
	m_settle->setInterval(20);
	connect(m_settle, &QTimer::timeout, this, &bssh_ordered_list::changed);

	/*
	 * The directory: the file is replaced whole, so a watch on it is one on
	 * a file that has gone. The stamp tells this list's changes from the
	 * locks' and the other lists'.
	 */
	m_watcher = new QFileSystemWatcher({ m_directory }, this);
	const auto stamp = [this] {
		const QFileInfo file(path());
		return file.exists() ? QString::number(file.lastModified().toMSecsSinceEpoch())
		                               + QLatin1Char('/') + QString::number(file.size())
		                     : QString();
	};
	connect(m_watcher, &QFileSystemWatcher::directoryChanged, this,
	        [this, stamp, seen = stamp()]() mutable {
		const QString now = stamp();
		if (now == seen) return;
		seen = now;
		m_settle->start();
	});
}
