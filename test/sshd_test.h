#ifndef BSSH_SSHD_TEST_H
#define BSSH_SSHD_TEST_H

#include <QObject>
#include <QProcess>
#include <QTemporaryDir>

#include <functional>
#include <memory>

#include "sshd/sshd.h"

/*
 * beersshd (project.md sec 19): the root a client is confined to, and the
 * server driven by OpenSSH's own sftp, scp and ssh -- a second witness
 * for every encoding, since a client written here would share whatever
 * this server got wrong.
 *
 * The live half skips when the OpenSSH client is not installed.
 */
class sshd_test : public QObject {
	Q_OBJECT

private slots:
	void init();
	void cleanup();

	void only_androids_reading_tools_are_run();

#ifdef BSSH_TEST_FUZZNET_USERS
	/* The root fuzznet daemon's map and login (src/sshd/fuzznet_users.h). */
	void the_user_map_refuses_the_whole_map_for_one_bad_line();
	void the_user_map_is_held_to_strict_modes();
	void a_login_is_refused_for_root_strangers_and_nologin();
	void a_login_environment_is_built_not_inherited();
	void becoming_a_user_needs_root_and_never_becomes_root();
#endif

	void a_client_path_never_climbs_above_the_root();
	void a_symlink_out_of_the_root_is_not_followed();
	void the_root_itself_is_never_removed_or_replaced();

	void files_go_up_and_down_inside_the_root();
	void each_file_a_client_changes_is_announced();
	void nothing_outside_the_root_is_reachable_over_the_wire();
	void only_a_listed_key_logs_in();
	void a_password_is_stored_as_a_salted_hash();
	void a_password_logs_in_once_it_is_set();
	void wrong_passwords_wait_longer_and_longer();
	void guessing_across_connections_stops_a_right_password_too();
	void a_named_pipe_is_refused_and_holds_nothing_up();
	void silent_connections_do_not_hold_the_server();
	void a_key_with_options_is_not_honoured_without_them();
	void sftp_is_all_it_serves();
	void scp_finishes_with_a_clean_exit();
	void a_listener_the_system_takes_away_comes_back_without_spinning();
	void with_sessions_on_it_runs_the_helper_and_nothing_else();
	void a_login_pairs_a_device_where_the_host_can();
	void a_login_installs_an_apk_from_the_folder();
	void a_login_tunnels_to_adb_and_nowhere_else();
	void a_kept_session_comes_back_through_beersshd();

	/* The reverse link (src/sshd/reverse.h), against OpenSSH's sshd as home. */
	void a_reverse_link_serves_home_and_dials_again();
	void a_reverse_link_refuses_home_with_another_key();
	void a_refused_link_leaves_no_descriptor_behind();

private:
	bool start_server(long exchange_seconds = 30, const QByteArray &session_helper = QByteArray());
	int client(const QString &program, const QStringList &args, const QByteArray &input = QByteArray(),
	           QByteArray *output = nullptr, const QStringList &environment = QStringList());
	QStringList client_options(const QString &key) const;
	bool start_home(int port, const QString &host_key);
	void stop_home();
	bool reverse_get(int port, QByteArray *got);
	std::unique_ptr<QProcess> m_home;

	std::unique_ptr<QTemporaryDir> m_dir;
	std::unique_ptr<bssh_sshd> m_server;
	/* config.pair_device for the next start_server(). */
	std::function<void(bssh_sshd_config_t::pair_done_t)> m_pair_device;
	/* config.device_tools and install_package, likewise. */
	bool m_device_tools = false;
	std::function<void(const QString &, bssh_sshd_config_t::install_done_t)> m_install_package;
	std::function<int(bool)> m_adb_port;
	QString m_root;
	QString m_outside;
	QString m_config;
};

#endif /* BSSH_SSHD_TEST_H */
