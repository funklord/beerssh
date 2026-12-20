#ifndef BSSH_TTY_DRAG_TEST_H
#define BSSH_TTY_DRAG_TEST_H

#include <QObject>

class tty_drag_test : public QObject {
	Q_OBJECT

private slots:
	void support_is_asked_and_answered();
	void a_program_takes_what_is_dropped_on_it();
	void nothing_is_read_that_was_not_dropped();
	void a_program_elsewhere_is_sent_the_files();
	void a_program_offers_what_is_dragged_out();
	void files_dragged_from_elsewhere_are_fetched();
	void a_folder_from_elsewhere_stays_in_its_place();
	void the_view_gives_the_program_its_drops_and_shift_keeps_them();
};

#endif /* BSSH_TTY_DRAG_TEST_H */
