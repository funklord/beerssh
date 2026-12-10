#include "ssh/login.h"

#include <QStandardPaths>
#include <QTimer>

#include <libssh/libssh.h>

#include "platform/platform.h"
#include "ssh/key_material.h"

QString bssh_key_directory() {
	const bssh_platform *platform = bssh_platform::instance();
	const QString dir = platform ? platform->openssh_directory() : QString();
	return dir.isEmpty() ? QStandardPaths::writableLocation(QStandardPaths::HomeLocation)
	                               + QStringLiteral("/.ssh")
	                     : dir;
}

bssh_auth_outcome_t bssh_auth_outcome(int auth_result) {
	/* An int rather than the enum, for the reason bssh_host_key_verdict
	 * gives: a value libssh never defined must not be cast into it. */
	switch (auth_result) {
	case SSH_AUTH_SUCCESS:
		return BSSH_AUTH_ACCEPTED;

	case SSH_AUTH_DENIED:
		return BSSH_AUTH_REJECTED;

	/*
	 * The credential WAS accepted and the server wants another method --
	 * `AuthenticationMethods password,keyboard-interactive` and friends.
	 * Reported as "Authentication failed", which is false in the way that
	 * costs the most: the user retypes a password that was right.
	 *
	 * The key paths already fell through to the next prompt on this,
	 * which is the correct move and was an accident of testing only for
	 * SUCCESS. Naming it makes both deliberate.
	 */
	case SSH_AUTH_PARTIAL:
		return BSSH_AUTH_NEEDS_MORE;

	/*
	 * No verdict on the credential. ERROR is a transport or protocol
	 * fault; INFO and AGAIN belong to keyboard-interactive, whose
	 * step_questions() takes both before it asks here. If one arrives from
	 * anything else, the safe reading is that nothing was decided rather
	 * than that the password was wrong.
	 */
	case SSH_AUTH_ERROR:
	case SSH_AUTH_INFO:
	case SSH_AUTH_AGAIN:
		return BSSH_AUTH_ERRORED;
	}

	return BSSH_AUTH_ERRORED;
}

/*
 * Asked first whether the server would take it, as ssh(1) does: a
 * signature is made only for a key that can work. And as there, a key with
 * a certificate is offered with it and then without.
 */
static bssh_auth_outcome_t offer_keys(ssh_session on, const QList<QByteArray> &keys) {
	struct offer_t {
		QByteArray key;
		QByteArray certificate;
	};
	QList<offer_t> offers;
	for (const QByteArray &text : keys) {
		offer_t offer;
		bssh_split_certificate(text, &offer.key, &offer.certificate);
		if (!offer.certificate.isEmpty()) offers.append(offer);
		offers.append({ offer.key, QByteArray() });
	}

	for (const offer_t &offer : offers) {
		ssh_key key = nullptr;
		if (ssh_pki_import_privkey_base64(offer.key.constData(), nullptr, nullptr, nullptr, &key) != SSH_OK)
			continue;
		ssh_key certificate = nullptr;
		if (!offer.certificate.isEmpty()) {
			const QList<QByteArray> words = offer.certificate.split(' ');
			if (ssh_pki_import_cert_base64(words.value(1).constData(),
			                               ssh_key_type_from_name(words.first().constData()),
			                               &certificate) != SSH_OK
			    || ssh_pki_copy_cert_to_privkey(certificate, key) != SSH_OK) {
				ssh_key_free(certificate);
				ssh_key_free(key);
				continue;
			}
		}

		/* Asked with the certificate itself: of a private key that has one
		 * libssh sends the certificate under the plain key's type, which
		 * OpenSSH refuses. Signed with the key, which then names it right. */
		int rc = ssh_userauth_try_publickey(on, nullptr, certificate ? certificate : key);
		if (rc == SSH_AUTH_SUCCESS) rc = ssh_userauth_publickey(on, nullptr, key);
		ssh_key_free(certificate);
		ssh_key_free(key);

		const bssh_auth_outcome_t outcome = bssh_auth_outcome(rc);
		if (outcome != BSSH_AUTH_REJECTED) return outcome;
	}
	return BSSH_AUTH_REJECTED;
}

bool bssh_asks_for_password(const QString &prompt) {
	QString text = prompt.simplified().toLower();

	/* OpenSSH's client-side-looking prefix, added by sshd's PAM. */
	if (text.startsWith(QLatin1Char('('))) {
		const int end = text.indexOf(QLatin1String(") "));
		if (end > 0) text = text.mid(end + 2);
	}
	while (text.endsWith(QLatin1Char(':')) || text.endsWith(QLatin1Char(' '))) text.chop(1);
	return text == QLatin1String("password") || text.startsWith(QLatin1String("password for "));
}

namespace {

/*
 * The key files that would be offered and cannot be read without a
 * passphrase: the host's own, which the defaults do not have to include,
 * and then those. Asked of the files. It was enough that a default one
 * existed, so a locked key named for the host was never asked about, and
 * an open one the server had just refused was.
 */
QStringList locked_key_files(const QString &identity_file) {
	QStringList paths;
	if (!identity_file.isEmpty()) {
		paths << identity_file;
		if (paths.first().startsWith(QStringLiteral("~/")))
			paths.first().replace(0, 1, QStandardPaths::writableLocation(QStandardPaths::HomeLocation));
	}
	for (const char *name : { "id_ed25519", "id_ecdsa", "id_rsa" })
		paths << bssh_key_directory() + QLatin1Char('/') + QString::fromLatin1(name);
	paths.removeDuplicates();

	QStringList locked;
	for (const QString &path : paths)
		if (bssh_key_file_opens(path, QString()) == BSSH_KEY_NEEDS_PASSPHRASE) locked << path;
	return locked;
}

} /* namespace */

bssh_login::bssh_login(ssh_session session, const QString &identity_file,
                       const QList<QByteArray> &offered_keys, QObject *parent)
    : QObject(parent), m_session(session), m_identity_file(identity_file),
      m_offered_keys(offered_keys) {
}

void bssh_login::fail(const QString &why) {
	take_banner();
	emit failed(why);
}

QString bssh_login::error() const {
	return m_session ? QString::fromUtf8(ssh_get_error(m_session)) : QStringLiteral("no session");
}

/*
 * A banner the server has sent since the last one. libssh keeps only the
 * latest, so it is looked for at every step of a login.
 */
void bssh_login::take_banner() {
	char *text = m_session ? ssh_get_issue_banner(m_session) : nullptr;
	if (!text) return;
	const QString said = QString::fromUtf8(text);
	ssh_string_free_char(text);
	if (said.isEmpty() || said == m_banner) return;
	m_banner = said;
	emit banner_received(said);
}

void bssh_login::let_in() {
	take_banner();
	emit accepted();
}

void bssh_login::start() {
	if (!m_session) return;

	/*
	 * "none" before anything, as ssh(1) does: the answer is the list of
	 * methods the server takes, which decides what is worth asking a
	 * person for. OpenSSH does not count a "none" that comes first as a
	 * failure. A server that lets it in wants no credential at all.
	 */
	m_asked_methods.start();
	ask_for_methods();
}

/* How often an answer still out is looked for: nobody sees 50 ms after
 * typing a code. */
static const int BSSH_QUESTION_POLL_MS = 50;

/* How long a server may take to answer "none": a link's time, or a
 * person's once it has said what it is waiting for. */
static const int BSSH_METHODS_PATIENCE_MS = 30 * 1000;
static const int BSSH_APPROVAL_PATIENCE_MS = 10 * 60 * 1000;

/*
 * Not blocking, for the reason step_questions() gives: Tailscale's SSH
 * server answers "none" with a banner naming a page to approve the login
 * on, and then with nothing until somebody has. So the banner is passed on
 * while the answer is still out, and a closing tab is not held up.
 */
void bssh_login::ask_for_methods() {
	if (!m_session) return;

	ssh_set_blocking(m_session, 0);
	const int rc = ssh_userauth_none(m_session, nullptr);
	ssh_set_blocking(m_session, 1);
	take_banner();

	if (rc == SSH_AUTH_AGAIN) {
		if (m_asked_methods.elapsed() > (m_banner.isEmpty() ? BSSH_METHODS_PATIENCE_MS
		                                                    : BSSH_APPROVAL_PATIENCE_MS)) {
			fail(QStringLiteral("the server did not answer the login"));
			return;
		}
		QTimer::singleShot(BSSH_QUESTION_POLL_MS, this, &bssh_login::ask_for_methods);
		return;
	}

	switch (bssh_auth_outcome(rc)) {
	case BSSH_AUTH_ACCEPTED:
		let_in();
		return;
	case BSSH_AUTH_ERRORED:
		fail(error());
		return;
	case BSSH_AUTH_REJECTED:
	case BSSH_AUTH_NEEDS_MORE:
		break;
	}
	try_keys();
}

void bssh_login::try_keys() {
	/*
	 * Keys first, and this is the ordering every SSH client uses:
	 * ssh_userauth_publickey_auto tries the agent and then the default
	 * identities (~/.ssh/id_ed25519 and friends). Most people have one,
	 * and asking for a password before trying is asking for a credential
	 * that was never needed.
	 *
	 * It also removes the reason M5 had to keep the password in memory
	 * for the life of the session: a key-authenticated session can
	 * reconnect on its own after a network drop, with nothing held.
	 *
	 * A passphrase-protected key with no agent loaded is NOT handled here
	 * -- passing nullptr means "unencrypted keys and the agent only", and
	 * a passphrase prompt is its own piece of UI. Such a key simply falls
	 * through to the password path rather than silently failing.
	 */
	const int taken = ssh_userauth_list(m_session, nullptr);
	bssh_auth_outcome_t key_outcome = BSSH_AUTH_REJECTED;
	if (taken == 0 || (taken & SSH_AUTH_METHOD_PUBLICKEY))
		key_outcome = offer_keys(m_session, m_offered_keys);
	if (key_outcome == BSSH_AUTH_REJECTED)
		key_outcome = bssh_auth_outcome(ssh_userauth_publickey_auto(m_session, nullptr, nullptr));
	if (key_outcome == BSSH_AUTH_ACCEPTED) {
		let_in();
		return;
	}

	/*
	 * A transport fault is not a rejected key. Prompting for a credential
	 * after one asks the user to answer for something that never reached
	 * a verdict, and their answer cannot help.
	 */
	if (key_outcome == BSSH_AUTH_ERRORED) {
		fail(error());
		return;
	}

	/*
	 * The key WORKED and the server wants a second factor
	 * (`AuthenticationMethods publickey,keyboard-interactive`). Straight
	 * to that: offering to unlock the key would be answering a question
	 * nobody asked, since the key is already accepted.
	 */
	if (key_outcome == BSSH_AUTH_NEEDS_MORE) {
		ask_next();
		return;
	}

	/*
	 * A key on disk that is locked, with no agent holding it, was not
	 * offered. Offer to unlock it before falling back to a
	 * password -- which for a server that only accepts keys is not a
	 * fallback at all, just a prompt that cannot succeed. Not where the
	 * server takes no key: unlocking one is then the prompt that cannot.
	 */
	const int methods = ssh_userauth_list(m_session, nullptr);
	const bool takes_keys = methods == 0 || (methods & SSH_AUTH_METHOD_PUBLICKEY);
	if (takes_keys && !locked_key_files(m_identity_file).isEmpty()) {
		emit key_passphrase_required();
		return;
	}

	ask_next();
}

/*
 * The method a person answers, from what the server last said it takes.
 *
 * Its own questions before the password method where it offers both, as
 * ssh(1) orders them: a server asking for a one-time code can only ask it
 * there, and refuses the right password sent the other way. One that
 * offers no list at all is asked for a password, as before there was a
 * choice to make.
 */
void bssh_login::ask_next() {
	take_banner();
	const int methods = ssh_userauth_list(m_session, nullptr);

	if ((methods & SSH_AUTH_METHOD_INTERACTIVE) && !m_questions_useless) {
		begin_questions();
		return;
	}
	if (methods == 0 || (methods & SSH_AUTH_METHOD_PASSWORD)) {
		m_password_by_question = false;
		emit password_required();
		return;
	}
	refuse_login();
}

/* Nothing left to offer, said with what the server would have taken. */
void bssh_login::refuse_login() {
	const int methods = ssh_userauth_list(m_session, nullptr);
	emit refused();
	fail(methods & SSH_AUTH_METHOD_PUBLICKEY
	             ? QStringLiteral("the server lets this user in with a key only, and accepted "
	                              "none of yours")
	             : QStringLiteral("the server offers no way to log in that BeerSSH has"));
}

/* How long a server may take over an answer: a push to a phone is
 * approved by a person, and the services give them a minute. */
static const int BSSH_QUESTION_PATIENCE_MS = 120 * 1000;

/* Rounds with nothing to answer, one after another. Each is legal and a
 * server sending them for ever would hold this thread. */
static const int BSSH_SILENT_ROUND_LIMIT = 16;

void bssh_login::begin_questions() {
	m_questions = questions_t();
	m_questions.since.start();
	step_questions();
}

/*
 * One exchange, as far as it goes without anybody.
 *
 * Not blocking, unlike every other call here: the server may wait on a
 * person with a phone before it answers, and a closing tab waits for this
 * thread. So an answer not here yet is asked for again from a timer, and
 * the one that closes it gets its turn between.
 */
void bssh_login::step_questions() {
	if (!m_session) return;

	for (;;) {
		ssh_set_blocking(m_session, 0);
		const int rc = ssh_userauth_kbdint(m_session, nullptr, nullptr);
		ssh_set_blocking(m_session, 1);
		take_banner();

		if (rc == SSH_AUTH_AGAIN) {
			if (m_questions.since.elapsed() > BSSH_QUESTION_PATIENCE_MS) {
				fail(QStringLiteral("the server did not answer the login"));
				return;
			}
			QTimer::singleShot(BSSH_QUESTION_POLL_MS, this, &bssh_login::step_questions);
			return;
		}

		if (rc != SSH_AUTH_INFO) {
			switch (bssh_auth_outcome(rc)) {
			case BSSH_AUTH_ACCEPTED:
				let_in();
				return;
			case BSSH_AUTH_NEEDS_MORE:
				ask_next();
				return;
			case BSSH_AUTH_ERRORED:
				fail(error());
				return;
			case BSSH_AUTH_REJECTED:
				break;
			}

			/*
			 * Refused without a question: the method is offered and
			 * nothing is behind it, as an sshd with neither PAM nor BSD
			 * auth does. The password method is what is left.
			 */
			if (!m_questions.password_given && !m_questions.others_asked) {
				m_questions_useless = true;
				ask_next();
				return;
			}

			/* Only the password was asked, so it is what was wrong. */
			if (!m_questions.others_asked) {
				emit password_rejected();
				return;
			}

			/* Which answer was wrong is not said, so all are asked again. */
			emit answers_rejected();
			begin_questions();
			return;
		}

		const QString said[] = {
			QString::fromUtf8(ssh_userauth_kbdint_getname(m_session)).trimmed(),
			QString::fromUtf8(ssh_userauth_kbdint_getinstruction(m_session)).trimmed()
		};
		for (const QString &line : said) {
			if (line.isEmpty()) continue;
			if (!m_questions.note.isEmpty()) m_questions.note += QLatin1Char('\n');
			m_questions.note += line;
		}

		/* Nothing to answer, and the server still waits to be told so. */
		const int count = ssh_userauth_kbdint_getnprompts(m_session);
		if (count <= 0) {
			if (++m_questions.silent_rounds > BSSH_SILENT_ROUND_LIMIT) {
				fail(QStringLiteral("the server kept the login going without asking anything"));
				return;
			}
			m_questions.since.start();
			continue;
		}

		QStringList prompts;
		QList<bool> echo;
		for (int i = 0; i < count; ++i) {
			char shown = 0;
			const char *prompt = ssh_userauth_kbdint_getprompt(m_session, (unsigned int)i, &shown);
			prompts.append(QString::fromUtf8(prompt));
			echo.append(shown != 0);
		}

		const bool first = !m_questions.password_given && !m_questions.others_asked;
		if (first && count == 1 && !echo.first() && bssh_asks_for_password(prompts.first())) {
			m_questions.password_given = true;
			if (!m_password_ready.isNull()) {
				const QByteArray answer = m_password_ready.toUtf8();
				m_password_ready = QString();
				ssh_userauth_kbdint_setanswer(m_session, 0, answer.constData());
				m_questions.since.start();
				continue;
			}
			m_questions.waiting = true;
			m_questions.round_is_password = true;
			m_password_by_question = true;
			emit password_required();
			return;
		}

		/* A password held for a question that did not come is not sent. */
		m_password_ready = QString();
		m_questions.others_asked = true;
		m_questions.waiting = true;
		m_questions.round_is_password = false;
		const QString note = m_questions.note;
		m_questions.note.clear();
		emit questions_asked(note, prompts, echo);
		return;
	}
}

void bssh_login::answer(const QStringList &answers) {
	/* Late, after a drop or a second answer to one round: nothing waits. */
	if (!m_session || !m_questions.waiting || m_questions.round_is_password) return;
	m_questions.waiting = false;

	const int count = ssh_userauth_kbdint_getnprompts(m_session);
	for (int i = 0; i < count; ++i) {
		const QByteArray answer = answers.value(i).toUtf8();
		ssh_userauth_kbdint_setanswer(m_session, (unsigned int)i, answer.constData());
	}
	m_questions.since.start();
	step_questions();
}

void bssh_login::give_passphrase(const QString &passphrase) {
	if (!m_session) return;

	/* Declined: what else the server takes is asked instead. */
	if (passphrase.isEmpty()) {
		ask_next();
		return;
	}

	/*
	 * Tried on the files before the server hears of it: libssh does not
	 * say whether the passphrase or the key was wrong, and a mistyped one
	 * went on to a password prompt, or to no prompt at all where only keys
	 * get in.
	 */
	bool opens = false;
	for (const QString &path : locked_key_files(m_identity_file))
		if (bssh_key_file_opens(path, passphrase) == BSSH_KEY_READ) opens = true;
	if (!opens) {
		emit key_passphrase_rejected();
		return;
	}

	const QByteArray passphrase_utf8 = passphrase.toUtf8();
	const bssh_auth_outcome_t outcome = bssh_auth_outcome(
	        ssh_userauth_publickey_auto(m_session, nullptr, passphrase_utf8.constData()));

	if (outcome == BSSH_AUTH_ACCEPTED) {
		let_in();
		return;
	}

	/* Not a wrong passphrase; nothing was decided. See try_keys(). */
	if (outcome == BSSH_AUTH_ERRORED) {
		fail(error());
		return;
	}

	/* The key is open and the server does not accept it, or wants more. */
	ask_next();
}

void bssh_login::give_password(const QString &password) {
	if (!m_session) {
		fail(QStringLiteral("not connected"));
		return;
	}

	/*
	 * Asked for by a question of the server's: answered there. After a
	 * refusal that exchange is over, so a new one is begun and the
	 * password waits for its question.
	 */
	if (m_password_by_question) {
		if (m_questions.waiting && m_questions.round_is_password) {
			m_questions.waiting = false;
			ssh_userauth_kbdint_setanswer(m_session, 0, password.toUtf8().constData());
			m_questions.since.start();
			step_questions();
			return;
		}
		m_password_ready = password.isNull() ? QStringLiteral("") : password;
		begin_questions();
		return;
	}

	const QByteArray password_utf8 = password.toUtf8();
	const int rc = ssh_userauth_password(m_session, nullptr, password_utf8.constData());

	switch (bssh_auth_outcome(rc)) {
	case BSSH_AUTH_ACCEPTED:
		let_in();
		return;

	/*
	 * Refused, and the session is still there to try another: libssh
	 * keeps it authenticating until the server gives up on its own
	 * MaxAuthTries, which arrives as a dropped connection.
	 */
	case BSSH_AUTH_REJECTED:
		emit password_rejected();
		return;

	/*
	 * The server took it and wants another method too
	 * (`AuthenticationMethods password,keyboard-interactive`).
	 */
	case BSSH_AUTH_NEEDS_MORE:
		ask_next();
		return;

	case BSSH_AUTH_ERRORED:
		fail(error());
		return;
	}
}
