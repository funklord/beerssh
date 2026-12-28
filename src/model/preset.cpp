#include "model/preset.h"

#include "term/term_features.h"

#include "model/document_path.h"
#include "qtkit/qtkit_picked.h"
#include <QTemporaryDir>
#include <QSettings>
#include <QFile>
#include <QUrl>

#include <QJsonArray>

namespace {

/*
 * Bumped when the shape changes, so a preset exported by a newer build
 * can be recognised rather than silently half-read (sec 10.5).
 */
const int BSSH_PRESET_SCHEMA = 1;

} /* namespace */

QJsonObject bssh_preset_t::to_json() const {
	QJsonObject object;

	object.insert(QStringLiteral("schema"), BSSH_PRESET_SCHEMA);
	object.insert(QStringLiteral("name"), name);
	object.insert(QStringLiteral("term"), term);
	object.insert(QStringLiteral("scrollback_lines"), scrollback_lines);
	object.insert(QStringLiteral("bell_enabled"), bell_enabled);
	object.insert(QStringLiteral("cursor_style"), cursor_style);
	object.insert(QStringLiteral("cursor_blink"), cursor_blink);
	object.insert(QStringLiteral("term_features"), term_features);
	object.insert(QStringLiteral("font_family"), font_family);
	object.insert(QStringLiteral("font_size"), font_size);
	object.insert(QStringLiteral("colour_scheme"), colour_scheme);
	object.insert(QStringLiteral("allow_clipboard_write"), allow_clipboard_write);
	object.insert(QStringLiteral("allow_clipboard_read"), allow_clipboard_read);
	object.insert(QStringLiteral("keepalive_seconds"), keepalive_seconds);
	object.insert(QStringLiteral("compression"), compression);
	object.insert(QStringLiteral("on_connect_command"), on_connect_command);
	object.insert(QStringLiteral("key_row_layout"), key_row_layout);

	/*
	 * id and is_builtin are deliberately NOT exported: they are facts
	 * about this installation's database, not about the preset, and a
	 * shared file carrying them would import as "builtin" somewhere it
	 * was never shipped.
	 */
	return object;
}

QStringList bssh_preset_t::setting_keys() {
	QStringList keys = bssh_preset_t().to_json().keys();
	keys.removeAll(QStringLiteral("schema"));
	keys.removeAll(QStringLiteral("name"));
	return keys;
}

QJsonObject bssh_preset_t::chosen_json() const {
	const QJsonObject all = to_json();
	QJsonObject out;
	out.insert(QStringLiteral("name"), name);
	for (const QString &key : chosen) {
		if (all.contains(key)) out.insert(key, all.value(key));
	}
	return out;
}

bssh_preset_t bssh_preset_t::from_json(const QJsonObject &object) {
	bssh_preset_t preset;
	for (const QString &key : setting_keys()) {
		if (object.contains(key)) preset.chosen.insert(key);
	}

	preset.name = object.value(QStringLiteral("name")).toString();
	preset.term = object.value(QStringLiteral("term")).toString(preset.term);
	/*
	 * CLAMPED, not taken as written. sec 10.5 makes a preset a file
	 * people send each other, so these numbers arrive from wherever that
	 * file came from -- and the only thing enforcing their ranges was a
	 * spinbox in the editor, which an import does not go through.
	 *
	 * Clamped rather than refused, which is what the spinbox does to a
	 * number typed past its range: rejecting a whole preset over one
	 * field would lose the fifteen that were fine.
	 */
	preset.scrollback_lines = qBound(
	        BSSH_PRESET_MIN_SCROLLBACK,
	        object.value(QStringLiteral("scrollback_lines")).toInt(preset.scrollback_lines),
	        BSSH_PRESET_MAX_SCROLLBACK);
	preset.bell_enabled = object.value(QStringLiteral("bell_enabled")).toBool(preset.bell_enabled);
	preset.cursor_style = object.value(QStringLiteral("cursor_style")).toString(preset.cursor_style);
	preset.cursor_blink = object.value(QStringLiteral("cursor_blink")).toBool(preset.cursor_blink);
	preset.term_features = object.value(QStringLiteral("term_features"))
	                               .toString(preset.term_features);
	preset.font_family = object.value(QStringLiteral("font_family")).toString();
	preset.font_size = qBound(
	        BSSH_PRESET_MIN_POINT_SIZE,
	        object.value(QStringLiteral("font_size")).toInt(preset.font_size),
	        BSSH_PRESET_MAX_POINT_SIZE);
	preset.colour_scheme = object.value(QStringLiteral("colour_scheme")).toString();
	preset.allow_clipboard_write =
	        object.value(QStringLiteral("allow_clipboard_write")).toBool(false);
	preset.allow_clipboard_read =
	        object.value(QStringLiteral("allow_clipboard_read")).toBool(false);
	preset.keepalive_seconds = qBound(
	        BSSH_PRESET_MIN_KEEPALIVE,
	        object.value(QStringLiteral("keepalive_seconds")).toInt(preset.keepalive_seconds),
	        BSSH_PRESET_MAX_KEEPALIVE);
	preset.compression = object.value(QStringLiteral("compression")).toBool(preset.compression);
	preset.on_connect_command = object.value(QStringLiteral("on_connect_command")).toString();
	preset.key_row_layout = object.value(QStringLiteral("key_row_layout")).toString();

	/*
	 * An imported preset is never builtin and never keeps a foreign id.
	 * Reading either from the file would let a shared preset claim to be
	 * one of the shipped ones, which are the things users clone from.
	 */
	preset.id = 0;
	preset.is_builtin = false;
	return preset;
}

QList<bssh_preset_t> bssh_preset_t::builtins() {
	/*
	 * Two, each for a host that genuinely needs something different (the
	 * holder's choice, 2026-11-02). Six shipped before, and four of them
	 * differed from the defaults by a value nobody would pick a template
	 * for -- BSD by TERM alone, a Raspberry Pi by a smaller scrollback --
	 * so they read, in the holder's words, as "not obviously different use
	 * cases". Everything else a person sets for every host or for one, with
	 * no preset at all.
	 */
	QList<bssh_preset_t> presets;

	bssh_preset_t tmux_first;
	tmux_first.name = QStringLiteral("tmux-first");
	tmux_first.is_builtin = true;
	tmux_first.on_connect_command = QStringLiteral("tmux attach || tmux new");
	tmux_first.chosen = { QStringLiteral("on_connect_command") };
	presets.append(tmux_first);

	/*
	 * Switches, routers, serial consoles behind a terminal server: vt100,
	 * no bell to ring at every rejected keystroke, none of the terminal
	 * extensions a modern shell asks about, and a long scrollback for the
	 * configuration dumps such equipment prints.
	 */
	bssh_preset_t limited;
	limited.name = QStringLiteral("Old or limited equipment");
	limited.is_builtin = true;
	limited.term = QStringLiteral("vt100");
	limited.bell_enabled = false;
	limited.term_features = QStringLiteral("none");
	limited.scrollback_lines = 10000;
	limited.chosen = { QStringLiteral("term"), QStringLiteral("bell_enabled"),
	                   QStringLiteral("term_features"), QStringLiteral("scrollback_lines") };
	presets.append(limited);

	return presets;
}

QStringList bssh_preset_t::retired_builtin_names() {
	return { QStringLiteral("Default Linux"), QStringLiteral("Raspberry Pi / SBC"),
	         QStringLiteral("OpenWrt / BusyBox router"), QStringLiteral("BSD"),
	         QStringLiteral("Network switch / serial-ish") };
}

/*
 * Qt reads and writes INI through a file path; Android hands out
 * content:// URIs, which QFile understands and QSettings does not. Rather
 * than write a second INI implementation for one platform, the bytes move
 * through a temporary file and QSettings stays the only thing that parses
 * the format. The two path questions themselves live in
 * model/document_path.h, shared with the OpenSSH config import (sec 10.5).
 */
bool bssh_preset_t::write_ini(const QString &raw_path) const {
	const QString path = bssh_normalise_document_path(raw_path);

	QTemporaryDir staging;
	const QString target = bssh_is_local_document_path(path)
	        ? path
	        : staging.filePath(QStringLiteral("preset.ini"));

	{
		QSettings file(target, QSettings::IniFormat);
		file.clear();
		file.beginGroup(QStringLiteral("preset"));

		/* What the preset chose, so it travels as a template and not a snapshot. */
		QJsonObject json = chosen_json();
		json.insert(QStringLiteral("schema"), to_json().value(QStringLiteral("schema")));
		for (auto it = json.constBegin(); it != json.constEnd(); ++it) {
			if (it.value().isBool()) {
				file.setValue(it.key(), it.value().toBool() ? QStringLiteral("true")
				                                            : QStringLiteral("false"));
			} else if (it.value().isDouble()) {
				file.setValue(it.key(), it.value().toInt());
			} else {
				file.setValue(it.key(), it.value().toString());
			}
		}

		file.endGroup();
		file.sync();

		if (file.status() != QSettings::NoError) return false;
	}

	if (bssh_is_local_document_path(path)) return true;

	QFile source(target);
	QFile destination(path);
	if (!source.open(QIODevice::ReadOnly)) return false;
	/* A name Android's picker gave: Qt's own open asks it for "w", which since
	 * Android 10 leaves the end of a longer file that was there. */
	if (!qtkit_open_picked(destination, QIODevice::WriteOnly)) return false;

	return destination.write(source.readAll()) >= 0;
}

bssh_preset_t bssh_preset_t::read_ini(const QString &raw_path, bool *ok,
                                       QString *error) {
	if (ok) *ok = false;
	if (error) error->clear();

	const QString path = bssh_normalise_document_path(raw_path);

	QTemporaryDir staging;
	QString source = path;

	if (!bssh_is_local_document_path(path)) {
		QFile incoming(path);
		if (!qtkit_open_picked(incoming, QIODevice::ReadOnly)) return bssh_preset_t();

		source = staging.filePath(QStringLiteral("preset.ini"));
		QFile local(source);
		if (!local.open(QIODevice::WriteOnly)) return bssh_preset_t();
		local.write(incoming.readAll());
		local.close();
	}

	QSettings file(source, QSettings::IniFormat);
	if (file.status() != QSettings::NoError) return bssh_preset_t();

	/*
	 * [preset] is what this project writes, but a file someone assembled
	 * by copying a section out of presets.ini carries that section's own
	 * name instead. Both are accepted: refusing the obvious way to make
	 * one of these by hand would defeat the point of a text format.
	 */
	QString section = QStringLiteral("preset");
	if (!file.childGroups().contains(section)) {
		if (file.childGroups().isEmpty()) return bssh_preset_t();
		section = file.childGroups().first();
	}

	file.beginGroup(section);

	/*
	 * Only what the file sets, so those are what the preset chooses; the
	 * types come from a default preset's fields.
	 */
	const QJsonObject shape = bssh_preset_t().to_json();
	QJsonObject json;
	json.insert(QStringLiteral("name"), section);

	for (const QString &key : file.childKeys()) {
		/*
		 * Everything in the section is read; nothing is filtered here.
		 *
		 * This used to skip "id" and "builtin" with a comment saying
		 * they are never imported. The field is called is_builtin, so
		 * the second name matched nothing -- and the filter was dead
		 * either way, because from_json() hard-sets both and this
		 * function sets them again below. A guard that cannot fire
		 * reads as protection, which is worse than no guard: it invites
		 * the next reader to weaken the one that does the work.
		 */
		const QJsonValue reference = shape.value(key);
		const QString raw = file.value(key).toString();

		if (reference.isBool()) {
			json.insert(key, raw.compare(QStringLiteral("true"), Qt::CaseInsensitive) == 0 ||
			                  raw == QStringLiteral("1"));
		} else if (reference.isDouble()) {
			json.insert(key, raw.toInt());
		} else {
			json.insert(key, raw);
		}
	}

	file.endGroup();

	bssh_preset_t preset = bssh_preset_t::from_json(json);
	if (preset.name.isEmpty()) preset.name = section;

	/*
	 * Arrives as a new, editable preset of this installation's own, never
	 * as a shipped one and never claiming an id.
	 */
	preset.id = 0;
	preset.is_builtin = false;

	/*
	 * The feature spec is checked HERE, at the one place a preset enters
	 * from outside, and a bad name refuses the import rather than
	 * silently dropping to the defaults.
	 *
	 * It is the odd field out: from_json() CLAMPS the numeric ones,
	 * because a scrollback of two billion has an obvious nearest legal
	 * value. A misspelled feature name has none -- "sixl" is not nearer
	 * to sixel than to anything else -- so guessing would hand somebody a
	 * preset describing a terminal they did not ask for.
	 *
	 * Which is exactly the hazard the command line refuses for the same
	 * string, and for the same reason: caught at the edge, because past
	 * it there is nobody to tell. bssh_session_t reads the field with an
	 * error argument named `ignored`, and cannot do better -- a session
	 * being built has no one to report to.
	 */
	QString feature_error;
	bssh_term_features_t::from_spec(preset.term_features, feature_error);
	if (!feature_error.isEmpty()) {
		if (error) *error = feature_error;
		return bssh_preset_t();
	}

	if (ok) *ok = true;
	return preset;
}
