#include "ui/session_dialog.h"
#include "ui/heading_label.h"
#include "ui/touch_metrics.h"
#include "model/key_ring.h"
#include "model/session_registry.h"
#include "ui/key_page.h"
#include "ui/password_prompt.h"

#include "ui/host_editor.h"

#include <QCloseEvent>
#include <QSignalBlocker>
#include <QToolButton>

#include "ui/ssh_config_import.h"

#include "model/settings_resolver.h"
#include "platform/platform.h"
#include "term/colour_scheme.h"
#include "term/font_catalog.h"
#include "ui/font_picker.h"
#include "ui/override_badge.h"
#include "ui/app_settings_view.h"
#include "ui/licences_view.h"
#include "ui/preset_editor.h"
#include "ui/terminal_fields.h"
#include "ui/form_wrap.h"

#include <QDir>
#include <QDialog>
#include <QDialogButtonBox>
#include <QFileDialog>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QLabel>

#include <QCheckBox>
#include <QComboBox>
#include <QLineEdit>
#include <QFormLayout>
#include <QListWidget>
#include <QMessageBox>
#include <QPushButton>
#include <QSpinBox>
#include <QStackedWidget>
#include <QTreeWidget>
#include <QVBoxLayout>

#include "model/profile_store.h"
#include "qtkit/qtkit_list.h"
#include "qtkit/qtkit_wrapping_label.h"

void bssh_session_dialog::choose_own_key() {
	QDialog dialog(this);
	dialog.setWindowTitle(QStringLiteral("SSH Keys"));
	QVBoxLayout *column = new QVBoxLayout(&dialog);
	bssh_key_page *keys = new bssh_key_page([&dialog] { return bssh_unlock_secret_store(&dialog); },
	                                        &dialog);
	keys->set_choosing(true);
	keys->set_registry(bssh_session_registry::shared());
	column->addWidget(keys);
	QDialogButtonBox *close = new QDialogButtonBox(QDialogButtonBox::Close, &dialog);
	column->addWidget(close);
	connect(close, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
	connect(keys, &bssh_key_page::key_chosen, &dialog, [this, &dialog](const QString &name) {
		m_identity->setText(bssh_ring_reference(name));
		dialog.accept();
	});
	dialog.resize(480, 360);
	dialog.exec();
}

bssh_session_dialog::bssh_session_dialog(bssh_profile_store *store, QWidget *parent)
    : QWidget(parent),
      m_store(store),
      m_categories(nullptr),
      m_pages(nullptr),
      m_host(nullptr),
      m_port(nullptr),
      m_user(nullptr),
      m_identity(nullptr),
      m_jump(nullptr),
      m_session_name(nullptr),
      m_sessions(nullptr),
      m_font_picker(nullptr),
      m_preset_editor(nullptr),
      m_font_scope(nullptr),
      m_font_revert(nullptr) {
	setWindowTitle(QStringLiteral("BeerSSH Configuration"));

	/*
	 * The session list is rebuilt from the store rather than edited
	 * alongside it -- sec 8.4's rule for the tab bar and the registry,
	 * which applies to every view onto a shared thing. It was rebuilt
	 * only from this dialog's own saves, so with two windows open a host
	 * added or deleted in one left the other's list stale, and that
	 * window's next save wrote from a list the store no longer matched.
	 *
	 * The SELECTION is carried across, because this reload can now be
	 * caused by somebody else: a list that jumps under the user's cursor
	 * because another window saved is a new annoyance in place of an old
	 * staleness. The form is unaffected either way -- it is driven by
	 * m_current, which reload_sessions does not touch.
	 */
	if (m_store) {
		connect(m_store, &bssh_profile_store::changed, this, [this] {
			const int selected = m_sessions && m_sessions->currentItem()
			        ? m_sessions->currentItem()->data(Qt::UserRole).toInt()
			        : 0;

			reload_sessions();

			if (selected <= 0 || !m_sessions) return;
			for (int i = 0; i < m_sessions->count(); ++i) {
				if (m_sessions->item(i)->data(Qt::UserRole).toInt() == selected) {
					m_sessions->setCurrentRow(i);
					return;
				}
			}
		});
	}

	QHBoxLayout *columns = new QHBoxLayout(this);

	/*
	 * The category tree, left, exactly where PuTTY puts it. Its width is
	 * fixed rather than stretchy for the same reason PuTTY's is: the
	 * category names are short and known, and a tree that grows with the
	 * window wastes the space the settings need.
	 */
	m_categories = new QTreeWidget(this);
	m_categories->setHeaderLabel(QStringLiteral("Category:"));
	m_categories->setMaximumWidth(190);
	m_categories->setMinimumWidth(150);

	QTreeWidgetItem *session = new QTreeWidgetItem(m_categories,
	        QStringList(QStringLiteral("Session")));
	/*
	 * "Appearance", not "Window". The page has always been headed
	 * Appearance and holds the font, its size and the colours; the tree
	 * said Window, so the two words disagreed and the category named
	 * something the page does not set. PuTTY nests Appearance UNDER
	 * Window, which needs a sub-tree to be worth doing -- one accurate
	 * word is better than two that argue.
	 */
	QTreeWidgetItem *window = new QTreeWidgetItem(m_categories,
	        QStringList(QStringLiteral("Appearance")));
	/*
	 * Not a category PuTTY has, because presets are not a concept PuTTY
	 * has (sec 10). It sits at the top level rather than under Session
	 * because a preset is not a property of the session being opened --
	 * it is the thing many sessions share.
	 */
	/*
	 * TERM, scrollback, the cursor, keepalive and the rest, for every host
	 * and for this one -- beside Appearance, which does the same for the
	 * font (the holder, 2026-11-02).
	 */
	QTreeWidgetItem *terminal = new QTreeWidgetItem(m_categories,
	        QStringList(QStringLiteral("Terminal")));


	/*
	 * sec 9.4's Open Source Licences screen. A category rather than an
	 * About button, because what it holds is not a boast about this app
	 * but a list of other people's terms, and those belong where settings
	 * are read rather than behind a splash.
	 */
	QTreeWidgetItem *application = new QTreeWidgetItem(m_categories,
	        QStringList(QStringLiteral("This device")));

	/*
	 * Last but the licences: most people never make a preset (the holder,
	 * 2026-11-02), and everything they set is on the pages above. A
	 * preset is a template a host can follow, chosen on Terminal.
	 */
	QTreeWidgetItem *presets = new QTreeWidgetItem(m_categories,
	        QStringList(QStringLiteral("Presets")));

	QTreeWidgetItem *licences = new QTreeWidgetItem(m_categories,
	        QStringList(QStringLiteral("Licences")));
	/*
	 * No SSH child any more. It was a signpost -- prose about keys and a
	 * button to the Session page -- and what it explained belongs beside
	 * the key field it is explaining, which is where it is now. A
	 * category that sets nothing is a category that reads as unfinished,
	 * and this one could not be given settings because it had none to
	 * give: the key is per host and lives on Session, and keepalive and
	 * compression are per preset and live on Presets.
	 */

	m_pages = new QStackedWidget(this);
	m_pages->addWidget(build_session_page());
	/*
	 * No Terminal or Connection category any more (the holder's choice,
	 * 2026-10-10). They were the preset editor below showing a slice of
	 * its fields each, so three categories edited one thing and read, in
	 * the holder's words, as doing almost the same thing. Presets is the
	 * one place, its fields under Terminal and Connection headings.
	 */
	m_pages->addWidget(build_window_page());
	m_pages->addWidget(build_terminal_page());

	/* Its appearance and terminal are on those pages; see above. */
	bssh_app_settings_view *device = new bssh_app_settings_view(
	        bssh_app_settings_view::THIS_DEVICE, this);
	m_pages->addWidget(device);
	connect(device, &bssh_app_settings_view::changed,
	         this, &bssh_session_dialog::device_settings_changed);

	m_preset_editor = new bssh_preset_editor(m_store, bssh_preset_editor::DESKTOP, this);
	m_pages->addWidget(m_preset_editor);
	connect(m_preset_editor, &bssh_preset_editor::preset_saved,
	         this, &bssh_session_dialog::presets_changed);
	connect(m_preset_editor, &bssh_preset_editor::preset_removed,
	         this, &bssh_session_dialog::presets_changed);
	connect(m_preset_editor, &bssh_preset_editor::preset_saved,
	         this, &bssh_session_dialog::reload_templates);
	connect(m_preset_editor, &bssh_preset_editor::preset_removed,
	         this, &bssh_session_dialog::reload_templates);

	m_pages->addWidget(new bssh_licences_view(this));

	Q_UNUSED(session);
	Q_UNUSED(window);
	Q_UNUSED(presets);
	Q_UNUSED(terminal);
	Q_UNUSED(licences);
	Q_UNUSED(application);

	columns->addWidget(m_categories);
	columns->addWidget(m_pages, 1);

	connect(m_categories, &QTreeWidget::itemSelectionChanged,
	         this, &bssh_session_dialog::on_category_changed);

	m_categories->setCurrentItem(m_categories->topLevelItem(0));
	reload_sessions();
}

QWidget *bssh_session_dialog::build_session_page() {
	QWidget *page = new QWidget(this);
	QVBoxLayout *layout = new QVBoxLayout(page);

	QLabel *heading = new QLabel(
	        QStringLiteral("Specify the destination you want to connect to"), page);
	layout->addWidget(heading);

	/*
	 * One form, not four rows of label-then-field.
	 *
	 * They were four independent QHBoxLayouts, so nothing lined the
	 * fields up: "Host Name (or IP address)" is twice the width of "User
	 * name", and each field started wherever its own label ended. Four
	 * left edges for what reads as one column, on the front door, in a
	 * dialog whose whole premise (sec 8.5) is that it borrows an
	 * interface people already know -- and PuTTY aligns them.
	 *
	 * A form layout also makes each label the field's BUDDY, which is
	 * what the accessible names below were compensating for by hand.
	 * They stay, because they say more than the visible label does.
	 */
	QFormLayout *destination = new QFormLayout();
	destination->setFieldGrowthPolicy(QFormLayout::ExpandingFieldsGrow);

	/*
	 * Host and port on one row, because a port is part of a destination
	 * rather than a setting of its own -- which is also where PuTTY puts
	 * it.
	 */
	QHBoxLayout *host_row = new QHBoxLayout();
	m_host = new QLineEdit(page);
	bssh_plain_text_field(m_host);
	m_host->setAccessibleName(QStringLiteral("Host name or IP address"));
	host_row->addWidget(m_host, 1);

	host_row->addWidget(new QLabel(QStringLiteral("Port"), page));
	m_port = new QSpinBox(page);
	m_port->setRange(1, 65535);
	m_port->setValue(22);
	m_port->setMaximumWidth(80);
	m_port->setAccessibleName(QStringLiteral("Port"));
	host_row->addWidget(m_port);

	destination->addRow(QStringLiteral("Host Name (or IP address)"), host_row);

	m_user = new QLineEdit(page);
	bssh_plain_text_field(m_user);
	m_user->setAccessibleName(QStringLiteral("User name"));
	destination->addRow(QStringLiteral("User name"), m_user);

	/*
	 * The key to offer this host, which is where an imported OpenSSH
	 * IdentityFile lands (sec 10.5). PuTTY files this under
	 * Connection > SSH > Auth; it sits with the destination here because
	 * that page is still a placeholder and a field nobody can find is a
	 * field that may as well not exist.
	 *
	 * Blank means the default identities, which is what almost everyone
	 * wants, so the placeholder says so rather than leaving an empty box
	 * looking unfinished. Browse is offered here and not on the touch
	 * editor because here the key really is a file on this machine.
	 */
	QHBoxLayout *identity_row = new QHBoxLayout();
	m_identity = new QLineEdit(page);
	bssh_plain_text_field(m_identity);
	m_identity->setPlaceholderText(QStringLiteral("default keys (~/.ssh/id_ed25519 and friends)"));
	m_identity->setAccessibleName(QStringLiteral("Private key file"));
	m_identity->setAccessibleDescription(
	        QStringLiteral("Leave empty to offer your default keys."));
	identity_row->addWidget(m_identity, 1);

	QPushButton *browse_key = new QPushButton(QStringLiteral("Browse..."), page);
	identity_row->addWidget(browse_key);

	/* BeerSSH's own keys (sec 11), named in the same field as `key:<name>`. */
	QPushButton *own_keys = new QPushButton(QStringLiteral("SSH Keys..."), page);
	own_keys->setObjectName(QStringLiteral("own_keys"));
	identity_row->addWidget(own_keys);
	connect(own_keys, &QPushButton::clicked, this, &bssh_session_dialog::choose_own_key);

	destination->addRow(QStringLiteral("Private key file"), identity_row);

	/*
	 * What the key field means, beside the key field (sec 8.5). This was
	 * a whole category of its own -- an SSH page holding a paragraph and
	 * a button back to here -- which put the explanation one click away
	 * from the control it explains.
	 */
	QLabel *keys_note = qtkit_note(
	        QStringLiteral("Keys are offered before any password is asked for: BeerSSH's "
	                        "own, the agent's, your default files. Name a file or a key above "
	                        "only if this host needs a particular one. Host keys are trusted "
	                        "on first use and checked every time after."),
	        page);
	destination->addRow(keys_note);

	connect(browse_key, &QPushButton::clicked, this, [this] {
		/*
		 * Starting in ~/.ssh, and with no name filter: a private key has
		 * no extension, so filtering by one would hide every file worth
		 * choosing.
		 */
		const QString start = QDir::homePath() + QStringLiteral("/.ssh");
		const QString chosen = QFileDialog::getOpenFileName(
		        this, QStringLiteral("Private key file"),
		        QDir(start).exists() ? start : QDir::homePath());
		if (!chosen.isEmpty()) m_identity->setText(chosen);
	});

	/*
	 * The bastion, if this host sits behind one (sec 10.5). Beside the
	 * key rather than on a page of its own: both answer "how do I get in
	 * to this machine", and both arrive together from an OpenSSH import.
	 *
	 * No Browse, because there is nothing to browse -- it is a host, and
	 * the field is spelled the way OpenSSH's ProxyJump and -J are
	 * spelled, since that is the string the user already has.
	 */
	m_jump = new QLineEdit(page);
	bssh_plain_text_field(m_jump);
	m_jump->setPlaceholderText(QStringLiteral("direct (or user@bastion[:port])"));
	m_jump->setAccessibleName(QStringLiteral("Connect via jump host"));
	m_jump->setAccessibleDescription(
	        QStringLiteral("Leave empty to connect straight to the host."));
	destination->addRow(QStringLiteral("Connect via"), m_jump);


	/*
	 * Per host and off unless asked for (bssh_kept_scrollback): the
	 * holder's answer of 2026-09-26. The label says the one thing a user
	 * must know before ticking it -- that it goes to disk unencrypted --
	 * and the rest is the tooltip's: this dialog has to fit an 800x600
	 * window, and a paragraph under the box did not.
	 */
	m_keep_scrollback = new QCheckBox(
	        QStringLiteral("Keep scrollback (stored unencrypted)"), page);
	m_keep_scrollback->setObjectName(QStringLiteral("keep_scrollback"));
	m_keep_scrollback->setToolTip(
	        QStringLiteral("Kept after closing, in your settings folder and readable only "
	                        "by you -- including anything that was on screen, a password "
	                        "typed at the wrong prompt too."));

	/*
	 * Beside it rather than under it: both are "what this host does
	 * beyond connecting", and the dialog has width to spare and no height
	 * -- a second row took it past 600 pixels.
	 *
	 * Only where the platform can do it (sec 5.5): a box that keeps nothing
	 * awake is a promise the app cannot keep, the rule the fingerprint box
	 * follows.
	 */
	QHBoxLayout *keeps = new QHBoxLayout();
	keeps->addWidget(m_keep_scrollback);
	if (bssh_platform::instance() && bssh_platform::instance()->can_inhibit_sleep()) {
		m_keep_awake = new QCheckBox(QStringLiteral("Keep the computer awake"), page);
		m_keep_awake->setObjectName(QStringLiteral("keep_awake"));
		m_keep_awake->setToolTip(QStringLiteral(
		        "While this host is connected, the computer does not go to sleep."));
		keeps->addWidget(m_keep_awake);
	}

	/* Outside that test: whether a host keeps a shell is nothing to do with sleep. */
	m_resume_session = new QComboBox(page);
	bssh_fill_resume_choice(m_resume_session);
	m_resume_session->setToolTip(QStringLiteral(
	        "Where the host has beerssh-session, a dropped connection comes back to "
	        "the same shell with everything it printed. Elsewhere it makes no "
	        "difference."));
	keeps->addStretch(1);
	destination->addRow(keeps);

	/*
	 * A row of its own: beside the other two it took the dialog to 834 pixels
	 * in the runner's fonts, past the 800 it must fit, with height to spare.
	 */
	m_old_algorithms = new QCheckBox(QStringLiteral("Allow old algorithms"), page);
	m_old_algorithms->setObjectName(QStringLiteral("old_algorithms"));
	m_old_algorithms->setToolTip(QStringLiteral(
	        "For equipment that speaks nothing newer: SHA-1 key exchange, ssh-rsa and CBC "
	        "ciphers, which are weak. Used only where the server has nothing better."));
	QHBoxLayout *server = new QHBoxLayout();
	server->addWidget(m_resume_session, 1);
	server->addWidget(m_old_algorithms);
	/* The host's own keys where it has any, or else this computer's agent,
	 * which on Windows is no socket (ssh/agent_forward.h). */
	m_forward_agent = new QCheckBox(QStringLiteral("Forward the agent"), page);
	m_forward_agent->setObjectName(QStringLiteral("forward_agent"));
	m_forward_agent->setToolTip(QStringLiteral(
	        "A shell there may use this host's keys, or else those of this computer's "
	        "SSH agent, for git or ssh onwards. Whoever is root there can use them "
	        "too, while connected."));
	server->addWidget(m_forward_agent);
	/* Named here: a form names the field of a row and not a layout's. */
	QLabel *keeps_shell = new QLabel(QStringLiteral("Keep the shell on the server:"), page);
	keeps_shell->setBuddy(m_resume_session);
	m_resume_session->setAccessibleName(QStringLiteral("Keep the shell on the server"));
	destination->addRow(keeps_shell, server);

	qtkit_attach_notes(destination);
	layout->addLayout(destination);

	/*
	 * No "Connection type" row: PuTTY's offers Raw/Telnet/Rlogin/SSH/Serial,
	 * and this one offered SSH, greyed out, with nothing to choose -- a
	 * widget that only restated what the app is (the holder, 2026-10-22).
	 * And one title on the saved sessions' box, not a group title and a
	 * label inside it saying the same thing.
	 */
	QGroupBox *saved = new QGroupBox(QStringLiteral("Saved Sessions"), page);
	QVBoxLayout *saved_layout = new QVBoxLayout(saved);

	m_session_name = new QLineEdit(saved);
	m_session_name->setAccessibleName(QStringLiteral("Saved session name"));

	/*
	 * The folder a host is listed under (sec 10.5), beside its name: they
	 * are both how the host is FOUND rather than how it connects, and a
	 * row of its own would take this page past the 800x600 it must fit.
	 * Editable, offering the folders that exist, so a new one is typed
	 * and an old one is picked.
	 */
	m_folder = new QComboBox(saved);
	m_folder->setEditable(true);
	m_folder->setObjectName(QStringLiteral("host_folder"));
	m_folder->setAccessibleName(QStringLiteral("Folder"));
	m_folder->setToolTip(QStringLiteral("Only for finding it in the list: a folder "
	                                     "carries no settings. Leave empty for none."));
	m_folder->lineEdit()->setPlaceholderText(QStringLiteral("no folder"));

	/* The typing half is a widget of its own, and a reader can land on it. */
	m_folder->lineEdit()->setAccessibleName(QStringLiteral("Folder"));

	QHBoxLayout *name_row = new QHBoxLayout();
	name_row->addWidget(m_session_name, 2);
	name_row->addWidget(m_folder, 1);
	saved_layout->addLayout(name_row);

	QHBoxLayout *list_row = new QHBoxLayout();
	m_sessions = new QListWidget(saved);

	/* By name: findChild order is not a contract, and this widget holds
	 * more than one list. */
	m_sessions->setObjectName(QStringLiteral("session_list"));

	/* Over the list it narrows, and only over a long one (sec 10.5). */
	m_find = new QLineEdit(saved);
	m_find->setObjectName(QStringLiteral("host_find"));
	m_find->setPlaceholderText(QStringLiteral("Find a host"));
	m_find->setAccessibleName(QStringLiteral("Find a host"));
	m_find->setClearButtonEnabled(true);
	connect(m_find, &QLineEdit::textChanged, this, &bssh_session_dialog::reload_sessions);
	/* Down goes on into what was found; Return is still the dialog's. */
	qtkit_find_by_keys(m_find, m_sessions);
	QVBoxLayout *found = new QVBoxLayout();
	found->addWidget(m_find);
	found->addWidget(m_sessions, 1);
	list_row->addLayout(found, 1);

	QVBoxLayout *buttons = new QVBoxLayout();
	QPushButton *load = new QPushButton(QStringLiteral("Load"), saved);
	QPushButton *save = new QPushButton(QStringLiteral("Save"), saved);
	QPushButton *remove = new QPushButton(QStringLiteral("Delete"), saved);
	/*
	 * Beside Load/Save/Delete because importing IS a way of getting a
	 * saved session, and sec 10.5 notes this is worth most on the desktop
	 * -- where the user's real ~/.ssh/config is usually sitting right
	 * there.
	 */
	QPushButton *import_config = new QPushButton(QStringLiteral("From SSH config..."), saved);
	import_config->setToolTip(
	        QStringLiteral("Copy hosts in from an OpenSSH config file. Read once, "
	                        "not followed afterwards."));
	buttons->addWidget(load);
	buttons->addWidget(save);
	buttons->addWidget(remove);
	buttons->addWidget(import_config);
	QPushButton *export_config = new QPushButton(QStringLiteral("To SSH config..."), saved);
	export_config->setToolTip(QStringLiteral("Write every saved host to a file, as an OpenSSH config."));
	buttons->addWidget(export_config);
	connect(export_config, &QPushButton::clicked, this,
	        [this] { bssh_ssh_config_import::run_export(m_store, this); });
	buttons->addStretch(1);
	list_row->addLayout(buttons);
	saved_layout->addLayout(list_row);

	layout->addWidget(saved, 1);

	QHBoxLayout *actions = new QHBoxLayout();
	actions->addStretch(1);
	QPushButton *open = new QPushButton(QStringLiteral("Open"), page);
	QPushButton *cancel = new QPushButton(QStringLiteral("Cancel"), page);
	/* Named so a test can press it rather than emit the signal behind it. */
	cancel->setObjectName(QStringLiteral("front_door_cancel"));
	open->setDefault(true);
	actions->addWidget(open);
	actions->addWidget(cancel);
	layout->addLayout(actions);

	connect(load, &QPushButton::clicked, this, &bssh_session_dialog::on_load);
	connect(save, &QPushButton::clicked, this, &bssh_session_dialog::on_save);
	connect(remove, &QPushButton::clicked, this, &bssh_session_dialog::on_delete);
	connect(import_config, &QPushButton::clicked, this, &bssh_session_dialog::on_import_ssh_config);
	connect(open, &QPushButton::clicked, this, &bssh_session_dialog::on_open);
	connect(cancel, &QPushButton::clicked, this, &bssh_session_dialog::cancelled);

	/* Double-clicking a saved session opens it, as PuTTY does. */
	connect(m_sessions, &QListWidget::itemDoubleClicked,
	         this, &bssh_session_dialog::on_session_activated);
	connect(m_sessions, &QListWidget::itemSelectionChanged, this, [this] {
		const int id = selected_profile_id();
		if (id != 0) m_session_name->setText(m_store->profile(id).name);
	});
	connect(m_sessions, &QListWidget::itemClicked, this, [this](QListWidgetItem *item) {
		const QString folder = item ? item->data(Qt::UserRole + 1).toString() : QString();
		if (folder.isEmpty()) return;
		if (m_collapsed.contains(folder)) m_collapsed.removeAll(folder);
		else m_collapsed.append(folder);

		/* Deferred: rebuilding the list deletes the item this signal is about. */
		QMetaObject::invokeMethod(this, [this] { reload_sessions(); }, Qt::QueuedConnection);
	});

	return page;
}

/*
 * A category whose settings live somewhere else, saying where and taking
 * you there.
 *
 * These three were placeholders promising the settings "arrive at M5/M6/
 * M10". All three milestones have since landed and every setting they
 * named is real -- it just lives in Presets, because sec 10 made these
 * properties of a preset rather than of one session. A page that still
 * says "not built yet" about shipped work is worse than one that is
 * merely empty: it sends the user away from the thing they were looking
 * for, and it is the kind of stale text nobody re-reads.
 */
QWidget *bssh_session_dialog::build_signpost_page(const QString &title,
                                                   const QString &body_text,
                                                   const QString &destination) {
	QWidget *page = new QWidget(this);
	QVBoxLayout *layout = new QVBoxLayout(page);

	QLabel *heading = bssh_heading_label(title, page);
	QLabel *body = qtkit_note(body_text, page);

	layout->addWidget(heading);
	layout->addWidget(body);

	QPushButton *go = new QPushButton(QStringLiteral("Open %1").arg(destination), page);
	go->setSizePolicy(QSizePolicy::Maximum, QSizePolicy::Fixed);
	connect(go, &QPushButton::clicked, this, [this, destination] {
		select_category(destination);
	});
	layout->addWidget(go);

	layout->addStretch(1);
	return page;
}

/* Selects a category by name, so a signpost can act rather than only point. */
void bssh_session_dialog::select_category(const QString &name) {
	const QList<QTreeWidgetItem *> found =
	        m_categories->findItems(name, Qt::MatchExactly | Qt::MatchRecursive);
	if (found.isEmpty()) return;

	m_categories->setCurrentItem(found.first());
	on_category_changed();
}


void bssh_session_dialog::on_category_changed() {
	const QList<QTreeWidgetItem *> selected = m_categories->selectedItems();
	if (selected.isEmpty()) return;

	const QString name = selected.first()->text(0);
	/*
	 * Indices, and they must match the order the pages were added in the
	 * constructor. Removing the SSH page shifted the two below it, which
	 * a list of magic numbers cannot notice -- so the categories are
	 * asserted against these by a test rather than trusted.
	 */
	if (name == QStringLiteral("Session")) m_pages->setCurrentIndex(0);
	else if (name == QStringLiteral("Appearance")) m_pages->setCurrentIndex(1);
	else if (name == QStringLiteral("Terminal")) m_pages->setCurrentIndex(2);
	else if (name == QStringLiteral("This device")) m_pages->setCurrentIndex(3);
	else if (name == QStringLiteral("Presets")) m_pages->setCurrentIndex(4);
	else if (name == QStringLiteral("Licences")) m_pages->setCurrentIndex(5);
}

void bssh_session_dialog::reload_sessions() {
	m_sessions->clear();
	if (!m_store) return;

	/*
	 * Grouped as the touch list groups them (sec 10.5), through the same
	 * function, so one host list cannot order hosts one way and the other
	 * another. A folder heading carries no host id, so Load and Delete on
	 * it do nothing; a click opens or shuts it.
	 */
	const QList<bssh_profile_t> all = m_store->profiles();
	if (all.size() < BSSH_HOSTS_WORTH_FINDING && !m_find->text().isEmpty()) {
		const QSignalBlocker quiet(m_find);
		m_find->clear();
	}
	m_find->setVisible(all.size() >= BSSH_HOSTS_WORTH_FINDING);
	const QString wanted = m_find->text().simplified();
	QList<bssh_profile_t> profiles;
	for (const bssh_profile_t &profile : all)
		if (wanted.isEmpty() || bssh_host_matches(profile, wanted)) profiles.append(profile);

	for (const bssh_folder_group_t &group : bssh_group_by_folder(profiles)) {
		const bool shut = wanted.isEmpty() && !group.folder.isEmpty() && m_collapsed.contains(group.folder);
		if (!group.folder.isEmpty()) {
			QListWidgetItem *heading = new QListWidgetItem(
			        (shut ? QStringLiteral("\u25b8 ") : QStringLiteral("\u25be "))
			                + group.folder + QStringLiteral("  (%1)").arg(group.hosts.size()),
			        m_sessions);
			heading->setData(Qt::UserRole, 0);
			heading->setData(Qt::UserRole + 1, group.folder);
			QFont bold = heading->font();
			bold.setBold(true);
			heading->setFont(bold);
		}
		if (shut) continue;

		for (const bssh_profile_t &profile : group.hosts) {
			/* Indented under a heading, so which folder a host is in reads at a glance. */
			QListWidgetItem *item = new QListWidgetItem(
			        (group.folder.isEmpty() ? QString() : QStringLiteral("    ")) + profile.name,
			        m_sessions);
			item->setData(Qt::UserRole, profile.id);
			item->setToolTip(profile.target());
		}
	}

	/* The folder field offers what exists, and keeps what was typed. */
	if (m_folder) {
		const QString typed = m_folder->currentText();
		m_folder->clear();
		m_folder->addItem(QString());
		m_folder->addItems(m_store->folders());
		m_folder->setCurrentText(typed);
	}
}

int bssh_session_dialog::selected_profile_id() const {
	const QListWidgetItem *item = m_sessions->currentItem();
	return item ? item->data(Qt::UserRole).toInt() : 0;
}

bssh_profile_t bssh_session_dialog::current_profile() const {
	/*
	 * Starts from the loaded profile so that everything this form does not
	 * show -- the preset it follows, its other overrides, whether a
	 * password is stored -- survives a save.
	 */
	bssh_profile_t profile = m_current;
	profile.name = m_session_name->text().trimmed();
	profile.host = m_host->text().trimmed();
	profile.user = m_user->text().trimmed();
	profile.port = static_cast<quint16>(m_port->value());
	profile.identity_file = m_identity->text().trimmed();
	profile.proxy_jump = m_jump->text().trimmed();
	profile.keep_scrollback = m_keep_scrollback->isChecked();
	if (m_keep_awake) profile.keep_awake = m_keep_awake->isChecked();
	profile.old_algorithms = m_old_algorithms->isChecked();
	if (m_forward_agent) profile.forward_agent = m_forward_agent->isChecked();
	profile.resume_choice = bssh_profile_t::resume_choice_t(m_resume_session->currentData().toInt());
	profile.folder = m_folder->currentText().trimmed();

	/*
	 * An unnamed host is named after itself, as the touch editor has
	 * always done. Only this form let a nameless one through, and it
	 * shows up as a blank row in the saved-sessions list -- the one place
	 * a host has to be recognisable.
	 */
	if (profile.name.isEmpty()) profile.name = profile.host;

	/*
	 * The appearance fields as sparse overrides, written only where they
	 * differ from what this host inherits and dropped where they agree
	 * (sec 10.1). Shared with the touch editor, because the two used to
	 * compute it differently and this one got it wrong: it compared the
	 * picker against what the host resolves to WITH its override applied,
	 * so choosing the value the preset already gives recorded an override
	 * pinning it, while the badge two lines away said "Following".
	 */
	if (m_font_picker) {
		profile.overrides = bssh_appearance_overrides(
		        m_store, m_current,
		        { m_font_picker->font_id(), m_font_picker->point_size(), m_font_picker->scheme_id() },
		        { m_shown_font, m_shown_size, m_shown_scheme });
	}

	/* And the terminal fields chosen on this page, and only those. */
	if (m_host_fields)
		profile.overrides = bssh_terminal_overrides(profile, m_host_fields->chosen_values());

	return profile;
}

QJsonObject bssh_session_dialog::resolved_settings(const bssh_profile_t &profile) const {
	if (!m_store || profile.preset_id == 0)
		return bssh_settings_resolver::for_host(nullptr, profile.overrides);

	const bssh_preset_t preset = m_store->preset(profile.preset_id);
	return bssh_settings_resolver::for_host(&preset, profile.overrides);
}

void bssh_session_dialog::show_resolved_font(const QJsonObject &resolved) {
	if (!m_font_picker) return;
	m_font_picker->set_font_choice(resolved.value(QStringLiteral("font_family")).toString(),
	                                resolved.value(QStringLiteral("font_size")).toInt());
	m_font_picker->set_scheme(resolved.value(QStringLiteral("colour_scheme")).toString());
	m_shown_font = m_font_picker->font_id();
	m_shown_size = m_font_picker->point_size();
	m_shown_scheme = m_font_picker->scheme_id();
}

void bssh_session_dialog::follow_new_defaults() {
	/*
	 * The device's defaults changed above: a host picker still showing
	 * what this host resolved to shows what it resolves to now. Left as
	 * it was, it showed the old default, and saving the host wrote that
	 * as an override -- pinning the host to the size the user had just
	 * moved every host away from. One the user has changed is theirs.
	 */
	/* Fields this host follows show the new defaults; its own stay. */
	if (m_host_fields) {
		m_host_fields->set_inherited(inherited_settings(m_current));
		update_terminal_scope();
	}
	if (!m_font_picker) return;
	if (m_font_picker->font_id() != m_shown_font || m_font_picker->point_size() != m_shown_size
	    || m_font_picker->scheme_id() != m_shown_scheme)
		return;
	show_resolved_font(resolved_settings(m_current));
	update_override_badges();
}

void bssh_session_dialog::set_current_profile(const bssh_profile_t &profile) {
	m_current = profile;
	m_session_name->setText(profile.name);
	m_host->setText(profile.host);
	m_user->setText(profile.user);
	m_port->setValue(profile.port);
	m_identity->setText(profile.identity_file);
	m_jump->setText(profile.proxy_jump);
	m_keep_scrollback->setChecked(profile.keep_scrollback);
	if (m_keep_awake) m_keep_awake->setChecked(profile.keep_awake);
	m_old_algorithms->setChecked(profile.old_algorithms);
	if (m_forward_agent) m_forward_agent->setChecked(profile.forward_agent);
	m_resume_session->setCurrentIndex(m_resume_session->findData(int(profile.resume_choice)));
	m_folder->setCurrentText(profile.folder);

	if (m_font_picker) {
		show_resolved_font(resolved_settings(profile));
		update_override_badges();
	}

	if (m_template) {
		const QSignalBlocker quiet(m_template);
		const int at = m_template->findData(profile.preset_id);
		m_template->setCurrentIndex(at < 0 ? 0 : at);
	}
	show_terminal(profile);

	/* Open where this host has something of its own to show, closed where
	 * it follows the defaults like nearly every host. */
	bool own_appearance = false;
	bool own_terminal = profile.preset_id != 0;
	for (auto it = profile.overrides.constBegin(); it != profile.overrides.constEnd(); ++it) {
		if (bssh_terminal_fields::keys().contains(it.key())) own_terminal = true;
		else own_appearance = true;
	}
	if (m_appearance_toggle) m_appearance_toggle->setChecked(own_appearance);
	if (m_terminal_toggle) m_terminal_toggle->setChecked(own_terminal);
}

QJsonObject bssh_session_dialog::inherited_settings(const bssh_profile_t &profile) const {
	return bssh_inherited_settings(m_store, profile);
}

void bssh_session_dialog::show_terminal(const bssh_profile_t &profile) {
	if (!m_host_fields) return;
	m_host_fields->set_source_name(profile.preset_id ? QStringLiteral("the template")
	                                                 : QStringLiteral("this device's default"));
	m_host_fields->show_settings(inherited_settings(profile), profile.overrides);
	update_terminal_scope();
}

void bssh_session_dialog::update_terminal_scope() {
	if (!m_terminal_scope || !m_host_fields) return;
	const int own = m_host_fields->chosen().size();
	const QString source = m_current.preset_id && m_store
	        ? QStringLiteral("the template \"%1\"").arg(m_store->preset(m_current.preset_id).name)
	        : QStringLiteral("this device's defaults");
	m_terminal_scope->setText(own == 0
	        ? QStringLiteral("Following %1.").arg(source)
	        : QStringLiteral("Following %1, with %2 setting%3 of its own.")
	                  .arg(source).arg(own).arg(own == 1 ? QString() : QStringLiteral("s")));
}

void bssh_session_dialog::reload_templates() {
	if (!m_template) return;
	const QSignalBlocker quiet(m_template);
	m_template->clear();
	m_template->addItem(QStringLiteral("None"), 0);
	if (m_store) {
		for (const bssh_preset_t &preset : m_store->presets())
			m_template->addItem(preset.name, preset.id);
	}
	const int at = m_template->findData(m_current.preset_id);
	m_template->setCurrentIndex(at < 0 ? 0 : at);
}

void bssh_session_dialog::on_template_chosen() {
	/*
	 * Whatever was changed on this page stays the host's own; the rest
	 * now comes from the template chosen.
	 */
	m_current = current_profile();
	m_current.preset_id = m_template->currentData().toInt();
	show_resolved_font(resolved_settings(m_current));
	update_override_badges();
	show_terminal(m_current);
}


QWidget *bssh_session_dialog::build_terminal_page() {
	QWidget *page = new QWidget(this);
	QVBoxLayout *layout = new QVBoxLayout(page);

	bssh_app_settings_view *everywhere = new bssh_app_settings_view(
	        bssh_app_settings_view::SECTION_TERMINAL, page);
	everywhere->setObjectName(QStringLiteral("device_terminal"));
	everywhere->set_heading(QStringLiteral("Every host on this device"));
	layout->addWidget(everywhere, 1);
	connect(everywhere, &bssh_app_settings_view::changed,
	         this, &bssh_session_dialog::device_settings_changed);
	connect(everywhere, &bssh_app_settings_view::changed,
	         this, &bssh_session_dialog::follow_new_defaults);

	QWidget *own = bssh_foldable(layout, QStringLiteral("This host"), page, &m_terminal_toggle);
	m_terminal_toggle->setObjectName(QStringLiteral("host_terminal_toggle"));
	QVBoxLayout *inside = qobject_cast<QVBoxLayout *>(own->layout());

	QFormLayout *choice = new QFormLayout();
	m_template = new QComboBox(own);
	m_template->setObjectName(QStringLiteral("host_template"));
	m_template->setToolTip(QStringLiteral(
	        "A preset this host follows: its settings stand in for this device's "
	        "defaults wherever this host has none of its own."));
	choice->addRow(QStringLiteral("Template"), m_template);
	inside->addLayout(choice);
	reload_templates();
	connect(m_template, &QComboBox::currentIndexChanged,
	         this, &bssh_session_dialog::on_template_chosen);

	m_host_fields = new bssh_terminal_fields(own);
	m_host_fields->setObjectName(QStringLiteral("host_terminal_fields"));
	inside->addWidget(m_host_fields);
	connect(m_host_fields, &bssh_terminal_fields::changed,
	         this, &bssh_session_dialog::update_terminal_scope);

	m_terminal_scope = qtkit_note(QString(), page);
	m_terminal_scope->setObjectName(QStringLiteral("host_terminal_scope"));
	layout->addWidget(m_terminal_scope);

	show_terminal(m_current);
	return page;
}

void bssh_session_dialog::on_load() {
	const int id = selected_profile_id();
	if (id == 0 || !m_store) return;

	set_current_profile(m_store->profile(id));
}

void bssh_session_dialog::on_save() {
	if (!m_store) return;

	bssh_profile_t profile = current_profile();
	if (!profile.is_valid()) return;

	/*
	 * Saving under a name that already exists updates it rather than
	 * creating a second entry, which is what PuTTY does and what anyone
	 * pressing Save twice expects.
	 */
	const QList<bssh_profile_t> existing = m_store->profiles();
	for (const bssh_profile_t &candidate : existing) {
		if (candidate.name == profile.name) {
			profile.id = candidate.id;
			break;
		}
	}

	const int saved = m_store->save(profile);
	if (saved == 0) {
		/*
		 * The same silence the touch editor had: the store can now say
		 * a write did not reach the disk (sec 10.6), and returning as
		 * though it had is how a session is lost between here and the
		 * next start.
		 */
		QMessageBox::warning(
		        this, QStringLiteral("Not saved"),
		        QStringLiteral("This session could not be written to your "
		                        "configuration.\n\n%1").arg(m_store->last_error()));
		return;
	}

	m_current.id = saved;
	reload_sessions();
}

void bssh_session_dialog::on_import_ssh_config() {
	const int added = bssh_ssh_config_import::run(m_store, this);
	if (added < 0) return;   /* backed out; not an error */

	reload_sessions();

	QMessageBox::information(
	        this, QStringLiteral("Hosts imported"),
	        added == 1 ? QStringLiteral("1 host was added to your saved sessions.")
	                   : QStringLiteral("%1 hosts were added to your saved sessions.").arg(added));
}

void bssh_session_dialog::on_delete() {
	const int id = selected_profile_id();
	if (id == 0 || !m_store) return;

	/*
	 * Said, for the reason Save says it (sec 10.6) and with more at stake.
	 * A discarded false left the host on screen as though nothing had
	 * happened, when what actually happened is that the write did not
	 * reach the disk.
	 */
	if (!m_store->remove(id)) {
		QMessageBox::warning(
		        this, QStringLiteral("Not deleted"),
		        QStringLiteral("This session could not be removed from your "
		                        "configuration.\n\n%1").arg(m_store->last_error()));
		reload_sessions();
		return;
	}

	/*
	 * And the half-success: the row went, its password did not. remove()
	 * records that and nothing read it, which is the "accessor nobody
	 * calls" this document keeps finding.
	 */
	if (!m_store->last_error().isEmpty()) {
		QMessageBox::warning(this, QStringLiteral("Password not removed"),
		                      m_store->last_error());
	}

	if (m_current.id == id) m_current = bssh_profile_t();
	reload_sessions();
}

void bssh_session_dialog::on_session_activated() {
	on_load();
	on_open();
}

void bssh_session_dialog::on_open() {
	const bssh_profile_t profile = current_profile();
	if (!profile.is_valid()) return;

	emit open_requested(profile);
}

QWidget *bssh_session_dialog::build_window_page() {
	QWidget *page = new QWidget(this);
	QVBoxLayout *layout = new QVBoxLayout(page);

	/*
	 * The device's appearance first -- text brightness, contrast, the
	 * theme -- then this host's font and colours. Brightness lived under
	 * "This device", where nobody looking for it looked (reported
	 * 2026-10-10, the holder's choice of where it goes). Headed so the
	 * two scopes cannot be mistaken for one: the top applies to every
	 * host, the bottom to the one selected.
	 */
	bssh_app_settings_view *everywhere = new bssh_app_settings_view(
	        bssh_app_settings_view::SECTION_APPEARANCE, page);
	everywhere->setObjectName(QStringLiteral("device_appearance"));
	everywhere->set_heading(QStringLiteral("Every host on this device"));
	layout->addWidget(everywhere, 1);
	connect(everywhere, &bssh_app_settings_view::changed,
	         this, &bssh_session_dialog::device_settings_changed);
	connect(everywhere, &bssh_app_settings_view::changed,
	         this, &bssh_session_dialog::follow_new_defaults);

	QWidget *own = bssh_foldable(layout, QStringLiteral("This host"), page, &m_appearance_toggle);
	m_appearance_toggle->setObjectName(QStringLiteral("host_appearance_toggle"));

	m_font_picker = new bssh_font_picker(own);

	/*
	 * Named, because the dialog contains several pickers -- this one and
	 * one inside each embedded preset editor -- and a test that finds it
	 * by what it is DISPLAYING is guessing. That guess held while there
	 * were two and broke when Terminal and Connection became real pages:
	 * a preset with no font of its own shows the platform default, so
	 * more than one picker started reporting the same family.
	 */
	m_font_picker->setObjectName(QStringLiteral("host_font_picker"));
	own->layout()->addWidget(m_font_picker);

	/*
	 * Filled from what the host resolves to from the start. It was left
	 * at the picker's own starting values until a saved host was loaded,
	 * so a new destination showed white on black over a light terminal
	 * and 11 pt whatever the device's default -- and could not follow a
	 * change to that default, having never shown it.
	 */
	show_resolved_font(resolved_settings(m_current));

	/*
	 * sec 10.1's badge and revert control. The three layers only mean
	 * something if a person can see which one a value is coming from:
	 * without this, "this host looks different from the others" and "this
	 * host overrides its preset" are the same observation, and the way
	 * back to following the preset is deleting and re-adding the host.
	 */
	QHBoxLayout *scope_row = new QHBoxLayout();

	m_font_scope = qtkit_note(QString(), page);
	/* The badge is rich ("<b>Overrides ...</b>") and escapes the names it quotes. */
	m_font_scope->setTextFormat(Qt::RichText);

	/* By name, as the picker beside it is: findChild order is not a
	 * contract, and this dialog holds more than one QLabel. */
	m_font_scope->setObjectName(QStringLiteral("host_font_scope"));
	scope_row->addWidget(m_font_scope, 1);

	m_font_revert = new QPushButton(QStringLiteral("Use the preset's font and colours"), page);
	scope_row->addWidget(m_font_revert, 0);
	layout->addLayout(scope_row);

	connect(m_font_revert, &QPushButton::clicked, this, [this] {
		/*
		 * Drops the override rather than setting the field to the
		 * preset's current value. The difference matters and is the
		 * whole point of sec 10.1's revert: a copied value stops
		 * following the preset the next time the preset changes, which
		 * is precisely what the user asked to undo.
		 */
		m_current.overrides =
		        bssh_settings_resolver::revert_field(m_current.overrides,
		                                              QStringLiteral("font_family"));
		m_current.overrides =
		        bssh_settings_resolver::revert_field(m_current.overrides,
		                                              QStringLiteral("font_size"));
		m_current.overrides =
		        bssh_settings_resolver::revert_field(m_current.overrides,
		                                              QStringLiteral("colour_scheme"));

		show_resolved_font(resolved_settings(m_current));
		update_override_badges();
	});

	connect(m_font_picker, &bssh_font_picker::font_chosen,
	         this, [this] { update_override_badges(); });

	/*
	 * And the colours, which had no listener anywhere in the tree. The
	 * badge weighed only the font and the size, so a scheme-only change
	 * wrote an override and said "Following preset X" one line below it.
	 */
	connect(m_font_picker, &bssh_font_picker::scheme_chosen,
	         this, [this] { update_override_badges(); });

	/* Said from the start, not only once a saved host is loaded. */
	update_override_badges();

	/* No stretch of its own: the device's half above scrolls and takes it. */
	return page;
}

void bssh_session_dialog::update_override_badges() {
	if (!m_font_scope || !m_font_picker) return;

	const bssh_override_badge_t badge = bssh_appearance_override_badge(
	        m_store, m_current,
	        { m_font_picker->font_id(), m_font_picker->point_size(), m_font_picker->scheme_id() },
	        { m_shown_font, m_shown_size, m_shown_scheme });

	m_font_scope->setText(badge.text);
	if (m_font_revert) {
		m_font_revert->setEnabled(badge.overridden);
		/* Most hosts follow no preset, and "the preset's" named nothing. */
		m_font_revert->setText(m_current.preset_id ? QStringLiteral("Use the preset's font and colours")
		                                           : QStringLiteral("Use the default font and colours"));
	}
}

void bssh_session_dialog::closeEvent(QCloseEvent *event) {
	QWidget::closeEvent(event);
	emit cancelled();
}
