#ifndef BSSH_LOGIN_TEST_H
#define BSSH_LOGIN_TEST_H

#include <QObject>

/*
 * The ways in a person answers, over the real transport (project.md sec
 * 11): keyboard-interactive, the password method, and the choice between
 * them. Against a scripted server in this process, since an sshd that asks
 * for a one-time code needs PAM configured as root. tool/check-ssh.sh is
 * where a real one is.
 */
class login_test : public QObject {
	Q_OBJECT

private slots:
	void initTestCase();
	void cleanupTestCase();

	void only_a_plain_password_question_is_a_password();
	void a_code_is_asked_for_after_the_password();
	void a_password_only_asked_as_a_question_gets_in();
	void refused_answers_are_asked_for_again();
	void questions_the_server_has_none_of_fall_back_to_the_password();
	void a_password_can_be_half_of_it();
	void a_server_that_takes_only_keys_says_so();
	void a_server_that_wants_nothing_is_let_in();
	void what_the_server_says_comes_with_the_question();
	void a_tab_closes_while_the_server_thinks();
	void a_key_of_beersshs_own_gets_in();
	void a_key_can_be_half_of_it();
	void a_locked_key_file_asks_for_its_passphrase();
	void an_open_key_the_server_refuses_asks_for_none();
	void a_banner_comes_while_the_server_waits();

	/* Through a jump host (sec 10.5), which is logged in to first. */
	void a_jump_host_and_its_target_each_get_their_own_password();
	void a_jump_host_asks_for_a_code();
	void a_jump_host_asks_for_a_locked_keys_passphrase();
	void a_jump_host_that_is_not_known_is_never_logged_in_to();

	/* ~/.ssh/config, which libssh reads: what BeerSSH was told wins. */
	void what_was_typed_or_saved_beats_the_ssh_config();
	void an_address_that_does_not_answer_does_not_cost_the_host();
	void what_nobody_gave_is_the_ssh_configs_to_say();
	void what_the_ssh_config_set_is_shown();
	void a_banner_comes_before_the_login_is_refused();
	void the_agent_answers_for_the_hosts_keys_alone();

private:
	QByteArray m_agent;
};

#endif /* BSSH_LOGIN_TEST_H */
