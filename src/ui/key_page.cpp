#include "ui/key_page.h"
#include "ui/heading_label.h"

#include <QClipboard>
#include <QDateTime>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QGridLayout>
#include <QGuiApplication>
#include <QLabel>
#include <QListWidget>
#include <QLocale>
#include <QMenu>
#include <QMessageBox>
#include <QPointer>
#include <QPushButton>
#include <QScroller>
#include <QUrl>
#include <QVBoxLayout>

#include "model/key_install.h"
#include "model/key_ring.h"
#include "model/session.h"
#include "model/session_registry.h"
#include "platform/platform.h"
#include "ssh/key_material.h"
#include "ui/password_prompt.h"
#include "ui/touch_metrics.h"
#include "qtkit/qtkit_wrapping_label.h"

namespace {

/* Until when, since one that ran out is why a server that took the key
 * yesterday does not today. Empty for one that never does. */
QString certificate_term(const QString &line, bool *over = nullptr) {
	bssh_certificate_t certificate;
	if (!bssh_read_certificate(line.toLatin1(), &certificate, nullptr) || !certificate.valid_until) return QString();
	const QDateTime until = QDateTime::fromSecsSinceEpoch(certificate.valid_until);
	const bool past = until < QDateTime::currentDateTime();
	if (over) *over = past;
	return (past ? QStringLiteral(" ran out %1") : QStringLiteral(" until %1"))
	        .arg(QLocale().toString(until, QLocale::ShortFormat));
}

} /* namespace */

bssh_key_page::bssh_key_page(std::function<bool()> unlock, QWidget *parent)
    : QWidget(parent),
      m_unlock(std::move(unlock)),
      m_list(new QListWidget(this)),
      m_said(qtkit_note(QString(), this)),
      m_copy(new QPushButton(QStringLiteral("Copy Public Key"), this)),
      m_remove(new QPushButton(QStringLiteral("Delete..."), this)),
      m_server(new QPushButton(QStringLiteral("Add to Server"), this)),
      m_servers(new QMenu(m_server)),
      m_use(new QPushButton(QStringLiteral("Use for This Host"), this)) {
	const bssh_platform *platform = bssh_platform::instance();
	const bool touch = platform && platform->is_touch_primary();

	QVBoxLayout *outer = new QVBoxLayout(this);
	if (touch) outer->addWidget(bssh_heading_label(QStringLiteral("SSH keys"), this));
	outer->addWidget(qtkit_note(
	        QStringLiteral("A key logs you in without a password, on a server that has its "
	                       "public half in ~/.ssh/authorized_keys. The private half stays in "
	                       "this device's credential store."),
	        this));

	m_list->setObjectName(QStringLiteral("key_list"));
	m_list->setWordWrap(true);   /* a certificate's date is past a phone's width */
	m_list->setAccessibleName(QStringLiteral("SSH keys"));
	outer->addWidget(m_list, 1);

	m_said->setObjectName(QStringLiteral("key_said"));
	m_said->setTextFormat(Qt::PlainText);
	m_said->hide();
	outer->addWidget(m_said);

	QPushButton *make = new QPushButton(QStringLiteral("New Key..."), this);
	QPushButton *import = new QPushButton(QStringLiteral("Import..."), this);
	make->setObjectName(QStringLiteral("key_new"));
	import->setObjectName(QStringLiteral("key_import"));
	m_copy->setObjectName(QStringLiteral("key_copy"));
	m_remove->setObjectName(QStringLiteral("key_remove"));
	m_use->setObjectName(QStringLiteral("key_use"));
	m_server->setObjectName(QStringLiteral("key_server"));

	/* Two by two: four in a row is wider than a phone. */
	QGridLayout *buttons = new QGridLayout();
	buttons->addWidget(make, 0, 0);
	buttons->addWidget(import, 0, 1);
	buttons->addWidget(m_copy, 1, 0);
	buttons->addWidget(m_remove, 1, 1);
	outer->addLayout(buttons);
	outer->addWidget(m_server);
	m_server->setMenu(m_servers);
	m_server->hide();
	outer->addWidget(m_use);
	m_use->hide();

	if (touch) {
		QPushButton *back = new QPushButton(QStringLiteral("Back"), this);
		connect(back, &QPushButton::clicked, this, &bssh_key_page::back_requested);
		outer->addWidget(back);
		for (QPushButton *button : { make, import, m_copy, m_remove, m_server, m_use, back })
			button->setMinimumHeight(BSSH_TOUCH_TARGET_DP);
		QScroller::grabGesture(m_list->viewport(), QScroller::LeftMouseButtonGesture);
	}

	connect(m_list, &QListWidget::itemSelectionChanged, this, &bssh_key_page::update_buttons);
	connect(m_servers, &QMenu::aboutToShow, this, &bssh_key_page::fill_servers);
	connect(make, &QPushButton::clicked, this, &bssh_key_page::ask_for_new_key);
	connect(m_copy, &QPushButton::clicked, this, &bssh_key_page::copy_public_key);
	connect(m_remove, &QPushButton::clicked, this, &bssh_key_page::ask_to_remove);
	connect(m_use, &QPushButton::clicked, this, [this] { emit key_chosen(selected_key()); });

	QMenu *from = new QMenu(import);
	connect(from->addAction(QStringLiteral("From a &File...")), &QAction::triggered,
	        this, &bssh_key_page::import_from_file);
	connect(from->addAction(QStringLiteral("From the &Clipboard")), &QAction::triggered,
	        this, &bssh_key_page::import_from_clipboard);
	import->setMenu(from);
	bssh_apply_touch_menu(from, touch);
	if (touch) from->setMinimumWidth(240);   /* or its entries are elided; see fill_servers() */

	reload();
}

void bssh_key_page::set_choosing(bool choosing) {
	m_use->setVisible(choosing);
}

void bssh_key_page::showEvent(QShowEvent *event) {
	QWidget::showEvent(event);
	reload();
}

QString bssh_key_page::selected_key() const {
	const QListWidgetItem *item = m_list->currentItem();
	return item && item->isSelected() ? item->data(Qt::UserRole).toString() : QString();
}

void bssh_key_page::reload() {
	const QString before = selected_key();
	const bssh_platform *platform = bssh_platform::instance();
	const bool touch = platform && platform->is_touch_primary();

	m_list->clear();
	for (const bssh_ring_key_t &key : bssh_ring_keys()) {
		/* The kind beside the name, since a server may refuse one. */
		QListWidgetItem *item = new QListWidgetItem(
		        QStringLiteral("%1  (%2%3)").arg(key.name, key.public_line.section(QLatin1Char(' '), 0, 0),
		                                         key.certificate.isEmpty() ? QString()
		                                                 : QStringLiteral(", certificate")
		                                                           + certificate_term(key.certificate)),
		        m_list);
		item->setData(Qt::UserRole, key.name);
		item->setToolTip(key.public_line);
		if (touch) item->setSizeHint(QSize(0, BSSH_TOUCH_TARGET_DP));
		if (key.name == before) m_list->setCurrentItem(item);
	}
	update_buttons();
}

void bssh_key_page::update_buttons() {
	const bool chosen = !selected_key().isEmpty();
	m_copy->setEnabled(chosen);
	m_remove->setEnabled(chosen);
	m_server->setEnabled(chosen);
	m_use->setEnabled(chosen);
}

void bssh_key_page::say(const QString &what) {
	m_said->setText(what);
	m_said->setVisible(!what.isEmpty());
}

QString bssh_key_page::ask(const QString &question, const QString &field, const QString &answer,
                           bool shown, const QString &note) {
	return bssh_ask_for_text(this, m_run, question, field, answer, shown, note);
}

QString bssh_key_page::ask_for_name(const QString &question, const QString &suggested) {
	QString name = suggested;
	QString why;
	for (;;) {
		name = ask(question, QStringLiteral("Key name"), name, true, why);
		if (name.isNull()) return name;
		name = name.trimmed();
		if (bssh_ring_name_ok(name, &why)) return name;
	}
}

bool bssh_key_page::add(const QString &name, const QByteArray &key) {
	if (!m_unlock || !m_unlock()) {
		say(QStringLiteral("The key was not kept: the credential store is locked."));
		return false;
	}
	QString why;
	if (!bssh_ring_add(name, key, &why)) {
		say(why);
		return false;
	}
	reload();
	for (int row = 0; row < m_list->count(); ++row)
		if (m_list->item(row)->data(Qt::UserRole).toString() == name) m_list->setCurrentRow(row);
	return true;
}

void bssh_key_page::ask_for_new_key() {
	const QString name = ask_for_name(QStringLiteral("A name for the new key"), QString());
	if (!name.isNull()) add_new_key(name);
}

bool bssh_key_page::add_new_key(const QString &name) {
	const QByteArray key = bssh_make_private_key();
	if (key.isEmpty()) {
		say(QStringLiteral("No key could be made."));
		return false;
	}
	if (!add(name, key)) return false;
	say(QStringLiteral("%1 is ready. Add it to the servers it is for, or copy its public half.").arg(name));
	return true;
}

void bssh_key_page::import_from_file() {
	/* As the font import's picker: a key has no type Android lists it
	 * under, and no extension worth a filter on a desktop. */
	const bssh_platform *platform = bssh_platform::instance();
	QFileDialog dialog(this, QStringLiteral("Import a private key or its certificate"));
	dialog.setAcceptMode(QFileDialog::AcceptOpen);
	dialog.setFileMode(QFileDialog::ExistingFile);
	if (platform && platform->is_touch_primary()) {
		dialog.setMimeTypeFilters({ QStringLiteral("*/*") });
	} else {
		dialog.setDirectory(platform && !platform->openssh_directory().isEmpty()
		                            ? platform->openssh_directory()
		                            : QDir::homePath());
	}
	if (dialog.exec() != QDialog::Accepted || dialog.selectedUrls().isEmpty()) return;

	const QUrl url = dialog.selectedUrls().first();
	QFile file(url.isLocalFile() ? url.toLocalFile() : url.toString());
	if (!file.open(QIODevice::ReadOnly)) {
		say(QStringLiteral("The file could not be opened."));
		return;
	}
	const QByteArray text = file.read(BSSH_KEY_FILE_LIMIT + 1);
	if (text.size() > BSSH_KEY_FILE_LIMIT) {
		say(QStringLiteral("This is not a private key."));
		return;
	}
	import_text(text, url.isLocalFile() ? QFileInfo(file).fileName() : QString());
}

void bssh_key_page::import_from_clipboard() {
	import_text(QGuiApplication::clipboard()->text().toUtf8(), QString());
}

bool bssh_key_page::import_text(const QByteArray &text, const QString &suggested_name) {
	if (bssh_is_certificate(text)) return import_certificate(text);

	QByteArray key;
	QString why;
	QString passphrase;
	QString note;
	for (;;) {
		const bssh_key_read_t read = bssh_read_private_key(text, passphrase, &key, &why);
		if (read == BSSH_KEY_READ) break;
		if (read == BSSH_KEY_UNREADABLE) {
			say(why);
			return false;
		}
		passphrase = ask(QStringLiteral("This key is encrypted"), QStringLiteral("Key passphrase"),
		                 QString(), false, note);
		if (passphrase.isNull()) return false;
		note = QStringLiteral("That passphrase did not open the key.");
	}

	const QString name = ask_for_name(QStringLiteral("A name for the imported key"), suggested_name);
	if (name.isNull() || !add(name, key)) return false;
	say(QStringLiteral("%1 is imported.").arg(name));
	return true;
}

bool bssh_key_page::import_certificate(const QByteArray &text) {
	bssh_certificate_t certificate;
	QString name;
	QString why;
	if (!bssh_read_certificate(text, &certificate, &why) || !bssh_ring_certify(certificate.line, &name, &why)) {
		say(why);
		return false;
	}
	reload();
	bool over = false;
	const QString term = certificate_term(certificate.line, &over);
	say((over ? QStringLiteral("%1 has its certificate, but it%2. Servers will refuse it.")
	          : QStringLiteral("%1 has its certificate%2.")).arg(name, term));
	return true;
}

bool bssh_key_page::copy_public_key() {
	const QString name = selected_key();
	for (const bssh_ring_key_t &key : bssh_ring_keys()) {
		if (key.name != name) continue;
		QGuiApplication::clipboard()->setText(key.public_line);
		say(QStringLiteral("Copied. On the server, add it as a line of ~/.ssh/authorized_keys."));
		return true;
	}
	return false;
}

void bssh_key_page::set_registry(bssh_session_registry *registry) {
	m_registry = registry;
	m_server->setVisible(registry != nullptr);
}

/* One entry a host: two tabs on it are the same file. */
void bssh_key_page::fill_servers() {
	m_servers->clear();
	QStringList seen;
	for (bssh_session *session : m_registry ? m_registry->sessions() : QList<bssh_session *>()) {
		const QString target = session->profile().target();
		if (!session->can_install_key() || seen.contains(target)) continue;
		seen.append(target);

		/* An ampersand in a name is a letter here, not an access key. */
		QAction *entry = m_servers->addAction(QString(target).replace(QLatin1Char('&'), QLatin1String("&&")));
		const QPointer<bssh_session> held(session);
		connect(entry, &QAction::triggered, this, [this, held] {
			if (held) add_to_server(held);
		});
	}
	if (seen.isEmpty())
		m_servers->addAction(QStringLiteral("Connect to the server first"))->setEnabled(false);

	bssh_fit_menu_to_input(m_servers);
	/* As wide as its button: on Android a popup sizes itself narrower than
	 * its entries and elides them, and here that is which server. */
	m_servers->setMinimumWidth(m_server->width());
}

void bssh_key_page::add_to_server(bssh_session *session) {
	const QString name = selected_key();
	const QString target = session->profile().target();
	for (const bssh_ring_key_t &key : bssh_ring_keys()) {
		if (key.name != name) continue;
		say(QStringLiteral("Adding %1 to %2...").arg(name, target));
		connect(session, &bssh_session::key_installed, this,
		        [this, name, target](int answer, const QString &why) {
			if (answer == BSSH_KEY_ADDED)
				say(QStringLiteral("%1 is added to %2. The next login there can use it.").arg(name, target));
			else if (answer == BSSH_KEY_THERE)
				say(QStringLiteral("%2 has %1 already.").arg(name, target));
			else
				say(why.isEmpty() ? QStringLiteral("%1 did not take the key: its ~/.ssh/authorized_keys "
				                                   "could not be written.").arg(target)
				                  : QStringLiteral("Not added: %1.").arg(why));
		}, Qt::SingleShotConnection);
		session->install_key(key.public_line);
		return;
	}
}

void bssh_key_page::ask_to_remove() {
	const QString name = selected_key();
	if (name.isEmpty()) return;

	QMessageBox box(this);
	box.setIcon(QMessageBox::Warning);
	box.setWindowTitle(QStringLiteral("Delete key"));
	box.setTextFormat(Qt::PlainText);
	box.setText(QStringLiteral("Delete the key %1?").arg(name));
	box.setInformativeText(QStringLiteral("There is no copy of it anywhere else unless you made "
	                                      "one, and a server that lets you in with this key "
	                                      "alone will not any more."));
	QPushButton *remove = box.addButton(QStringLiteral("Delete"), QMessageBox::DestructiveRole);
	box.addButton(QMessageBox::Cancel);
	box.setDefaultButton(QMessageBox::Cancel);
	box.exec();
	if (box.clickedButton() == remove) remove_key(name);
}

bool bssh_key_page::remove_key(const QString &name) {
	QString why;
	if (!m_unlock || !m_unlock()) why = QStringLiteral("The credential store is locked.");
	else if (bssh_ring_remove(name, &why)) {
		reload();
		say(QStringLiteral("%1 is deleted.").arg(name));
		return true;
	}
	say(why);
	return false;
}
