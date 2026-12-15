#include "platform/platform.h"

#include <QApplication>
#include <QGuiApplication>
#include <QNetworkInformation>

/*
 * Only the parts of bssh_platform that are the same everywhere live here.
 * instance() is deliberately NOT one of them -- each platform file defines
 * it, returning its own concrete type, which is what keeps the selection a
 * build-time question rather than a runtime branch.
 */

bssh_platform::bssh_platform(QObject *parent) : QObject(parent) {
	if (QGuiApplication *app = qobject_cast<QGuiApplication *>(QCoreApplication::instance())) {
		connect(app, &QGuiApplication::applicationStateChanged, this,
		        [this](Qt::ApplicationState) { emit application_active_changed(); });
	}

	/*
	 * Captured now, before anything has applied a palette of its own;
	 * see startup_palette().
	 *
	 * Only when there IS a GUI application. QGuiApplication::palette()
	 * builds the platform theme on first call, which dereferences an
	 * event dispatcher a QCoreApplication does not have -- so this
	 * segfaults rather than returning a default. Anything console-shaped
	 * that reaches the platform layer, and every non-GUI test, hits it.
	 */
	if (qobject_cast<QGuiApplication *>(QCoreApplication::instance())) {
		m_startup_palette = QGuiApplication::palette();
	}

	/*
	 * Network changes, on every platform, from one place (sec 5.3).
	 *
	 * This used to be desktop-only, and the Android side had a comment
	 * promising ConnectivityManager callbacks and no code -- so the
	 * platform sec 5 exists FOR was the one that waited out the backoff
	 * and the TCP timeout on a Wi-Fi-to-mobile handover, while a laptop
	 * waking from suspend reconnected at once.
	 *
	 * No JNI and no second Java file were needed after all: Qt ships an
	 * Android backend for QNetworkInformation that is ConnectivityManager
	 * underneath, which is what sec 5.3 asked for by name. Having asked
	 * the same question twice and answered it once, it is now asked here
	 * rather than in either platform file.
	 *
	 * Best-effort: a system with no backend simply reconnects on the
	 * keepalive timeout instead, which is slower and not broken.
	 */
	if (QNetworkInformation::loadDefaultBackend()) {
		QNetworkInformation *info = QNetworkInformation::instance();
		if (info) {
			connect(info, &QNetworkInformation::reachabilityChanged,
			         this, [this](QNetworkInformation::Reachability) {
				emit network_changed();
			});
			/*
			 * Wi-Fi back on a phone with mobile data never changes
			 * reachability: it was online throughout. The Fold sat out
			 * its backoff against a LAN host with the LAN already back.
			 */
			connect(info, &QNetworkInformation::transportMediumChanged,
			         this, [this](QNetworkInformation::TransportMedium) {
				emit network_changed();
			});
		}
	}
}

bssh_platform::~bssh_platform() {
}

/*
 * -1 until something says otherwise, which is every run of the app.
 */
static int bssh_forced_touch = -1;

QString bssh_platform::session_status(int connected, int connecting, int waiting, int asking) {
	QStringList parts;

	/* The first count says what is being counted, the rest only how many. */
	const auto add = [&parts](int count, const QString &what) {
		if (!parts.isEmpty()) parts.append(QStringLiteral("%1 %2").arg(count).arg(what));
		else if (count == 1) parts.append(QStringLiteral("1 session ") + what);
		else parts.append(QStringLiteral("%1 sessions %2").arg(count).arg(what));
	};

	if (connected > 0 || connecting + waiting + asking == 0) add(connected, QStringLiteral("connected"));
	if (asking > 0) add(asking, QStringLiteral("waiting for you"));
	if (connecting > 0) add(connecting, QStringLiteral("connecting"));
	if (waiting > 0) add(waiting, QStringLiteral("waiting to reconnect"));
	return parts.join(QStringLiteral(", "));
}

bool bssh_platform::is_touch_primary() const {
	if (bssh_forced_touch >= 0) return bssh_forced_touch != 0;
	return platform_is_touch_primary();
}

void bssh_platform::force_touch_primary(int touch) {
	bssh_forced_touch = touch;
}

static QSize bssh_forced_screen;

QSize bssh_platform::screen_size() const {
	if (bssh_forced_screen.isValid()) return bssh_forced_screen;
	return platform_screen_size();
}

void bssh_platform::force_screen_size(const QSize &size_dp) {
	bssh_forced_screen = size_dp;
}

/* 0 until something says otherwise: no real scale is 0. */
static double bssh_forced_font_scale = 0.0;

double bssh_platform::system_font_scale() const {
	if (bssh_forced_font_scale > 0.0) return bssh_forced_font_scale;
	return platform_system_font_scale();
}

void bssh_platform::force_system_font_scale(double scale) {
	bssh_forced_font_scale = scale;
}

/* -1 until something says otherwise, as bssh_forced_touch is. */
static int bssh_forced_active = -1;

bool bssh_platform::is_application_active() const {
	if (bssh_forced_active >= 0) return bssh_forced_active != 0;
	return QGuiApplication::applicationState() == Qt::ApplicationActive;
}

void bssh_platform::force_application_active(int active) {
	bssh_forced_active = active;
	if (bssh_platform *platform = instance()) emit platform->application_active_changed();
}

/*
 * Null until something says otherwise. Null rather than empty, because
 * empty is a real answer here -- the desktop returns it to mean "say
 * nothing" -- and a sentinel that collides with a legitimate value is
 * not a sentinel.
 */
static QString bssh_forced_terminfo;

QString bssh_platform::terminfo_directory() const {
	if (!bssh_forced_terminfo.isNull()) return bssh_forced_terminfo;
	return platform_terminfo_directory();
}

void bssh_platform::force_terminfo_directory(const QString &directory) {
	bssh_forced_terminfo = directory;
}

/* -1 until something says otherwise, exactly as above. */
static int bssh_forced_biometric = -1;

bool bssh_platform::has_biometric() const {
	if (bssh_forced_biometric >= 0) return bssh_forced_biometric != 0;
	return platform_has_biometric();
}

void bssh_platform::notify(const QString &title, const QString &body) {
	emit notified(title, body);
	platform_notify(title, body);
}

static quint32 bssh_forced_notification_handle = 0;
static bssh_rich_notification_t bssh_forced_notification;
static QList<quint32> bssh_forced_closes;

void bssh_platform::force_rich_notifications(quint32 handle) {
	bssh_forced_notification_handle = handle;
	bssh_forced_notification = bssh_rich_notification_t();
	bssh_forced_closes.clear();
}

bssh_rich_notification_t bssh_platform::last_forced_notification() {
	return bssh_forced_notification;
}

QList<quint32> bssh_platform::forced_closes() {
	return bssh_forced_closes;
}

quint32 bssh_platform::notify_rich(const rich_notification_t &notification) {
	emit notified(notification.title, notification.body);
	if (bssh_forced_notification_handle != 0) {
		bssh_forced_notification = notification;
		return bssh_forced_notification_handle;
	}
	return platform_notify_rich(notification);
}

void bssh_platform::close_notification(quint32 handle) {
	if (handle == 0) return;
	if (bssh_forced_notification_handle != 0) {
		bssh_forced_closes.append(handle);
		return;
	}
	platform_close_notification(handle);
}

void bssh_platform::request_attention(QWidget *window) {
	if (!window) return;
	emit attention_requested(window);
	QApplication::alert(window);
}

void bssh_platform::set_sleep_inhibited(bool inhibit) {
	if (inhibit == m_sleep_inhibited) return;
	m_sleep_inhibited = inhibit;
	emit sleep_inhibition_changed(inhibit);
	platform_set_sleep_inhibited(inhibit);
}

void bssh_platform::force_biometric(int available) {
	bssh_forced_biometric = available;
}

static bool bssh_forced_biometric_answer = false;

void bssh_platform::force_biometric_answer(bool given) {
	bssh_forced_biometric_answer = given;
}

bool bssh_platform::forced_biometric_answer() {
	return bssh_forced_biometric_answer;
}

/* -1 until something says otherwise, exactly as above. */
static int bssh_forced_way_back = -1;

bool bssh_platform::has_way_back() const {
	if (bssh_forced_way_back >= 0) return bssh_forced_way_back != 0;
	return platform_has_way_back();
}

void bssh_platform::force_way_back(int available) {
	bssh_forced_way_back = available;
}
