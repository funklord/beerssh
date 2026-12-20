#include "model/tty_transfer.h"

#include <cerrno>
#include <algorithm>
#include <cstring>

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QLoggingCategory>
#include <QSaveFile>
#include <QSet>
#include <QTimer>

#include <zlib.h>

#ifndef _WIN32
#include <unistd.h>
#endif

Q_LOGGING_CATEGORY(bssh_transfer_log, "bssh.transfer", QtInfoMsg)

namespace {

const int CHUNK = 4096;                  /* the protocol's most, as bytes */
const qint64 AHEAD = 256 * 1024;         /* unsent on the connection before reading on */
const int GATHER_MS = 250;               /* after the last file named */
const int MAX_PATH_BYTES = 4096;
const int MAX_PART_BYTES = 255;
const int MAX_DEPTH = 100;

/* The protocol's safe_string, which an id is and goes back as. */
bool safe(const QByteArray &text) {
	if (text.isEmpty() || text.size() > 256) return false;
	for (const char c : text)
		if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || strchr("_:./@-", c)))
			return false;
	return true;
}

QByteArray errno_name(int error) {
	switch (error) {
	case EACCES:
	case EPERM:   return "EPERM";
	case ENOENT:  return "ENOENT";
	case EEXIST:  return "EEXIST";
	case EISDIR:  return "EISDIR";
	case ENOTDIR: return "ENOTDIR";
	case ENOSPC:  return "ENOSPC";
	default:      return "EIO";
	}
}

std::shared_ptr<z_stream_s> inflater() {
	auto *stream = new z_stream_s{};
	if (inflateInit(stream) != Z_OK) {
		delete stream;
		return {};
	}
	return std::shared_ptr<z_stream_s>(stream, [](z_stream_s *each) {
		inflateEnd(each);
		delete each;
	});
}

std::shared_ptr<z_stream_s> deflater() {
	auto *stream = new z_stream_s{};
	if (deflateInit(stream, Z_DEFAULT_COMPRESSION) != Z_OK) {
		delete stream;
		return {};
	}
	return std::shared_ptr<z_stream_s>(stream, [](z_stream_s *each) {
		deflateEnd(each);
		delete each;
	});
}

int unix_permissions(const QFileInfo &info) {
	const QFile::Permissions has = info.permissions();
	int bits = 0;
	const QPair<QFile::Permission, int> each[] = {
		{ QFile::ReadOwner, 0400 }, { QFile::WriteOwner, 0200 }, { QFile::ExeOwner, 0100 },
		{ QFile::ReadGroup, 0040 }, { QFile::WriteGroup, 0020 }, { QFile::ExeGroup, 0010 },
		{ QFile::ReadOther, 0004 }, { QFile::WriteOther, 0002 }, { QFile::ExeOther, 0001 },
	};
	for (const auto &one : each)
		if (has & one.first) bits |= one.second;
	return bits;
}

QFile::Permissions qt_permissions(int bits) {
	QFile::Permissions out;
	const QPair<int, QFile::Permission> each[] = {
		{ 0400, QFile::ReadOwner }, { 0200, QFile::WriteOwner }, { 0100, QFile::ExeOwner },
		{ 0040, QFile::ReadGroup }, { 0020, QFile::WriteGroup }, { 0010, QFile::ExeGroup },
		{ 0004, QFile::ReadOther }, { 0002, QFile::WriteOther }, { 0001, QFile::ExeOther },
	};
	for (const auto &one : each)
		if (bits & one.first) out |= one.second;
	return out;
}

/* A link's target as it is stored, which may be relative: symLinkTarget()
 * makes every one absolute, and a tree copied elsewhere then points back. */
QByteArray link_as_written(const QString &path) {
#ifdef _WIN32
	return QFile::symLinkTarget(path).toUtf8();
#else
	char target[4096];
	const ssize_t length = ::readlink(QFile::encodeName(path).constData(), target, sizeof target);
	return length > 0 ? QByteArray(target, int(length)) : QByteArray();
#endif
}

qint64 mtime_of(const QFileInfo &info) {
	return info.lastModified().toMSecsSinceEpoch() * 1000000;
}

}  // namespace

bssh_tty_transfer::bssh_tty_transfer(QObject *parent)
    : QObject(parent), m_home(QDir::homePath()), m_pump(new QTimer(this)) {
	m_pump->setInterval(5);
	connect(m_pump, &QTimer::timeout, this, &bssh_tty_transfer::pump);
}

bssh_tty_transfer::~bssh_tty_transfer() = default;

/* Its base64 is without padding, as kitty writes it: kitten refuses "=". */
void bssh_tty_transfer::say(const QByteArray &id, const QList<QPair<QByteArray, QByteArray>> &fields) {
	QByteArray out("\x1b]5113;");
	for (const auto &field : fields) out += field.first + '=' + field.second + ';';
	out += "id=" + id + "\x1b\\";
	emit reply(out);
}

void bssh_tty_transfer::status(const QByteArray &id, const QByteArray &file, const QByteArray &what, qint64 size,
                               const QString &name) {
	const auto found = m_sessions.constFind(id);
	const int quiet = found == m_sessions.constEnd() ? 0 : found->quiet;
	const bool good = what == "OK" || what == "STARTED" || what == "PROGRESS" || what == "CANCELED";
	if (quiet >= 2 || (quiet == 1 && good)) return;
	QList<QPair<QByteArray, QByteArray>> fields{ { "ac", "status" }, { "st", what.toBase64(QByteArray::OmitTrailingEquals) } };
	if (!file.isEmpty()) fields.append({ "fid", file });
	if (size >= 0) fields.append({ "sz", QByteArray::number(size) });
	if (!name.isEmpty()) fields.append({ "n", name.toUtf8().toBase64(QByteArray::OmitTrailingEquals) });
	say(id, fields);
}

QString bssh_tty_transfer::local_path(const QByteArray &encoded, QString *why) const {
	const QByteArray raw = QByteArray::fromBase64(encoded);
	QString path = QString::fromUtf8(raw);
	*why = QStringLiteral("EINVAL:Not a path");
	if (raw.isEmpty() || raw.size() > MAX_PATH_BYTES || path.toUtf8() != raw) return QString();
	for (const QChar c : path)
		if (c.unicode() < 0x20 || c.unicode() == 0x7f) return QString();
	if (path == QLatin1String("~")) path = m_home;
	else if (path.startsWith(QLatin1String("~/"))) path = m_home + path.mid(1);
#ifdef _WIN32
	/* "/C:/some/file" */
	if (path.size() > 2 && path.at(0) == QLatin1Char('/') && path.at(2) == QLatin1Char(':')) path.remove(0, 1);
#endif
	if (!QDir::isAbsolutePath(path)) path = m_home + QLatin1Char('/') + path;
	path = QDir::cleanPath(path);
	for (const QString &part : path.split(QLatin1Char('/')))
		if (part.toUtf8().size() > MAX_PART_BYTES) return QString();
	why->clear();
	return path;
}

void bssh_tty_transfer::take(const QByteArray &payload) {
	fields_t fields;
	for (const QByteArray &part : payload.split(';')) {
		const qsizetype equals = part.indexOf('=');
		if (equals > 0) fields.insert(part.left(equals).trimmed(), part.mid(equals + 1));
	}
	const QByteArray id = fields.value("id");
	const QByteArray action = fields.value("ac");
	if (!safe(id)) return;

	if (action == "send" || action == "receive") {
		begin(id, fields);
		return;
	}
	const auto found = m_sessions.find(id);
	if (found == m_sessions.end()) {
		/* One that goes on after it was refused hears nothing more, but for
		 * the answer it has to wait for before it may end. */
		if (action == "cancel") status(id, QByteArray(), "CANCELED");
		return;
	}
	session_t &session = *found;

	if (action == "cancel") {
		qCInfo(bssh_transfer_log, "a file transfer was given up by the program after %d file(s)", session.moved);
		status(id, QByteArray(), "CANCELED");
		end(id);
		return;
	}
	if (action == "file" && (!session.fetching || session.state == session_t::GATHERING)) {
		name_file(id, session, fields);
		return;
	}
	/* For a file that was agreed to and begun, whatever has been named since. */
	if (!session.fetching && (action == "data" || action == "end_data")) {
		const file_t file = session.files.value(fields.value("fid"));
		if (file.started) {
			put_data(id, session, fields, action == "end_data");
			return;
		}
	}
	if (session.state != session_t::ALLOWED) {
		/* A program that does not wait to be told: held, and done once allowed. */
		session.held_bytes += payload.size();
		if (session.held_bytes > max_held) {
			status(id, QByteArray(), "EFBIG:Too much sent before it was allowed");
			end(id);
			return;
		}
		session.held.append(fields);
		if (session.state == session_t::GATHERING && !session.order.isEmpty()) ask(id);
		return;
	}
	if (session.fetching && action == "file") send_wanted(id, session, fields);
	else if (!session.fetching && (action == "data" || action == "end_data"))
		put_data(id, session, fields, action == "end_data");
	else if (action == "finish") {
		if (!session.fetching) finish_put(id, session);
		if (session.moved > 0) emit finished(session.fetching, session.moved, session.first);
		qCInfo(bssh_transfer_log, "a file transfer ended: %d file(s) %s", session.moved,
		       session.fetching ? "sent from here" : "put here");
		end(id);
	}
}

void bssh_tty_transfer::begin(const QByteArray &id, const fields_t &fields) {
	if (m_sessions.contains(id)) end(id);
	session_t session;
	session.fetching = fields.value("ac") == "receive";
	session.quiet = qBound(0, fields.value("q").toInt(), 2);
	session.expected = fields.value("sz").toInt();
	const bool full = m_sessions.size() >= max_sessions;
	m_sessions.insert(id, session);
	if (full) {
		status(id, QByteArray(), "EMFILE:Too many transfers at once");
		end(id);
		return;
	}
	if (session.fetching && (session.expected < 1 || session.expected > max_files)) {
		status(id, QByteArray(), "EINVAL:No files named");
		end(id);
		return;
	}
	if (!session.fetching) status(id, QByteArray(), "OK");
}

void bssh_tty_transfer::name_file(const QByteArray &id, session_t &session, const fields_t &fields) {
	const QByteArray file_id = fields.value("fid");
	if (!safe(file_id) || session.files.contains(file_id)) {
		status(id, safe(file_id) ? file_id : QByteArray(), "EINVAL:A file id is missing or used twice");
		return;
	}
	if (session.order.size() >= max_files) {
		status(id, file_id, "EMFILE:Too many files");
		return;
	}
	file_t file;
	QString why;
	file.path = local_path(fields.value("n"), &why);
	const QByteArray kind = fields.value("ft");
	file.kind = kind == "directory" ? DIRECTORY : kind == "symlink" ? SYMLINK : kind == "link" ? LINK : REGULAR;
	file.zipped = fields.value("zip") == "zlib";
	if (fields.contains("mod")) file.mtime = fields.value("mod").toLongLong();
	if (fields.contains("prm")) file.permissions = fields.value("prm").toInt();
	if (!why.isEmpty()) {
		status(id, file_id, why.toUtf8());
		file.refused = true;
	}
	session.order.append(file_id);
	session.files.insert(file_id, file);

	if (session.fetching) {
		if (session.order.size() >= session.expected) ask(id);
		return;
	}
	/* Named after the list was agreed to: asked about like the first. */
	if (session.state == session_t::ALLOWED) session.state = session_t::GATHERING;
	if (session.state == session_t::GATHERING) ask_soon(id, session);
}

/* Once the program has named them all, which nothing says. */
void bssh_tty_transfer::ask_soon(const QByteArray &id, session_t &session) {
	if (!session.gathering) {
		session.gathering = new QTimer(this);
		session.gathering->setSingleShot(true);
		session.gathering->setInterval(GATHER_MS);
		connect(session.gathering, &QTimer::timeout, this, [this, id] { ask(id); });
	}
	session.gathering->start();
}

void bssh_tty_transfer::ask(const QByteArray &id) {
	const auto found = m_sessions.find(id);
	if (found == m_sessions.end() || found->state != session_t::GATHERING) return;
	if (found->gathering) found->gathering->stop();
	request_t request;
	request.id = QString::fromLatin1(id);
	request.fetching = found->fetching;
	for (const QByteArray &each : std::as_const(found->order)) {
		file_t &file = found->files[each];
		if (file.refused || file.shown) continue;
		file.shown = true;
		if (request.paths.size() >= shown_paths) {
			++request.more;
			continue;
		}
		request.paths.append(file.path);
		const QFileInfo there(file.path);
		if (!found->fetching && file.kind != DIRECTORY && (there.exists() || there.isSymLink()))
			request.replaced.append(file.path);
	}
	found->state = session_t::ASKED;
	if (request.paths.isEmpty()) {
		answer(request.id, true);
		return;
	}
	qCInfo(bssh_transfer_log, "a program asks to %s %lld file(s), the first %s; asking whoever is here",
	       found->fetching ? "fetch" : "put here", static_cast<long long>(request.paths.size() + request.more),
	       qPrintable(request.paths.first()));
	emit wanted(request);
}

void bssh_tty_transfer::answer(const QString &name, bool allowed) {
	const QByteArray id = name.toLatin1();
	const auto found = m_sessions.find(id);
	if (found == m_sessions.end() || found->state != session_t::ASKED) return;
	if (!allowed) {
		qCInfo(bssh_transfer_log, "the file transfer was refused");
		if (found->fetching) {
			status(id, QByteArray(), "EPERM:User refused the transfer");
		} else {
			for (const QByteArray &each : std::as_const(found->order))
				if (!found->files.value(each).started && !found->files.value(each).refused)
					status(id, each, "EPERM:User refused the transfer");
			status(id, QByteArray(), "EPERM:User refused the transfer");
		}
		end(id);
		return;
	}
	found->state = session_t::ALLOWED;
	if (found->fetching) {
		status(id, QByteArray(), "OK");
		list(id, *found);
	} else {
		start_files(id, *found);
		/* Any named while this was being looked at was not in the list. */
		for (const file_t &file : std::as_const(found->files)) {
			if (file.shown || file.refused) continue;
			found->state = session_t::GATHERING;
			ask_soon(id, *found);
			break;
		}
	}

	/* What came meanwhile, in its order; any of it may end the session. */
	const QList<fields_t> held = found->held;
	found->held.clear();
	found->held_bytes = 0;
	for (const fields_t &fields : held) {
		QByteArray payload;
		for (auto it = fields.constBegin(); it != fields.constEnd(); ++it) payload += it.key() + '=' + it.value() + ';';
		take(payload);
	}
}

void bssh_tty_transfer::start_files(const QByteArray &id, session_t &session) {
	for (const QByteArray &each : std::as_const(session.order)) {
		file_t &file = session.files[each];
		if (!file.shown || file.refused || file.started) continue;
		file.started = true;
		if (session.first.isEmpty()) session.first = file.path;
		if (file.kind == DIRECTORY) {
			if (QDir().mkpath(file.path)) {
				status(id, each, "OK");
			} else {
				file.refused = true;
				status(id, each, "EIO:The folder could not be made");
			}
			continue;
		}
		if (file.kind == REGULAR) {
			QDir().mkpath(QFileInfo(file.path).path());
			/* Written beside and moved into place whole: one cut short
			 * leaves what was there before. */
			auto out = std::make_shared<QSaveFile>(file.path);
			if (QFileInfo(file.path).isDir() || !out->open(QIODevice::WriteOnly)) {
				file.refused = true;
				const QByteArray why = QFileInfo(file.path).isDir() ? QByteArray("EISDIR:A folder has that name")
				                                                    : errno_name(errno) + ':' + out->errorString().toUtf8();
				status(id, each, why);
				continue;
			}
			file.out = out;
			if (file.zipped) file.unzip = inflater();
		}
		status(id, each, "STARTED");
	}
}

bool bssh_tty_transfer::write(file_t &file, const QByteArray &data, bool last, QString *why) {
	QSaveFile *out = file.out.get();
	if (!file.zipped) {
		if (!data.isEmpty() && out->write(data) != data.size()) {
			*why = out->errorString();
			return false;
		}
		file.written += data.size();
		return true;
	}
	if (!file.unzip) {
		/* Its end was reached already: bytes after it are no part of it. */
		return true;
	}
	file.unzip->next_in = reinterpret_cast<Bytef *>(const_cast<char *>(data.constData()));
	file.unzip->avail_in = uInt(data.size());
	char piece[16384];
	int state = Z_OK;
	do {
		file.unzip->next_out = reinterpret_cast<Bytef *>(piece);
		file.unzip->avail_out = sizeof piece;
		state = inflate(file.unzip.get(), Z_NO_FLUSH);
		if (state != Z_OK && state != Z_STREAM_END && state != Z_BUF_ERROR) {
			*why = QStringLiteral("The data is not zlib's");
			return false;
		}
		const qint64 made = qint64(sizeof piece) - file.unzip->avail_out;
		if (made > 0 && out->write(piece, made) != made) {
			*why = out->errorString();
			return false;
		}
		file.written += made;
	} while (state == Z_OK && (file.unzip->avail_in > 0 || file.unzip->avail_out == 0));
	if (state == Z_STREAM_END) file.unzip.reset();
	if (last && file.unzip) {
		*why = QStringLiteral("The data ends too soon");
		return false;
	}
	return true;
}

void bssh_tty_transfer::put_data(const QByteArray &id, session_t &session, const fields_t &fields, bool last) {
	const QByteArray file_id = fields.value("fid");
	const auto found = session.files.find(file_id);
	if (found == session.files.end() || found->refused || found->done || !found->started) return;
	const QByteArray data = QByteArray::fromBase64(fields.value("d"));

	if (found->kind == SYMLINK || found->kind == LINK) {
		if (found->link.size() + data.size() > MAX_PATH_BYTES + 16) {
			found->refused = true;
			status(id, file_id, "EINVAL:The link's target is too long");
			return;
		}
		found->link += data;
		if (last) {
			found->done = true;
			status(id, file_id, "OK", 0);
		}
		return;
	}
	if (found->kind != REGULAR) return;

	QString why;
	const bool good = write(*found, data, last, &why) && (!last || found->out->commit());
	if (!good) {
		if (why.isEmpty()) why = found->out->errorString();
		qCWarning(bssh_transfer_log, "%s could not be written from a program's transfer: %s", qPrintable(found->path),
		          qPrintable(why));
		found->refused = true;
		found->out.reset();
		found->unzip.reset();
		status(id, file_id, "EIO:" + why.toUtf8());
		return;
	}
	if (!last) {
		status(id, file_id, "PROGRESS", found->written);
		return;
	}
	found->done = true;
	found->out.reset();
	++session.moved;
	status(id, file_id, "OK", found->written);
}

/* The links, and then times and permissions: a folder's last, since what is
 * put in it changes its time, and one without write leave takes no more. */
void bssh_tty_transfer::finish_put(const QByteArray &id, session_t &session) {
	for (const QByteArray &each : std::as_const(session.order)) {
		file_t &file = session.files[each];
		if (!file.done || (file.kind != SYMLINK && file.kind != LINK)) continue;
		QString target;
		bool known = true;
		if (file.kind == LINK) {
			target = session.files.value(file.link).path;
			known = session.files.value(file.link).done;
		} else if (file.link.startsWith("path:")) {
			target = QString::fromUtf8(file.link.mid(5));
		} else {
			const bool absolute = file.link.startsWith("fid_abs:");
			const QByteArray other = file.link.mid(absolute ? 8 : 4);
			known = (absolute || file.link.startsWith("fid:")) && session.files.contains(other);
			target = session.files.value(other).path;
			if (!absolute) target = QDir(QFileInfo(file.path).path()).relativeFilePath(target);
		}
		QDir().mkpath(QFileInfo(file.path).path());
		const QFileInfo there(file.path);
		if (known && (there.isSymLink() || (there.exists() && !there.isDir()))) QFile::remove(file.path);
		bool made = false;
		if (known && !target.isEmpty()) {
			if (file.kind == SYMLINK) made = QFile::link(target, file.path);
			else made = QFile::copy(target, file.path);   /* a file of its own: Qt makes no hard links */
		}
		if (made) ++session.moved;
		else status(id, QByteArray(), "EIO:The link " + file.path.toUtf8() + " could not be made");
	}

	QList<QByteArray> backwards = session.order;
	std::reverse(backwards.begin(), backwards.end());
	for (const bool folders : { false, true }) {
		for (const QByteArray &each : std::as_const(backwards)) {
			const file_t &file = session.files.value(each);
			if (file.refused || (file.kind == DIRECTORY) != folders || (file.kind != REGULAR && !folders)) continue;
			if (!folders && !file.done) continue;
			if (file.permissions >= 0) QFile::setPermissions(file.path, qt_permissions(file.permissions & 0777));
			if (file.mtime < 0 || folders) continue;
			QFile set(file.path);
			if (set.open(QIODevice::ReadWrite | QIODevice::ExistingOnly))
				set.setFileTime(QDateTime::fromMSecsSinceEpoch(file.mtime / 1000000), QFileDevice::FileModificationTime);
		}
	}
}

/* Each file asked for, and what is under each folder, then this account's
 * home, by which kitten works out where each belongs at its end. */
void bssh_tty_transfer::list(const QByteArray &id, session_t &session) {
	int number = 0;
	for (const QByteArray &each : std::as_const(session.order)) {
		const file_t &file = session.files.value(each);
		if (file.refused) continue;
		QHash<QString, QByteArray> ids;
		list_one(id, session, each, file.path, QByteArray(), &number, &ids);
	}
	status(id, QByteArray(), "OK", -1, m_home);
}

void bssh_tty_transfer::list_one(const QByteArray &id, session_t &session, const QByteArray &asked, const QString &path,
                                 const QByteArray &parent, int *number, QHash<QString, QByteArray> *ids) {
	const QFileInfo info(path);
	if (!info.exists() && !info.isSymLink()) {
		status(id, asked, "ENOENT:Does not exist");
		return;
	}
	const bool link = info.isSymLink();
	const bool folder = !link && info.isDir();
	/* A device or a pipe has no end to read to. */
	if (!link && !folder && !info.isFile()) return;
	if (*number >= max_files) {
		if (*number == max_files) status(id, asked, "EMFILE:Too many files");
		++*number;
		return;
	}
	const QByteArray own = QByteArray::number(++*number);
	if (ids->size() > MAX_DEPTH * 1000) return;
	ids->insert(path, own);
	session.listed.insert(path);
	if (session.first.isEmpty()) session.first = path;

	QList<QPair<QByteArray, QByteArray>> fields{
		{ "ac", "file" },
		{ "fid", asked },
		{ "mod", QByteArray::number(mtime_of(info)) },
		{ "prm", QByteArray::number(unix_permissions(info)) },
		{ "n", path.toUtf8().toBase64(QByteArray::OmitTrailingEquals) },
		{ "st", own.toBase64(QByteArray::OmitTrailingEquals) },
		{ "ft", link ? "symlink" : folder ? "directory" : "regular" },
	};
	if (!link && !folder) fields.append({ "sz", QByteArray::number(info.size()) });
	if (!parent.isEmpty()) fields.append({ "pr", parent });
	if (link && ids->contains(info.symLinkTarget())) fields.append({ "d", ids->value(info.symLinkTarget()).toBase64(QByteArray::OmitTrailingEquals) });
	say(id, fields);

	if (!folder || path.count(QLatin1Char('/')) > MAX_DEPTH) return;
	const QStringList inside = QDir(path).entryList(QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot,
	                                                QDir::Name);
	for (const QString &each : inside) list_one(id, session, asked, path + QLatin1Char('/') + each, own, number, ids);
}

void bssh_tty_transfer::send_wanted(const QByteArray &id, session_t &session, const fields_t &fields) {
	const QByteArray file_id = fields.value("fid");
	if (!safe(file_id)) return;
	QString why;
	const QString path = local_path(fields.value("n"), &why);
	if (fields.value("tt") == "rsync") {
		status(id, file_id, "ENOTSUP:Deltas are not spoken here");
		return;
	}
	/* Only what was listed, which is only what was agreed to. */
	if (!session.listed.contains(path)) {
		status(id, file_id, "EPERM:Not one of the files allowed");
		return;
	}
	session.queue.append({ file_id, path, fields.value("zip") == "zlib" });
	m_pump->start();
}

/* A little more of each file being fetched, for as long as the connection
 * takes it: a file read faster than it is sent would be held whole. */
void bssh_tty_transfer::pump() {
	bool more = false;
	const QList<QByteArray> ids = m_sessions.keys();
	for (const QByteArray &id : ids) {
		for (int turn = 0; turn < 64; ++turn) {
			const auto found = m_sessions.find(id);
			if (found == m_sessions.end() || found->queue.isEmpty()) break;
			more = true;
			if (m_unsent && m_unsent() > AHEAD) break;
			const session_t::wanted_file_t file = found->queue.first();
			const QFileInfo info(file.path);
			const auto send = [&](const QByteArray &data, bool last) {
				say(id, { { "ac", last ? "end_data" : "data" }, { "fid", file.id }, { "d", data.toBase64(QByteArray::OmitTrailingEquals) } });
			};
			if (info.isSymLink()) {
				found->queue.removeFirst();
				++found->moved;
				send(link_as_written(file.path), true);
				continue;
			}
			if (!found->in) {
				found->in = std::make_shared<QFile>(file.path);
				found->zip = file.zipped ? deflater() : nullptr;
				if (info.isDir() || !found->in->open(QIODevice::ReadOnly)) {
					found->queue.removeFirst();
					const QByteArray why = info.isDir() ? QByteArray("EISDIR:A folder has no data")
					                                    : errno_name(errno) + ':' + found->in->errorString().toUtf8();
					found->in.reset();
					status(id, file.id, why);
					continue;
				}
			}
			QByteArray data = found->in->read(CHUNK);
			const bool failed = found->in->error() != QFileDevice::NoError;
			const bool last = failed || data.size() < CHUNK;
			if (failed) {
				status(id, file.id, "EIO:" + found->in->errorString().toUtf8());
			} else if (found->zip) {
				QByteArray out;
				char piece[CHUNK];
				found->zip->next_in = reinterpret_cast<Bytef *>(data.data());
				found->zip->avail_in = uInt(data.size());
				do {
					found->zip->next_out = reinterpret_cast<Bytef *>(piece);
					found->zip->avail_out = sizeof piece;
					deflate(found->zip.get(), last ? Z_FINISH : Z_NO_FLUSH);
					out.append(piece, int(sizeof piece - found->zip->avail_out));
				} while (found->zip->avail_out == 0);
				for (qsizetype at = 0; at + CHUNK < out.size(); at += CHUNK) send(out.mid(at, CHUNK), false);
				const QByteArray tail = out.mid(out.isEmpty() ? 0 : (out.size() - 1) / CHUNK * CHUNK);
				if (last || !tail.isEmpty()) send(tail, last);
			} else {
				send(data, last);
			}
			if (last) {
				found->queue.removeFirst();
				found->in.reset();
				found->zip.reset();
				if (!failed) ++found->moved;
			}
		}
	}
	if (!more) m_pump->stop();
}

void bssh_tty_transfer::end(const QByteArray &id) {
	const auto found = m_sessions.find(id);
	if (found == m_sessions.end()) return;
	const bool asked = found->state == session_t::ASKED;
	/* Later: this may be inside its own timeout. */
	if (found->gathering) found->gathering->deleteLater();
	/* A QSaveFile let go of uncommitted takes its half-written file away. */
	m_sessions.erase(found);
	if (asked) emit no_longer_wanted(QString::fromLatin1(id));
}

void bssh_tty_transfer::stop() {
	const QList<QByteArray> ids = m_sessions.keys();
	for (const QByteArray &id : ids) end(id);
	m_pump->stop();
}
