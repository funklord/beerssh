#ifndef BSSH_PRESET_H
#define BSSH_PRESET_H

#include <QJsonObject>
#include <QSet>
#include <QString>
#include <QStringList>

/*
 * bssh_preset_t -- a reusable named template attached to many hosts
 * (project.md sec 10).
 *
 * Editing one changes every host using it; that is the entire point, and
 * why a preset is a separate thing rather than a pile of duplicated
 * per-host settings.
 *
 * **This struct is structurally incapable of holding a secret, and that is
 * the design (sec 10.3).** There is no field for a password, a key, a key
 * reference, a hostname, a username or a known-hosts entry -- so an export
 * path cannot serialise one by accident, no matter how it is written. That
 * is what makes a preset safe to share: it describes how a terminal should
 * behave, and reveals nothing about whose infrastructure it belongs to.
 *
 * Anything added here in future has to pass the same test: would sending
 * this file to a stranger tell them something about the sender's network
 * or credentials? If yes, it belongs on the host profile instead.
 */
/*
 * The ranges a preset's numeric fields may take (sec 10.2).
 *
 * Here rather than in the editors, because they are properties of the
 * FIELD and not of a spinbox. They lived as file-static constants inside
 * preset_editor.cpp and font_picker.cpp, so the only path that enforced
 * them was somebody typing into a widget -- and sec 10.5 makes a preset a
 * file people send each other, which arrives through from_json() and was
 * bounded by nothing at all.
 *
 * A scrollback of two billion is the case that matters: sec 7 caps the
 * ring precisely because "a terminal left open on a chatty log is the
 * normal case", and an imported preset could raise that cap past any
 * memory the device has.
 */
const int BSSH_PRESET_MIN_SCROLLBACK = 0;
const int BSSH_PRESET_MAX_SCROLLBACK = 200000;
const int BSSH_PRESET_MIN_POINT_SIZE = 6;
const int BSSH_PRESET_MAX_POINT_SIZE = 32;
const int BSSH_PRESET_MIN_KEEPALIVE = 0;
const int BSSH_PRESET_MAX_KEEPALIVE = 3600;

struct bssh_preset_t {
	int id;
	QString name;

	/* Terminal behaviour (sec 10.2). */
	QString term;               /* TERM string */
	int scrollback_lines;
	bool bell_enabled;
	QString cursor_style;       /* block | underline | bar */
	bool cursor_blink;

	/* Appearance -- the font a host's output is read in (sec 9). */
	QString font_family;
	int font_size;
	QString colour_scheme;

	/*
	 * Whether this host may put things on the local clipboard (OSC 52,
	 * sec 7.1). Off by default and per host, because it is a question of
	 * trust rather than of taste: a build box of one's own is not a jump
	 * host shared with strangers, and a compromised remote that can
	 * rewrite the clipboard can swap a copied command for a destructive
	 * one and wait for it to be pasted.
	 */
	bool allow_clipboard_write;

	/*
	 * Whether this host may ASK for the local clipboard (OSC 52's query,
	 * sec 7.1). Off by default and per host as the write is, and on it
	 * only lets the question be asked: each query shows what would be
	 * sent and goes nowhere until the person says yes to it, because what
	 * is on the clipboard is whatever they copied last, a password
	 * included.
	 */
	bool allow_clipboard_read;

	/* Connection behaviour. */
	int keepalive_seconds;
	bool compression;

	/*
	 * Run on connect -- the natural place to attach tmux, which is the
	 * available answer to sec 5.3's "a reconnect is a new shell".
	 */
	QString on_connect_command;

	/*
	 * Which of sec 7.1's terminal extensions to speak, as a spec string
	 * ("-sixel,-kitty-graphics"). Empty means all of them, which is the
	 * default and what every host should normally have.
	 *
	 * It is a preset field because it is a property of the far end, in
	 * exactly the sense sec 10.2 means: a box whose TUI misbehaves
	 * against one of these is the same kind of fact as a switch console
	 * that cannot take box drawing. And it makes the switch reachable
	 * per host rather than only from a command line, which is what a
	 * library author testing against a real session needs.
	 *
	 * One string rather than twelve booleans, so a feature added later
	 * costs no schema change and an old file loses nothing.
	 */
	QString term_features;

	/* The on-screen key row for this kind of host (sec 6.2). */
	QString key_row_layout;

	/*
	 * Shipped presets are cloned, not edited (sec 10.4), so a user cannot
	 * damage the starting points everyone else's clones came from.
	 */
	bool is_builtin;

	/*
	 * The settings this preset sets, by their JSON names; every other
	 * field holds this build's default and is not the preset's. A preset
	 * records choices, not values (the holder's rule, 2026-11-06): one
	 * that wrote all sixteen laid every one over this device's defaults,
	 * so a host on "tmux-first" lost the scrollback set for every host.
	 */
	QSet<QString> chosen;

	/* The names chosen can hold: every field to_json() writes but the name and schema. */
	static QStringList setting_keys();

	/* The name and the chosen settings, which is what a preset stores and exports. */
	QJsonObject chosen_json() const;

	bssh_preset_t()
	    : id(0),
	      term(QStringLiteral("xterm-256color")),
	      scrollback_lines(5000),
	      bell_enabled(true),
	      cursor_style(QStringLiteral("block")),
	      cursor_blink(false),
	      font_size(11),
	      allow_clipboard_write(false),
	      allow_clipboard_read(false),
	      keepalive_seconds(60),
	      compression(false),
	      is_builtin(false) {}

	/*
	 * JSON, human-readable and diffable, with a schema version (sec 10.5).
	 * to_json() is every field, defaults included: what the preset
	 * resolves to on its own. from_json() takes every setting the object
	 * holds as chosen.
	 */
	QJsonObject to_json() const;
	static bssh_preset_t from_json(const QJsonObject &object);

	/*
	 * Export and import, in the INI the store itself uses (sec 10.5, sec
	 * 10.6). One format rather than two: a second serialiser for sharing
	 * is a second serialiser to keep in step, and the first divergence
	 * shows up as a preset that imports subtly wrong.
	 *
	 * The path may be a content:// URI on Android, which QSettings cannot
	 * open and QFile can -- so the bytes are bridged through a temporary
	 * file rather than by hand-rolling an INI parser for one platform.
	 *
	 * id and is_builtin never travel: they are facts about THIS
	 * installation's store, and importing someone else's "id 4, shipped"
	 * would claim a slot and a status that are not theirs to give.
	 */
	bool write_ini(const QString &raw_path) const;
	/*
	 * `error`, where given, carries the reason a readable file was still
	 * refused -- text for whoever handed the file over. It stays empty
	 * when the file was not a preset at all, because there is nothing to
	 * say about it beyond that.
	 */
	static bssh_preset_t read_ini(const QString &raw_path, bool *ok = nullptr,
	                               QString *error = nullptr);

	/* The starter set (sec 10.4). Read-only; users clone them. */
	static QList<bssh_preset_t> builtins();

	/*
	 * The shipped presets that no longer ship (2026-11-02). One still in a
	 * presets file, marked shipped, is taken out on load; a host that
	 * followed it follows none, which is this device's defaults.
	 */
	static QStringList retired_builtin_names();
};

#endif /* BSSH_PRESET_H */
