#ifndef BSSH_LOGIN_H
#define BSSH_LOGIN_H

#include <QByteArray>
#include <QElapsedTimer>
#include <QList>
#include <QObject>
#include <QString>
#include <QStringList>

/* libssh's own name for it, without its header: see the promise in
 * ssh_session_libssh.h. */
struct ssh_session_struct;

/*
 * What libssh's authentication result actually said (project.md sec 11).
 *
 * Same reasoning as bssh_host_key_verdict (ssh_session_libssh.h), and the same int rather
 * than enum ssh_auth_e for the same header promise. libssh answers six
 * ways and only one of them means "the credential was wrong"; collapsing
 * the rest into that is how a correct password came to be reported as a
 * failure.
 */
enum bssh_auth_outcome_t {
	BSSH_AUTH_ACCEPTED,    /* through; nothing further is wanted */
	BSSH_AUTH_REJECTED,    /* the credential was wrong */
	BSSH_AUTH_NEEDS_MORE,  /* accepted, and the server wants another factor */
	BSSH_AUTH_ERRORED      /* no verdict on the credential at all */
};

bssh_auth_outcome_t bssh_auth_outcome(int auth_result);

/*
 * Where the default key files are, told to libssh for every session. Left
 * to itself it takes the account's home from the password database, so a
 * HOME set to something else was followed by this app and not by it: the
 * suite, in a home of its own, offered its servers the key of whoever ran
 * it, and on Android that database names no home an app can have.
 */
QString bssh_key_directory();

/*
 * Whether a server's question is plainly the account's password, as PAM
 * and BSD auth ask it: "Password:", "Password for alice@host:", and
 * OpenSSH's "(alice@host) Password:". Strict on purpose. A question taken
 * for it is answered with a stored password without anybody seeing it, so
 * "One-time password", "New password" and everything not recognised is
 * put to the user instead.
 */
bool bssh_asks_for_password(const QString &prompt);

/*
 * One login to one server (project.md sec 11): the methods it takes, the
 * keys there are, and whatever a person has to answer, until it lets us in
 * or will not.
 *
 * Its own class because a connection can need two: the jump host's, and
 * then the target's through it (sec 10.5). Both are asked the same way,
 * and who is asking is the owner's to say.
 *
 * It lives on the transport's thread and uses a session it does not own.
 * stop() before that session goes; nothing is touched after it.
 */
class bssh_login : public QObject {
	Q_OBJECT

public:
	bssh_login(ssh_session_struct *session, const QString &identity_file,
	           const QList<QByteArray> &offered_keys, QObject *parent);

	void start();
	void stop() { m_session = nullptr; }

	/* The answers to the signals below, each to its own. An empty
	 * passphrase declines: what else the server takes is asked instead. */
	void give_passphrase(const QString &passphrase);
	void give_password(const QString &password);
	void answer(const QStringList &answers);

signals:
	void accepted();

	/* refused() before failed() where nothing we have could get in. */
	void refused();
	void failed(const QString &why);

	/* As bssh_ssh_session has them. */
	void banner_received(const QString &text);
	void key_passphrase_required();
	void key_passphrase_rejected();
	void password_required();
	void password_rejected();
	void questions_asked(const QString &note, const QStringList &prompts, const QList<bool> &echo);
	void answers_rejected();

private:
	void let_in();
	void fail(const QString &why);
	QString error() const;
	void take_banner();
	void ask_for_methods();
	void try_keys();

	/*
	 * Keyboard-interactive. ask_next() picks the method a person answers,
	 * from what the server says it takes; the rest is one exchange, which
	 * step_questions() carries on until the server asks, accepts or
	 * refuses.
	 */
	void ask_next();
	void begin_questions();
	void step_questions();
	void refuse_login();

	struct questions_t {
		bool waiting = false;         /* a round stands unanswered */
		bool round_is_password = false;
		bool password_given = false;  /* this exchange asked for it */
		bool others_asked = false;    /* and for something else */
		int silent_rounds = 0;        /* rounds with no question in them */
		QString note;
		QElapsedTimer since;          /* what the server is slow to answer */
	};
	questions_t m_questions;

	/* The password last asked for was the server's question, not the method. */
	bool m_password_by_question = false;

	/* Offered by the server, and refused before it asked anything. */
	bool m_questions_useless = false;

	/* A password typed after a refusal, for the exchange about to start. */
	QString m_password_ready;

	ssh_session_struct *m_session;
	QString m_identity_file;
	QList<QByteArray> m_offered_keys;
	QString m_banner;          /* the last one passed on */
	QElapsedTimer m_asked_methods;
};

#endif /* BSSH_LOGIN_H */
