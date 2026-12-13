#pragma once

#include <QObject>
#include <QTimer>

#include <memory>

/*
 * The size every terminal keeps while something large is done to the
 * windows (the holder, 2026-12-13): tiling, a workspace shown, a pane
 * maximised, a new version taking the terminals over, the windows put back
 * at start. Each takes its widgets down and builds them again, and Qt lays
 * the new ones out in steps; a terminal followed each step, so its program
 * was told several sizes, redrew for each, and the operation looked slow.
 *
 * One hold for the whole process, counted, so operations may nest and
 * overlap and windows share it. While it is held no session takes a new
 * size (bssh_session::hold_size). When the last holder lets go and the
 * layout has been quiet for SETTLE_MS, every session is let go in the
 * same call and takes the size it settled at, once. A hold left held by
 * mistake expires EXPIRE_MS after the last take or release, rather than
 * freezing every terminal.
 */
class bssh_size_hold : public QObject {
	Q_OBJECT
public:
	static const int SETTLE_MS = 50;
	static const int EXPIRE_MS = 30000;

	static bssh_size_hold *instance();

	/* Held: taken and not yet let go, or let go and not yet settled. */
	bool held() const { return m_held; }
	int holders() const { return m_holders; }

	/* take() answers the hold's generation, which release() is given
	 * back: a release of a hold that has since expired lets go of nothing. */
	unsigned take();
	void release(unsigned generation);

signals:
	void held_changed(bool held);

private:
	explicit bssh_size_hold(QObject *parent = nullptr);
	void settle();
	void expire();

	int m_holders = 0;
	bool m_held = false;
	unsigned m_generation = 0;
	QTimer m_settle;
	QTimer m_expiry;
};

/*
 * A hold for one operation's length: taken when made, let go when the last
 * copy goes, so a copy captured by a callback holds an operation that ends
 * later (a takeover over a socket).
 */
class bssh_size_hold_t {
public:
	bssh_size_hold_t();
	/* This copy lets go of its share now. */
	void release() { m_token.reset(); }

private:
	struct token_t;
	std::shared_ptr<token_t> m_token;
};
