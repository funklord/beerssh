#ifndef BSSH_TTY_TRANSFER_TEST_H
#define BSSH_TTY_TRANSFER_TEST_H

#include <QObject>

class tty_transfer_test : public QObject {
	Q_OBJECT

private slots:
	void files_are_put_where_they_were_shown_to_go();
	void nothing_is_written_before_it_is_allowed_nor_after_a_refusal();
	void links_come_last_and_folders_keep_their_permissions();
	void files_are_fetched_and_only_those_allowed();
	void what_is_malformed_is_refused();
	void kitten_puts_and_fetches_a_tree();
};

#endif /* BSSH_TTY_TRANSFER_TEST_H */
