#include "ssh/media_forward.h"

#include <QHash>
#include <QLoggingCategory>

/* The media APC's channel: connections taken, refused and closed. */
Q_LOGGING_CATEGORY(bssh_media_socket_log, "bssh.media.socket", QtInfoMsg)

namespace {

quint32 little32(const char *at) {
	const unsigned char *b = reinterpret_cast<const unsigned char *>(at);
	return quint32(b[0]) | (quint32(b[1]) << 8) | (quint32(b[2]) << 16) | (quint32(b[3]) << 24);
}

} /* namespace */

bool bssh_media_take(bssh_media_link_t &link, const QByteArray &token,
                     QList<bssh_media_event_t> &events) {
	for (;;) {
		if (link.buffer.size() < 12) return true;

		const int type = static_cast<unsigned char>(link.buffer.at(0));
		const int stream = static_cast<unsigned char>(link.buffer.at(1));
		const quint32 length = little32(link.buffer.constData() + 4);
		if (length > quint32(BSSH_MEDIA_MAX_FRAME)) return false;
		if (link.buffer.size() < 12 + int(length)) return true;

		const QByteArray payload = link.buffer.mid(12, int(length));
		link.buffer.remove(0, 12 + int(length));

		if (!link.trusted) {
			/* The token first, and nothing before it counts. */
			if (type != 0 || token.isEmpty() || payload != token) return false;
			link.trusted = true;
			continue;
		}

		bssh_media_event_t event;
		event.stream = stream;
		switch (type) {
		case 0:
			continue;
		case bssh_media_event_t::OPEN: {
			QHash<QByteArray, QByteArray> c;
			for (const QByteArray &pair : payload.split(',')) {
				const int equals = pair.indexOf('=');
				if (equals > 0) c.insert(pair.left(equals), pair.mid(equals + 1));
			}
			if (c.value("fmt", "s16le") != "s16le") continue;
			event.type = bssh_media_event_t::OPEN;
			event.rate = c.value("rate").toInt();
			event.channels = c.value("ch", "2").toInt();
			break;
		}
		case bssh_media_event_t::PCM:
			event.type = bssh_media_event_t::PCM;
			event.pcm = payload;
			break;
		case bssh_media_event_t::CLOSE:
			event.type = bssh_media_event_t::CLOSE;
			break;
		default:
			return false;
		}
		if (stream < 1) continue;
		events.append(event);
	}
}

bssh_media_forward::bssh_media_forward(QObject *parent) : QObject(parent) {
}

bssh_media_forward::~bssh_media_forward() {
	clear();
}

ssh_channel bssh_media_forward::open(ssh_session session) {
	if (m_token.isEmpty()) {
		qCInfo(bssh_media_socket_log).noquote()
		        << tr("a forwarded connection refused: no media socket was asked for");
		return nullptr;
	}

	/* A program needs one, a few at most. */
	if (m_connections.size() >= 8) {
		qCWarning(bssh_media_socket_log).noquote()
		        << tr("a forwarded connection refused: %1 media connections already open")
		                   .arg(m_connections.size());
		return nullptr;
	}

	ssh_channel channel = ssh_channel_new(session);
	if (!channel) return nullptr;
	auto connection = std::make_unique<connection_t>();
	connection->channel = channel;
	m_connections.push_back(std::move(connection));
	qCDebug(bssh_media_socket_log).noquote() << tr("media connection %1 accepted, waiting for its token")
	                                                   .arg(m_connections.size());
	return channel;
}

void bssh_media_forward::pump() {
	char buffer[16384];
	for (size_t i = 0; i < m_connections.size();) {
		connection_t &connection = *m_connections[i];
		bool broken = false;
		for (;;) {
			const int n = ssh_channel_read_nonblocking(connection.channel, buffer, sizeof(buffer), 0);
			if (n == SSH_ERROR) broken = true;
			if (n <= 0) break;
			connection.link.buffer.append(buffer, n);
			if (connection.link.buffer.size() > 2 * (BSSH_MEDIA_MAX_FRAME + 12)) break;
		}

		QList<bssh_media_event_t> events;
		if (!bssh_media_take(connection.link, m_token, events)) {
			/*
			 * Not the token first, a wrong one, a frame over the bound or
			 * a type it does not know: whoever it is, it is not heard.
			 */
			qCWarning(bssh_media_socket_log).noquote()
			        << (connection.link.trusted
			                    ? tr("media connection closed: a frame over %1 bytes or of an unknown type")
			                              .arg(BSSH_MEDIA_MAX_FRAME)
			                    : tr("media connection closed: it did not begin with this terminal's token"));
			broken = true;
		}
		for (const bssh_media_event_t &event : events) {
			if (event.type == bssh_media_event_t::OPEN) emit opened(event.stream, event.rate, event.channels);
			if (event.type == bssh_media_event_t::PCM) emit pcm(event.stream, event.pcm);
			if (event.type == bssh_media_event_t::CLOSE) emit closed(event.stream);
		}

		if (!broken && ssh_channel_is_eof(connection.channel)) {
			qCDebug(bssh_media_socket_log).noquote() << tr("media connection ended by the program");
			broken = true;
		}
		if (broken) {
			if (ssh_channel_is_open(connection.channel)) ssh_channel_close(connection.channel);
			ssh_channel_free(connection.channel);
			m_connections.erase(m_connections.begin() + long(i));
			continue;
		}
		++i;
	}
}

void bssh_media_forward::clear() {
	for (auto &connection : m_connections) {
		if (ssh_channel_is_open(connection->channel)) ssh_channel_close(connection->channel);
		ssh_channel_free(connection->channel);
	}
	m_connections.clear();
}
