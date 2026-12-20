#include "model/tty_drag.h"

#include <QCryptographicHash>
#include <QDir>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QLoggingCategory>
#include <QMessageAuthenticationCode>
#include <QPointer>
#include <QSysInfo>
#include <QTemporaryDir>
#include <QTimer>
#include <QUrl>

#ifndef _WIN32
#include <unistd.h>
#endif

Q_LOGGING_CATEGORY(bssh_drag_log, "bssh.drag", QtInfoMsg)

namespace {

const char ADDRESSES[] = "text/uri-list";
const int PIECE = 3072;                  /* 4096 once it is base64 */
const qint64 AHEAD = 256 * 1024;         /* unsent on the connection before reading on */
const int MAX_LIST = 64 * 1024;

QByteArray number(char key, qint64 value) {
	return QByteArray(1, key) + '=' + QByteArray::number(value);
}

/* The addresses in a text/uri-list: a line each, '#' a comment. */
QList<QByteArray> addresses_in(const QByteArray &data) {
	QList<QByteArray> out;
	for (QByteArray line : data.split('\n')) {
		line = line.trimmed();
		if (!line.isEmpty() && !line.startsWith('#')) out.append(line);
	}
	return out;
}

/* A kind goes out between spaces in an escape sequence. */
bool sayable(const QString &kind) {
	if (kind.isEmpty() || kind.size() > 200) return false;
	for (const QChar c : kind)
		if (c.unicode() <= 0x20 || c.unicode() > 0x7e || c == QLatin1Char(';')) return false;
	return true;
}

/* A name from the other machine, as one part of a path here. */
bool plain_name(const QString &name) {
	return !name.isEmpty() && name != QLatin1String(".") && name != QLatin1String("..") && name.toUtf8().size() <= 255
	       && !name.contains(QLatin1Char('/')) && !name.contains(QLatin1Char('\\')) && !name.contains(QChar(0));
}

}  // namespace

bssh_tty_drag::bssh_tty_drag(QObject *parent)
    : QObject(parent), m_answering(new QTimer(this)), m_own_machine(machine_id()) {
	m_answering->setInterval(5);
	connect(m_answering, &QTimer::timeout, this, &bssh_tty_drag::answer_next);
}

bssh_tty_drag::~bssh_tty_drag() = default;

QByteArray bssh_tty_drag::machine_id() {
	const QByteArray raw = QSysInfo::machineUniqueId().trimmed();
	if (raw.isEmpty()) return QByteArray();
	return "1:" + QMessageAuthenticationCode::hash(raw, "tty-dnd-protocol-machine-id", QCryptographicHash::Sha256).toHex();
}

/* Said to be another, or of a form not known here, which counts as one. */
bool bssh_tty_drag::elsewhere(const QByteArray &machine) const {
	return !machine.isEmpty() && machine != m_own_machine;
}

void bssh_tty_drag::say(const QByteArray &fields, const QByteArray &payload) {
	QByteArray out = "\x1b]72;" + fields;
	if (!m_multiplexer.isEmpty()) out += ':' + m_multiplexer;
	if (!payload.isEmpty()) out += ';' + payload;
	emit reply(out + "\x1b\\");
}

void bssh_tty_drag::say_data(const QByteArray &fields, const QByteArray &data) {
	for (qsizetype at = 0; at < data.size(); at += PIECE) say(fields + ":m=1", data.mid(at, PIECE).toBase64());
	say(fields + ":m=0");
}

void bssh_tty_drag::refuse(const QByteArray &fields, const QByteArray &why) {
	say("t=R" + fields, why);
}

void bssh_tty_drag::refuse_offer(const QByteArray &why) {
	say("t=E", why);
	const bool under_way = m_started;
	clear_offer();
	m_failed = true;
	if (under_way) emit drag_withdrawn();
}

void bssh_tty_drag::reset() {
	m_open = false;
	m_undecoded.clear();
	m_multiplexer.clear();
	m_takes_drops = false;
	m_program_machine.clear();
	end_drop();
	m_over = false;
	m_wanted = NONE;
	m_offers = false;
	m_offer_machine.clear();
	const bool under_way = m_started;
	clear_offer();
	m_failed = true;
	if (under_way) emit drag_withdrawn();
}

void bssh_tty_drag::take(const QByteArray &payload) {
	const qsizetype semicolon = payload.indexOf(';');
	const QByteArray keys = semicolon < 0 ? payload : payload.left(semicolon);
	const QByteArray text = semicolon < 0 ? QByteArray() : payload.mid(semicolon + 1);

	command_t command;
	bool typed = false;
	QByteArray multiplexer;
	for (const QByteArray &part : keys.split(':')) {
		const qsizetype equals = part.indexOf('=');
		if (equals != 1) continue;
		const char key = part.at(0);
		const QByteArray value = part.mid(2);
		if (key == 't') {
			command.type = value.size() == 1 ? value.at(0) : '?';
			typed = true;
			continue;
		}
		bool ok = false;
		const qlonglong read = value.toLongLong(&ok);
		if (!ok || read < INT_MIN || read > qint64(UINT_MAX)) continue;
		if (key == 'i') multiplexer = part;
		command.fields.insert(key, qint32(read));
	}
	command.more = command.number('m') == 1;

	if (command.type == 'q') {
		say(multiplexer.isEmpty() || !m_multiplexer.isEmpty() ? QByteArray("t=q") : "t=q:" + multiplexer, "T=1");
		return;
	}
	/* More of one begun: its first piece's keys are the ones that count. */
	if (m_open && typed) {
		bool same = command.type == m_first.type;
		for (const char key : { 'x', 'y', 'X', 'Y' })
			same = same && (!command.fields.contains(key) || command.fields.value(key) == m_first.number(key));
		if (!same) m_open = false;
	}
	if (m_open) {
		const bool more = command.more;
		command = m_first;
		command.more = more;
	} else {
		m_undecoded.clear();
		m_first = command;
		m_first.text.clear();
	}
	if ((command.type == 'a' || command.type == 'o') && !m_open) m_multiplexer = multiplexer;
	m_open = command.more;
	act(command, text);
}

void bssh_tty_drag::act(const command_t &command, const QByteArray &payload) {
	/* The kinds that are a list or a word, whole once the last piece is in. */
	if (strchr("aAmrPEo", command.type)) {
		if (m_first.text.size() + payload.size() > MAX_LIST) {
			m_open = false;
			if (command.type == 'o') refuse_offer("EFBIG");
			return;
		}
		m_first.text += payload;
		if (command.more) return;
	}
	const QByteArray text = m_first.text;

	switch (command.type) {
	case 'a':
		if (command.number('x') == 1) {
			m_program_machine = text.trimmed();
			return;
		}
		m_takes_drops = true;
		return;
	case 'A':
		m_takes_drops = false;
		m_over = false;
		m_wanted = NONE;
		end_drop();
		return;
	case 'm':
		/* 1 or 2, and only while there is something to say it of. */
		if (m_over) m_wanted = command.number('o') == 1 ? COPY : command.number('o') == 2 ? MOVE : NONE;
		return;
	case 'r':
		take_drop_request(command);
		return;
	case 'o':
		take_offer(command, text);
		return;
	case 'p':
		take_offer_data(command, payload);
		return;
	case 'P':
		if (command.number('x') != -1) {
			emit drag_image_changed(m_images.value(command.number('x')).image);
			return;
		}
		if (!m_begun || m_kinds.isEmpty()) {
			refuse_offer("EPERM");
			return;
		}
		emit drag_ready();
		return;
	case 'e':
		if (!m_started) {
			refuse_offer("EINVAL");
			return;
		}
		take_offer_data(command, payload);
		return;
	case 'E':
		if (!m_started && command.number('y') != -1) {
			refuse_offer("EINVAL");
			return;
		}
		if (command.number('y') >= 0 && command.fields.contains('y')) {
			m_data.insert(command.number('y'), QByteArray());   /* none will come */
			++m_arrivals;
			return;
		}
		m_failed = true;
		emit drag_withdrawn();
		return;
	case 'k':
		take_file(command, payload);
		return;
	default:
		return;
	}
}

/* --- drops ------------------------------------------------------------- */

void bssh_tty_drag::drag_moved(const place_t &at, int actions, const QStringList &kinds) {
	if (!m_takes_drops) return;
	if (!m_over) {
		end_drop();
		m_over = true;
		m_wanted = NONE;
		m_told_kinds.clear();
	}
	QStringList named;
	for (const QString &kind : kinds)
		if (sayable(kind)) named.append(kind);
	const bool told = named == m_told_kinds;
	m_told_kinds = named;
	say("t=m:" + number('x', at.cell.x()) + ':' + number('y', at.cell.y()) + ':' + number('X', at.pixel.x()) + ':'
	            + number('Y', at.pixel.y()) + ':' + number('o', actions),
	    told ? QByteArray() : named.join(QLatin1Char(' ')).toLatin1());
}

void bssh_tty_drag::drag_left() {
	if (!m_over) return;
	m_over = false;
	m_wanted = NONE;
	end_drop();
	if (m_takes_drops) say("t=m:x=-1:y=-1");
}

void bssh_tty_drag::dropped(const place_t &at, int actions, const QStringList &kinds,
                            const QHash<QString, QByteArray> &data, bool from_here) {
	if (!m_takes_drops) return;
	end_drop();
	m_over = false;
	for (const QString &kind : kinds)
		if (sayable(kind)) m_drop_kinds.append(kind);
	m_drop_data = data;
	m_dropped = true;
	m_from_here = from_here;
	say("t=M:" + number('x', at.cell.x()) + ':' + number('y', at.cell.y()) + ':' + number('X', at.pixel.x()) + ':'
	            + number('Y', at.pixel.y()) + ':' + number('o', actions),
	    m_drop_kinds.join(QLatin1Char(' ')).toLatin1());
}

void bssh_tty_drag::end_drop() {
	m_dropped = false;
	m_from_here = false;
	m_addresses_read = false;
	m_drop_kinds.clear();
	m_drop_data.clear();
	m_addresses.clear();
	m_folders.clear();
	m_requests.clear();
	m_reading.reset();
	m_answering->stop();
}

void bssh_tty_drag::take_drop_request(const command_t &command) {
	const qint32 index = command.number('x');
	const qint32 handle = command.number('Y');
	const qint32 entry = command.number('y');

	if (handle != 0) {
		const QByteArray fields = ':' + number('Y', handle) + (index ? ':' + number('x', index) : QByteArray());
		if (!m_folders.contains(handle)) {
			refuse(fields, "EINVAL");
			return;
		}
		if (index == 0) {
			m_folders.remove(handle);
			return;
		}
		const QStringList inside = m_folders.value(handle);
		if (index < 1 || index > inside.size()) {
			refuse(fields, "ENOENT");
			return;
		}
		m_requests.append({ fields, QByteArray(), inside.at(index - 1), false });
	} else if (index == 0) {
		/* Done with it, whatever it did. */
		qCInfo(bssh_drag_log, "a drop on the terminal was taken by its program, action %d", int(command.number('o')));
		end_drop();
		return;
	} else {
		const QByteArray fields = ':' + number('x', index) + (entry ? ':' + number('y', entry) : QByteArray());
		if (!m_dropped) {
			refuse(fields, "EPERM");
			return;
		}
		if (index < 1 || index > m_drop_kinds.size()) {
			refuse(fields, "ENOENT");
			end_drop();
			return;
		}
		const QString kind = m_drop_kinds.at(index - 1);
		const bool addresses = kind == QLatin1String(ADDRESSES);
		if (entry == 0) {
			if (addresses) {
				m_addresses_read = true;
				m_addresses = addresses_in(m_drop_data.value(kind));
			}
			m_requests.append({ fields + (addresses && elsewhere(m_program_machine) ? ":X=1" : ""),
			                    m_drop_data.value(kind), QString(), false });
		} else {
			QByteArray why;
			if (!addresses || !m_addresses_read) why = "EINVAL";
			else if (entry < 1 || entry > m_addresses.size()) why = "ENOENT";
			else if (m_from_here) why = "EPERM";
			const QUrl url = why.isEmpty() ? QUrl::fromEncoded(m_addresses.at(entry - 1)) : QUrl();
			if (why.isEmpty() && !url.isLocalFile()) why = "EUNKNOWN";
			if (!why.isEmpty()) {
				refuse(fields, why);
				end_drop();
				return;
			}
			m_requests.append({ fields, QByteArray(), url.toLocalFile(), true });
		}
	}
	if (m_requests.size() > max_requests) {
		refuse(QByteArray(), "EMFILE");
		end_drop();
		return;
	}
	if (!m_answering->isActive()) m_answering->start(0);
}

/* The first request, a piece at a time: a large file is read as fast as the
 * connection takes it and no faster. */
void bssh_tty_drag::answer_next() {
	m_answering->setInterval(5);
	for (int turn = 0; turn < 64; ++turn) {
		if (m_requests.isEmpty()) {
			m_answering->stop();
			return;
		}
		if (m_unsent && m_unsent() > AHEAD) return;
		const request_t request = m_requests.first();
		if (request.path.isEmpty()) {
			m_requests.removeFirst();
			say_data("t=r" + request.fields, request.data);
			continue;
		}
		if (!answer_file(request.fields, request.path, request.top)) continue;
		if (!m_requests.isEmpty()) m_requests.removeFirst();
	}
}

/* Whether that file is done with. */
bool bssh_tty_drag::answer_file(const QByteArray &fields, const QString &path, bool top) {
	if (m_reading) {
		const QByteArray piece = m_reading->read(PIECE);
		if (m_reading->error() != QFileDevice::NoError) {
			m_reading.reset();
			refuse(fields, "EIO");
			end_drop();
			return true;
		}
		if (!piece.isEmpty()) {
			say("t=r" + fields + ":m=1", piece.toBase64());
			return false;
		}
		m_reading.reset();
		say("t=r" + fields + ":m=0");
		return true;
	}

	const QFileInfo info(path);
	const auto fail = [&](const QByteArray &why) {
		refuse(fields, why);
		/* One entry of a folder that cannot be read is no reason to end it. */
		if (top) end_drop();
		return true;
	};
	if (info.isSymLink()) {
		/* As it is written, which symLinkTarget() would make absolute. */
		const QFileInfo target(info.symLinkTarget());
		const QByteArray type = !target.exists() ? QByteArray() : target.isDir() ? QByteArray(":T=2") : QByteArray(":T=1");
#ifndef _WIN32
		char written[4096];
		const ssize_t length = ::readlink(QFile::encodeName(path).constData(), written, sizeof written);
		say_data("t=r" + fields + ":X=1" + type, length > 0 ? QByteArray(written, int(length)) : QByteArray());
#else
		say_data("t=r" + fields + ":X=1" + type, info.symLinkTarget().toUtf8());
#endif
		return true;
	}
	if (!info.exists()) return fail("ENOENT");
	if (info.isDir()) {
		if (m_folders.size() >= max_folders) return fail("ENOMEM");
		const QFileInfoList inside = QDir(path).entryInfoList(
		        QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot, QDir::Name);
		QStringList paths;
		QByteArray names;
		for (const QFileInfo &each : inside) {
			if (!each.isSymLink() && !each.isDir() && !each.isFile()) continue;
			if (paths.size() >= max_entries) return fail("ENOMEM");
			if (!paths.isEmpty()) names += '\0';
			names += each.fileName().toUtf8();
			paths.append(each.filePath());
		}
		const qint32 handle = m_next_handle++;
		m_folders.insert(handle, paths);
		say_data("t=r" + fields + ':' + number('X', handle), names);
		return true;
	}
	if (!info.isFile()) return fail("EINVAL");
	m_reading = std::make_shared<QFile>(path);
	if (!m_reading->open(QIODevice::ReadOnly)) {
		const bool denied = m_reading->error() == QFileDevice::PermissionsError || !info.isReadable();
		m_reading.reset();
		return fail(denied ? "EPERM" : "EIO");
	}
	return false;
}

/* --- drags out ----------------------------------------------------------- */

void bssh_tty_drag::clear_offer() {
	m_begun = false;
	m_started = false;
	m_failed = false;
	m_kinds.clear();
	m_actions = 0;
	m_data.clear();
	m_coming.clear();
	m_offered_bytes = 0;
	m_images.clear();
	m_fetched_addresses.clear();
	m_fetched_folders.clear();
	m_file_coming.clear();
	m_entries_left = 0;
	m_entries = 0;
	m_fetched_bytes = 0;
}

void bssh_tty_drag::drag_begun(const place_t &at) {
	if (!m_offers || m_started) return;
	clear_offer();
	m_begun = true;
	say("t=o:" + number('x', at.cell.x()) + ':' + number('y', at.cell.y()) + ':' + number('X', at.pixel.x()) + ':'
	    + number('Y', at.pixel.y()));
}

void bssh_tty_drag::drag_refused() {
	if (!m_started) refuse_offer("EPERM");
}

void bssh_tty_drag::drag_abandoned() {
	if (!m_started) clear_offer();
}

void bssh_tty_drag::take_offer(const command_t &command, const QByteArray &text) {
	if (command.number('x') == 1) {
		m_offers = true;
		m_offer_machine = text.trimmed();
		return;
	}
	if (command.number('x') == 2) {
		m_offers = false;
		if (!m_started) clear_offer();
		return;
	}
	const int actions = command.number('o') & 3;
	if (!m_begun || m_started || actions == 0) {
		refuse_offer("EPERM");
		return;
	}
	m_kinds.clear();
	for (const QByteArray &kind : text.split(' '))
		if (sayable(QString::fromLatin1(kind))) m_kinds.append(QString::fromLatin1(kind));
	m_actions = actions;
}

/* t=p before the drag, a kind's data or a picture; t=e after, a kind's. */
void bssh_tty_drag::take_offer_data(const command_t &command, const QByteArray &payload) {
	const bool asked_for = command.type == 'e';
	const int index = command.number(asked_for ? 'y' : 'x');
	if (asked_for ? !m_started : (!m_begun || m_started)) {
		refuse_offer(asked_for ? "EINVAL" : "EPERM");
		return;
	}
	if (index >= m_kinds.size() || (asked_for && index < 0) || index < -16) {
		refuse_offer("EINVAL");
		return;
	}
	/* Each piece is base64 of its own or a part of one whole: both read the
	 * same four characters at a time, whatever the pieces' lengths. */
	const QByteArray all = m_undecoded + payload;
	const qsizetype whole = all.size() - all.size() % 4;
	const bool ended = !command.more && payload.isEmpty();
	QByteArray bytes = QByteArray::fromBase64(all.left(whole));
	m_undecoded = all.mid(whole);
	if (ended && !m_undecoded.isEmpty()) {
		bytes += QByteArray::fromBase64(m_undecoded);
		m_undecoded.clear();
	}
	m_offered_bytes += bytes.size();
	if (m_offered_bytes > max_offered * 2) {
		refuse_offer("EFBIG");
		return;
	}
	m_coming[index] += bytes;
	++m_arrivals;
	if (!ended) {
		/* The next piece may say no more than that it is one. */
		m_first = command;
		m_open = true;
		return;
	}
	const QByteArray data = m_coming.take(index);
	if (index >= 0) {
		m_data.insert(index, data);
		return;
	}

	image_t image;
	const int format = command.number('y');
	const int width = command.number('X');
	const int height = command.number('Y');
	if (format == 0) {
		image.text = QString::fromUtf8(data).simplified().left(200);
	} else if (format == 100) {
		image.image.loadFromData(data, "PNG");
	} else if ((format == 24 || format == 32) && width > 0 && height > 0 && width <= 4096 && height <= 4096
	           && data.size() == qsizetype(width) * height * (format / 8)) {
		image.image = QImage(reinterpret_cast<const uchar *>(data.constData()), width, height, width * (format / 8),
		                     format == 24 ? QImage::Format_RGB888 : QImage::Format_RGBA8888).copy();
	}
	if (image.image.isNull() && format != 0) {
		refuse_offer("EINVAL");
		return;
	}
	if (image.image.width() > 4096 || image.image.height() > 4096) {
		refuse_offer("EFBIG");
		return;
	}
	m_images.append(image);
}

void bssh_tty_drag::drag_started() {
	m_started = true;
	m_begun = false;
	say("t=E", "OK");
}

void bssh_tty_drag::drag_action_changed(action_t action) {
	if (m_started) say("t=e:x=2:" + number('o', action));
}

void bssh_tty_drag::drag_target_accepted(const QString &kind) {
	const qsizetype index = m_kinds.indexOf(kind);
	if (m_started && index >= 0) say("t=e:x=1:" + number('y', index));
}

void bssh_tty_drag::drag_dropped() {
	if (m_started) say("t=e:x=3");
}

void bssh_tty_drag::drag_finished(action_t action) {
	if (!m_started) return;
	/* The action it was dropped with is the desktop's word for what was
	 * wanted, not the target's for what it did, so no more is said of it. */
	say(action == NONE ? "t=e:x=4:y=1" : "t=e:x=4:y=0");
	clear_offer();
}

/* The loop run until `come`, the drag is off, or nothing arrives. */
bool bssh_tty_drag::wait_for(const std::function<bool()> &come) {
	const QPointer<bssh_tty_drag> alive(this);
	QElapsedTimer quiet;
	quiet.start();
	int arrivals = m_arrivals;
	while (!come()) {
		if (m_failed || quiet.elapsed() > m_patience) return false;
		QEventLoop loop;
		QTimer::singleShot(10, &loop, &QEventLoop::quit);
		loop.exec(QEventLoop::ExcludeUserInputEvents);
		if (!alive) return false;
		if (arrivals != m_arrivals) {
			arrivals = m_arrivals;
			quiet.restart();
		}
	}
	return true;
}

QByteArray bssh_tty_drag::offered_data(const QString &kind) {
	const int index = int(m_kinds.indexOf(kind));
	if (index < 0) return QByteArray();
	if (!m_data.contains(index) && m_started) {
		say("t=e:x=5:" + number('y', index));
		if (!wait_for([this, index] { return m_data.contains(index); })) {
			qCWarning(bssh_drag_log, "a program did not send the %s it offered in a drag", qPrintable(kind));
			return QByteArray();
		}
	}
	if (kind == QLatin1String(ADDRESSES) && elsewhere(m_offer_machine)) return fetched_addresses();
	return m_data.value(index);
}

/*
 * The files a program on another machine offers, fetched here once for the
 * drag, and their addresses here. A directory for each drag, kept for as long
 * as this terminal: whoever they were dropped on may read them later.
 */
QByteArray bssh_tty_drag::fetched_addresses() {
	const int index = int(m_kinds.indexOf(QLatin1String(ADDRESSES)));
	const QList<QByteArray> there = addresses_in(m_data.value(index));
	if (m_fetched_addresses.isEmpty()) {
		if (!m_started) return QByteArray();
		/* Whoever the last were dropped on may be reading them still. */
		if (m_fetched) m_fetched_before.push_back(std::move(m_fetched));
		if (m_fetched_before.size() > 4) m_fetched_before.erase(m_fetched_before.begin());
		m_fetched = std::make_unique<QTemporaryDir>();
		if (!m_fetched->isValid()) return QByteArray();
		for (int i = 0; i < there.size() && i < max_requests; ++i) {
			const QUrl url = QUrl::fromEncoded(there.at(i));
			if (url.scheme() != QLatin1String("file")) {
				m_fetched_addresses.append(there.at(i));
				continue;
			}
			QString name = url.path();
			while (name.endsWith(QLatin1Char('/'))) name.chop(1);
			name = name.section(QLatin1Char('/'), -1);
			if (!plain_name(name)) continue;
			/* Each in a folder of its own: two may have one name. */
			const QString under = m_fetched->filePath(QString::number(i + 1));
			if (!QDir().mkpath(under)) return QByteArray();
			m_fetched_addresses.append(QUrl::fromLocalFile(under + QLatin1Char('/') + name).toEncoded());
			++m_entries_left;
			say("t=k:" + number('x', i + 1));
		}
		qCInfo(bssh_drag_log, "fetching %d dragged file(s) from the program's machine", m_entries_left);
	}
	if (!wait_for([this] { return m_entries_left <= 0; }) || m_failed) {
		qCWarning(bssh_drag_log, "the dragged files did not come from the program's machine");
		say("t=E", "EIO");
		return QByteArray();
	}
	return m_fetched_addresses.join("\r\n") + "\r\n";
}

void bssh_tty_drag::take_file(const command_t &command, const QByteArray &payload) {
	const int top = command.number('x');
	const qint32 parent = command.number('Y');
	const int entry = command.number('y');
	const qint32 kind = command.number('X');
	if (!m_started || m_failed || !m_fetched || m_entries_left <= 0) return;

	/* Where it goes: under a folder that was sent, or one of the first. */
	QString path;
	if (parent != 0) {
		const auto folder = m_fetched_folders.constFind(parent);
		if (folder == m_fetched_folders.constEnd() || entry < 1 || entry > folder->names.size()) return;
		path = folder->path + QLatin1Char('/') + folder->names.at(entry - 1);
	} else {
		if (top < 1 || top > m_fetched_addresses.size()) return;
		const QUrl url = QUrl::fromEncoded(m_fetched_addresses.at(top - 1));
		if (!url.isLocalFile()) return;
		path = url.toLocalFile();
	}

	const QByteArray all = m_undecoded + payload;
	const qsizetype whole = all.size() - all.size() % 4;
	const bool ended = !command.more && payload.isEmpty();
	QByteArray bytes = QByteArray::fromBase64(all.left(whole));
	m_undecoded = all.mid(whole);
	if (ended && !m_undecoded.isEmpty()) {
		bytes += QByteArray::fromBase64(m_undecoded);
		m_undecoded.clear();
	}
	++m_arrivals;
	m_fetched_bytes += bytes.size();
	const auto give_up = [this](const QByteArray &why) {
		say("t=E", why);
		m_failed = true;
		emit drag_withdrawn();
	};
	if (m_fetched_bytes > max_fetched) {
		give_up("EFBIG");
		return;
	}

	if (kind == 0) {
		QFile file(path);
		const bool first = !m_file_coming.contains(path);
		m_file_coming.insert(path, QByteArray());
		if (!file.open(QIODevice::WriteOnly | (first ? QIODevice::Truncate : QIODevice::Append))
		    || file.write(bytes) != bytes.size()) {
			give_up("EIO");
			return;
		}
	} else {
		m_file_coming[path] += bytes;
		if (m_file_coming.value(path).size() > MAX_LIST * 64) {
			give_up("EFBIG");
			return;
		}
	}
	if (!ended) {
		m_first = command;
		m_open = true;
		return;
	}

	--m_entries_left;
	const QByteArray data = m_file_coming.take(path);
	if (kind == 1) {
		/* Only one that stays inside what was dragged: another would show
		 * whoever opens it a file of this machine's in its place. */
		const QString target = QString::fromUtf8(data);
		const QString to = QDir::cleanPath(QFileInfo(path).path() + QLatin1Char('/') + target);
		if (QDir::isRelativePath(target) && to.startsWith(m_fetched->path() + QLatin1Char('/'))) QFile::link(target, path);
	} else if (kind != 0) {
		folder_t folder;
		folder.path = path;
		for (const QByteArray &name : data.split('\0')) {
			const QString each = QString::fromUtf8(name);
			if (name.isEmpty() && data.isEmpty()) break;
			if (!plain_name(each) || ++m_entries > max_entries) {
				give_up("EINVAL");
				return;
			}
			folder.names.append(each);
		}
		if (!QDir().mkpath(path) || m_fetched_folders.contains(kind)) {
			give_up("EIO");
			return;
		}
		m_entries_left += int(folder.names.size());
		m_fetched_folders.insert(kind, folder);
	}
}
