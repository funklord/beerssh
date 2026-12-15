#ifndef BSSH_GRAPHICS_INTERNAL_H
#define BSSH_GRAPHICS_INTERNAL_H

#include <QHash>
#include <QImage>
#include <QList>
#include <QMap>
#include <QString>

#include "term/image_store.h"

/*
 * Parsers for the three inline-image protocols (project.md sec 7.1).
 *
 * Split out from the emulator so they can be tested directly on a byte
 * string, without a VTerm, a screen or a widget -- these are pure
 * functions from protocol bytes to a placement, which is the easiest
 * possible thing to test and the hardest thing to get right by eye.
 */
struct bssh_graphics_result_t {
	enum action_t {
		NOTHING,        /* unparseable, or a protocol we decline */
		PLACE,
		CONTINUE,       /* a chunk arrived; more follows */
		DELETE_IMAGES,

		/*
		 * a=q -- kitty's "can you hear me". The client sends a tiny
		 * image with the query action and expects an acknowledgement;
		 * no image is stored and nothing is drawn. It carries an id so
		 * the answer can be matched to the question.
		 */
		ACKNOWLEDGE,

		/* kitty a=t: decoded and kept under its id, not shown. */
		TRANSMIT,

		/* kitty a=p: show an image kept earlier, by its id. */
		PLACE_STORED,

		/* kitty a=f: a frame's pixels, added or edited (kept: the data). */
		FRAME,

		/* kitty a=a: which frame is shown, and the playing. */
		ANIMATE,

		/* kitty a=c: a rectangle copied from one frame to another. */
		COMPOSE,

		/*
		 * A transmission too large to decode on the drawing thread:
		 * data and controls to decode elsewhere, then
		 * bssh_kitty_decoded() for what it is.
		 */
		DECODE
	};

	action_t action;
	int id;
	/* For ACKNOWLEDGE: empty for OK, else kitty's "ECODE:message". */
	QByteArray error;
	bssh_image_placement_t placement;

	/*
	 * kitty only. The image as sent, before any source rectangle: what
	 * a=t and a=T keep under the id, so a later a=p can show a
	 * different part of it.
	 */
	QImage kept;

	/*
	 * kitty only: the controls of the whole transmission, for what the
	 * emulator decides -- delete selectors, a=p's footprint -- and q=,
	 * which says which answers the client wants (0 all, 1 errors only,
	 * 2 none).
	 */
	QMap<QString, QString> controls;
	QByteArray data;   /* DECODE: the transmission's base64 */
	int quiet;

	/* C=1: the cursor stays where it was. */
	bool move_cursor;

	bssh_graphics_result_t() : action(NOTHING), id(0), quiet(0), move_cursor(true) {}
};

/*
 * A kitty placement of `image` as the controls ask: the source rectangle
 * (x, y, w, h) cut from it, the footprint in cells (c, r, else from the
 * pixel size), z and the placement id. Shared by a=T, which places what
 * it has just decoded, and a=p, which places what a=t kept.
 */
bssh_image_placement_t bssh_kitty_placement(const QImage &image,
                                            const QMap<QString, QString> &controls,
                                            int cell_width, int cell_height);

/*
 * State for a chunked transmission -- a large image does not arrive in one
 * APC. Both halves matter: the payload accumulates, and so do the controls,
 * because the format, dimensions and id are sent only on the FIRST chunk.
 * Keeping just the bytes and re-reading the controls from the final chunk
 * gets a default-format decode of a PNG, which fails silently.
 */
/*
 * The most base64 a single kitty transmission may accumulate.
 *
 * bssh_accumulate bounds ONE APC payload at 8 MB and clears on the
 * initial fragment. It does not bound a TRANSMISSION, which m=1 stitches
 * together from any number of complete, in-budget payloads -- and the
 * only things that ever emptied it were m=0, which a remote need never
 * send, and a reset -- and the reset half of that was a claim rather
 * than a fact until 2026-09-22, since the soft reset goes through
 * libvterm and this buffer is ours. bssh_emulator::reset_modes clears
 * it now, which is what sec 6.4's Reset Terminal is for. So the wire could hand this 8 MB at a time for as
 * long as it liked: the product of two bounds, which is not a bound.
 *
 * 32 MB of base64 is about 24 MB decoded, which is already past the image
 * store's whole 32 MB budget once decoded to pixels -- so nothing a real
 * client sends comes near it. A 4K screenshot is a few megabytes.
 */
const qint64 BSSH_MAX_TRANSMISSION_BYTES = 32 * 1024 * 1024;

struct bssh_graphics_transmission_t {
	QByteArray data;
	QMap<QString, QString> controls;

	/*
	 * This transmission went past BSSH_MAX_TRANSMISSION_BYTES and is
	 * being thrown away.
	 *
	 * Held until m=0 rather than only clearing the buffer, because the
	 * chunks that follow belong to the same doomed image: accumulating
	 * them again would leave a tail in the buffer for the NEXT
	 * transmission to be prepended to, which decodes to nothing and
	 * reads as the terminal having stopped accepting images.
	 */
	bool abandoned = false;

	/*
	 * Whether t=f, t=t and t=s may name a file or a shared-memory object
	 * to read the picture from: only where the program runs on this
	 * machine (a local terminal). Over SSH a path names a file on the
	 * phone or the desktop, not the server, and is refused.
	 */
	bool allow_media = false;
};

/*
 * The images kitty's a=t and a=T keep under their ids, for a=p to show
 * again. Bounded by bytes and by count, oldest kept dropped first: a
 * program numbering every frame afresh would otherwise keep every frame
 * it ever sent. Pictures on screen share their pixels with this, so
 * keeping one costs nothing more while it is shown.
 */
const qint64 BSSH_MAX_KEPT_IMAGE_BYTES = 64 * 1024 * 1024;
const int BSSH_MAX_KEPT_IMAGES = 512;

/*
 * One kept kitty image and its animation frames. Frame 1, the root, is
 * the image as transmitted; a=f adds frames or edits one in place, a=a
 * chooses which is shown and plays them, a=c copies between them.
 */
const int BSSH_MAX_KITTY_FRAMES = 1000;
const int BSSH_KITTY_DEFAULT_GAP_MS = 40;

struct bssh_kitty_animation_t {
	QList<QImage> frames;    /* [0] is the root */
	QList<int> gaps;         /* ms; negative is gapless */
	int current = 0;         /* index into frames */
	int state = 1;           /* 1 stopped, 2 loading, 3 running */
	int loops = 0;           /* v=: 0 or 1 for ever, N plays N-1 times more */
	int loops_done = 0;
	qint64 next_at = -1;     /* on the emulator's clock; -1 not due */

	qint64 bytes() const;
};

struct bssh_kitty_kept_t {
	void keep(int id, const QImage &image);
	/* The frame shown now; null if there is no such image. */
	QImage find(int id) const;
	bssh_kitty_animation_t *animation(int id);
	void forget(int id);
	void clear();
	QList<int> ids() const { return m_order; }
	qint64 bytes() const;

	/*
	 * Whether `extra` more bytes fit the bound, the oldest images other
	 * than `id` dropped first to make room.
	 */
	bool make_room(int id, qint64 extra);

private:
	QHash<int, bssh_kitty_animation_t> m_images;
	QList<int> m_order;      /* oldest first */
};

/*
 * The base64 of a kitty transmission past which it is decoded off the
 * drawing thread, where the parser may (not on a replay): about a 190 kB
 * picture, a few milliseconds' work below it.
 */
const int BSSH_KITTY_DEFER_BYTES = 256 * 1024;

bssh_graphics_result_t bssh_parse_kitty(const QByteArray &payload,
                                         bssh_graphics_transmission_t &transmission,
                                         int cell_width, int cell_height, bool may_defer = false);

/* A kitty transmission's base64 as a picture: zlib, PNG or raw pixels. */
QImage bssh_decode_kitty_image(const QByteArray &base64, const QMap<QString, QString> &controls,
                               bool allow_media = false);

/*
 * The bytes t=f, t=t or t=s name, as kitty and Ghostty read them: a
 * regular file only, links followed, nothing under /proc, /sys or /dev
 * but /dev/shm; S= bytes from O=, at most BSSH_MAX_MEDIUM_BYTES; a t=t
 * file removed after, but only one in a temporary directory whose name
 * says tty-graphics-protocol, and a t=s object always. Empty on any
 * refusal, which every caller answers the same way, so a program learns
 * nothing about what is there.
 */
QByteArray bssh_read_kitty_medium(const QString &medium, const QByteArray &name, qint64 size, qint64 offset);
const qint64 BSSH_MAX_MEDIUM_BYTES = 64 * 1024 * 1024;

/* What a decoded transmission does: transmit, place, frame, or an error. */
bssh_graphics_result_t bssh_kitty_decoded(const QImage &image, bool had_data,
                                          const QMap<QString, QString> &controls,
                                          int cell_width, int cell_height);

bssh_graphics_result_t bssh_parse_iterm2(const QByteArray &payload,
                                          int cell_width, int cell_height);

bssh_graphics_result_t bssh_parse_sixel(const QByteArray &payload,
                                         int cell_width, int cell_height);

#endif /* BSSH_GRAPHICS_INTERNAL_H */
