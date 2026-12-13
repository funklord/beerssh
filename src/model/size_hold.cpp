#include "model/size_hold.h"

#include <QCoreApplication>
#include <QDebug>

bssh_size_hold *bssh_size_hold::instance() {
	static bssh_size_hold *hold = new bssh_size_hold(QCoreApplication::instance());
	return hold;
}

bssh_size_hold::bssh_size_hold(QObject *parent) : QObject(parent) {
	m_settle.setSingleShot(true);
	m_settle.setInterval(SETTLE_MS);
	connect(&m_settle, &QTimer::timeout, this, &bssh_size_hold::settle);
	m_expiry.setSingleShot(true);
	m_expiry.setInterval(EXPIRE_MS);
	connect(&m_expiry, &QTimer::timeout, this, &bssh_size_hold::expire);
}

unsigned bssh_size_hold::take() {
	++m_holders;
	m_settle.stop();
	m_expiry.start();
	if (!m_held) {
		m_held = true;
		emit held_changed(true);
	}
	return m_generation;
}

void bssh_size_hold::release(unsigned generation) {
	if (generation != m_generation || m_holders == 0) return;
	m_expiry.start();
	if (--m_holders) return;
	/* The layout an operation started goes on after it returns: Qt lays
	 * new widgets out from posted events. So a quiet moment first. */
	m_settle.start();
}

void bssh_size_hold::settle() {
	if (m_holders || !m_held) return;
	m_expiry.stop();
	m_held = false;
	emit held_changed(false);
}

void bssh_size_hold::expire() {
	if (!m_held) return;
	qWarning("bssh: a terminal size hold was not let go in %d ms; letting every terminal resize", EXPIRE_MS);
	m_holders = 0;
	++m_generation;
	m_settle.stop();
	m_held = false;
	emit held_changed(false);
}

struct bssh_size_hold_t::token_t {
	unsigned generation;
	~token_t() { bssh_size_hold::instance()->release(generation); }
};

bssh_size_hold_t::bssh_size_hold_t()
        : m_token(new token_t{ bssh_size_hold::instance()->take() }) {}
