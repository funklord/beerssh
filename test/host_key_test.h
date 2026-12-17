#ifndef BSSH_HOST_KEY_TEST_H
#define BSSH_HOST_KEY_TEST_H

#include <QObject>

/*
 * What the known-hosts check said, as a rule rather than as a connection
 * (project.md sec 11).
 *
 * The whole of src/ssh/ssh_session_libssh.cpp needs a real server to
 * exercise, so `make check-ssh` is the only thing that has ever reached
 * it -- and that is a gate somebody has to remember to run, against a
 * host they have to have. The most consequential decision in the file
 * therefore had no test at all, which is how two of libssh's six verdicts
 * came to be handled as a third.
 *
 * bssh_host_key_verdict is pulled out so this can be asked without a
 * socket. The same move bssh_tab_status::state_for makes, for the same
 * reason and with more at stake.
 */
class host_key_test : public QObject {
	Q_OBJECT

private slots:
	void a_recorded_and_unchanged_key_is_trusted();
	void a_revocation_is_read_as_ssh_reads_it();
	void an_unrecorded_host_is_a_first_contact();
	void a_key_that_does_not_match_is_a_mismatch_whichever_way();
	void a_check_that_could_not_run_is_never_a_first_contact();
	void an_unrecognised_verdict_refuses_rather_than_trusts();

	/* sec 11's other collapsed enum: what libssh's auth result said. */
	void an_accepted_credential_is_accepted();
	void only_denied_means_the_credential_was_wrong();
	void a_partial_acceptance_is_not_a_failure();
	void an_auth_error_is_not_a_rejected_credential();
	void an_unrecognised_auth_result_is_not_an_acceptance();

	/* sec 11's known_hosts, which this app shares with OpenSSH. */
	void an_appended_entry_starts_on_a_line_of_its_own();
	void appending_to_a_terminated_file_adds_no_blank_line();
	void appending_creates_a_file_that_was_not_there();
};

#endif /* BSSH_HOST_KEY_TEST_H */
