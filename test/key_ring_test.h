#ifndef BSSH_KEY_RING_TEST_H
#define BSSH_KEY_RING_TEST_H

#include <QObject>
#include <QTemporaryDir>

#include <memory>

/*
 * BeerSSH's own keys (project.md sec 11): made, imported, listed, offered
 * and deleted, and never anywhere but the secret store. That a server
 * takes one is login_test's.
 */
class key_ring_test : public QObject {
	Q_OBJECT

private slots:
	void init();
	void cleanup();

	void a_new_key_is_one_ssh_reads();
	void an_imported_key_is_the_same_key();
	void an_encrypted_key_asks_for_its_passphrase();
	void what_is_not_a_private_key_is_named();
	void a_security_keys_file_is_named_and_not_asked_a_passphrase();

	void a_certificate_goes_to_its_own_key();
	void a_certificate_of_no_use_is_explained();
	void the_page_says_until_when_a_certificate_lasts();

	void only_the_public_half_is_in_the_list();
	void a_name_is_one_keys_only();
	void a_deleted_key_takes_its_secret_with_it();
	void a_host_is_offered_the_key_it_names_or_all_of_them();
	void a_key_that_cannot_be_had_is_explained();

	void the_page_makes_copies_and_deletes_a_key();
	void the_page_asks_for_an_imported_keys_passphrase();

	void a_key_is_added_to_a_server_once();
	void a_server_that_cannot_take_a_key_says_so();
	void the_page_adds_a_key_over_a_connection_there_is();

	void a_key_waits_for_the_fingerprint_its_host_asks_for();

private:
	std::unique_ptr<QTemporaryDir> m_dir;
};

#endif /* BSSH_KEY_RING_TEST_H */
