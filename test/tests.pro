# =============================================================================
# test/tests.pro -- host unit tests (project.md sec 12.3)
#
# Built in its own directory from its own .pro, for the reason every Qt
# test project needs one: the test binary needs the app's sources but not
# src/main.cpp, or it would have two main() functions.
#
# No device, no server and no display: these run under the offscreen QPA
# plugin, which is what lets CI check them at all. Run via `make test`
# from the repo root.
# =============================================================================

TEMPLATE = app
TARGET = beerssh_test

QT += widgets network testlib dbus

RESOURCES += ../resources.qrc
LIBS += -lz

# The level the app ships at (beerssh.pro): size over speed. The tests ran
# at qmake's -O2 default and so tested code the app never runs -- the
# scrollback rewrap emptied every long line in the -Os app and passed all
# 860 tests at -O2 (2026-10-29, the holder's "almost everything
# disappeared"). Tested as shipped, or not tested.
QMAKE_CXXFLAGS_RELEASE -= -O2
QMAKE_CXXFLAGS_RELEASE += -Os
# Strict aliasing off, for Qt 6.8's headers, as beerssh.pro explains.
QMAKE_CXXFLAGS_RELEASE += -fno-strict-aliasing
QMAKE_CFLAGS_RELEASE   -= -O2
QMAKE_CFLAGS_RELEASE   += -Os

# The app's unused-code flags, so the suite runs against what they keep.
QMAKE_CFLAGS_RELEASE   += -ffunction-sections -fdata-sections
QMAKE_CXXFLAGS_RELEASE += -ffunction-sections -fdata-sections
!macx: QMAKE_LFLAGS_RELEASE += -Wl,--gc-sections
macx:  QMAKE_LFLAGS_RELEASE += -Wl,-dead_strip

# Same define as the app's, and passed in the same way by the top-level
# Makefile. The emulator answers XTVERSION with the program's own name and
# version (sec 7.1), so this file has to carry it or that source will not
# compile here -- which is how an app and its tests stop building from the
# same sources without anybody choosing that.
isEmpty(BSSH_VERSION): BSSH_VERSION = 0.1.0
DEFINES += BSSH_VERSION_STRING=\\\"$$BSSH_VERSION\\\"

CONFIG += link_pkgconfig
PKGCONFIG += libsixel libcrypto libsecret-1
!win32: PKGCONFIG += xcb
include($$PWD/../libssh.pri)
include($$PWD/../fuzznet.pri)
CONFIG += c++17 console
CONFIG -= app_bundle

INCLUDEPATH += $$PWD/../src $$PWD $$PWD/../vterm/include

# The on-screen keyboard is softkeys, vendored as a submodule (project.md
# sec 6.2): its .pri adds its sources, its headers for moc, and its
# include/ so "softkeys/keyboard.h" resolves. Not listed here a second
# time, so a file softkeys adds needs no edit in this tree.
include($$PWD/../softkeys/softkeys.pri)
include($$PWD/../qtkit/qtkit.pri)

# Where tool/fetch-fonts.sh puts the curated set (project.md sec 9.2).
# The font tests skip themselves when it is not there, so a checkout that
# has never run the fetch script still has a green test suite.
DEFINES += BSSH_TEST_FONT_DIR=\\\"$$PWD/../fonts\\\"
# forkpty(3) for the local shell transport (sec 2, sec 3); glibc puts
# it in libutil. macOS keeps it in libSystem.
!macx:!win32: LIBS += -lutil

LIBS += $$PWD/../build-vterm/libvterm.a
PRE_TARGETDEPS += $$PWD/../build-vterm/libvterm.a

SOURCES += \
    main.cpp \
    command_line_test.cpp \
    conn_manager_test.cpp \
    output_log_test.cpp \
    line_gaps_test.cpp \
    session_host_test.cpp \
    stream_test.cpp \
    tty_transfer_test.cpp \
    tty_drag_test.cpp \
    fuzznet_session_test.cpp \
    emulator_bench.cpp \
    live_ssh_test.cpp \
    login_test.cpp \
    handoff_test.cpp \
    emulator_test.cpp \
    conformance_test.cpp \
    graphics_test.cpp \
    platform_test.cpp \
    preset_test.cpp \
    secret_store_test.cpp \
    ui_shots.cpp \
    profile_store_test.cpp \
    session_registry_test.cpp \
    tab_status_test.cpp \
    host_key_test.cpp \
    key_ring_test.cpp \
    input_router_test.cpp \
    pty_session_test.cpp \
    layout_test.cpp \
    font_catalog_test.cpp \
    font_download_test.cpp \
    font_picker_test.cpp \
    preset_editor_test.cpp \
    screen_test.cpp \
    spoken_output_test.cpp \
    ssh_config_test.cpp \
    sshd_test.cpp \
    sshd_window_test.cpp \
    terminal_view_test.cpp \
    fake_ssh_session.cpp \
    ../src/crash_trace.cpp \
    ../src/hang_watchdog.cpp \
    ../src/input/input_router.cpp \
    ../src/ssh/pty_session.cpp \
    ../src/ssh/working_directory.cpp \
    ../src/ssh/ssh_session.cpp \
    ../src/ssh/jump_tunnel.cpp \
    ../src/ssh/revoked_keys.cpp \
    ../src/ssh/login.cpp \
    ../src/ssh/config_used.cpp \
    ../src/ssh/old_algorithms.cpp \
    ../src/ssh/agent_forward.cpp \
    ../src/ssh/media_forward.cpp \
    ../src/ssh/shell_environment.cpp \
    ../src/ssh/ssh_session_libssh.cpp \
    ../src/ssh/tcp_keepalive.cpp \
    ../src/sshd/helper_channel.cpp \
    ../src/sshd/device_tools.cpp \
    ../src/sshd/root_path.cpp \
    ../src/sshd/sftp_handler.cpp \
    ../src/sshd/sshd.cpp \
    ../src/sshd/reverse.cpp \
    ../src/sshd/sshd_demo.cpp \
    ../src/sshd/sshd_keeper.cpp \
    ../src/sshd/sshd_platform.cpp \
    ../src/sshd/sshd_remote.cpp \
    ../src/sshd/sshd_platform_desktop.cpp \
    ../src/sshd/sshd_window.cpp \
    ../src/sshd/fuzznet_pair.cpp \
    ../src/term/emulator_vterm.cpp \
    ../src/term/vterm_modes.c \
    ../src/term/colour_scheme.cpp \
    ../src/term/font_catalog.cpp \
    ../src/term/graphics.cpp \
    ../src/term/pointer_shape.cpp \
    ../src/term/bidi.cpp \
    ../src/term/text_size.cpp \
    ../src/term/sized_text.c \
    ../src/term/program_colours.c \
    ../src/term/extra_cursors.c \
    ../src/term/kitty_diacritics.cpp \
    ../src/term/image_store.cpp \
    ../src/term/scrollback.cpp \
    ../src/term/screen.cpp \
    ../src/term/box_drawing.cpp \
    ../src/term/grapheme.cpp \
    ../src/platform/platform.cpp \
    ../src/platform/secret_store.cpp \
    ../src/platform/secret_store_file.cpp \
    ../src/platform/secret_store_libsecret.cpp \
    ../src/platform/secret_store_select_desktop.cpp \
    ../src/model/app_settings.cpp \
    ../src/model/conn_manager.cpp \
    ../src/session/output_log.c \
    ../src/session/line_gaps.c \
    ../src/session/session_client.c \
    ../src/session/stream.c \
    ../src/session/session_host.c \
    ../src/session/screen_model.c \
    ../src/session/wire.c \
    ../src/session/generated/frame.c \
    ../src/session/generated/situ.c \
    ../src/model/command_line.cpp \
    ../src/model/document_path.cpp \
    ../src/model/preset.cpp \
    ../src/model/multiplexer.cpp \
    ../src/model/ordered_list.cpp \
    ../src/model/tty_transfer.cpp \
    ../src/ui/pointer_focus.cpp \
    ../src/ui/transfer_question.cpp \
    ../src/ui/clipboard_question.cpp \
    ../src/model/tty_drag.cpp \
    ../src/ui/multiplexer_drawer.cpp \
    ../src/model/ssh_config.cpp \
    ../src/model/profile_store.cpp \
    ../src/model/store_lock.cpp \
    ../src/model/key_ring.cpp \
    ../src/model/server_words.cpp \
    ../src/model/key_install.cpp \
    ../src/model/session_helper.cpp \
    ../src/ssh/key_material.cpp \
    ../src/ui/key_page.cpp \
    ../src/ui/back_key.cpp \
    ../src/model/settings_resolver.cpp \
    ../src/model/window_title.cpp \
    ../src/model/session.cpp \
    ../src/model/size_hold.cpp \
    ../src/model/handoff_wire.cpp \
    ../src/model/arrangement.cpp \
    ../src/model/program_watch.cpp \
    ../src/model/handoff_point.cpp \
    ../src/model/session_registry.cpp \
    ../src/model/kept_scrollback.cpp \
    ../src/model/font_sources.cpp \
    ../src/model/font_download.cpp \
    ../src/term/zip_index.cpp \
    ../src/term/picture_spill.cpp \
    ../src/model/custom_font.cpp \
    ../src/ui/font_picker.cpp \
    ../src/ui/form_wrap.cpp \
    ../src/ui/password_prompt.cpp \
    ../src/ui/preset_editor.cpp \
    ../src/ui/terminal_fields.cpp \
    ../src/ui/host_editor.cpp \
    ../src/ui/override_badge.cpp \
    ../src/ui/host_list.cpp \
    ../src/ui/terminals_panel.cpp \
    ../src/ui/layout_manager.cpp \
    ../src/ui/ordered_window.cpp \
    ../src/ui/session_lister.cpp \
    ../src/ui/pane_bar.cpp \
    ../src/ui/pane_container.cpp \
    ../src/ui/divider_links.cpp \
    ../src/ui/file_panel.cpp \
    ../src/ui/remote_drag.cpp \
    ../src/platform/fuse_shelf.cpp \
    ../src/media/media_bytes.cpp \
    ../src/model/piece_map.cpp \
    ../src/media/media_player.cpp \
    ../src/media/media_mixer.cpp \
    ../src/media/media_audio.cpp \
    ../src/media/player_choice.cpp \
    ../src/ui/input_selector.cpp \
    ../src/ui/pane_corner.cpp \
    ../src/ui/interface_scale.cpp \
    ../src/ui/long_press.cpp \
    ../src/term/term_features.cpp \
    ../src/ui/main_window.cpp \
    ../src/ui/session_dialog.cpp \
    ../src/ui/ssh_config_import.cpp \
    ../src/ui/tab_status.cpp \
    ../src/ui/touch_metrics.cpp \
    ../src/platform/platform_desktop.cpp \
    ../src/ui/app_settings_view.cpp \
    ../src/ui/store_view.cpp \
    ../src/ui/colour_editor.cpp \
    ../src/ui/term_features_editor.cpp \
    ../src/ui/key_row_editor.cpp \
    ../src/ui/licences_view.cpp \
    ../src/ui/terminal_accessible.cpp \
    ../src/ui/spoken_output.cpp \
    ../src/ui/list_keys.cpp \
    ../src/ui/reader_menu.cpp \
    ../src/ui/theme.cpp \
    ../src/ui/terminal_view.cpp

HEADERS += \
    fake_ssh_session.h \
    phone_metrics.h \
    command_line_test.h \
    conn_manager_test.h \
    output_log_test.h \
    line_gaps_test.h \
    session_host_test.h \
    stream_test.h \
    tty_transfer_test.h \
    tty_drag_test.h \
    fuzznet_session_test.h \
    emulator_bench.h \
    live_ssh_test.h \
    login_test.h \
    handoff_test.h \
    emulator_test.h \
    conformance_test.h \
    graphics_test.h \
    platform_test.h \
    preset_test.h \
    secret_store_test.h \
    ui_shots.h \
    profile_store_test.h \
    store_writers.h \
    pty_host.h \
    session_registry_test.h \
    tab_status_test.h \
    host_key_test.h \
    key_ring_test.h \
    input_router_test.h \
    pty_session_test.h \
    layout_test.h \
    font_catalog_test.h \
    font_download_test.h \
    font_picker_test.h \
    preset_editor_test.h \
    screen_test.h \
    spoken_output_test.h \
    ssh_config_test.h \
    sshd_test.h \
    sshd_window_test.h \
    terminal_view_test.h \
    ../src/crash_trace.h \
    ../src/hang_watchdog.h \
    ../src/input/input_router.h \
    ../src/ssh/pty_session.h \
    ../src/ssh/working_directory.h \
    ../src/ssh/ssh_session.h \
    ../src/ssh/jump_tunnel.h \
    ../src/ssh/revoked_keys.h \
    ../src/ssh/login.h \
    ../src/ssh/config_used.h \
    ../src/ssh/old_algorithms.h \
    ../src/ssh/agent_forward.h \
    ../src/ssh/media_forward.h \
    ../src/ssh/shell_environment.h \
    ../src/ssh/ssh_session_libssh.h \
    ../src/ssh/tcp_keepalive.h \
    ../src/sshd/helper_channel.h \
    ../src/sshd/device_tools.h \
    ../src/sshd/root_path.h \
    ../src/sshd/sftp_handler.h \
    ../src/sshd/login_throttle.h \
    ../src/sshd/sshd.h \
    ../src/sshd/reverse.h \
    ../src/sshd/sshd_platform.h \
    ../src/sshd/sshd_control.h \
    ../src/sshd/sshd_demo.h \
    ../src/sshd/sshd_keeper.h \
    ../src/sshd/sshd_remote.h \
    ../src/sshd/sshd_window.h \
    ../src/term/emulator.h \
    ../src/term/graphics_internal.h \
    ../src/term/pointer_shape.h \
    ../src/term/bidi.h \
    ../src/term/text_size.h \
    ../src/term/sized_text.h \
    ../src/term/program_colours.h \
    ../src/term/extra_cursors.h \
    ../src/term/kitty_diacritics.h \
    ../src/term/image_store.h \
    ../src/term/scrollback.h \
    ../src/term/screen.h \
    ../src/term/box_drawing.h \
    ../src/term/grapheme.h \
    ../src/platform/platform.h \
    ../src/platform/secret_store.h \
    ../src/model/profile.h \
    ../src/model/app_settings.h \
    ../src/model/conn_manager.h \
    ../src/session/output_log.h \
    ../src/session/screen_model.h \
    ../src/session/line_gaps.h \
    ../src/session/session_client.h \
    ../src/session/stream.h \
    ../src/session/session_host.h \
    ../src/session/wire.h \
    ../src/model/command_line.h \
    ../src/model/document_path.h \
    ../src/model/preset.h \
    ../src/model/multiplexer.h \
    ../src/model/ordered_list.h \
    ../src/model/tty_transfer.h \
    ../src/ui/pointer_focus.h \
    ../src/ui/transfer_question.h \
    ../src/ui/clipboard_question.h \
    ../src/ui/heading_label.h \
    ../src/model/tty_drag.h \
    ../src/ui/multiplexer_drawer.h \
    ../src/model/ssh_config.h \
    ../src/model/profile_store.h \
    ../src/model/store_lock.h \
    ../src/model/key_ring.h \
    ../src/model/server_words.h \
    ../src/model/key_install.h \
    ../src/model/session_helper.h \
    ../src/ssh/key_material.h \
    ../src/ui/key_page.h \
    ../src/ui/back_key.h \
    ../src/model/settings_resolver.h \
    ../src/model/window_title.h \
    ../src/model/session.h \
    ../src/model/size_hold.h \
    ../src/model/handoff_wire.h \
    ../src/model/arrangement.h \
    ../src/model/program_watch.h \
    ../src/model/handoff_point.h \
    ../src/model/session_registry.h \
    ../src/model/kept_scrollback.h \
    ../src/model/font_sources.h \
    ../src/model/font_download.h \
    ../src/term/zip_index.h \
    ../src/term/picture_spill.h \
    ../src/model/custom_font.h \
    ../src/ui/font_picker.h \
    ../src/ui/form_wrap.h \
    ../src/ui/password_prompt.h \
    ../src/ui/preset_editor.h \
    ../src/ui/terminal_fields.h \
    ../src/ui/host_editor.h \
    ../src/ui/override_badge.h \
    ../src/ui/host_list.h \
    ../src/ui/terminals_panel.h \
    ../src/ui/layout_manager.h \
    ../src/ui/ordered_window.h \
    ../src/ui/session_lister.h \
    ../src/ui/pane_bar.h \
    ../src/ui/pane_container.h \
    ../src/ui/divider_links.h \
    ../src/ui/pane_snap.h \
    ../src/ui/file_panel.h \
    ../src/ui/remote_drag.h \
    ../src/platform/fuse_shelf.h \
    ../src/media/media_bytes.h \
    ../src/model/piece_map.h \
    ../src/media/media_player.h \
    ../src/media/media_mixer.h \
    ../src/media/media_audio.h \
    ../src/media/player_choice.h \
    ../src/ui/input_selector.h \
    ../src/ui/pane_corner.h \
    ../src/ui/input_mode.h \
    ../src/ui/interface_scale.h \
    ../src/platform/headless.h \
    ../src/ui/long_press.h \
    ../src/term/term_features.h \
    ../src/ui/main_window.h \
    ../src/ui/session_dialog.h \
    ../src/ui/ssh_config_import.h \
    ../src/ui/tab_status.h \
    ../src/ui/touch_metrics.h \
    ../src/ui/app_settings_view.h \
    ../src/ui/store_view.h \
    ../src/ui/colour_editor.h \
    ../src/ui/term_features_editor.h \
    ../src/ui/key_row_editor.h \
    ../src/ui/licences_view.h \
    ../src/ui/terminal_accessible.h \
    ../src/ui/spoken_output.h \
    ../src/ui/list_keys.h \
    ../src/ui/reader_menu.h \
    ../src/ui/theme.h \
    ../src/ui/terminal_view.h

# Header dependencies from the compiler: tool/qmake-deps.mk says why.
QMAKE_CFLAGS   += -MMD -MP
QMAKE_CXXFLAGS += -MMD -MP
QMAKE_CLEAN    += *.d

# beersshd's map of fuzznet devices to users and its drop to one (project.md
# sec 5.6): plain C over Linux's password, group and shadow calls, which is
# where the root fuzznet daemon runs; macOS spells getgrouplist differently
# and Windows has none of them.
linux {
    DEFINES += BSSH_TEST_FUZZNET_USERS
    SOURCES += ../src/sshd/fuzznet_users.c
    HEADERS += ../src/sshd/fuzznet_users.h
}

# Windows (sec 1, best-effort): what beerssh.pro leaves out there, and the
# classes that test only it -- the local shell (forkpty), moving a session
# between processes (SCM_RIGHTS), the session helper's host side, and
# beersshd, which is not built there. test/main.cpp skips their classes
# under _WIN32; the rest of the suite runs as on Linux.
win32 {
    CONFIG -= debug_and_release debug_and_release_target
    SOURCES -= \
        session_host_test.cpp live_ssh_test.cpp login_test.cpp handoff_test.cpp \
        pty_session_test.cpp sshd_test.cpp sshd_window_test.cpp \
        ../src/ssh/pty_session.cpp ../src/model/handoff_wire.cpp \
        ../src/session/session_host.c \
        ../src/sshd/root_path.cpp ../src/sshd/sftp_handler.cpp ../src/sshd/helper_channel.cpp \
        ../src/sshd/sshd.cpp ../src/sshd/reverse.cpp ../src/sshd/sshd_demo.cpp \
        ../src/sshd/sshd_keeper.cpp ../src/sshd/sshd_platform.cpp \
        ../src/sshd/sshd_remote.cpp ../src/sshd/sshd_platform_desktop.cpp \
        ../src/sshd/sshd_window.cpp
    HEADERS -= \
        session_host_test.h live_ssh_test.h login_test.h handoff_test.h pty_host.h \
        pty_session_test.h sshd_test.h sshd_window_test.h \
        ../src/ssh/pty_session.h ../src/model/handoff_wire.h \
        ../src/session/session_host.h \
        ../src/sshd/root_path.h ../src/sshd/sftp_handler.h ../src/sshd/helper_channel.h \
        ../src/sshd/login_throttle.h ../src/sshd/sshd.h ../src/sshd/reverse.h \
        ../src/sshd/sshd_platform.h ../src/sshd/sshd_control.h \
        ../src/sshd/sshd_demo.h ../src/sshd/sshd_keeper.h \
        ../src/sshd/sshd_remote.h ../src/sshd/sshd_window.h
    SOURCES += ../src/ssh/conpty_session.cpp conpty_test.cpp
    HEADERS += conpty_test.h
}

# Headers are looked for along INCLUDEPATH as the compiler does. Without
# this qmake tries each entry one level too high first, so with a sibling
# project checked out beside this tree its headers were the ones watched
# and not the vendored copy's (reported by claude-guidelines, 2026-12-10).
# Last, after every INCLUDEPATH.
CONFIG -= depend_includepath
DEPENDPATH += $$INCLUDEPATH
