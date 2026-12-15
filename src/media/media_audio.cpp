#include "media/media_audio.h"

#include <QLoggingCategory>
#include <QStringList>

/* A terminal's sound: streams opened and refused, the output found or not. */
Q_LOGGING_CATEGORY(bssh_media_log, "bssh.media", QtInfoMsg)

/*
 * Per piece of sound, so trace: under its own root, off unless asked for
 * by name (QT_LOGGING_RULES=trace.bssh.media.debug=true), as the logging
 * rules have it -- bssh.* switched on does not reach it.
 */
Q_LOGGING_CATEGORY(bssh_media_trace, "trace.bssh.media", QtInfoMsg)

#include <chrono>

#if defined(BSSH_MEDIA) && __has_include("snurra/output.h")
#define BSSH_MEDIA_OUTPUT 1
#include "snurra/clock.h"
#include "snurra/output.h"
#endif

namespace {

int64_t now_us() {
#ifdef BSSH_MEDIA_OUTPUT
	return snurra_clock_us();
#else
	return std::chrono::duration_cast<std::chrono::microseconds>(
	               std::chrono::steady_clock::now().time_since_epoch())
	        .count();
#endif
}

} /* namespace */

#ifndef BSSH_MEDIA_OUTPUT
/* No output to own: the type is complete enough for the unique_ptr. */
class snurra_output {
public:
	virtual ~snurra_output() = default;
};
#endif

bssh_media_audio::bssh_media_audio(QObject *parent) : QObject(parent) {
}

bssh_media_audio::~bssh_media_audio() {
#ifdef BSSH_MEDIA_OUTPUT
	/* Stopped before the mixer it renders from goes. */
	if (m_output) m_output->stop();
#endif
}

namespace {
bool pretending = false;
}

void bssh_media_audio::pretend_available(bool pretend) {
	pretending = pretend;
}

bool bssh_media_audio::available() {
#ifdef BSSH_MEDIA_OUTPUT
	return true;
#else
	return pretending;
#endif
}

QByteArray bssh_media_audio::capabilities() {
	if (!available()) return QByteArrayLiteral("v=1");
	return QByteArrayLiteral("v=1,pcm=s16le,rates=")
	       + QByteArray::number(bssh_media_mixer::MIN_RATE) + '-'
	       + QByteArray::number(bssh_media_mixer::MAX_RATE) + QByteArrayLiteral(",ch=1:2");
}

bool bssh_media_audio::start_output() {
#ifdef BSSH_MEDIA_OUTPUT
	if (m_output) return true;
	/*
	 * As snurra's own engine chooses: $SNURRA_OUTPUT, else ALSA's default
	 * (AAudio, then Qt's, on Android). No output, no sound, and the
	 * pictures waiting for it are shown at once (wait_ms says -1).
	 */
	const QByteArray wanted = qgetenv("SNURRA_OUTPUT");
#ifdef Q_OS_ANDROID
	const QStringList specs = wanted.isEmpty() ? QStringList{QStringLiteral("aaudio"), QStringLiteral("qt")}
	                                           : QStringList{QString::fromLocal8Bit(wanted)};
#else
	const QStringList specs{wanted.isEmpty() ? QStringLiteral("alsa:default") : QString::fromLocal8Bit(wanted)};
#endif
	for (const QString &spec : specs) {
		m_output = snurra_open_output(spec);
		if (m_output) break;
		qCInfo(bssh_media_log).noquote() << tr("no sound output from %1").arg(spec);
	}
	if (!m_output) {
		qCWarning(bssh_media_log).noquote()
		        << tr("a program's sound is not played: no output opened (tried %1)").arg(specs.join(QStringLiteral(", ")));
		return false;
	}
	bssh_media_mixer *mixer = &m_mixer;
	const int rate = m_output->rate();
	if (!m_output->start([mixer, rate](float *out, int frames, int64_t present_us) {
		    mixer->render(out, frames, rate, present_us);
	    })) {
		qCWarning(bssh_media_log).noquote()
		        << tr("a program's sound is not played: %1 would not start").arg(m_output->name());
		m_output.reset();
		return false;
	}
	qCDebug(bssh_media_log).noquote() << tr("sound plays through %1 at %2 Hz").arg(m_output->name()).arg(rate);
	return true;
#else
	return false;
#endif
}

bool bssh_media_audio::open(int stream, int rate, int channels) {
	if (!available()) return false;
	if (!m_mixer.open(stream, rate, channels)) {
		qCInfo(bssh_media_log).noquote()
		        << tr("sound stream %1 refused: %2 Hz, %3 channels (plays %4 to %5 Hz, 1 or 2)")
		                   .arg(stream).arg(rate).arg(channels)
		                   .arg(bssh_media_mixer::MIN_RATE).arg(bssh_media_mixer::MAX_RATE);
		return false;
	}
	return start_output() || pretending;
}

void bssh_media_audio::push(int stream, const QByteArray &pcm) {
	/* Per piece, so trace: a sender ahead of the bound drops many. */
	if (!m_mixer.push(stream, pcm)) {
		qCDebug(bssh_media_trace).noquote()
		        << tr("sound for stream %1 dropped: %2 bytes, the stream unknown or %3 s ahead already")
		                   .arg(stream).arg(pcm.size()).arg(bssh_media_mixer::MAX_AHEAD_SECONDS);
	}
}

void bssh_media_audio::close(int stream) {
	m_mixer.close(stream);
}

qint64 bssh_media_audio::wait_ms(int stream, qint64 sample) const {
	return m_mixer.wait_ms(stream, sample, now_us());
}
