#ifndef BSSH_PROFILE_STORE_TEST_H
#define BSSH_PROFILE_STORE_TEST_H

#include <QObject>

/*
 * Saved hosts (project.md sec 10.6) and the two front doors (sec 8.5).
 *
 * The store is worth testing hard because it is the first thing in this
 * project that persists: a bug here outlives the process and takes the
 * user's profiles with it.
 */
class profile_store_test : public QObject {
	Q_OBJECT

private slots:
	void a_store_that_loaded_first_does_not_erase_a_later_save();
	void two_processes_saving_at_once_lose_nothing();
	void each_window_keeps_a_layout_of_its_own();
	void the_same_hosts_do_not_pile_up_windows();
	void remembered_windows_are_bounded();
	void an_empty_window_and_a_handed_over_one_leave_no_layout();
	void another_stores_save_is_seen_and_announced();
	void an_open_store_leaves_its_host_list_alone();
	void deleting_a_host_takes_its_password_with_it();
	void a_password_a_locked_store_kept_is_swept_at_the_next_unlock();
	void an_id_is_never_reissued_to_another_host();
	void a_sweep_does_not_erase_a_password_a_live_host_now_owns();
	void remembering_a_password_writes_the_secret_and_the_flag();
	void a_fuzznet_device_is_kept_flagged_and_taken_with_its_host();
	void a_password_whose_flag_cannot_be_written_is_taken_back();
	void a_host_deleted_while_its_session_lived_gets_no_credential();
	void a_delete_that_cannot_be_written_keeps_the_password_too();
	void a_save_that_cannot_reach_the_disk_is_not_reported_as_saved();
	void a_save_blocked_for_a_moment_still_lands();
	void a_device_setting_that_cannot_be_written_says_so();
	void a_hand_typed_port_out_of_range_falls_back_rather_than_wrapping();
	void a_hand_typed_override_meets_the_same_bounds_as_a_preset();
	void the_saved_sessions_can_be_listed_without_opening_the_app();
	void saves_and_lists_profiles();
	void updates_rather_than_duplicating();
	void removes_profiles();
	void survives_being_reopened();
	void schema_has_nowhere_to_put_a_secret();
	void layout_round_trips();
	void a_hosts_choices_are_written_to_disk();
	void layout_forgets_deleted_hosts();
	void an_old_database_gains_the_layout_table();
	void the_stored_password_flag_round_trips();
	void the_starter_presets_are_seeded_once();
	void the_retired_shipped_presets_go_and_their_hosts_follow_none();
	void a_shipped_preset_follows_the_build_not_the_file();
	void a_host_follows_a_preset_and_may_override_it();
	void a_preset_in_use_cannot_be_deleted();
	void a_shipped_preset_cannot_be_edited();
	void a_refused_preset_save_says_why();
	void a_refused_preset_removal_says_why();
	void an_unwritable_preset_file_is_reported_and_undone();
	void the_host_editor_builds_a_profile();

	/*
	 * A host's scrollback kept across restarts, when it asks (2026-09-26):
	 * the file format, the file, and the registry's part in it.
	 */
	void kept_scrollback_round_trips_its_cells();
	void kept_scrollback_refuses_what_it_did_not_write();
	void kept_scrollback_is_the_owners_alone();
	void a_host_that_keeps_its_scrollback_gets_it_back();
	void both_editors_carry_the_keep_scrollback_choice();

	/* Folders for organising the host list only (sec 10.5, 2026-09-26). */
	void a_layout_remembers_which_shell_each_host_kept();
	void keeping_the_shell_is_offered_by_both_editors();
	void old_algorithms_are_allowed_by_the_host_alone();
	void the_agent_is_forwarded_by_the_host_alone();
	void a_host_is_found_by_typing();
	void keeping_the_shell_is_a_choice_and_not_a_value();
	void hosts_are_grouped_by_folder_the_same_everywhere();
	void a_folder_heading_folds_its_hosts_and_opens_nothing();
	void the_desktop_list_folds_and_files_hosts_too();
	void front_door_follows_the_input_device();
	void an_identity_file_survives_the_round_trip();
	void a_jump_host_survives_the_round_trip();
	void the_touch_editor_resolves_through_the_preset();
	void the_touch_editor_saves_the_colour_scheme();
	void a_list_follows_a_host_added_in_another_window();
	void the_biometric_flag_survives_the_round_trip();
	void the_capability_decides_whether_the_option_exists();
	void the_touch_front_door_can_edit_a_host_it_created();
	void repeated_imports_get_distinguishable_names();
	void an_explicit_directory_is_never_left();
	void an_existing_host_list_is_migrated_once();
};

#endif /* BSSH_PROFILE_STORE_TEST_H */
