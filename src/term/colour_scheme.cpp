#include "term/colour_scheme.h"

#include <QColor>
#include <cmath>

namespace {

/*
 * The set. Five fixed schemes and a custom one, and the shape of the list
 * is the decision: a terminal is not a canvas.
 *
 * The palette argument is settled and has been for decades. What a program
 * means by \e[31m is "the user's red", and it is entitled to assume that
 * red is red -- so the sixteen are the CLASSIC ANSI set, the VGA text-mode
 * values every console, every DOS program and every ANSI art file was
 * written against. Normal 0-7 are the dimmed half and bright 8-15 the
 * saturated one, which is what makes bold mean something rather than
 * nothing.
 *
 * The designer palettes this list used to carry -- Solarized, Gruvbox,
 * Nord, Tango -- are gone. They were reproduced faithfully and that was
 * the problem: each one redefines what red is, so a program's colour
 * choices stop meaning what the program meant and start meaning what a
 * palette author preferred. Anyone who wants those numbers can still have
 * them through the custom scheme; they are no longer offered as though
 * choosing one were an ordinary thing to do.
 *
 * What a user actually wants to change is the colour of ORDINARY TEXT,
 * which is the one the remote never sets. Hence three on black -- white,
 * green, amber, the three phosphors terminals were actually built with --
 * and one inverse for e-paper, where a black background is a battery cost
 * and a readability loss rather than a preference.
 */
const QRgb BSSH_CLASSIC_ANSI[16] = {
	/* Normal: the dimmed half. Yellow is brown, as it has always been. */
	0x000000, 0xaa0000, 0x00aa00, 0xaa5500,
	0x0000aa, 0xaa00aa, 0x00aaaa, 0xaaaaaa,
	/* Bright: the saturated half, which is what bold selects. */
	0x555555, 0xff5555, 0x55ff55, 0xffff55,
	0x5555ff, 0xff55ff, 0x55ffff, 0xffffff
};

/*
 * The holder's own TDE Konsole colours, its Linux.schema: the Linux
 * console's palette, dimmer than VGA in the normal half (0xb2 against
 * 0xaa) and a grey rather than VGA's for bright black. The one entry with
 * a palette of its own, asked for by name (2026-11-02) -- the argument
 * above is against offering designer palettes as an ordinary choice, and
 * this is the set the holder already reads every day in Konsole.
 */
const QRgb BSSH_KONSOLE_LINUX[16] = {
	0x000000, 0xb21818, 0x18b218, 0xb26818,
	0x1818b2, 0xb218b2, 0x18b2b2, 0xb2b2b2,
	0x686868, 0xff5454, 0x54ff54, 0xffff54,
	0x5454ff, 0xff54ff, 0x54ffff, 0xffffff
};

struct entry_t {
	const char *id;
	const char *display_name;
	const char *licence;
	bool dark;
	QRgb background;
	QRgb foreground;
	QRgb cursor;

	/* The sixteen, or null for the classic ANSI set every other uses. */
	const QRgb *ansi = nullptr;
};

/*
 * Backgrounds are PURE black or PURE white, not a near-black. #1c1c1c was
 * what this shipped with, and a background that is nearly black is the
 * worst of both: it costs an OLED panel its switched-off pixels and buys
 * no readability, since the contrast that matters is against the text.
 *
 * The id "default" is kept rather than renamed to what it now is, so that
 * every profile already saying "default" keeps working.
 */
const entry_t BSSH_SCHEMES[] = {
	{ "default", "White on black", "Classic ANSI", true,
		0x000000, 0xffffff, 0xffffff },

	/* Konsole's "Linux Colors": grey text on black, white for bold. */
	{ "konsole", "Konsole", "TDE Konsole, Linux.schema", true,
		0x000000, 0xb2b2b2, 0xb2b2b2, BSSH_KONSOLE_LINUX },

	{ "green-on-black", "Green on black", "Classic ANSI", true,
		0x000000, 0x00ff00, 0x00ff00 },

	{ "yellow-on-black", "Yellow on black", "Classic ANSI", true,
		0x000000, 0xffff00, 0xffff00 },

	/*
	 * Inverse. It was named for e-paper, which holds a light background
	 * for free and pays for a dark one, and it is also the light default
	 * now (sec 6.2) -- the one light scheme the rules above allow, pure
	 * ground and the shared palette, with the renderer's contrast clamp
	 * keeping bright yellow readable on it.
	 */
	{ "black-on-white", "Black on white", "Classic ANSI", false,
		0xffffff, 0x000000, 0x000000 },

	/*
	 * The escape hatch, and the only place a user should have to think
	 * about sixteen numbers. It starts as a copy of the default and is
	 * overwritten from settings.
	 */
	{ "custom", "Custom", "This device", true,
		0x000000, 0xffffff, 0xffffff }
};

} /* namespace */

bssh_colour_scheme_catalog &bssh_colour_scheme_catalog::instance() {
	static bssh_colour_scheme_catalog catalog;
	return catalog;
}

bssh_colour_scheme_catalog::bssh_colour_scheme_catalog() {
	for (const entry_t &entry : BSSH_SCHEMES) {
		bssh_colour_scheme_t scheme;
		scheme.id = QString::fromLatin1(entry.id);
		scheme.display_name = QString::fromLatin1(entry.display_name);
		scheme.licence = QString::fromLatin1(entry.licence);
		scheme.dark = entry.dark;

		/*
		 * One palette, shared by every scheme but the one that brings its
		 * own. A scheme chooses the background and the colour of ordinary
		 * text; it does not get to redefine what the program meant by red.
		 */
		const QRgb *palette = entry.ansi ? entry.ansi : BSSH_CLASSIC_ANSI;
		for (int i = 0; i < 16; ++i) {
			/* The table is written as 0xRRGGBB for readability; QRgb wants
			 * the alpha byte set or every colour is transparent. */
			scheme.ansi[i] = 0xff000000u | palette[i];
		}

		scheme.background = 0xff000000u | entry.background;
		scheme.foreground = 0xff000000u | entry.foreground;
		scheme.cursor = 0xff000000u | entry.cursor;

		m_schemes.append(scheme);
	}
}

const bssh_colour_scheme_t *bssh_colour_scheme_catalog::by_id(const QString &id) const {
	for (const bssh_colour_scheme_t &scheme : m_schemes) {
		if (scheme.id == id) return &scheme;
	}
	return nullptr;
}

QString bssh_colour_scheme_catalog::effective_id(const QString &stored) const {
	if (stored.isEmpty()) return default_id();
	if (by_id(stored)) return stored;

	for (const bssh_colour_scheme_t &scheme : m_schemes) {
		if (scheme.display_name.compare(stored, Qt::CaseInsensitive) == 0) return scheme.id;
	}

	/*
	 * Unknown names pass through rather than being guessed at, so a
	 * profile from a newer build keeps saying what it asked for. The view
	 * falls back to the default to draw with, and the picker shows the
	 * name so the user can see what is missing.
	 */
	return stored;
}

QString bssh_colour_scheme_catalog::default_id() const {
	/*
	 * The id "default" stays the dark one whatever the app looks like: it
	 * is also a name a profile can store, and a profile that says
	 * "default" chose white on black.
	 */
	return m_light_default ? QStringLiteral("black-on-white") : QStringLiteral("default");
}

void bssh_colour_scheme_catalog::set_custom(const bssh_colour_scheme_t &scheme) {
	for (bssh_colour_scheme_t &entry : m_schemes) {
		if (entry.id != QStringLiteral("custom")) continue;

		/*
		 * The colours only. The id, the display name and the licence
		 * are this catalog's, not the caller's -- a custom scheme that
		 * could rename itself would be one the picker cannot find.
		 */
		for (int i = 0; i < 16; ++i) entry.ansi[i] = scheme.ansi[i];
		entry.background = scheme.background;
		entry.foreground = scheme.foreground;
		entry.cursor = scheme.cursor;
		entry.dark = scheme.dark;
		return;
	}
}

namespace {

double srgb_channel(int value) {
	const double c = value / 255.0;
	return c <= 0.03928 ? c / 12.92 : std::pow((c + 0.055) / 1.055, 2.4);
}

} /* namespace */

double bssh_relative_luminance(QRgb colour) {
	const QColor c(colour);
	return 0.2126 * srgb_channel(c.red()) + 0.7152 * srgb_channel(c.green()) +
	        0.0722 * srgb_channel(c.blue());
}

double bssh_contrast_ratio(QRgb a, QRgb b) {
	const double la = bssh_relative_luminance(a);
	const double lb = bssh_relative_luminance(b);
	return (qMax(la, lb) + 0.05) / (qMin(la, lb) + 0.05);
}

QRgb bssh_dim(QRgb colour, int percent) {
	const int scale = qBound(0, percent, 100);
	if (scale == 100) return colour;

	const QColor c(colour);

	/*
	 * Scaled in sRGB rather than linear light, because this is a
	 * brightness knob and a brightness knob should behave like the one on
	 * a monitor: halfway looks halfway. Scaling linear light instead
	 * measures correctly and feels wrong, since perception is roughly the
	 * curve sRGB already encodes.
	 */
	return qRgba(c.red() * scale / 100, c.green() * scale / 100,
	              c.blue() * scale / 100, qAlpha(colour));
}

static QRgb raised_contrast(QRgb colour, QRgb against) {
	if (bssh_contrast_ratio(colour, against) >= BSSH_CONTRAST_FLOOR) return colour;

	/*
	 * Away from the background, because that is the only direction that
	 * gains anything: a dark colour on a dark background has to get
	 * lighter, and no amount of darkening will help it.
	 */
	const bool lighten = bssh_relative_luminance(against) < 0.5;

	QColor start(colour);
	float h = 0.0f;
	float sat = 0.0f;
	float l = 0.0f;
	start.getHslF(&h, &sat, &l);

	/*
	 * Walked in small steps rather than solved, because the target is a
	 * ratio in linear light and the knob is HSL lightness -- and because
	 * stepping stops at the FIRST value that clears the floor, which is
	 * the least the colour can be changed. A solved answer would be no
	 * more accurate and would overshoot on saturated hues.
	 */
	for (int step = 1; step <= 100; ++step) {
		const float moved = lighten ? l + (1.0f - l) * (step / 100.0f)
		                             : l * (1.0f - step / 100.0f);

		QColor candidate = QColor::fromHslF(h < 0.0f ? 0.0f : h, sat,
		                                     qBound(0.0f, moved, 1.0f));
		if (bssh_contrast_ratio(candidate.rgb(), against) >= BSSH_CONTRAST_FLOOR) {
			return candidate.rgb();
		}
	}

	/*
	 * Nothing in the hue reached the floor -- a fully saturated blue on
	 * mid grey cannot. White or black then, whichever side the background
	 * is not: an ugly answer beats an unreadable one, and this is the
	 * case the user turned the setting on for.
	 */
	return lighten ? qRgb(255, 255, 255) : qRgb(0, 0, 0);
}

/*
 * Remembered, since a paint asks for every cell of the screen, blank ones
 * too, and a screen has a handful of pairs. One answer is six powers, or
 * six for each of up to a hundred steps where the colour has to be lifted.
 * A small table each pair has one place in: a screen of truecolour works
 * them out again, as before, and it never grows.
 */
QRgb bssh_raise_contrast(QRgb colour, QRgb against) {
	struct answer_t {
		QRgb colour;
		QRgb against;
		QRgb raised;
		bool known;
	};
	static thread_local answer_t answers[256] = {};
	const quint32 mixed = (quint32(colour) * 0x9e3779b1u) ^ (quint32(against) * 0x85ebca6bu);
	answer_t &answer = answers[mixed >> 24];
	if (!answer.known || answer.colour != colour || answer.against != against)
		answer = { colour, against, raised_contrast(colour, against), true };
	return answer.raised;
}

QRgb bssh_palette_colour(const QRgb ansi[16], int index) {
	if (index < 0) return ansi[0];
	if (index < 16) return ansi[index];

	if (index < 232) {
		const int offset = index - 16;
		static const int steps[6] = { 0, 95, 135, 175, 215, 255 };
		return qRgb(steps[(offset / 36) % 6], steps[(offset / 6) % 6], steps[offset % 6]);
	}

	if (index < 256) {
		const int grey = 8 + (index - 232) * 10;
		return qRgb(grey, grey, grey);
	}

	return ansi[0];
}
