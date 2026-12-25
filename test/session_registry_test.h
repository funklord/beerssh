#ifndef BSSH_SESSION_REGISTRY_TEST_H
#define BSSH_SESSION_REGISTRY_TEST_H

#include <QObject>

/*
 * The registry (project.md sec 3, core principle 2).
 *
 * The point of these is the one property the whole architecture rests on:
 * a session is not a widget's possession. If that holds, tabs, splits,
 * activity recreation and background survival are bookkeeping; if it ever
 * stops holding, all four break at once and none of them obviously.
 */
class session_registry_test : public QObject {
	Q_OBJECT

private slots:
	void a_host_edited_keeps_what_its_session_was_launched_with();
	void a_kitty_notification_answers_its_program();
	void the_last_of_several_kitty_notifications_is_shown();
	void a_trusted_hosts_programs_are_told_they_may_copy();
	void a_flood_of_output_is_taken_a_frame_at_a_time();
	void the_session_helpers_commands_do_what_they_say();
	void a_host_without_the_session_helper_is_given_one();
	void an_older_session_helper_of_ours_is_replaced();
	void program_notifications_follow_the_setting();
	void creates_and_lists_sessions();
	void session_outlives_the_view_that_showed_it();
	void closing_announces_before_destroying();
	void live_count_ignores_dead_sessions();
	void only_a_connected_session_counts_as_connected();

	/* Only a CONNECTED session of a keep-awake host asks (sec 5.5, 2026-09-26). */
	void only_a_connected_keep_awake_host_keeps_the_computer_awake();
	void a_session_out_of_attempts_is_waiting_and_not_connecting();
	void title_falls_back_from_osc_to_profile();
	void the_transport_reports_which_kind_of_ending_it_was();
	void a_shell_that_ends_closes_its_session();
	void a_held_session_stays_when_its_shell_ends();
	void a_password_is_requested_only_when_keys_fail();
	void a_host_key_is_never_trusted_without_an_answer();
	void an_encrypted_key_is_offered_before_a_password();
	void a_hosts_keepalive_interval_reaches_its_transport();
	void every_resolved_setting_reaches_something_that_uses_it();
	void the_on_connect_command_runs_on_every_connect();
	void a_reconnect_hands_the_new_shell_a_clean_terminal();
	void editing_a_host_reaches_the_session_already_open_on_it();
	void a_reconnected_session_shows_and_takes_the_new_shell();
	void connection_details_say_what_the_link_carried();

	/* sec 5.6: a host set to On hears at once that its shell is not kept. */
	void a_shell_that_could_not_be_kept_is_said_so();
	void a_store_view_touches_nothing_of_the_users();
	void a_bell_rings_whoever_is_looking_unless_silenced();
	void a_notification_reaches_whoever_is_not_looking();
	void a_programs_progress_is_on_its_tab();
	void turning_scrollback_off_actually_turns_it_off();

	/* sec 8.3's window title, which is a format rather than a choice. */
	void the_window_title_expands_what_the_session_knows();
	void the_three_events_sec_5_5_names_reach_the_platform();
	void a_session_stopped_on_a_question_is_not_connecting();
	void tmux_and_screen_listings_are_read();
	void tmux_and_screen_are_offered_on_connect();
	void an_onward_ssh_is_read_from_its_arguments();
	void sessions_one_host_on_are_offered_too();
	void a_host_reached_by_ssh_is_listed_when_the_title_says_so();
	void the_attached_session_is_kept_for_the_next_start();
	void the_terminals_list_names_a_host_one_on();

	/*
	 * An open drawer lists them again -- on opening and while it stays
	 * open, and not once it is closed -- so who is attached where is what
	 * it says (the holder, 2026-11-20: "almost always the wrong state").
	 */
	void an_open_drawer_lists_them_again();
	void the_terminals_list_offers_screens_then_tmux();
	void the_corner_button_and_a_chord_open_the_list_over_the_pane();
};

#endif /* BSSH_SESSION_REGISTRY_TEST_H */
