#ifndef BSSH_SSHD_WINDOW_TEST_H
#define BSSH_SSHD_WINDOW_TEST_H

#include <QObject>

/*
 * beersshd's Android screen (project.md sec 19), on the desktop over a
 * platform the test controls: storage access, the Wi-Fi address, the
 * foreground service and Android's time limit are all answers it can
 * change, which a phone does not let a test do.
 */
class sshd_window_test : public QObject {
	Q_OBJECT

private slots:
	void without_access_it_asks_and_does_not_start();
	void it_serves_the_platform_root_on_the_platform_address();
	void with_every_row_the_page_fits_a_phone();
	void the_time_limit_stops_the_server_and_says_why();
	void losing_wifi_waits_and_a_new_address_restarts();
	void with_a_way_in_from_home_it_serves_without_wifi();
	void a_hint_is_drawn_fainter_than_what_is_typed();
	void the_stopped_window_asks_for_wifi_only_without_a_home();
	void a_new_default_network_dials_home_at_once();
	void switched_on_lasts_and_serves_again_when_it_can();
	void the_remote_window_shows_what_the_server_process_reports();
	void a_dead_server_process_is_started_again_while_switched_on();
	void the_server_process_is_believed_as_the_platform_says();
	void the_battery_line_shows_until_the_app_is_allowed();
	void the_store_demo_shows_only_made_up_content();
	void saved_keys_are_counted_by_the_login_parse();
	void the_keys_box_follows_the_file_but_not_over_edits();
	void the_way_home_is_typed_as_it_is();
	void sessions_are_offered_only_with_a_helper_and_off_until_asked();
	void with_sessions_the_fuzznet_host_runs_and_pairs_a_device();
};

#endif /* BSSH_SSHD_WINDOW_TEST_H */
