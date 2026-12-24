#include "ui/touch_metrics.h"
#include "ui/host_editor.h"
#include "model/key_ring.h"

#include <QAbstractSpinBox>
#include <QCheckBox>
#include <QComboBox>

#include <QFormLayout>
#include <QLabel>

#include <QLineEdit>
#include <QPushButton>
#include <QSpinBox>
#include <QScrollArea>
#include <QVBoxLayout>

#include "model/settings_resolver.h"
#include "platform/platform.h"
#include "term/font_catalog.h"
#include "ui/font_picker.h"
#include "ui/form_wrap.h"
#include "ui/override_badge.h"
#include "ui/terminal_fields.h"

#include <QSignalBlocker>
#include <QToolButton>

#include "model/profile_store.h"

#include "term/font_catalog.h"
#include "qtkit/qtkit_finger.h"
#include "qtkit/qtkit_wheel.h"
#include "qtkit/qtkit_wrapping_label.h"

static const int BSSH_BUTTON_HEIGHT_DP = 56;

void bssh_fill_resume_choice(QComboBox *box) {
	box->setObjectName(QStringLiteral("resume_session"));
	box->addItem(QStringLiteral("Default (%1)").arg(bssh_profile_t::resume_by_default()
	                                                         ? QStringLiteral("on") : QStringLiteral("off")),
	             int(bssh_profile_t::RESUME_FOLLOW_DEFAULT));
	box->addItem(QStringLiteral("On"), int(bssh_profile_t::RESUME_ALWAYS));
	box->addItem(QStringLiteral("Off"), int(bssh_profile_t::RESUME_NEVER));
}

bssh_host_editor::bssh_host_editor(bssh_profile_store *store, QWidget *parent)
    : QWidget(parent),
      m_store(store),
      m_title(nullptr),
      m_font_scope(nullptr),
      m_font_revert(nullptr),
      m_save(nullptr),
      m_name(nullptr),
      m_identity(nullptr),
      m_jump(nullptr),
      m_biometric(nullptr),
      m_host(nullptr),
      m_user(nullptr),
      m_port(nullptr),
      m_font_picker(nullptr) {
	/*
	 * The fields scroll; the actions do not.
	 *
	 * This form needs 821px of height, and a phone has 640. Without
	 * anywhere to scroll, Qt squeezes the rows past their minimums until
	 * they overlap -- which is what a device showed: "Name" drawn on top
	 * of "TERM", a spin box across a checkbox. The buttons stay pinned to
	 * the bottom rather than becoming something to scroll down to, for
	 * the same reason they are stacked full-width: a phone is held in one
	 * hand and the bottom is what the thumb reaches.
	 */
	QVBoxLayout *outer = new QVBoxLayout(this);
	outer->setContentsMargins(0, 0, 0, 0);
	outer->setSpacing(0);

	QWidget *content = new QWidget(this);
	QVBoxLayout *body = new QVBoxLayout(content);
	body->setContentsMargins(16, 16, 16, 16);
	body->setSpacing(12);

	QScrollArea *scroll = new QScrollArea(this);
	scroll->setWidget(content);
	scroll->setWidgetResizable(true);
	scroll->setFrameShape(QFrame::NoFrame);

	/* Sideways scrolling would mean something above is too wide, which is
	 * a bug rather than something to let the user work around. */
	scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
	qtkit_scroll_by_finger(scroll);   /* a page: qtkit takes lists alone */
	outer->addWidget(scroll, 1);

	m_title = new QLabel(QStringLiteral("Add host"), this);
	QFont title_font = bssh_scaled_font(m_title->font(), 1.4);
	title_font.setBold(true);
	m_title->setFont(title_font);
	body->addWidget(m_title);

	QFormLayout *form = new QFormLayout();
	form->setSpacing(12);
	form->setFieldGrowthPolicy(QFormLayout::ExpandingFieldsGrow);

	m_host = new QLineEdit(this);
	bssh_plain_text_field(m_host);
	m_host->setPlaceholderText(QStringLiteral("example.com or 10.0.0.42"));
	m_host->setMinimumHeight(BSSH_TOUCH_TARGET_DP);

	m_user = new QLineEdit(this);
	bssh_plain_text_field(m_user);
	m_user->setPlaceholderText(QStringLiteral("root"));
	m_user->setMinimumHeight(BSSH_TOUCH_TARGET_DP);

	m_port = new QSpinBox(this);
	m_port->setRange(1, 65535);
	m_port->setValue(22);
	m_port->setMinimumHeight(BSSH_TOUCH_TARGET_DP);

	m_name = new QLineEdit(this);
	m_name->setPlaceholderText(QStringLiteral("optional"));
	m_name->setMinimumHeight(BSSH_TOUCH_TARGET_DP);

	/*
	 * The key this host should be offered, which is what an imported
	 * OpenSSH IdentityFile lands in (sec 10.5). Blank means the default
	 * identities, which is what almost everyone wants -- so the
	 * placeholder says that rather than leaving an empty box looking like
	 * something unfinished.
	 *
	 * Chosen, not typed: a phone has no key file to name. What there is
	 * are BeerSSH's own keys (sec 11), made or imported under Settings,
	 * SSH keys -- and a path, where an OpenSSH import (sec 10.5) put one
	 * here, kept as a row of its own so that editing the host does not
	 * lose it.
	 */
	m_identity = new QComboBox(this);
	m_identity->setObjectName(QStringLiteral("host_key"));
	m_identity->setAccessibleName(QStringLiteral("Key"));
	m_identity->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
	m_identity->setMinimumHeight(BSSH_TOUCH_TARGET_DP);

	/*
	 * The bastion, if this host sits behind one (sec 10.5). Blank is a
	 * direct connection, which is what nearly every host is, so the
	 * placeholder says so rather than leaving a box that looks like a
	 * missing answer.
	 *
	 * Spelled the way OpenSSH spells it, because that is what the person
	 * filling this in has already typed after -J or pasted out of a
	 * config file, and because an import (sec 10.5) puts that exact
	 * string here.
	 */
	m_jump = new QLineEdit(this);
	bssh_plain_text_field(m_jump);
	m_jump->setPlaceholderText(QStringLiteral("direct"));
	m_jump->setMinimumHeight(BSSH_TOUCH_TARGET_DP);

	/*
	 * Host first, because it is the only field that must be filled in.
	 * The name is last and optional: making someone name a thing before
	 * they can connect to it is a form asking for tidiness rather than
	 * for what it needs.
	 */
	form->addRow(QStringLiteral("Host"), m_host);
	form->addRow(QStringLiteral("User"), m_user);
	form->addRow(QStringLiteral("Port"), m_port);
	form->addRow(QStringLiteral("Name"), m_name);

	/*
	 * The folder it is listed under (sec 10.5), after the name because it
	 * is the same kind of thing: how the host is found, not how it
	 * connects. Editable, offering the folders that exist.
	 */
	m_folder = new QComboBox(this);
	m_folder->setEditable(true);
	m_folder->setObjectName(QStringLiteral("host_folder"));
	m_folder->lineEdit()->setPlaceholderText(QStringLiteral("none"));
	m_folder->setAccessibleName(QStringLiteral("Folder"));
	m_folder->lineEdit()->setAccessibleName(QStringLiteral("Folder"));
	m_folder->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
	form->addRow(QStringLiteral("Folder"), m_folder);
	form->addRow(QStringLiteral("Key"), m_identity);
	form->addRow(QStringLiteral("Via"), m_jump);

#ifdef BSSH_FUZZNET
	/*
	 * Over fuzznet rather than SSH (sec 5.6): a host running beersshd
	 * --fuzznet --sessions, at the host and UDP port above, this device
	 * paired to it. The image is what the pairing ends with
	 * (`beersshd --fuzznet --device-image=...`), pasted here once and kept
	 * in the secret store -- a password field, since it is the device's keys.
	 * Left empty on an edit, the stored one stays.
	 */
	m_fuzznet = new QCheckBox(QStringLiteral("Reach over fuzznet, keeping the session"), this);
	m_fuzznet->setObjectName(QStringLiteral("host_fuzznet"));
	m_fuzznet->setMinimumHeight(BSSH_TOUCH_TARGET_DP);
	m_fuzznet_image = new QLineEdit(this);
	m_fuzznet_image->setObjectName(QStringLiteral("host_fuzznet_image"));
	m_fuzznet_image->setEchoMode(QLineEdit::Password);
	m_fuzznet_image->setPlaceholderText(QStringLiteral("device image, FZD1:..."));
	m_fuzznet_image->setAccessibleName(QStringLiteral("Fuzznet device image"));
	m_fuzznet_image->setMinimumHeight(BSSH_TOUCH_TARGET_DP);
	m_fuzznet_image->setEnabled(false);
	connect(m_fuzznet, &QCheckBox::toggled, m_fuzznet_image, &QWidget::setEnabled);
	form->addRow(QString(), m_fuzznet);
	form->addRow(QStringLiteral("Device"), m_fuzznet_image);
#endif
	body->addLayout(form);

	/*
	 * Where the room is short the label goes ABOVE its field rather than
	 * beside it, and ui/form_wrap.h holds why and at what width.
	 *
	 * The measurement this page supplied: two columns at 320dp took 88 of
	 * the 306 the scroll area leaves for the label column, and the sample
	 * host's "nabbe@bastion.internal.example.com:2222" arrived in 218px
	 * of the 245 its own text needs.
	 *
	 * WrapAllRows rather than the settings page's WrapLongRows, and the
	 * difference is the same distinction: WrapLongRows wraps a row whose
	 * MINIMUM will not fit, and a field willing to scroll its own text
	 * has a small minimum, so it would never fire here. That page's
	 * fields hold chords from a fixed table and can state what they
	 * need; these cannot.
	 *
	 * Watched rather than set once, because the width changes under the
	 * page: a foldable unfolds, a desktop window is dragged.
	 */
	bssh_watch_form_width(form, this);

	/*
	 * sec 11's per-host biometric release, and it is on the page only
	 * where the device can actually raise a prompt.
	 *
	 * ABSENT rather than disabled, which is the same rule that keeps the
	 * hide-from-screenshots checkbox off the desktop settings page: a
	 * control promising a fingerprint dialog to a device with no reader
	 * -- or with a reader and nothing enrolled -- is a promise the app
	 * cannot keep, and the user who ticks it has made their own stored
	 * password unreachable.
	 *
	 * Per host because the question is about trust in one machine, which
	 * is the same reasoning sec 7.1 gives for OSC 52's write half being
	 * a per-host setting. Off by default for the reason sec 11 gives:
	 * the fallback is the typed password, so this adds a lock rather
	 * than removing one, and nobody should acquire it without asking.
	 */
	m_biometric = nullptr;
	if (bssh_platform::instance() && bssh_platform::instance()->has_biometric()) {
		m_biometric = new QCheckBox(
		        QStringLiteral("Ask for a fingerprint first"), this);
		m_biometric->setMinimumHeight(BSSH_TOUCH_TARGET_DP);
		body->addWidget(m_biometric);

		/* What it guards goes under it, where it can wrap: a checkbox
		 * does not, and the whole sentence was wider than a phone. */
		body->addWidget(qtkit_note(
		        QStringLiteral("Before the saved password or one of BeerSSH's own keys is used."),
		        this));
	}

	/* A phone is where a connection drops, so this is where it matters most. */
	QLabel *resume_label = new QLabel(QStringLiteral("Keep the shell on the server"), this);
	body->addWidget(resume_label);
	m_resume_session = new QComboBox(this);
	bssh_fill_resume_choice(m_resume_session);
	/*
	 * Named by the question rather than by its current answer: a screen
	 * reader had "Default (on)" here and, under Qt 6.12 on the Windows
	 * job, "empty" (2026-11-17). The buddy for Alt+letter and Windows'
	 * name; the accessible name as well, since Linux names a combo box
	 * by a label relation this Qt did not report for a buddy alone. The
	 * session dialog's form row names its copy by itself.
	 */
	resume_label->setBuddy(m_resume_session);
	m_resume_session->setAccessibleName(resume_label->text());
	m_resume_session->setMinimumHeight(BSSH_TOUCH_TARGET_DP);
	body->addWidget(m_resume_session);
	body->addWidget(qtkit_note(
	        QStringLiteral("Where the host has beerssh-session, a dropped connection comes back "
	                        "to the same shell. Elsewhere it makes no difference."),
	        this));

	m_old_algorithms = new QCheckBox(QStringLiteral("Allow old algorithms"), this);
	m_old_algorithms->setObjectName(QStringLiteral("old_algorithms"));
	m_old_algorithms->setMinimumHeight(BSSH_TOUCH_TARGET_DP);
	body->addWidget(m_old_algorithms);
	body->addWidget(qtkit_note(
	        QStringLiteral("For equipment that speaks nothing newer. They are weak, and used "
	                        "only where the server has nothing better."),
	        this));

	/* Off unless asked for; the keys are this host's own (ssh/agent_forward.h). */
	m_forward_agent = new QCheckBox(QStringLiteral("Forward the agent"), this);
	m_forward_agent->setObjectName(QStringLiteral("forward_agent"));
	m_forward_agent->setMinimumHeight(BSSH_TOUCH_TARGET_DP);
	body->addWidget(m_forward_agent);
	body->addWidget(qtkit_note(
	        QStringLiteral("A shell there may use this host's SSH keys, for git or ssh "
	                        "onwards. Whoever is root there can use them too, while "
	                        "connected."),
	        this));

	/* Per host and off unless asked for; see bssh_kept_scrollback. */
	m_keep_scrollback = new QCheckBox(QStringLiteral("Keep this host's scrollback after closing"),
	                                  this);
	m_keep_scrollback->setObjectName(QStringLiteral("keep_scrollback"));
	m_keep_scrollback->setMinimumHeight(BSSH_TOUCH_TARGET_DP);
	body->addWidget(m_keep_scrollback);
	body->addWidget(qtkit_note(
	        QStringLiteral("Saved unencrypted in your settings folder, readable only by "
	                        "you -- including anything that was on screen, a password "
	                        "typed at the wrong prompt too."),
	        this));

	/*
	 * The same picker the desktop dialog embeds, sized for touch (sec
	 * 9.4: one list on both platforms). It is on the host page rather
	 * than behind a settings screen because on a phone this IS the
	 * settings screen -- there is no second window to put it in.
	 */
	m_font_picker = new bssh_font_picker(this);
	m_font_picker->set_touch_sized(true);
	body->addWidget(m_font_picker);

	/*
	 * Line the picker's label column up with this form's (sec 8.5).
	 *
	 * They already agreed, and only by accident: this form's widest label
	 * is "Key file" and the picker's is "Colours", which happen to be
	 * within a few pixels of each other. Rename either -- or translate
	 * the app -- and the page grows a second left edge, which is exactly
	 * the defect the preset editor had and which took measuring a
	 * screenshot to see. An accident that looks like a decision is worth
	 * turning into one.
	 */
	bssh_font_picker::align_labels(form, m_font_picker);

	/*
	 * sec 10.1's badge and revert, the same pair the desktop Window page
	 * carries. Without it "this host looks different from the others" and
	 * "this host overrides its preset" are the same observation, and the
	 * only way back to following the preset is deleting the host and
	 * adding it again.
	 */
	m_font_scope = qtkit_note(QString(), this);
	/* The badge is rich ("<b>Overrides ...</b>") and escapes the names it quotes. */
	m_font_scope->setTextFormat(Qt::RichText);

	/*
	 * By NAME, so a test can ask this page what its badge says rather
	 * than guessing which QLabel it is. findChild order is not a
	 * contract; an object name is.
	 */
	m_font_scope->setObjectName(QStringLiteral("host_font_scope"));
	body->addWidget(m_font_scope);

	m_font_revert = new QPushButton(QStringLiteral("Use the preset's font and colours"), this);
	m_font_revert->setMinimumHeight(BSSH_TOUCH_TARGET_DP);
	body->addWidget(m_font_revert);
	/*
	 * The badge follows the picker. It did not: nothing connected these
	 * on the touch page, so choosing a font left the badge saying
	 * "Following preset X" while profile() went on to write a font
	 * override -- the screen and the store disagreeing, which is the one
	 * thing this badge exists to prevent. The revert button was hidden
	 * too, so the override just made was unreachable until the page was
	 * left and reopened. The desktop dialog has always had this.
	 */
	connect(m_font_picker, &bssh_font_picker::font_chosen,
	         this, [this] { update_override_badge(); });
	connect(m_font_picker, &bssh_font_picker::scheme_chosen,
	         this, [this] { update_override_badge(); });

	connect(m_font_revert, &QPushButton::clicked,
	         this, &bssh_host_editor::revert_font_to_preset);

	/*
	 * TERM, scrollback, the cursor, keepalive and the rest of this host's
	 * own, and the preset it follows as a template -- closed, since nearly
	 * every host has what every host on this device has (the holder,
	 * 2026-11-02), and those are on the settings page.
	 */
	QWidget *own = bssh_foldable(body, QStringLiteral("Terminal settings for this host"),
	                             this, &m_terminal_toggle);
	m_terminal_toggle->setObjectName(QStringLiteral("host_terminal_toggle"));
	m_terminal_toggle->setMinimumHeight(BSSH_TOUCH_TARGET_DP);
	QVBoxLayout *inside = qobject_cast<QVBoxLayout *>(own->layout());
	QFormLayout *choice = new QFormLayout();
	m_template = new QComboBox(own);
	m_template->setObjectName(QStringLiteral("host_template"));
	choice->addRow(QStringLiteral("Template"), m_template);
	inside->addLayout(choice);
	reload_templates();
	connect(m_template, &QComboBox::currentIndexChanged,
	         this, &bssh_host_editor::on_template_chosen);
	m_host_fields = new bssh_terminal_fields(own);
	m_host_fields->setObjectName(QStringLiteral("host_terminal_fields"));
	inside->addWidget(m_host_fields);
	bssh_watch_form_width(m_host_fields->form(), this);

	body->addStretch(1);
	qtkit_attach_notes(body);

	m_save = new QPushButton(QStringLiteral("Add host"), this);
	QPushButton *cancel = new QPushButton(QStringLiteral("Cancel"), this);
	m_save->setMinimumHeight(BSSH_BUTTON_HEIGHT_DP);
	cancel->setMinimumHeight(BSSH_BUTTON_HEIGHT_DP);
	m_save->setDefault(true);
	/* Which a dialog does for its default button, and a page does not: drawn
	 * as the one Enter presses, it was not. The fields that are lists keep
	 * Enter for choosing. */
	for (QLineEdit *field : findChildren<QLineEdit *>()) {
		if (qobject_cast<QComboBox *>(field->parentWidget()) || qobject_cast<QAbstractSpinBox *>(field->parentWidget()))
			continue;
		connect(field, &QLineEdit::returnPressed, m_save, [this] { m_save->click(); });
	}

	/*
	 * Full-width and stacked rather than a right-aligned row: a phone is
	 * held in one hand, and the reachable part of the screen is the
	 * bottom, not its right-hand corner.
	 */
	QWidget *actions = new QWidget(this);
	QVBoxLayout *action_row = new QVBoxLayout(actions);
	action_row->setContentsMargins(16, 8, 16, 16);
	action_row->setSpacing(8);
	action_row->addWidget(m_save);
	action_row->addWidget(cancel);
	outer->addWidget(actions, 0);

	connect(m_save, &QPushButton::clicked, this, [this] {
		const bssh_profile_t edited = profile();
		if (!edited.is_valid()) {
			/* Nothing to save, and saying so beats saving an empty row. */
			m_host->setFocus();
			return;
		}
		emit save_requested(edited);
	});
	connect(cancel, &QPushButton::clicked, this, &bssh_host_editor::cancelled);

	/*
	 * The floor, for everything on the page at once (sec 6.2). This form
	 * is touch-only -- the desktop reaches the same profile through the
	 * PuTTY-shaped dialog (sec 8.5) -- so there is no condition to ask.
	 */
	bssh_apply_touch_heights(this, true);

	/*
	 * And the wheel scrolls this page rather than changing whatever
	 * control the pointer is over. Last, because it walks the form
	 * and the form has to exist.
	 */
	qtkit_wheel_to_page(this);

}

void bssh_host_editor::set_profile(const bssh_profile_t &profile) {
	m_profile = profile;

	m_host->setText(profile.host);
	m_user->setText(profile.user);
	m_port->setValue(profile.port);
	m_name->setText(profile.name);

	m_folder->clear();
	m_folder->addItem(QString());
	if (m_store) m_folder->addItems(m_store->folders());
	m_folder->setCurrentText(profile.folder);
	fill_keys(profile.identity_file);
	m_jump->setText(profile.proxy_jump);
	if (m_fuzznet) {
		m_fuzznet->setChecked(profile.fuzznet);
		m_fuzznet_image->clear();
		m_fuzznet_image->setPlaceholderText(profile.fuzznet ? QStringLiteral("kept; paste another to replace it")
		                                                    : QStringLiteral("device image, FZD1:..."));
	}
	if (m_biometric) m_biometric->setChecked(profile.require_biometric);
	m_keep_scrollback->setChecked(profile.keep_scrollback);
	m_resume_session->setCurrentIndex(m_resume_session->findData(int(profile.resume_choice)));
	m_old_algorithms->setChecked(profile.old_algorithms);
	m_forward_agent->setChecked(profile.forward_agent);

	const QJsonObject resolved = resolved_settings();

	m_font_picker->set_font_choice(
	        resolved.value(QStringLiteral("font_family")).toString(),
	        resolved.value(QStringLiteral("font_size")).toInt());
	m_font_picker->set_scheme(resolved.value(QStringLiteral("colour_scheme")).toString());
	m_shown = { m_font_picker->font_id(), m_font_picker->point_size(), m_font_picker->scheme_id() };

	reload_templates();
	m_host_fields->set_source_name(profile.preset_id ? QStringLiteral("the template")
	                                                 : QStringLiteral("this device's default"));
	m_host_fields->show_settings(bssh_inherited_settings(m_store, profile), profile.overrides);
	bool own_terminal = profile.preset_id != 0;
	for (const QString &key : bssh_terminal_fields::keys())
		own_terminal = own_terminal || profile.overrides.contains(key);
	m_terminal_toggle->setChecked(own_terminal);

	update_override_badge();
	m_host->setFocus();
}

void bssh_host_editor::reload_templates() {
	if (!m_template) return;
	const QSignalBlocker quiet(m_template);
	m_template->clear();
	m_template->addItem(QStringLiteral("None"), 0);
	if (m_store) {
		for (const bssh_preset_t &preset : m_store->presets())
			m_template->addItem(preset.name, preset.id);
	}
	const int at = m_template->findData(m_profile.preset_id);
	m_template->setCurrentIndex(at < 0 ? 0 : at);
}

void bssh_host_editor::on_template_chosen() {
	/*
	 * What was chosen here stays this host's own; the rest now comes from
	 * the template chosen. profile() takes the template from m_profile,
	 * not from the list, so the appearance half is measured against the
	 * template it had.
	 */
	m_profile = profile();
	m_profile.preset_id = m_template->currentData().toInt();
	const QJsonObject resolved = resolved_settings();
	m_font_picker->set_font_choice(resolved.value(QStringLiteral("font_family")).toString(),
	                                resolved.value(QStringLiteral("font_size")).toInt());
	m_font_picker->set_scheme(resolved.value(QStringLiteral("colour_scheme")).toString());
	m_shown = { m_font_picker->font_id(), m_font_picker->point_size(), m_font_picker->scheme_id() };
	m_host_fields->set_source_name(m_profile.preset_id ? QStringLiteral("the template")
	                                                   : QStringLiteral("this device's default"));
	m_host_fields->show_settings(bssh_inherited_settings(m_store, m_profile), m_profile.overrides);
	update_override_badge();
}

/*
 * All three layers (sec 10.1), which is what this page used to skip.
 *
 * It resolved against the app defaults alone -- correct back when this
 * page could only ADD a host, and wrong the moment it could open one that
 * follows a preset: the picker then showed a font the host does not
 * render in, and the obvious way to "fix" that is to choose the font you
 * can see, which writes an override pinning it and quietly stops the host
 * following its preset at all.
 */
QJsonObject bssh_host_editor::resolved_settings() const {
	if (!m_store || m_profile.preset_id == 0)
		return bssh_settings_resolver::for_host(nullptr, m_profile.overrides);

	const bssh_preset_t preset = m_store->preset(m_profile.preset_id);
	return bssh_settings_resolver::for_host(&preset, m_profile.overrides);
}

void bssh_host_editor::set_editing(bool editing) {
	if (m_title) m_title->setText(editing ? QStringLiteral("Edit host")
	                                      : QStringLiteral("Add host"));
	if (m_save) m_save->setText(editing ? QStringLiteral("Save")
	                                    : QStringLiteral("Add host"));
}

void bssh_host_editor::update_override_badge() {
	if (!m_font_scope || !m_font_revert) return;

	/*
	 * Only meaningful once a host exists and follows something. While
	 * ADDING one there is nothing to be following or overriding yet, so
	 * saying either would be noise and a revert button would have nothing
	 * to revert to.
	 */
	if (!m_store || m_profile.id == 0) {
		m_font_scope->setVisible(false);
		m_font_revert->setVisible(false);
		return;
	}

	const bssh_override_badge_t badge = bssh_appearance_override_badge(
	        m_store, m_profile,
	        { m_font_picker->font_id(), m_font_picker->point_size(), m_font_picker->scheme_id() },
	        m_shown);

	m_font_scope->setText(badge.text);
	m_font_scope->setVisible(true);
	m_font_revert->setVisible(badge.overridden);
	/* Most hosts follow no preset, and "the preset's" named nothing. */
	m_font_revert->setText(m_profile.preset_id ? QStringLiteral("Use the preset's font and colours")
	                                           : QStringLiteral("Use the default font and colours"));
}

void bssh_host_editor::revert_font_to_preset() {
	m_profile.overrides =
	        bssh_settings_resolver::revert_field(m_profile.overrides,
	                                              QStringLiteral("font_family"));
	m_profile.overrides =
	        bssh_settings_resolver::revert_field(m_profile.overrides,
	                                              QStringLiteral("font_size"));
	m_profile.overrides =
	        bssh_settings_resolver::revert_field(m_profile.overrides,
	                                              QStringLiteral("colour_scheme"));

	const QJsonObject resolved = resolved_settings();
	m_font_picker->set_font_choice(
	        resolved.value(QStringLiteral("font_family")).toString(),
	        resolved.value(QStringLiteral("font_size")).toInt());
	m_font_picker->set_scheme(resolved.value(QStringLiteral("colour_scheme")).toString());
	m_shown = { m_font_picker->font_id(), m_font_picker->point_size(), m_font_picker->scheme_id() };

	update_override_badge();
}

void bssh_host_editor::fill_keys(const QString &identity) {
	m_identity->clear();
	m_identity->addItem(QStringLiteral("Any of your keys"), QString());
	for (const bssh_ring_key_t &key : bssh_ring_keys())
		m_identity->addItem(key.name, bssh_ring_reference(key.name));

	int at = m_identity->findData(identity);
	if (at < 0) {
		const QString name = bssh_ring_name_in(identity);
		m_identity->addItem(name.isEmpty() ? identity
		                                   : QStringLiteral("%1 (not on this device)").arg(name),
		                    identity);
		at = m_identity->count() - 1;
	}
	m_identity->setCurrentIndex(at);
}

QString bssh_host_editor::fuzznet_image() const {
	if (!m_fuzznet || !m_fuzznet->isChecked()) return QString();
	const QString image = m_fuzznet_image->text().trimmed();
	return image.startsWith(QLatin1String("FZD1:")) ? image : QString();
}

bssh_profile_t bssh_host_editor::profile() const {
	bssh_profile_t edited = m_profile;

	edited.host = m_host->text().trimmed();
	edited.user = m_user->text().trimmed();
	edited.port = static_cast<quint16>(m_port->value());
	edited.name = m_name->text().trimmed();
	edited.folder = m_folder->currentText().trimmed();
	edited.identity_file = m_identity->currentData().toString();
	edited.proxy_jump = m_jump->text().trimmed();
	/* Over fuzznet only with a device to speak as: one kept, or one pasted now. */
	if (m_fuzznet)
		edited.fuzznet = m_fuzznet->isChecked() && (m_profile.fuzznet || !fuzznet_image().isEmpty());

	/*
	 * Left as it was found where the control is absent, never forced to
	 * false. A profile synced from a phone that HAS a reader keeps its
	 * setting when it is edited on a machine that does not -- otherwise
	 * opening the host on a desktop would quietly disarm it, and the
	 * user would learn that by finding the lock gone.
	 */
	if (m_biometric) edited.require_biometric = m_biometric->isChecked();
	edited.keep_scrollback = m_keep_scrollback->isChecked();
	edited.resume_choice = bssh_profile_t::resume_choice_t(m_resume_session->currentData().toInt());
	edited.old_algorithms = m_old_algorithms->isChecked();
	edited.forward_agent = m_forward_agent->isChecked();

	/*
	 * Sparse appearance overrides, computed by the same function the
	 * desktop dialog uses so the two cannot drift (sec 10.1).
	 */
	edited.overrides = bssh_appearance_overrides(
	        m_store, edited,
	        { m_font_picker->font_id(), m_font_picker->point_size(), m_font_picker->scheme_id() },
	        m_shown);
	if (m_host_fields)
		edited.overrides = bssh_terminal_overrides(edited, m_host_fields->chosen_values());

	/* An unnamed host is named after itself, so the list never shows a
	 * blank row. */
	if (edited.name.isEmpty()) edited.name = edited.host;

	return edited;
}
