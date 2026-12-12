#ifndef BSSH_HOST_EDITOR_H
#define BSSH_HOST_EDITOR_H

#include "ui/override_badge.h"
#include <QWidget>

#include <QJsonObject>

#include "model/profile.h"

class QCheckBox;
class QComboBox;

class QLabel;
class QLineEdit;
class QPushButton;
class QSpinBox;
class bssh_font_picker;
class bssh_terminal_fields;
class QToolButton;
class bssh_profile_store;

/* The three answers to keeping a shell, for both host editors (sec 5.6). */
void bssh_fill_resume_choice(QComboBox *box);

/*
 * bssh_host_editor -- adding or editing a host, on touch (project.md
 * sec 8.5).
 *
 * A full-screen page, not a dialog. The first Android build used a
 * QInputDialog here, and driving it on a device showed exactly what sec
 * 8.5 warns about: a small floating box with a single cramped line edit,
 * in the middle of a screen the user is holding in one hand. It worked,
 * which is the problem -- it is the desktop idiom surviving into the
 * mobile front door because nobody looked at it.
 *
 * The desktop keeps the PuTTY-shaped Session page for the same job. Same
 * profile, same store, different shape, exactly as the front doors
 * themselves differ.
 */
class bssh_host_editor : public QWidget {
	Q_OBJECT

public:
	/*
	 * The store is not optional in practice, however it looks: without it
	 * this page cannot see which preset a host follows, so it resolves
	 * against the app defaults and shows a font the host does not use
	 * (sec 10.1). It defaults to null only so the tests can build a bare
	 * editor for the fields that do not need one.
	 */
	explicit bssh_host_editor(bssh_profile_store *store = nullptr,
	                           QWidget *parent = nullptr);

	/* Empty profile to add; an existing one to edit. */
	void set_profile(const bssh_profile_t &profile);

	/*
	 * What the fields currently describe. Invalid (empty host) when there
	 * is nothing worth saving, which is what the caller checks rather
	 * than the editor refusing to be read.
	 */
	bssh_profile_t profile() const;

	/* Add or Edit -- the heading and the save button both say which. */
	void set_editing(bool editing);

	/*
	 * A device image pasted for a host reached over fuzznet (sec 5.6), for
	 * the caller to put in the secret store once the host has an id; empty
	 * when none was pasted, or what was pasted is not one. The image is the
	 * device's keys, so it never goes into the profile.
	 */
	QString fuzznet_image() const;

signals:
	void save_requested(const bssh_profile_t &profile);
	void cancelled();

private slots:
	/*
	 * Drops the font override rather than copying the preset's current
	 * value into it (sec 10.1). Copying stops following the preset the
	 * next time it changes, which is exactly what the user asked to undo.
	 */
	void revert_font_to_preset();

private:
	/* The three layers this host resolves through (sec 10.1). */
	QJsonObject resolved_settings() const;
	void update_override_badge();

	bssh_profile_store *m_store;
	bssh_profile_t m_profile;
	QLabel *m_title;
	QLabel *m_font_scope;
	QPushButton *m_font_revert;

	/* What the picker was set to show, so a pick is told from the inherited value it shows. */
	bssh_appearance_pick_t m_shown;
	QPushButton *m_save;
	QLineEdit *m_name;
	QComboBox *m_folder = nullptr;
	/* The key: the default ones, one of BeerSSH's own, or a file an
	 * import named. */
	QComboBox *m_identity;
	void fill_keys(const QString &identity);
	QLineEdit *m_jump;
	/* Reached over fuzznet, and the device image pasted; null where fuzznet is not built. */
	QCheckBox *m_fuzznet = nullptr;
	QLineEdit *m_fuzznet_image = nullptr;

	/*
	 * sec 11's per-host biometric release, or nullptr where the device
	 * cannot raise a prompt. Absent rather than disabled: a control that
	 * promises a fingerprint dialog a device has no reader for is the
	 * dishonesty sec 11 forbids, and it is the same rule that keeps the
	 * screenshot setting off the desktop page.
	 */
	QCheckBox *m_biometric;
	QCheckBox *m_keep_scrollback = nullptr;
	QComboBox *m_resume_session = nullptr;
	QCheckBox *m_old_algorithms = nullptr;
	QCheckBox *m_forward_agent = nullptr;
	QLineEdit *m_host;
	QLineEdit *m_user;
	QSpinBox *m_port;
	bssh_font_picker *m_font_picker;

	/* This host's terminal settings and the preset it follows as a
	 * template (the holder, 2026-11-02), folded away until opened. */
	QComboBox *m_template = nullptr;
	bssh_terminal_fields *m_host_fields = nullptr;
	QToolButton *m_terminal_toggle = nullptr;
	void reload_templates();
	void on_template_chosen();
};

#endif /* BSSH_HOST_EDITOR_H */
