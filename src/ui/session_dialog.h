#ifndef BSSH_SESSION_DIALOG_H
#define BSSH_SESSION_DIALOG_H

#include <QJsonObject>
#include <QStringList>
#include <QWidget>

#include "model/profile.h"

class QCloseEvent;
class QCheckBox;
class QComboBox;
class QLineEdit;
class QListWidget;
class QSpinBox;
class QStackedWidget;
class QTreeWidget;
class QTreeWidgetItem;
class QLabel;
class QPushButton;
class bssh_font_picker;
class bssh_terminal_fields;
class QToolButton;
class bssh_preset_editor;
class bssh_profile_store;

/*
 * bssh_session_dialog -- the desktop front door, in PuTTY's shape
 * (project.md sec 8.5).
 *
 * PuTTY's configuration window is the interface a very large number of
 * people already have in their fingers: a category tree down the left, the
 * chosen category's settings on the right, the destination at the top, and
 * a saved-sessions list with Load / Save / Delete. Anyone arriving from
 * PuTTY should be able to use this without reading anything, which is the
 * entire point of borrowing it rather than inventing a layout.
 *
 * Categories beyond Session are listed but say plainly which milestone
 * fills them in. An empty pane that looks finished is worse than one that
 * admits it is not: the terminal, window and connection settings arrive
 * with the preset system at M10 (sec 10.2), and it is the same set of
 * settings a preset owns.
 */
class bssh_session_dialog : public QWidget {
	Q_OBJECT

public:
	explicit bssh_session_dialog(bssh_profile_store *store, QWidget *parent = nullptr);

	/* The destination as currently typed, saved or not. */
	bssh_profile_t current_profile() const;

	void set_current_profile(const bssh_profile_t &profile);

signals:
	/* "Open" -- connect to this. */
	void open_requested(const bssh_profile_t &profile);
	void cancelled();

	/*
	 * A preset was saved or deleted. The window re-resolves every open
	 * session on this: propagation the user cannot see happening, on the
	 * hosts they are looking at, is propagation they will not believe in.
	 */
	void presets_changed(int preset_id);

	/* A device-level setting changed; the key row may need re-reading. */
	void device_settings_changed();

protected:
	/*
	 * The frame's close button means what Cancel means (sec 8.5).
	 *
	 * This grew a control the page-shaped version never had: as a page
	 * there was no X, so the only way out was the button that told the
	 * window about it. A window that hid itself without saying so would
	 * leave the app running with no terminal and no way back to one --
	 * which is the complaint that made this a window in the first place,
	 * arriving through the door the fix opened.
	 */
	void closeEvent(QCloseEvent *event) override;

private slots:
	void on_load();
	void on_save();
	void on_delete();
	void on_import_ssh_config();
	void on_open();
	void on_category_changed();
	void on_session_activated();

private:
	QWidget *build_session_page();
	QWidget *build_signpost_page(const QString &title, const QString &body_text,
	                              const QString &destination);
	void select_category(const QString &name);

	/*
	 * PuTTY keeps font selection under Window > Appearance, and so does
	 * this (sec 8.5's "borrow the shape people already know"). It is the
	 * same bssh_font_picker the Android host page embeds -- one list, both
	 * platforms (sec 9.4).
	 */
	QWidget *build_window_page();

	/*
	 * This host's terminal and connection settings (the holder,
	 * 2026-11-02): the defaults for every host above, the host's own
	 * below, and the preset it follows, if any, as a template.
	 */
	QWidget *build_terminal_page();
	void reload_templates();
	void on_template_chosen();
	void show_terminal(const bssh_profile_t &profile);
	void update_terminal_scope();

	/* What this host would have without settings of its own. */
	QJsonObject inherited_settings(const bssh_profile_t &profile) const;

	/* This host's preset with its own overrides applied (sec 10.1). */
	QJsonObject resolved_settings(const bssh_profile_t &profile) const;

	/*
	 * Repaints sec 10.1's "this field overrides its preset" badge and the
	 * revert control beside it. Called whenever the value or the host
	 * changes, because a badge that is right only when a dialog opens is
	 * a badge that lies for the rest of the session.
	 */
	void update_override_badges();

	/*
	 * Puts what this host resolves to in its font picker, and remembers
	 * what that showed, so a change to the device's defaults can tell a
	 * picker still showing them from one the user has changed.
	 */
	void show_resolved_font(const QJsonObject &resolved);
	void follow_new_defaults();
	QString m_shown_font;
	int m_shown_size = 0;
	QString m_shown_scheme;

	void reload_sessions();
	int selected_profile_id() const;

	bssh_profile_store *m_store;
	QTreeWidget *m_categories;
	QStackedWidget *m_pages;
	QLineEdit *m_host;
	QSpinBox *m_port;
	QLineEdit *m_user;
	/* The SSH Keys dialog, for m_identity. */
	void choose_own_key();
	QLineEdit *m_identity;
	QLineEdit *m_jump;
	QCheckBox *m_keep_scrollback = nullptr;
	QCheckBox *m_keep_awake = nullptr;
	QCheckBox *m_old_algorithms = nullptr;
	QCheckBox *m_forward_agent = nullptr;
	QComboBox *m_resume_session = nullptr;
	QLineEdit *m_session_name;
	QListWidget *m_sessions;
	QLineEdit *m_find = nullptr;

	/* Folders folded shut in the saved list (sec 10.5), by name. */
	QStringList m_collapsed;
	QComboBox *m_folder = nullptr;
	/*
	 * The profile being edited, whole -- not just its id.
	 *
	 * This used to be an id, and current_profile() rebuilt a bare
	 * bssh_profile_t from the text fields around it. Everything the form
	 * does NOT show was therefore dropped on every save: the preset the
	 * host follows and its per-field overrides (sec 10.1), which is a
	 * host quietly losing its settings by being opened and saved.
	 */
	bssh_profile_t m_current;
	bssh_font_picker *m_font_picker;
	bssh_preset_editor *m_preset_editor;
	QLabel *m_font_scope;
	QComboBox *m_template = nullptr;
	QToolButton *m_appearance_toggle = nullptr;
	QToolButton *m_terminal_toggle = nullptr;
	bssh_terminal_fields *m_host_fields = nullptr;
	QLabel *m_terminal_scope = nullptr;
	QPushButton *m_font_revert;
};

#endif /* BSSH_SESSION_DIALOG_H */
