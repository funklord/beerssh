#ifndef BSSH_MEDIA_MIXER_H
#define BSSH_MEDIA_MIXER_H

#include <QByteArray>
#include <QHash>
#include <QMutex>
#include <QVector>

#include <cstdint>

/*
 * The sound a program sends with the media APC (doc/terminal-standards.md,
 * "Proposed: video and audio"): streams of 16-bit PCM, each at its own
 * rate and channel count, mixed into the output's stereo float and
 * counted, so a picture can be shown when its stream has been HEARD up to
 * a sample. No device here: render() is called by whatever plays it --
 * snurra's output in the media build (bssh_media_audio), a test directly.
 *
 * Thread-safe: render() runs on the output's thread, the rest on the
 * terminal's.
 */
class bssh_media_mixer {
public:
	/* What a stream may be: rates and channels outside these are refused. */
	static const int MIN_RATE = 8000;
	static const int MAX_RATE = 192000;

	/*
	 * How far ahead of the ear a stream may be sent, in seconds of its
	 * own sound. Past it, push() takes nothing more: the sender is
	 * meant to pace itself, and a terminal holding minutes of somebody's
	 * audio would only be playing it late.
	 */
	static const int MAX_AHEAD_SECONDS = 2;

	bool open(int stream, int rate, int channels);
	void close(int stream);
	void clear();
	bool is_open(int stream) const;

	/*
	 * Appends interleaved signed 16-bit little-endian PCM. Returns false,
	 * and takes nothing, for an unknown stream or past MAX_AHEAD_SECONDS;
	 * a trailing partial frame is dropped.
	 */
	bool push(int stream, const QByteArray &pcm);

	/*
	 * Fills `out` with `frames` interleaved stereo floats at `rate`, to be
	 * heard at `present_us` (snurra_clock_us's clock). Streams resampled
	 * linearly and summed; silence where one has run dry.
	 */
	void render(float *out, int frames, int rate, int64_t present_us);

	/*
	 * Frames of `stream` heard by `now_us`; -1 for an unknown stream. 0
	 * until something has been rendered.
	 */
	int64_t heard(int stream, int64_t now_us) const;

	/*
	 * Milliseconds until `stream` has been heard up to `sample`: 0 if it
	 * already has, -1 if the stream is unknown or has nothing left to
	 * play that would reach it.
	 */
	int64_t wait_ms(int stream, int64_t sample, int64_t now_us) const;

	/* Frames of `stream` waiting to be played; -1 for an unknown one. */
	int64_t queued(int stream) const;

private:
	struct stream_t {
		int rate = 0;
		int channels = 0;
		QVector<int16_t> samples;     /* interleaved, not yet consumed */
		double position = 0;          /* in frames, into samples */
		int64_t consumed = 0;         /* frames consumed, ever */
		int64_t block_consumed = 0;   /* `consumed` when the last block began */
		int64_t block_present_us = -1;
		bool closing = false;
	};

	mutable QMutex m_mutex;
	QHash<int, stream_t> m_streams;
};

#endif /* BSSH_MEDIA_MIXER_H */
