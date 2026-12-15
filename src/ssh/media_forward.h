#ifndef BSSH_MEDIA_FORWARD_H
#define BSSH_MEDIA_FORWARD_H

#include <QByteArray>
#include <QList>
#include <QObject>

#include <memory>
#include <vector>

#include <libssh/libssh.h>

/*
 * The media APC's own channel (doc/terminal-standards.md, "Audio goes
 * outside the terminal stream where it can"): the server listens on a
 * loopback port for this connection, a program connects to it, and its
 * sound arrives on a channel of its own, shaped and buffered apart from
 * the screen. The a=q answer names the port and a one-time token; the
 * token is the first thing a connection sends, and one that does not is
 * closed, so another user on the server cannot play into this terminal.
 *
 * Frames: a 12-byte little-endian header -- u8 type, u8 stream,
 * u16 reserved, u32 length, u32 sample position -- then `length` bytes.
 * Types: 0 the token (hex), 1 open ("rate=R,ch=C[,fmt=s16le]"), 2 PCM,
 * 3 close.
 */
struct bssh_media_event_t {
	enum type_t { OPEN = 1, PCM = 2, CLOSE = 3 };
	type_t type = OPEN;
	int stream = 0;
	int rate = 0;
	int channels = 0;
	QByteArray pcm;
};

struct bssh_media_link_t {
	QByteArray buffer;
	bool trusted = false;
};

/* The most one frame may carry: a second of 192 kHz stereo is 768 kB. */
const int BSSH_MEDIA_MAX_FRAME = 1024 * 1024;

/*
 * Takes the whole frames in link.buffer, appending what they say to
 * `events`. False when the link must be closed: a first frame that is not
 * the token, a wrong token, a frame over the bound, an unknown type.
 */
bool bssh_media_take(bssh_media_link_t &link, const QByteArray &token,
                     QList<bssh_media_event_t> &events);

class bssh_media_forward : public QObject {
	Q_OBJECT

public:
	explicit bssh_media_forward(QObject *parent = nullptr);
	~bssh_media_forward() override;

	void set_token(const QByteArray &token) { m_token = token; }

	/* libssh's forwarded-tcpip callback: a channel for the connection. */
	ssh_channel open(ssh_session session);

	/* Reads every connection, emitting what arrived; closes the broken. */
	void pump();
	void clear();

signals:
	void opened(int stream, int rate, int channels);
	void pcm(int stream, const QByteArray &pcm);
	void closed(int stream);

private:
	struct connection_t {
		ssh_channel channel = nullptr;
		bssh_media_link_t link;
	};
	std::vector<std::unique_ptr<connection_t>> m_connections;
	QByteArray m_token;
};

#endif /* BSSH_MEDIA_FORWARD_H */
