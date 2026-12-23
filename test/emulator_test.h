#ifndef BSSH_EMULATOR_TEST_H
#define BSSH_EMULATOR_TEST_H

#include <QObject>

/*
 * Golden-file style tests for the emulator (project.md sec 12.3): byte
 * stream in, expected screen out. Cheap to write, and the only practical
 * defence against a parser fix quietly breaking three other sequences.
 *
 * These assert on bssh_screen, not on libvterm's own state, which is what
 * makes them survive a change of parser -- they describe what a terminal
 * must do, not what this particular library does.
 */
class emulator_test : public QObject {
	Q_OBJECT

private slots:
	void more_parameters_than_there_is_room_for_are_dropped();
	void a_colour_is_read_as_x_writes_it();
	void a_program_sets_the_colours_and_takes_them_back();
	void dark_and_light_are_asked_and_told();
	void a_program_adds_cursors_of_its_own();
	void set_colours_and_added_cursors_come_back();
	void the_cursor_lands_where_xterm_puts_it_data();
	void the_cursor_lands_where_xterm_puts_it();
	void each_screen_keeps_its_own_saved_cursor();
	void a_position_report_is_relative_in_origin_mode();
	void mode_47_is_the_alternate_screen();
	void a_soft_reset_keeps_the_alternate_screen();
	void decrc_with_nothing_saved_is_a_clean_cursor();
	void decsc_keeps_the_line_drawing_set();
	void a_characters_marks_stay_with_it();
	void grapheme_clusters_are_one_cell_in_mode_2027();
	void a_terminal_from_six_character_cells_is_taken_over();
	void the_ansi_modes_answer_decrqm();
	void urxvt_mouse_reports_carry_the_32();
	void modified_plain_keys_need_a_protocol_for_csi_u();
	void ctrl_makes_what_xterm_makes_of_a_character_data();
	void ctrl_makes_what_xterm_makes_of_a_character();
	void a_terminal_moves_whole_into_another_emulator();
	void a_moved_terminal_refuses_what_it_cannot_take();
	void the_kitty_query_reports_only_the_flags_in_force();
	void a_remote_cannot_grow_the_title_without_limit();
	void a_switched_off_image_protocol_costs_no_memory();
	void the_kitty_graphics_query_is_answered();
	void the_terminal_answers_for_itself_not_for_libvterm();
	void the_terminal_answers_the_questions_a_compositing_client_asks();
	void the_palette_query_reports_the_hosts_own_sixteen();
	void decrqm_answers_for_the_alternate_screen();
	void a_switched_off_feature_is_not_advertised_either();
	void a_mode_libvterm_models_can_still_be_declined();
	void a_feature_spec_reads_left_to_right();
	void an_unknown_feature_name_is_refused();
	void focus_is_reported_only_when_the_remote_asked();
	void plain_text_lands_on_the_first_row();
	void a_line_longer_than_the_grid_wraps_without_debris();
	void wrapped_lines_scrolling_off_leave_no_debris();
	void a_wrapped_line_redrawn_shorter_leaves_no_debris();
	void a_reconnect_keeps_the_history_and_drops_the_modes();
	void a_reset_from_the_remote_clears_the_modes_it_did_not_set();
	void decscusr_sets_the_cursor_shape_and_blink();
	void decscnm_toggles_reverse_video();
	void newline_and_carriage_return_move_as_expected();
	void cursor_addressing_places_text();
	void erase_display_clears_everything();
	void scrolling_drops_the_top_line();
	void sgr_sets_colour_and_attributes();
	void the_servers_screen_agrees_with_the_clients();
	void a_repaint_draws_the_servers_screen_on_a_fresh_client();
	void a_repaint_carries_the_modes_a_program_set();
	void a_repaint_says_the_title_and_the_directory();
	void a_repaint_keeps_the_screen_under_a_full_screen_program();
	void a_history_line_wider_than_the_terminal_is_wrapped_to_it();
	void the_servers_history_agrees_with_the_clients_scrollback();
	void the_servers_history_says_which_lines_a_client_lacks();
	void several_lines_scrolled_at_once_are_all_kept();
	void the_servers_history_rewraps_as_the_clients_does();
	void a_rewrapped_history_is_sent_on_from_where_it_was();
	void wide_characters_take_two_cells();
	void utf8_split_across_chunks_still_composes();
	void device_status_report_produces_a_reply();
	void title_is_reported_from_osc();
	void a_compressed_picture_is_drawn_and_said_so();
	void a_shells_prompt_is_marked_in_its_cells();
	void in_band_resize_reports_in_the_stream();
	void a_program_can_ask_for_a_notification();
	void underline_styles_and_colours_reach_the_cell_and_stay();
	void overline_reaches_the_cell_and_stays();
	void newer_marks_combine_and_newer_emoji_are_wide();
	void x10_and_pixel_mouse_modes_report_as_asked();
	void rectangles_are_filled_erased_and_copied();
	void every_spelling_of_a_direct_colour_is_the_same_colour();
	void a_pushed_title_comes_back_when_popped();
	void the_unit_id_is_answered_with_zeros();
	void a_program_chooses_the_pointer_over_its_screen();
	void a_programs_progress_is_kept_until_it_ends();
	void a_kitty_notification_is_shown_when_it_is_whole();
	void the_last_column_survives_the_canonical_erase();
	void resize_keeps_existing_text();
	void a_rotation_and_back_keeps_the_prompt();
	void osc8_marks_cells_with_a_link();
	void osc8_survives_a_wrap_and_ends_where_told();
	void an_enormous_link_is_dropped_whole_and_shown_short();
	void erase_saved_lines_actually_empties_the_scrollback();
	void the_kitty_flags_stack_is_bounded();
	void a_bare_kitty_push_and_pop_take_their_defaults();
	void the_hyperlink_table_is_bounded_and_a_reset_empties_it();
	void synchronised_output_holds_the_repaint();
	void synchronised_output_releases_itself_if_abandoned();
	void scrolled_lines_enter_the_scrollback();
	void a_row_scrolled_off_before_its_damage_is_flushed_is_still_intact();
	void scrollback_is_capped();
	void scrollback_keeps_colour();
	void alternate_screen_does_not_pollute_the_scrollback();
	void the_remote_may_ask_for_the_clipboard_and_is_sent_only_an_answer();
	void scrolling_moves_the_grid_without_losing_anything();
	void a_write_is_on_the_screen_when_it_returns();
	void damage_is_reported_per_row_not_per_cell();
	void damage_names_the_rows_it_touched();
	void scrolling_output_is_one_scroll_and_the_rows_it_exposed();
	void growing_the_terminal_brings_back_scrollback_as_it_was();
	void a_terminal_resized_several_ways_keeps_its_lines_in_order();
	void joining_lists_of_cells_keeps_every_cell();
	void a_terminal_made_very_small_and_back_keeps_every_line_data();
	void a_terminal_made_very_small_and_back_keeps_every_line();
	void a_wide_glyph_at_the_edge_moves_whole_and_joins_back_without_a_gap();
	void a_one_column_terminal_survives_a_wide_glyph();
	void a_scroll_region_the_window_shrinks_past_is_dropped();
	void a_cursor_above_a_split_line_survives_a_resize();
	void a_saved_cursor_comes_back_inside_a_smaller_screen();
	void a_resize_under_the_alternate_screen_keeps_a_cursor();
	void leaving_the_alternate_screen_after_a_resize_resumes_at_the_prompt();
	void repeating_nothing_does_not_hang();
	void a_typed_command_survives_resizing_under_a_real_shell();
	void the_cursors_line_keeps_its_rows_for_the_shell_to_redraw();
	void narrowing_past_the_prompt_keeps_the_cursor_on_it();
	void the_cursor_follows_the_prompt_when_rows_come_back();
	void random_input_and_resizes_do_not_break_the_emulator();
	void a_line_pulled_back_by_a_grow_narrows_without_blank_rows();
	void a_narrowed_terminal_rewraps_and_a_widened_one_joins_again();
	void scrollback_drops_trailing_blanks_but_not_blank_colour();

	/*
	 * A line written and scrolled away in the same breath.
	 *
	 * The interesting case for where the scrollback's copy comes FROM.
	 * Damage is row-merged (sec 9.5), so a row's contents reach the
	 * mirror when writing moves off it -- and a program that addresses
	 * row 0, writes, and immediately scrolls has not moved off anything.
	 * If the scrollback took the mirror's row without that having landed,
	 * it would file the PREVIOUS occupant of the row.
	 */
	void a_line_written_then_immediately_scrolled_lands_intact();

	/*
	 * The screen mirror is a ring (sec 9.5): scrolling the whole screen
	 * rotates an offset instead of moving every row. These are the cases
	 * that offset gets wrong -- scrolling far enough to wrap it round
	 * more than once, scrolling BACKWARDS, and scrolling inside margins,
	 * where rotating the whole thing would take rows with it that must
	 * not move.
	 */
	void scrolling_past_a_full_screen_keeps_the_rows_in_order();
	void scrolling_backwards_keeps_the_rows_in_order();
	void a_margin_scroll_leaves_the_rows_outside_it_alone();

	/*
	 * sec 7.1 tier 3: letting a remote ASK what this terminal supports
	 * rather than guess it from TERM. The sibling fuzzypickles TUI probes
	 * exactly these from the other side.
	 */
	void decrqm_answers_for_modes_it_knows();
	void decrqm_says_nothing_it_cannot_stand_behind();
	void xtgettcap_reports_what_this_terminal_is();
	void a_program_is_told_whether_it_may_copy();
	void a_control_character_in_utf8_does_not_move_the_cursor_back();
	void line_drawing_goes_on_after_a_character_in_utf8();
	void a_rendering_draws_the_terminal_again_in_a_fresh_one();
	void sized_text_takes_the_cells_it_says();
	void scaled_text_stands_in_a_block_of_cells();
	void scaled_text_is_placed_as_the_protocol_says();
	void text_steps_past_the_rows_a_block_reaches_down_into();
	void scaled_text_goes_where_the_terminal_goes();
	void right_to_left_text_is_drawn_in_its_order_when_asked();
	void a_wide_glyph_scrolls_back_the_way_it_was_on_screen();
};

#endif /* BSSH_EMULATOR_TEST_H */
