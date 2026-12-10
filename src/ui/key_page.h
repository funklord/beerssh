#ifndef BSSH_KEY_PAGE_H
#define BSSH_KEY_PAGE_H

#include <QWidget>

#include <functional>

class QLabel;
class QListWidget;
class QPushButton;
class bssh_password_prompt;
class bssh_session;
class bssh_session_registry;
class QMenu;

/*
 * bssh_key_page -- BeerSSH's own private keys: made here, imported, their
 * public halves copied out, deleted (project.md sec 11, *Keys of BeerSSH's
 * own*).
 *
 * One widget for both platforms, as the licences page is: a page of the
 * phone's settings, and a dialog beside the desktop's key field. It shows
 * names and public halves and never a private key, which leaves the secret
 * store only to be offered to a server.
 */
class bssh_key_page : public QWidget {
	Q_OBJECT

public:
	/*
	 * `unlock` opens the credential store, asking for its passphrase where
	 * it has one, and answers whether it is open.
	 */
	explicit bssh_key_page(std::function<bool()> unlock, QWidget *parent = nullptr);

	/* The list as it is now; another window may have changed it. */
	void reload();

	/*
	 * How a prompt is opened and whether it was answered: the window's,
	 * which puts its keyboard away and follows the choice between
	 * Android's and BeerSSH's. Without it a prompt is opened plainly.
	 */
	void set_prompt_runner(std::function<bool(bssh_password_prompt &)> run) { m_run = std::move(run); }

	/*
	 * Whose connections "Add to Server" offers; without it the button is
	 * not there.
	 */
	void set_registry(bssh_session_registry *registry);

	/* Offers "Use for This Host" too, answered with key_chosen. */
	void set_choosing(bool choosing);

	QString selected_key() const;

	/*
	 * What the buttons do, once their file, name or confirmation is had.
	 * Each says on the page what happened, and answers whether it did.
	 */
	bool add_new_key(const QString &name);
	bool import_text(const QByteArray &text, const QString &suggested_name);

	/* What import_text() does with a certificate: it goes to its key. */
	bool import_certificate(const QByteArray &text);
	bool copy_public_key();
	bool remove_key(const QString &name);
	void add_to_server(bssh_session *session);

signals:
	void back_requested();
	void key_chosen(const QString &name);

protected:
	void showEvent(QShowEvent *event) override;

private:
	void ask_for_new_key();
	void import_from_file();
	void import_from_clipboard();
	void ask_to_remove();
	void fill_servers();
	void update_buttons();
	void say(const QString &what);

	/* A line of text, or a null string where it was cancelled. `note` says
	 * why it is asked again. */
	QString ask(const QString &question, const QString &field, const QString &answer, bool shown,
	            const QString &note = QString());

	/* A name that can be a key's, asked for until it is one. */
	QString ask_for_name(const QString &question, const QString &suggested);

	/* Adds a key and shows it chosen in the list. */
	bool add(const QString &name, const QByteArray &key);

	std::function<bool()> m_unlock;
	std::function<bool(bssh_password_prompt &)> m_run;
	QListWidget *m_list;
	QLabel *m_said;
	QPushButton *m_copy;
	QPushButton *m_remove;
	QPushButton *m_server;
	QMenu *m_servers;
	bssh_session_registry *m_registry = nullptr;
	QPushButton *m_use;
};

#endif /* BSSH_KEY_PAGE_H */
