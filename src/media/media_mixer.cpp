#include "media/media_mixer.h"

#include <QMutexLocker>

#include <algorithm>
#include <cmath>
#include <cstring>

bool bssh_media_mixer::open(int stream, int rate, int channels) {
	if (rate < MIN_RATE || rate > MAX_RATE) return false;
	if (channels != 1 && channels != 2) return false;

	QMutexLocker lock(&m_mutex);
	stream_t fresh;
	fresh.rate = rate;
	fresh.channels = channels;
	m_streams.insert(stream, fresh);
	return true;
}

/*
 * Closing lets what is already queued play out, as the proposal says; the
 * stream goes once render() has emptied it.
 */
void bssh_media_mixer::close(int stream) {
	QMutexLocker lock(&m_mutex);
	auto found = m_streams.find(stream);
	if (found == m_streams.end()) return;
	if (found->samples.isEmpty()) {
		m_streams.erase(found);
	} else {
		found->closing = true;
	}
}

void bssh_media_mixer::clear() {
	QMutexLocker lock(&m_mutex);
	m_streams.clear();
}

bool bssh_media_mixer::is_open(int stream) const {
	QMutexLocker lock(&m_mutex);
	const auto found = m_streams.constFind(stream);
	return found != m_streams.constEnd() && !found->closing;
}

bool bssh_media_mixer::push(int stream, const QByteArray &pcm) {
	QMutexLocker lock(&m_mutex);
	auto found = m_streams.find(stream);
	if (found == m_streams.end() || found->closing) return false;

	const int frame_bytes = 2 * found->channels;
	const int frames = int(pcm.size() / frame_bytes);
	const int64_t waiting = found->samples.size() / found->channels - int64_t(found->position);
	if (waiting + frames > int64_t(found->rate) * MAX_AHEAD_SECONDS) return false;

	const int old = found->samples.size();
	found->samples.resize(old + frames * found->channels);
	const unsigned char *bytes = reinterpret_cast<const unsigned char *>(pcm.constData());
	for (int i = 0; i < frames * found->channels; ++i) {
		/* Little-endian on the wire, whatever this machine is. */
		found->samples[old + i] = int16_t(uint16_t(bytes[2 * i]) | (uint16_t(bytes[2 * i + 1]) << 8));
	}
	return true;
}

void bssh_media_mixer::render(float *out, int frames, int rate, int64_t present_us) {
	std::fill(out, out + 2 * frames, 0.0f);
	if (rate <= 0 || frames <= 0) return;

	QMutexLocker lock(&m_mutex);
	for (auto it = m_streams.begin(); it != m_streams.end();) {
		stream_t &s = *it;
		s.block_consumed = s.consumed;
		s.block_present_us = present_us;

		const int have = s.samples.size() / s.channels;
		const double step = double(s.rate) / double(rate);
		for (int f = 0; f < frames; ++f) {
			const int index = int(s.position);
			/* Run dry: silence, and the clock waits with it. */
			if (index >= have) break;
			const double frac = s.position - index;
			const int next = std::min(index + 1, have - 1);
			for (int c = 0; c < 2; ++c) {
				const int channel = s.channels == 1 ? 0 : c;
				const float a = s.samples[index * s.channels + channel];
				const float b = s.samples[next * s.channels + channel];
				out[2 * f + c] += float((a + (b - a) * frac) / 32768.0);
			}
			s.position += step;
		}

		/* What has been played goes; the fraction stays. */
		const int used = std::min(int(s.position), have);
		if (used > 0) {
			s.samples.remove(0, used * s.channels);
			s.position -= used;
			s.consumed += used;
		}

		if (s.closing && s.samples.isEmpty()) {
			it = m_streams.erase(it);
		} else {
			++it;
		}
	}

	for (int i = 0; i < 2 * frames; ++i) out[i] = std::clamp(out[i], -1.0f, 1.0f);
}

int64_t bssh_media_mixer::heard(int stream, int64_t now_us) const {
	QMutexLocker lock(&m_mutex);
	const auto found = m_streams.constFind(stream);
	if (found == m_streams.constEnd()) return -1;
	if (found->block_present_us < 0) return 0;

	/*
	 * The last block began to be heard at block_present_us, with
	 * block_consumed frames already behind it; between that and the
	 * frames it took, the ear is wherever the time says.
	 */
	const int64_t since = std::max<int64_t>(0, now_us - found->block_present_us);
	const int64_t played = found->block_consumed + since * found->rate / 1000000;
	return std::min(played, found->consumed);
}

int64_t bssh_media_mixer::wait_ms(int stream, int64_t sample, int64_t now_us) const {
	const int64_t at = heard(stream, now_us);
	if (at < 0) return -1;
	if (at >= sample) return 0;

	QMutexLocker lock(&m_mutex);
	const auto found = m_streams.constFind(stream);
	if (found == m_streams.constEnd()) return -1;
	const int64_t reachable = found->consumed + found->samples.size() / found->channels;
	if (reachable < sample) return -1;
	return (sample - at) * 1000 / found->rate;
}

int64_t bssh_media_mixer::queued(int stream) const {
	QMutexLocker lock(&m_mutex);
	const auto found = m_streams.constFind(stream);
	if (found == m_streams.constEnd()) return -1;
	return found->samples.size() / found->channels - int64_t(found->position);
}
