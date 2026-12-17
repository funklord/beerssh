#ifndef BSSH_SPOKEN_OUTPUT_TEST_H
#define BSSH_SPOKEN_OUTPUT_TEST_H

#include <QObject>

/* What a screen reader is told as the terminal changes (project.md sec 14, M11). */
class spoken_output_test : public QObject {
	Q_OBJECT

private slots:
	void a_command_and_its_output_are_said();
	void typing_is_said_as_it_is_echoed();
	void stepping_through_the_history_says_the_command();
	void output_that_scrolled_away_is_not_lost();
	void much_output_is_counted_and_its_end_said();
	void lines_drawn_for_the_eye_are_left_out();
	void a_program_redrawing_itself_is_heard_only_in_answer();
	void a_shell_inside_tmux_is_heard();
	void taking_the_whole_screen_is_a_new_page();
	void it_waits_for_a_pause_and_says_it_once();
	void a_progress_bar_is_not_said_at_every_step();
	void the_terminal_gives_its_rows_numbered_from_the_top_of_the_history();
};

#endif /* BSSH_SPOKEN_OUTPUT_TEST_H */
