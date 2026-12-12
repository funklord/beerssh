#include "ssh/agent_forward.h"

#include "ssh/key_material.h"

#include <QSocketNotifier>
#include <QtEndian>

#ifndef _WIN32
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#endif

struct bssh_agent_forward::link_t {
	ssh_channel channel = nullptr;
	/* -1 for one answered here, with the host's own keys. */
	int fd = -1;
	QSocketNotifier *notifier = nullptr;
	QByteArray to_agent;
	QByteArray to_server;
	bool agent_ended = false;
};

/*
 * The agent protocol (draft-miller-ssh-agent): each message a length, a
 * type and its fields; a string is a length and its bytes.
 */
namespace {

const char AGENT_FAILURE = 5;
const char AGENT_REQUEST_IDENTITIES = 11;
const char AGENT_IDENTITIES_ANSWER = 12;
const char AGENT_SIGN_REQUEST = 13;
const char AGENT_SIGN_RESPONSE = 14;

/* OpenSSH's agent takes no message larger; nor is one needed. */
const quint32 BSSH_AGENT_MESSAGE_LIMIT = 256 * 1024;

void put_u32(QByteArray &out, quint32 value) {
	char bytes[4];
	qToBigEndian(value, bytes);
	out.append(bytes, 4);
}

void put_string(QByteArray &out, const QByteArray &text) {
	put_u32(out, quint32(text.size()));
	out.append(text);
}

bool take_u32(const QByteArray &in, qsizetype &at, quint32 *value) {
	if (in.size() - at < 4) return false;
	*value = qFromBigEndian<quint32>(in.constData() + at);
	at += 4;
	return true;
}

bool take_string(const QByteArray &in, qsizetype &at, QByteArray *text) {
	quint32 length = 0;
	if (!take_u32(in, at, &length) || quint64(in.size() - at) < length) return false;
	*text = in.mid(at, qsizetype(length));
	at += qsizetype(length);
	return true;
}

struct key_free_t {
	void operator()(ssh_key key) const { ssh_key_free(key); }
};
using owned_key_t = std::unique_ptr<ssh_key_struct, key_free_t>;

QByteArray from_string(ssh_string text) {
	if (!text) return QByteArray();
	const QByteArray bytes(static_cast<const char *>(ssh_string_data(text)), qsizetype(ssh_string_len(text)));
	ssh_string_free(text);
	return bytes;
}

/* By way of base64: the blob itself is not libssh's to give. */
QByteArray blob_of(ssh_key key) {
	char *text = nullptr;
	if (ssh_pki_export_pubkey_base64(key, &text) != SSH_OK || !text) return QByteArray();
	const QByteArray blob = QByteArray::fromBase64(QByteArray(text));
	ssh_string_free_char(text);
	return blob;
}

owned_key_t private_key_of(const QByteArray &text) {
	QByteArray key, certificate;
	bssh_split_certificate(text, &key, &certificate);
	ssh_key read = nullptr;
	if (ssh_pki_import_privkey_base64(key.constData(), nullptr, nullptr, nullptr, &read) != SSH_OK) return owned_key_t();
	return owned_key_t(read);
}

/* What the agent offers: of each key its certificate first, then the key,
 * as ssh-add puts a key and its certificate in; with which key signs. */
struct identity_t {
	QByteArray blob;
	qsizetype key = 0;
};

QList<identity_t> identities_of(const QList<QByteArray> &keys) {
	QList<identity_t> identities;
	for (qsizetype i = 0; i < keys.size(); ++i) {
		const owned_key_t key = private_key_of(keys.at(i));
		if (!key) continue;
		QByteArray plain, certificate;
		bssh_split_certificate(keys.at(i), &plain, &certificate);
		if (!certificate.isEmpty()) {
			const QList<QByteArray> words = certificate.split(' ');
			ssh_key read = nullptr;
			if (ssh_pki_import_cert_base64(words.value(1).constData(),
			                               ssh_key_type_from_name(words.first().constData()), &read) == SSH_OK) {
				const owned_key_t cert(read);
				const QByteArray blob = blob_of(cert.get());
				if (!blob.isEmpty()) identities.append({ blob, i });
			}
		}
		const QByteArray blob = blob_of(key.get());
		if (!blob.isEmpty()) identities.append({ blob, i });
	}
	return identities;
}

} // namespace

QByteArray bssh_agent_forward::answer(const QList<QByteArray> &keys, const QByteArray &request) {
	const QByteArray failure(1, AGENT_FAILURE);
	if (request.isEmpty()) return failure;
	qsizetype at = 1;

	if (request.at(0) == AGENT_REQUEST_IDENTITIES) {
		const QList<identity_t> identities = identities_of(keys);
		QByteArray reply(1, AGENT_IDENTITIES_ANSWER);
		put_u32(reply, quint32(identities.size()));
		for (const identity_t &each : identities) {
			put_string(reply, each.blob);
			put_string(reply, QByteArrayLiteral("BeerSSH"));
		}
		return reply;
	}

	if (request.at(0) == AGENT_SIGN_REQUEST) {
		QByteArray blob, data;
		quint32 flags = 0;
		if (!take_string(request, at, &blob) || !take_string(request, at, &data) || !take_u32(request, at, &flags))
			return failure;
		for (const identity_t &each : identities_of(keys)) {
			if (each.blob != blob) continue;
			const owned_key_t key = private_key_of(keys.at(each.key));
			const QByteArray signature = from_string(ssh_pki_sign_for_agent(
			        key.get(), reinterpret_cast<const unsigned char *>(data.constData()), size_t(data.size()), flags));
			if (signature.isEmpty()) return failure;
			QByteArray reply(1, AGENT_SIGN_RESPONSE);
			put_string(reply, signature);
			return reply;
		}
		return failure;
	}

	/* Adding, removing, locking, and the extensions: an agent of the
	 * host's own keys is changed by the host, not over the connection. */
	return failure;
}

bool bssh_agent_forward::serve(link_t &link) {
	while (link.to_agent.size() >= 4) {
		const quint32 length = qFromBigEndian<quint32>(link.to_agent.constData());
		if (length == 0 || length > BSSH_AGENT_MESSAGE_LIMIT) return false;
		if (quint64(link.to_agent.size()) < 4 + quint64(length)) break;
		const QByteArray reply = answer(m_keys, link.to_agent.mid(4, qsizetype(length)));
		link.to_agent.remove(0, 4 + qsizetype(length));
		put_u32(link.to_server, quint32(reply.size()));
		link.to_server.append(reply);
	}
	return true;
}

bssh_agent_forward::bssh_agent_forward(QObject *parent) : QObject(parent) {}

bssh_agent_forward::~bssh_agent_forward() {
	clear();
}

QString bssh_agent_forward::local_agent() {
#ifdef _WIN32
	return QString();
#else
	return qEnvironmentVariable("SSH_AUTH_SOCK");
#endif
}

ssh_channel bssh_agent_forward::open(ssh_session session) {
	if (!m_allowed) return nullptr;
	if (!m_keys.isEmpty()) {
		ssh_channel channel = ssh_channel_new(session);
		if (!channel) return nullptr;
		auto link = std::make_unique<link_t>();
		link->channel = channel;
		m_links.push_back(std::move(link));
		return channel;
	}
#ifdef _WIN32
	return nullptr;
#else
	const QByteArray path = local_agent().toLocal8Bit();
	sockaddr_un address;
	std::memset(&address, 0, sizeof(address));
	if (path.isEmpty() || size_t(path.size()) >= sizeof(address.sun_path)) return nullptr;
	address.sun_family = AF_UNIX;
	std::memcpy(address.sun_path, path.constData(), size_t(path.size()));

	/* FD_CLOEXEC afterwards: macOS has no SOCK_CLOEXEC. */
	const int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
	if (fd < 0) return nullptr;
	::fcntl(fd, F_SETFD, FD_CLOEXEC);
	/* Connected while blocking: a local socket answers at once or not at all. */
	if (::connect(fd, reinterpret_cast<const sockaddr *>(&address), sizeof(address)) != 0) {
		::close(fd);
		return nullptr;
	}
	::fcntl(fd, F_SETFL, ::fcntl(fd, F_GETFL) | O_NONBLOCK);

	ssh_channel channel = ssh_channel_new(session);
	if (!channel) {
		::close(fd);
		return nullptr;
	}
	auto link = std::make_unique<link_t>();
	link->channel = channel;
	link->fd = fd;
	link->notifier = new QSocketNotifier(fd, QSocketNotifier::Read, this);
	connect(link->notifier, &QSocketNotifier::activated, this, &bssh_agent_forward::readable);
	m_links.push_back(std::move(link));
	return channel;
#endif
}

void bssh_agent_forward::pump() {
	char buffer[4096];
	/* By index, and the length read again each time: reading a channel can
	 * handle a packet that opens another. */
	for (size_t i = 0; i < m_links.size();) {
		link_t &link = *m_links[i];
		const bool served = link.fd < 0;
		bool broken = false;

#ifndef _WIN32
		/* The agent's side: what it answered, and whether it hung up. */
		while (!served && !link.agent_ended) {
			const ssize_t n = ::read(link.fd, buffer, sizeof(buffer));
			if (n > 0) {
				link.to_server.append(buffer, int(n));
				continue;
			}
			if (n == 0) link.agent_ended = true;
			else if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) broken = true;
			break;
		}
#endif

		/* The server's side: what it asked, answered here where it is ours. */
		while (!broken) {
			const int n = ssh_channel_read_nonblocking(link.channel, buffer, sizeof(buffer), 0);
			if (n == SSH_ERROR) broken = true;
			if (n <= 0) break;
			link.to_agent.append(buffer, n);
		}
		if (!broken && served && !serve(link)) broken = true;

		while (!broken && !link.to_server.isEmpty()) {
			const int n = ssh_channel_write(link.channel, link.to_server.constData(),
			                                uint32_t(link.to_server.size()));
			if (n == SSH_ERROR) broken = true;
			else if (n == 0) break;
			else link.to_server.remove(0, n);
		}

#ifndef _WIN32
		while (!broken && !served && !link.to_agent.isEmpty()) {
			const ssize_t n = ::write(link.fd, link.to_agent.constData(), size_t(link.to_agent.size()));
			if (n > 0) link.to_agent.remove(0, int(n));
			else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) break;
			else broken = true;
		}
#endif

		const bool server_ended = ssh_channel_is_eof(link.channel) || !ssh_channel_is_open(link.channel);
		if (!broken && link.agent_ended && link.to_server.isEmpty()) {
			ssh_channel_send_eof(link.channel);
			broken = true;
		}
		/* One served here has nothing more to say once the server is done:
		 * a part of a request left is a request that will not come. */
		if (broken || (server_ended && (served || link.to_agent.isEmpty()))) {
			close_link(i, true);
			continue;
		}
		++i;
	}
}

void bssh_agent_forward::close_link(size_t index, bool tell_server) {
	link_t &link = *m_links[index];
	delete link.notifier;
#ifndef _WIN32
	if (link.fd >= 0) ::close(link.fd);
#endif
	if (tell_server && ssh_channel_is_open(link.channel)) ssh_channel_close(link.channel);
	ssh_channel_free(link.channel);
	m_links.erase(m_links.begin() + std::ptrdiff_t(index));
}

/* Freed only: the session is going, and may have no connection to say it
 * over. */
void bssh_agent_forward::clear() {
	while (!m_links.empty()) close_link(m_links.size() - 1, false);
}
