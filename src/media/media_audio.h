#ifndef BSSH_MEDIA_AUDIO_H
#define BSSH_MEDIA_AUDIO_H

#include <QByteArray>
#include <QObject>

#include <memory>

#include "media/media_mixer.h"

class snurra_output;

/*
 * A terminal's sound (the media APC, doc/terminal-standards.md): its
 * streams mixed by bssh_media_mixer and played through snurra's output,
 * opened with the first stream and closed when the terminal goes. Only
 * the media build has an output; elsewhere available() is false and the
 * terminal says it plays no sound.
 */
class bssh_media_audio : public QObject {
	Q_OBJECT

public:
	explicit bssh_media_audio(QObject *parent = nullptr);
	~bssh_media_audio() override;

	/* Whether this build can play sound at all. */
	static bool available();

	/*
	 * For the live tests, whose build has no output: the session then
	 * asks for the media channel as a media build would, and what
	 * arrives is mixed (mixer()) though nothing plays it.
	 */
	static void pretend_available(bool pretend);

	/* What the a=q answer says this terminal plays. */
	static QByteArray capabilities();

	bool open(int stream, int rate, int channels);
	void push(int stream, const QByteArray &pcm);
	void close(int stream);

	/* As bssh_media_mixer::wait_ms, on the output's clock now. */
	qint64 wait_ms(int stream, qint64 sample) const;

	bssh_media_mixer &mixer() { return m_mixer; }

private:
	bool start_output();

	bssh_media_mixer m_mixer;
	std::unique_ptr<snurra_output> m_output;
};

#endif /* BSSH_MEDIA_AUDIO_H */
