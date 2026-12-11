#include "ui/ssh_config_import.h"

#include <QCheckBox>
#include <QDialogButtonBox>
#include <QFileDialog>
#include <QFileInfo>
#include <QLabel>

#include "ui/wrapped_note.h"
#include <QListWidget>
#include <QMessageBox>
#include <QPushButton>
#include <QUrl>
#include <QVBoxLayout>

#include "model/profile_store.h"
#include "platform/platform.h"

namespace {

/* Everything the app cannot honour, phrased for someone who did not write it. */
QStringList caveats_of(const bssh_ssh_config_host_t &host) {
	QStringList out;
	/*
	 * The key IS imported now, so it is shown as information rather than
	 * as a warning -- it tells the user which host got which key without
	 * implying something was lost.
	 */
	if (!host.identity_file.isEmpty()) {
		out.append(QStringLiteral("key %1").arg(host.identity_file));
	}
	/*
	 * Same for the jump host, with one exception: a CHAIN cannot be
	 * honoured, and that is what has_unsupported() now reports.
	 */
	if (host.old_algorithms) out.append(QStringLiteral("allows old algorithms"));
	if (!host.proxy_jump.isEmpty()) {
		out.append(host.proxy_jump.contains(QLatin1Char(','))
		                   ? QStringLiteral("NOT imported: connects via %1")
		                             .arg(host.proxy_jump)
		                   : QStringLiteral("via %1").arg(host.proxy_jump));
	}
	if (!host.proxy_command.isEmpty())
		out.append(QStringLiteral("NOT imported: connects by running %1").arg(host.proxy_command));
	return out;
}

} /* namespace */

bssh_ssh_config_import::bssh_ssh_config_import(bssh_profile_store *store, QWidget *parent)
    : QDialog(parent),
      m_store(store),
      m_list(new QListWidget(this)),
      m_summary(new QLabel(this)),
      m_caveat(new QLabel(this)),
      m_included(bssh_wrapped_note(QString(), this)),
      m_ok(nullptr) {
	setWindowTitle(QStringLiteral("Import from OpenSSH config"));

	QVBoxLayout *layout = new QVBoxLayout(this);

	QLabel *intro = bssh_wrapped_note(
	        QStringLiteral("These hosts were found. Importing copies them in once -- "
	                        "BeerSSH does not read the file again, so editing a host here "
	                        "will not change your SSH config, and editing your SSH config "
	                        "will not change these."),
	        this);
	layout->addWidget(intro);

	m_included->setObjectName(QStringLiteral("import_included"));
	m_included->setTextFormat(Qt::PlainText);
	m_included->hide();
	layout->addWidget(m_included);

	m_list->setSelectionMode(QAbstractItemView::NoSelection);
	layout->addWidget(m_list, 1);

	bssh_wrap_note(m_caveat);
	layout->addWidget(m_caveat);

	layout->addWidget(m_summary);

	QDialogButtonBox *buttons =
	        new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, this);
	m_ok = buttons->button(QDialogButtonBox::Ok);
	m_ok->setText(QStringLiteral("Import"));
	connect(buttons, &QDialogButtonBox::accepted, this, &QDialog::accept);
	connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
	layout->addWidget(buttons);

	/*
	 * Roomier rows on touch, for the same reason the host list has them
	 * (sec 8.5): a checkbox is the smallest thing here and the one that
	 * has to be hit accurately.
	 */
	const bssh_platform *platform = bssh_platform::instance();
	if (platform && platform->is_touch_primary()) {
		m_list->setStyleSheet(QStringLiteral("QListWidget::item { min-height: 48px; }"));
	}

	resize(520, 420);
}

/* The first few: a file can include a hundred. */
static QString included_names(const QStringList &included) {
	QStringList some = included.mid(0, 4);
	if (included.size() > some.size()) some << QStringLiteral("...");
	return some.join(QStringLiteral(", "));
}

void bssh_ssh_config_import::set_included(const QStringList &included) {
	m_included->setText(QStringLiteral("It also includes %1, which BeerSSH does not open by itself. Import "
	                                   "those files on their own for the hosts in them.")
	                            .arg(included_names(included)));
	m_included->setVisible(!included.isEmpty());
}

QString bssh_ssh_config_import::nothing_to_import(const QString &file, const QStringList &included) {
	if (included.isEmpty())
		return QStringLiteral("%1 parsed, but it names no specific hosts -- only wildcard or Match rules.")
		        .arg(file);
	return QStringLiteral("%1 names no hosts itself. It includes %2, which BeerSSH does not open by itself: "
	                      "import those files on their own.").arg(file, included_names(included));
}

void bssh_ssh_config_import::set_hosts(const QList<bssh_ssh_config_host_t> &hosts) {
	m_hosts = hosts;
	m_list->clear();

	for (const bssh_ssh_config_host_t &host : m_hosts) {
		const bssh_profile_t profile = host.to_profile();

		QString label = host.alias;
		if (profile.target() != host.alias) {
			label += QStringLiteral("  --  ") + profile.target();
		}

		const QStringList caveats = caveats_of(host);
		if (!caveats.isEmpty()) {
			label += QStringLiteral("   [%1]").arg(caveats.join(QStringLiteral(", ")));
		}

		QListWidgetItem *item = new QListWidgetItem(label, m_list);
		item->setFlags(item->flags() | Qt::ItemIsUserCheckable);
		item->setCheckState(Qt::Checked);
	}

	connect(m_list, &QListWidget::itemChanged, this, &bssh_ssh_config_import::update_summary);
	update_summary();
}

void bssh_ssh_config_import::update_summary() {
	int checked = 0;
	int flagged = 0;

	for (int i = 0; i < m_list->count() && i < m_hosts.size(); ++i) {
		if (m_list->item(i)->checkState() != Qt::Checked) continue;
		++checked;
		if (m_hosts.at(i).has_unsupported()) ++flagged;
	}

	m_summary->setText(checked == 1 ? QStringLiteral("1 host selected.")
	                                : QStringLiteral("%1 hosts selected.").arg(checked));
	if (m_ok) m_ok->setEnabled(checked > 0);

	/*
	 * Said before the import rather than after, and said as what it means
	 * for connecting rather than as the name of a directive. A host that
	 * quietly loses its jump host looks like an app that cannot reach the
	 * machine, and the user has no reason to suspect the importer.
	 */
	if (flagged == 0) {
		m_caveat->clear();
		return;
	}

	m_caveat->setText(QStringLiteral(
	        "%1 of them reach their machine through a CHAIN of hosts, or a program "
	        "of their own. BeerSSH goes through one jump host and runs no program, "
	        "so those may not connect -- "
	        "everything else about them, including any key they name, still comes "
	        "across.").arg(flagged));
}

int bssh_ssh_config_import::import_selected() {
	if (!m_store) return 0;

	/*
	 * Added, never merged onto an existing host of the same name. The
	 * config file and the store are two independent lists after this
	 * point (see the dialog's own comment), so a second import must not
	 * silently rewrite hosts the user has since edited here.
	 */
	int added = 0;
	for (int i = 0; i < m_list->count() && i < m_hosts.size(); ++i) {
		if (m_list->item(i)->checkState() != Qt::Checked) continue;

		bssh_profile_t profile = m_hosts.at(i).to_profile();

		/*
		 * Asked of the store each time round rather than tracked here,
		 * so a name taken by the host saved on the previous iteration
		 * counts -- and so this agrees with the preset importers, which
		 * ask the same question of the same object.
		 */
		profile.name = m_store->unique_profile_name(profile.name);

		if (m_store->save(profile) == 0) continue;
		++added;
	}

	return added;
}

int bssh_ssh_config_import::run(bssh_profile_store *store, QWidget *parent) {
	if (!store) return -1;

	const bssh_platform *platform = bssh_platform::instance();
	const bool touch = platform && platform->is_touch_primary();

	QFileDialog dialog(parent, QStringLiteral("Open OpenSSH config"));
	dialog.setAcceptMode(QFileDialog::AcceptOpen);
	dialog.setFileMode(QFileDialog::ExistingFile);

	if (touch) {
		/* Same wildcard, and the same known limitation, as the preset
		 * import -- see bssh_preset_editor::import_preset. */
		dialog.setMimeTypeFilters({ QStringLiteral("*/*") });
	} else {
		/*
		 * The config has no extension, so a name filter would hide the
		 * one file this dialog exists to open. Starting IN ~/.ssh is
		 * what saves the typing instead.
		 */
		const QFileInfo config(bssh_ssh_config::default_path());
		if (config.exists()) {
			dialog.setDirectory(config.absolutePath());
			dialog.selectFile(config.absoluteFilePath());
		}
	}

	if (dialog.exec() != QDialog::Accepted) return -1;

	const QList<QUrl> chosen = dialog.selectedUrls();
	if (chosen.isEmpty()) return -1;

	const QUrl url = chosen.first();
	const QString path = url.isLocalFile() ? url.toLocalFile() : url.toString();
	if (path.isEmpty()) return -1;

	bool ok = false;
	QStringList included;
	const QList<bssh_ssh_config_host_t> hosts = bssh_ssh_config::read(path, &ok, &included);

	if (!ok) {
		QMessageBox::warning(parent, QStringLiteral("Import failed"),
		                      QStringLiteral("%1 could not be opened.").arg(path));
		return -1;
	}

	/*
	 * An empty result is reported rather than shown as an empty list. A
	 * config of nothing but `Host *` and Match blocks parses perfectly
	 * and describes no machine anyone can connect to, and "0 hosts" in a
	 * blank dialog reads as a broken importer.
	 */
	if (hosts.isEmpty()) {
		QMessageBox::information(parent, QStringLiteral("Nothing to import"),
		                          nothing_to_import(QFileInfo(path).fileName(), included));
		return -1;
	}

	bssh_ssh_config_import importer(store, parent);
	importer.set_hosts(hosts);
	importer.set_included(included);
	if (importer.exec() != QDialog::Accepted) return -1;

	return importer.import_selected();
}

void bssh_ssh_config_import::run_export(bssh_profile_store *store, QWidget *parent) {
	if (!store) return;

	QMessageBox said(parent);
	said.setTextFormat(Qt::PlainText);
	said.setWindowTitle(QStringLiteral("Export hosts"));

	QStringList refused;
	const QList<bssh_profile_t> hosts = store->profiles();
	const QString text = bssh_ssh_config::write(hosts, &refused);
	const int written = int(hosts.size() - refused.size());
	if (written <= 0) {
		said.setIcon(QMessageBox::Information);
		said.setText(QStringLiteral("There are no saved hosts to export."));
		said.exec();
		return;
	}

	const QString path = QFileDialog::getSaveFileName(parent, QStringLiteral("Export hosts"),
	                                                  QStringLiteral("beerssh-hosts.conf"));
	if (path.isEmpty()) return;

	if (!bssh_ssh_config::save(path, text)) {
		said.setIcon(QMessageBox::Warning);
		said.setText(QStringLiteral("The file could not be written."));
		said.exec();
		return;
	}
	said.setIcon(QMessageBox::Information);
	said.setText(written == 1 ? QStringLiteral("1 host was exported as an OpenSSH config.")
	                          : QStringLiteral("%1 hosts were exported as an OpenSSH config.").arg(written));
	QString more = QStringLiteral("On another device, Import from SSH config reads it. Passwords, keys, "
	                              "folders and terminal settings are not in it.");
	if (!refused.isEmpty())
		more += QStringLiteral("\n\nLeft out, having a value such a file cannot hold: %1")
		                .arg(refused.join(QStringLiteral(", ")));
	said.setInformativeText(more);
	said.exec();
}
