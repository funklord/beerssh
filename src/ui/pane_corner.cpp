#include "ui/pane_corner.h"

#include <QContextMenuEvent>
#include <QCursor>

#include <QApplication>
#include <QEnterEvent>
#include <QGraphicsOpacityEffect>
#include <QMouseEvent>
#include <QPainter>
#include <QTimer>
#include <QToolButton>

#include <initializer_list>

#include "platform/platform.h"
#include "ui/input_selector.h"
#include "ui/long_press.h"
#include "ui/touch_metrics.h"

namespace {

const int PAD = 2;

/*
 * How much of the corner shows while nothing points at it: enough to see
 * that it is there and which mode is lit, little enough that the text
 * under it reads through.
 */
const qreal IDLE_OPACITY = 0.3;

/*
 * The grip. It starts nothing on a press: the drag begins once the pointer
 * has moved as far as the platform says a drag must, so a click on it is
 * not a gesture -- the same rule the view's Alt+drag keeps (sec 8.4).
 */
class corner_grip : public QWidget {
public:
	explicit corner_grip(bssh_pane_corner *corner) : QWidget(corner), m_corner(corner) {
		setObjectName(QStringLiteral("pane_grip"));
		setAccessibleName(QStringLiteral("Drag to move this pane"));
		setToolTip(QStringLiteral("Drag to move this pane\nRight-click to click through to the text under it"));
		setCursor(Qt::OpenHandCursor);
	}

protected:
	void paintEvent(QPaintEvent *) override {
		QPainter painter(this);
		painter.setRenderHint(QPainter::Antialiasing);
		QColor ink = palette().color(QPalette::WindowText);
		ink.setAlphaF(0.55);
		QPen pen(ink);
		pen.setWidthF(qMax(1.0, height() / 12.0));
		pen.setCapStyle(Qt::RoundCap);
		painter.setPen(pen);
		const int side = qMin(width(), height());
		const qreal left = (width() - side) / 2.0;
		for (int i = 0; i < 3; ++i) {
			const qreal y = height() * (0.32 + i * 0.18);
			painter.drawLine(QPointF(left + side * 0.24, y), QPointF(left + side * 0.76, y));
		}
	}

	void mousePressEvent(QMouseEvent *event) override {
		if (event->button() == Qt::RightButton) {
			emit m_corner->grip_right_clicked();
			event->accept();
			return;
		}
		if (event->button() != Qt::LeftButton) return;
		m_from = event->position().toPoint();
		m_armed = true;
		event->accept();
	}

	void mouseMoveEvent(QMouseEvent *event) override {
		if (!m_armed) return;
		/* On touch the grip is the handle a hold puts aside, never a
		 * drag: there a drag hands the window to the system (sec 8.4). */
		const bssh_platform *platform = bssh_platform::instance();
		if (platform && platform->is_touch_primary()) return;
		if ((event->position().toPoint() - m_from).manhattanLength()
		    < QApplication::startDragDistance())
			return;
		m_armed = false;
		emit m_corner->drag_requested();
		event->accept();
	}

	void mouseReleaseEvent(QMouseEvent *event) override {
		m_armed = false;
		event->accept();
	}

	/* The right button is the grip's own: not the terminal's menu as well. */
	void contextMenuEvent(QContextMenuEvent *event) override { event->accept(); }

private:
	bssh_pane_corner *m_corner;
	QPoint m_from;
	bool m_armed = false;
};

} /* namespace */

bssh_pane_corner::bssh_pane_corner(QWidget *parent, bool with_drum)
    : QWidget(parent),
      m_grip(new corner_grip(this)),
      m_selector(with_drum ? new bssh_input_selector(this) : nullptr),
      m_multiplexer(new QToolButton(this)),
      m_tabs(new QToolButton(this)),
      m_menu(new QToolButton(this)),
      m_maximise(new QToolButton(this)),
      m_opacity(new QGraphicsOpacityEffect(this)) {
	setObjectName(QStringLiteral("pane_corner"));
	m_opacity->setOpacity(1.0);
	setGraphicsEffect(m_opacity);

	m_multiplexer->setObjectName(QStringLiteral("multiplexer_handle"));
	m_multiplexer->setToolTip(QStringLiteral("tmux and screen sessions running here"));
	m_multiplexer->setAutoRaise(true);
	m_multiplexer->setFocusPolicy(Qt::NoFocus);
	m_multiplexer->hide();
	connect(m_multiplexer, &QToolButton::clicked, this, &bssh_pane_corner::multiplexer_clicked);

	/*
	 * The two bars' stand-ins, each there only while its bar is hidden.
	 * The menu's is a vertical ellipsis, not three lines: the grip above
	 * is already drawn as three lines, and two of them stacked would be
	 * one control twice.
	 */
	m_tabs->setObjectName(QStringLiteral("corner_tabs"));
	m_tabs->setToolTip(QStringLiteral("This pane's tabs"));
	m_menu->setObjectName(QStringLiteral("corner_menu"));
	m_menu->setText(QString::fromUtf8("\u22ee"));
	m_menu->setToolTip(QStringLiteral("Menus"));
	m_menu->setAccessibleName(QStringLiteral("Menus"));
	m_maximise->setObjectName(QStringLiteral("corner_maximise"));
	for (QToolButton *button : { m_tabs, m_menu, m_maximise }) {
		button->setAutoRaise(true);
		button->setFocusPolicy(Qt::NoFocus);
		button->hide();
	}

	/*
	 * On touch each is a thumb's target, held to sec 6.2's 48dp as the
	 * drum's rows above them are: at their own height they were 24dp,
	 * which the sweep never saw, the corner being built inside a window
	 * rather than opened as a surface of its own.
	 */
	const bssh_platform *platform = bssh_platform::instance();
	if (platform && platform->is_touch_primary()) {
		for (QToolButton *button : { m_multiplexer, m_tabs, m_menu, m_maximise })
			button->setMinimumHeight(BSSH_TOUCH_TARGET_DP);

		/*
		 * Held and lifted, any part of it: put aside, so the text under
		 * it can be tapped -- the desktop's right click on the grip, which
		 * touch has neither of (the holder, 2026-12-12: on a phone "it
		 * cannot be hidden ... if I want to click in that spot"). The
		 * hold consumes the release, so the button under the finger is
		 * not pressed as well; it is let up without a click.
		 */
		/*
		 * And the grip is shown on touch now as the handle for it -- the
		 * holder, 2026-12-14: "we need to find a way to hide it on
		 * touchscreen too as we don't have right click. maybe hold on the
		 * handle." The hold anywhere worked, and nothing said it was there.
		 */
		m_grip->setAccessibleName(QStringLiteral("Hold to put this aside"));
		m_grip->setToolTip(QStringLiteral("Hold to put this aside, so the text under it can be tapped"));
		for (QWidget *part : std::initializer_list<QWidget *>{ m_grip, m_selector, m_multiplexer, m_tabs, m_menu, m_maximise }) {
			if (!part) continue;
			bssh_long_press *hold = new bssh_long_press(part, this);
			hold->set_enabled(true);
			connect(hold, &bssh_long_press::triggered, this, [this] {
				for (QToolButton *button : { m_multiplexer, m_tabs, m_menu, m_maximise })
					button->setDown(false);
				emit aside_requested();
			});
		}
	}
	connect(m_tabs, &QToolButton::clicked, this, [this] {
		emit tabs_clicked(m_tabs->mapToGlobal(QPoint(0, m_tabs->height())));
	});
	connect(m_menu, &QToolButton::clicked, this, [this] {
		emit menu_clicked(m_menu->mapToGlobal(QPoint(0, m_menu->height())));
	});
	connect(m_maximise, &QToolButton::clicked, this, &bssh_pane_corner::maximise_clicked);

	m_grip->hide();
	relayout();
}

void bssh_pane_corner::set_tabs_text(const QString &text) {
	m_tabs->setText(text);
	m_tabs->setVisible(!text.isEmpty());
	relayout();
}

void bssh_pane_corner::set_menu_shown(bool shown) {
	if (shown == !m_menu->isHidden()) return;
	m_menu->setVisible(shown);
	relayout();
}

/*
 * A square for one pane filling the window, and the square halved for
 * the panes coming back: drawn as text like the menu's ellipsis, from
 * Geometric Shapes, which every platform's fallback fonts carry.
 */
void bssh_pane_corner::set_maximise(maximise_t state) {
	if (state == m_maximise_state) return;
	m_maximise_state = state;
	const bool on = state == MAXIMISE_ON;
	const QString name = on ? QStringLiteral("Show every pane") : QStringLiteral("Maximise this pane");
	m_maximise->setText(on ? QString::fromUtf8("\u25eb") : QString::fromUtf8("\u25a1"));
	m_maximise->setToolTip(name);
	m_maximise->setAccessibleName(name);
	m_maximise->setVisible(state != MAXIMISE_NONE);
	relayout();
}

void bssh_pane_corner::set_grip_shown(bool shown) {
	if (shown == !m_grip->isHidden()) return;
	m_grip->setVisible(shown);
	relayout();
}

bool bssh_pane_corner::grip_shown() const {
	return !m_grip->isHidden();
}

void bssh_pane_corner::set_selector_shown(bool shown) {
	if (!m_selector || shown == !m_selector->isHidden()) return;
	m_selector->setVisible(shown);
	relayout();
}

void bssh_pane_corner::set_drum_rows(int rows) {
	if (!m_selector || rows == m_selector->rows()) return;
	m_selector->set_rows(rows);
	relayout();
}

void bssh_pane_corner::set_grip_side(int side) {
	if (side == m_grip_side) return;
	m_grip_side = side;
	relayout();
}

QRect bssh_pane_corner::grip_rect() const {
	return m_grip->isHidden() ? QRect() : m_grip->geometry();
}

void bssh_pane_corner::set_multiplexer_text(const QString &text) {
	m_multiplexer->setText(text);
	m_multiplexer->setVisible(!text.isEmpty());
	relayout();
}

void bssh_pane_corner::set_faint_when_idle(bool faint) {
	if (faint == m_faint_when_idle) return;
	m_faint_when_idle = faint;
	sync_opacity();
}

bool bssh_pane_corner::is_faint() const {
	return m_opacity->opacity() < 1.0;
}

void bssh_pane_corner::sync_opacity() {
	m_opacity->setOpacity(m_faint_when_idle && !m_hovered ? IDLE_OPACITY : 1.0);
}

void bssh_pane_corner::enterEvent(QEnterEvent *event) {
	set_hovered(true);
	QWidget::enterEvent(event);
}

void bssh_pane_corner::leaveEvent(QEvent *event) {
	set_hovered(false);
	QWidget::leaveEvent(event);
}

void bssh_pane_corner::set_hovered(bool hovered) {
	m_hovered = hovered;
	sync_opacity();
	if (!hovered) {
		if (m_hover_check) m_hover_check->stop();
		return;
	}
	/* Four times a second, only while pointed at: the pointer off it is
	 * the corner faint again, whatever Qt did or did not send. */
	if (!m_hover_check) {
		m_hover_check = new QTimer(this);
		m_hover_check->setInterval(250);
		connect(m_hover_check, &QTimer::timeout, this, [this] {
			if (!isVisible() || !rect().contains(mapFromGlobal(QCursor::pos()))) set_hovered(false);
		});
	}
	m_hover_check->start();
}

/*
 * Shown and hidden, the pointer asked where it is rather than the last
 * enter or leave believed. The corner shows on the focused pane only, so
 * with focus following the mouse it is hidden and shown all the time,
 * and one hidden under the pointer got no leave: that pane's corner came
 * back solid every time after, the next pane's faint -- "as if they
 * remember some state" (the holder, 2026-11-13).
 */
void bssh_pane_corner::showEvent(QShowEvent *event) {
	set_hovered(rect().contains(mapFromGlobal(QCursor::pos())));
	QWidget::showEvent(event);
}

void bssh_pane_corner::hideEvent(QHideEvent *event) {
	set_hovered(false);
	QWidget::hideEvent(event);
}

QSize bssh_pane_corner::sizeHint() const {
	const bool drum = m_selector && !m_selector->isHidden();
	int wide = drum ? m_selector->sizeHint().width() : 0;
	int high = drum ? m_selector->sizeHint().height() : 0;
	if (!m_grip->isHidden()) {
		wide = qMax(wide, m_grip_side);
		high += m_grip_side;
	}
	for (const QToolButton *button : { m_multiplexer, m_tabs, m_menu, m_maximise }) {
		if (button->isHidden()) continue;
		wide = qMax(wide, button->sizeHint().width());
		high += qMax(button->sizeHint().height(), button->minimumHeight());
	}
	return QSize(wide + 2 * PAD, high + 2 * PAD);
}

void bssh_pane_corner::relayout() {
	const QSize size = sizeHint();
	const int inner = size.width() - 2 * PAD;
	int y = PAD;
	if (!m_grip->isHidden()) {
		m_grip->setGeometry(PAD, y, inner, m_grip_side);
		y += m_grip_side;
	}
	/* The menus first, under the grip: the top of the corner is where
	 * the menu bar they stand in for would be (the holder's placement). */
	/* Then the maximise, which like the menus is about the pane rather
	 * than about what is typed into it. */
	for (QToolButton *button : { m_menu, m_maximise }) {
		if (button->isHidden()) continue;
		const int high = qMax(button->sizeHint().height(), button->minimumHeight());
		button->setGeometry(PAD, y, inner, high);
		y += high;
	}
	if (m_selector && !m_selector->isHidden()) {
		const int drum = m_selector->sizeHint().height();
		m_selector->setGeometry(PAD, y, inner, drum);
		y += drum;
	}
	/* Under the drum: the tmux picker, then the tab bar's stand-in. */
	for (QToolButton *button : { m_multiplexer, m_tabs }) {
		if (button->isHidden()) continue;
		const int high = qMax(button->sizeHint().height(), button->minimumHeight());
		button->setGeometry(PAD, y, inner, high);
		y += high;
	}
	updateGeometry();
	if (size != this->size()) resize(size);
}

void bssh_pane_corner::resizeEvent(QResizeEvent *event) {
	QWidget::resizeEvent(event);
	update();
}

void bssh_pane_corner::paintEvent(QPaintEvent *) {
	/*
	 * Opaque enough to read over any text, the window's own colour so it
	 * reads as a control rather than as part of the terminal's output.
	 */
	QPainter painter(this);
	painter.setRenderHint(QPainter::Antialiasing);
	QColor fill = palette().color(QPalette::Window);
	fill.setAlphaF(0.92);
	QColor edge = palette().color(QPalette::Mid);
	painter.setPen(edge);
	painter.setBrush(fill);
	painter.drawRoundedRect(QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5), 4, 4);
}
