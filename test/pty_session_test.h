#ifndef BSSH_PTY_SESSION_TEST_H
#define BSSH_PTY_SESSION_TEST_H

#include <QObject>

/*
 * The local shell transport (project.md sec 2, sec 3).
 *
 * This is the one transport that can be tested for real without a server,
 * because the far end is a process on this machine. The SSH one needs
 * either a fake or tool/check-ssh.sh's throwaway sshd; a pty needs
 * /bin/sh, which is present wherever this suite runs at all.
 */
class pty_session_test : public QObject {
	Q_OBJECT

private slots:
	void a_live_local_session_moves_to_another_session();
	void a_refused_move_leaves_the_session_running();
	void a_screen_from_another_build_moves_the_session_without_it();
	void a_session_mid_resize_still_moves();
	void kitty_itself_decodes_what_the_router_sends();
	void kittens_icat_draws_its_picture_here();
	void the_program_is_told_the_size_in_pixels();
	void kittens_notify_is_shown_here();
	void kittens_clipboard_copies_where_the_host_may();
	void a_shell_starts_and_echoes_what_it_is_given();
	void a_shell_knows_the_terminal_it_is_in();
	void a_server_is_told_the_locale_and_the_colours();
	void a_local_shell_lists_tmux_and_screen_beside_itself();
	void a_named_session_is_joined_by_its_whole_name_or_started();
	void the_tmux_listing_survives_a_c_locale();

	/* sec 6.4's dropped files: where "here" is, found without the shell's
	 * help, and a copy that never replaces what is there. */
	void the_working_directory_rules_hold();
	void the_probe_finds_the_shell_on_its_connections_terminal();
	void a_local_shells_directory_is_read_from_proc();
	void a_local_copy_keeps_both_when_a_name_is_taken();
	void the_file_panel_works_on_a_local_shell_too();
	void a_local_copy_can_be_stopped();
	void a_closed_local_session_leaves_no_half_copied_file();
	void a_copy_cut_off_by_a_reconnect_is_reported_once();
	void a_local_session_copying_a_file_is_not_moved();
	void a_restarted_shell_is_replaced_without_an_exit();
	void exiting_the_shell_is_not_a_dropped_connection();
	void a_resize_reaches_the_shell();
	void a_command_runs_instead_of_the_shell();
	void a_command_starts_where_it_was_told_to();
	void a_command_that_cannot_be_run_says_so();
	void a_big_send_does_not_block_the_ui_thread();
	void a_local_profile_is_valid_without_a_host();

	/*
	 * The user's report: typing past the right edge and then holding
	 * Backspace deleted back to the start of the wrapped row and stopped.
	 *
	 * Driven through a REAL shell, because the interesting half is what
	 * the shell emits. Measured with a plain pty first: bash crosses the
	 * wrap with cursor-up and a redraw, and dash emits nothing but
	 * `\b \b` and never moves up -- so the same keystrokes are correct
	 * on one shell and visually stuck on the other, on every terminal
	 * including xterm. This asserts the half that is ours: that the
	 * emulator follows a line editor that does it properly.
	 */
	void a_shipped_terminfo_reaches_the_shell();
	void the_factory_asks_the_platform_for_the_terminfo_directory();
	void backspace_crosses_a_wrapped_line();
};

#endif /* BSSH_PTY_SESSION_TEST_H */
