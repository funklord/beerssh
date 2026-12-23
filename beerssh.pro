# =============================================================================
# beerssh.pro -- qmake project for BeerSSH, the Qt Widgets SSH terminal
#
# One project file for both shipping platforms (project.md sec 1): a plain
# host build on desktop, and an androiddeployqt build for Android. The only
# platform conditional in here is the scope below that picks the
# bssh_platform implementation -- everything else is shared by
# construction, which is the point (sec 3, core principle 3).
#
# Built through the top-level Makefile, not by hand: `make` wraps qmake the
# same way fuzzypickles' gui/Makefile does, so the Qt subtree and the
# hand-written Makefiles present one interface. See project.md sec 12.1.
#
# No QtQuick/QML, ever -- project.md sec 2, non-negotiable. Nothing above
# requests it; this comment is the tripwire for the next person tempted to
# add `QT += quick` for "just one screen".
# =============================================================================

TEMPLATE = app
TARGET = beerssh

# Passed in by the top-level Makefile so the version lives in one place.
isEmpty(BSSH_VERSION): BSSH_VERSION = 0.1.0
DEFINES += BSSH_VERSION_STRING=\\\"$$BSSH_VERSION\\\"

QT += widgets network

# The font set's pins, which the phone checks a download against (sec 9.4).
RESOURCES += resources.qrc

# The zip reader under font downloads (term/zip_index.cpp) inflates with zlib.
LIBS += -lz

# QtDBus is desktop-only: the XDG portal is where Linux keeps the
# light/dark preference, and Qt does not always read it for us (sec 6.2).
!android: QT += dbus
# The new-intent listener: Qt has no public way to hear one (sec 8.6).
# gui-private to tell Qt that a display's scale changed (platform_android.cpp).
android: QT += core-private gui-private
CONFIG += c++17
CONFIG -= app_bundle

# Size over speed. qmake's release default is -O2 and it is applied by the
# generated Makefile, so saying it here is the only place it takes effect.
QMAKE_CXXFLAGS_RELEASE -= -O2
QMAKE_CXXFLAGS_RELEASE += -Os

# Strict aliasing off, because Qt's headers before its 2026 fix have
# undefined behaviour that GCC turns into wrong code. QArrayDataPointer's
# operator->() static_casts itself to QArrayDataOps, a derived type it is
# not, so an out-of-line QList append writes `size` through that type and
# GCC's type-based alias analysis concludes the caller's list cannot have
# changed. Built against Debian's Qt 6.8.2, appending one list of cells to
# an empty one left it empty: the scrollback rewrap that lost every long
# line (project.md sec 12.3x). Every QList, QString and QByteArray goes
# through the same cast, so it is the whole build, not the one call that
# showed it. It cost 217 bytes of the app's 2.1 MB. Qt 6.12 (the Android
# kit) is fixed; drop this when the desktop Qt is too.
QMAKE_CXXFLAGS_RELEASE += -fno-strict-aliasing
QMAKE_CFLAGS_RELEASE   -= -O2
QMAKE_CFLAGS_RELEASE   += -Os

# Unused code goes at the link: `-Os` works a function at a time, and without
# sections the linker keeps every object on the line whole, so libssh's
# server half would ride along in the client. Nothing here is reached only
# by name or by section; the suite runs against the same flags.
QMAKE_CFLAGS_RELEASE   += -ffunction-sections -fdata-sections
QMAKE_CXXFLAGS_RELEASE += -ffunction-sections -fdata-sections
!macx: QMAKE_LFLAGS_RELEASE += -Wl,--gc-sections
macx:  QMAKE_LFLAGS_RELEASE += -Wl,-dead_strip

INCLUDEPATH += $$PWD/src

# Not the project root either, which qmake adds by itself: macOS reads
# paths without case, so the root's VERSION answered libc++'s <version>.
CONFIG += no_include_pwd

SOURCES += \
    src/main.cpp \
    src/crash_trace.cpp \
    src/hang_watchdog.cpp \
    src/model/app_settings.cpp \
    src/model/conn_manager.cpp \
    src/model/command_line.cpp \
    src/model/document_path.cpp \
    src/model/preset.cpp \
    src/model/multiplexer.cpp \
    src/model/ordered_list.cpp \
    src/model/tty_transfer.cpp \
    src/ui/pointer_focus.cpp \
    src/ui/transfer_question.cpp \
    src/ui/clipboard_question.cpp \
    src/model/tty_drag.cpp \
    src/ui/multiplexer_drawer.cpp \
    src/model/ssh_config.cpp \
    src/model/profile_store.cpp \
    src/model/store_lock.cpp \
    src/model/key_ring.cpp \
    src/model/server_words.cpp \
    src/model/key_install.cpp \
    src/model/session_helper.cpp \
    src/ssh/key_material.cpp \
    src/ui/key_page.cpp \
    src/ui/back_key.cpp \
    src/model/settings_resolver.cpp \
    src/model/window_title.cpp \
    src/model/session.cpp \
    src/model/size_hold.cpp \
    src/session/session_client.c \
    src/session/wire.c \
    src/session/generated/frame.c \
    src/session/generated/situ.c \
    src/model/handoff_wire.cpp \
    src/model/arrangement.cpp \
    src/model/program_watch.cpp \
    src/model/handoff_point.cpp \
    src/model/session_registry.cpp \
    src/model/kept_scrollback.cpp \
    src/model/font_sources.cpp \
    src/model/font_download.cpp \
    src/term/zip_index.cpp \
    src/term/picture_spill.cpp \
    src/model/custom_font.cpp \
    src/input/input_router.cpp \
    src/platform/platform.cpp \
    src/platform/secret_store.cpp \
    src/ssh/pty_session.cpp \
    src/ssh/working_directory.cpp \
    src/ssh/ssh_session.cpp \
    src/ssh/jump_tunnel.cpp \
    src/ssh/revoked_keys.cpp \
    src/ssh/login.cpp \
    src/ssh/config_used.cpp \
    src/ssh/old_algorithms.cpp \
    src/ssh/agent_forward.cpp \
    src/ssh/media_forward.cpp \
    src/ssh/shell_environment.cpp \
    src/ssh/ssh_session_libssh.cpp \
    src/ssh/tcp_keepalive.cpp \
    src/term/emulator_vterm.cpp \
    src/term/vterm_modes.c \
    src/term/colour_scheme.cpp \
    src/term/font_catalog.cpp \
    src/term/graphics.cpp \
    src/term/pointer_shape.cpp \
    src/term/bidi.cpp \
    src/term/text_size.cpp \
    src/term/sized_text.c \
    src/term/program_colours.c \
    src/term/extra_cursors.c \
    src/term/kitty_diacritics.cpp \
    src/term/image_store.cpp \
    src/term/scrollback.cpp \
    src/term/screen.cpp \
    src/term/box_drawing.cpp \
    src/term/grapheme.cpp \
    src/ui/font_picker.cpp \
    src/ui/form_wrap.cpp \
    src/ui/password_prompt.cpp \
    src/ui/preset_editor.cpp \
    src/ui/terminal_fields.cpp \
    src/ui/host_editor.cpp \
    src/ui/override_badge.cpp \
    src/ui/host_list.cpp \
    src/ui/terminals_panel.cpp \
    src/ui/layout_manager.cpp \
    src/ui/ordered_window.cpp \
    src/ui/pane_bar.cpp \
    src/ui/pane_container.cpp \
    src/ui/divider_links.cpp \
    src/ui/file_panel.cpp \
    src/ui/remote_drag.cpp \
    src/platform/fuse_shelf.cpp \
    src/media/media_bytes.cpp \
    src/model/piece_map.cpp \
    src/media/media_player.cpp \
    src/media/media_mixer.cpp \
    src/media/media_audio.cpp \
    src/media/player_choice.cpp \
    src/ui/input_selector.cpp \
    src/ui/pane_corner.cpp \
    src/ui/interface_scale.cpp \
    src/ui/app_settings_view.cpp \
    src/ui/store_view.cpp \
    src/ui/colour_editor.cpp \
    src/ui/term_features_editor.cpp \
    src/ui/key_row_editor.cpp \
    src/ui/licences_view.cpp \
    src/ui/long_press.cpp \
    src/term/term_features.cpp \
    src/ui/main_window.cpp \
    src/ui/session_dialog.cpp \
    src/ui/ssh_config_import.cpp \
    src/ui/tab_status.cpp \
    src/ui/touch_metrics.cpp \
    src/ui/terminal_accessible.cpp \
    src/ui/spoken_output.cpp \
    src/ui/list_keys.cpp \
    src/ui/reader_menu.cpp \
    src/ui/theme.cpp \
    src/ui/terminal_view.cpp

HEADERS += \
    src/input/input_router.h \
    src/crash_trace.h \
    src/hang_watchdog.h \
    src/model/profile.h \
    src/model/app_settings.h \
    src/model/conn_manager.h \
    src/model/command_line.h \
    src/model/document_path.h \
    src/model/preset.h \
    src/model/multiplexer.h \
    src/model/ordered_list.h \
    src/model/tty_transfer.h \
    src/ui/pointer_focus.h \
    src/ui/transfer_question.h \
    src/ui/clipboard_question.h \
    src/model/tty_drag.h \
    src/ui/multiplexer_drawer.h \
    src/model/ssh_config.h \
    src/model/profile_store.h \
    src/model/store_lock.h \
    src/model/key_ring.h \
    src/model/server_words.h \
    src/model/key_install.h \
    src/model/session_helper.h \
    src/ssh/key_material.h \
    src/ui/key_page.h \
    src/ui/back_key.h \
    src/model/settings_resolver.h \
    src/model/window_title.h \
    src/model/session.h \
    src/model/size_hold.h \
    src/model/handoff_wire.h \
    src/model/arrangement.h \
    src/model/program_watch.h \
    src/model/handoff_point.h \
    src/model/session_registry.h \
    src/model/kept_scrollback.h \
    src/model/font_sources.h \
    src/model/font_download.h \
    src/term/zip_index.h \
    src/term/picture_spill.h \
    src/model/custom_font.h \
    src/platform/platform.h \
    src/platform/secret_store.h \
    src/ssh/pty_session.h \
    src/ssh/working_directory.h \
    src/ssh/ssh_session.h \
    src/ssh/jump_tunnel.h \
    src/ssh/revoked_keys.h \
    src/ssh/login.h \
    src/ssh/config_used.h \
    src/ssh/old_algorithms.h \
    src/ssh/agent_forward.h \
    src/ssh/media_forward.h \
    src/ssh/shell_environment.h \
    src/ssh/ssh_session_libssh.h \
    src/ssh/tcp_keepalive.h \
    src/term/emulator.h \
    src/term/colour_scheme.h \
    src/term/font_catalog.h \
    src/term/graphics_internal.h \
    src/term/pointer_shape.h \
    src/term/bidi.h \
    src/term/text_size.h \
    src/term/sized_text.h \
    src/term/program_colours.h \
    src/term/extra_cursors.h \
    src/term/kitty_diacritics.h \
    src/term/image_store.h \
    src/term/scrollback.h \
    src/term/screen.h \
    src/term/box_drawing.h \
    src/term/grapheme.h \
    src/ui/font_picker.h \
    src/ui/form_wrap.h \
    src/ui/password_prompt.h \
    src/ui/preset_editor.h \
    src/ui/terminal_fields.h \
    src/ui/host_editor.h \
    src/ui/override_badge.h \
    src/ui/host_list.h \
    src/ui/terminals_panel.h \
    src/ui/layout_manager.h \
    src/ui/ordered_window.h \
    src/ui/pane_bar.h \
    src/ui/pane_container.h \
    src/ui/divider_links.h \
    src/ui/file_panel.h \
    src/ui/remote_drag.h \
    src/platform/fuse_shelf.h \
    src/media/media_bytes.h \
    src/model/piece_map.h \
    src/media/media_player.h \
    src/media/media_mixer.h \
    src/media/media_audio.h \
    src/media/player_choice.h \
    src/ui/input_selector.h \
    src/ui/pane_corner.h \
    src/ui/input_mode.h \
    src/ui/interface_scale.h \
    src/platform/headless.h \
    src/ui/app_settings_view.h \
    src/ui/store_view.h \
    src/ui/colour_editor.h \
    src/ui/term_features_editor.h \
    src/ui/key_row_editor.h \
    src/ui/licences_view.h \
    src/ui/long_press.h \
    src/term/term_features.h \
    src/ui/main_window.h \
    src/ui/session_dialog.h \
    src/ui/ssh_config_import.h \
    src/ui/tab_status.h \
    src/ui/touch_metrics.h \
    src/ui/terminal_accessible.h \
    src/ui/spoken_output.h \
    src/ui/list_keys.h \
    src/ui/reader_menu.h \
    src/ui/theme.h \
    src/ui/terminal_view.h

# libssh is the only third-party dependency so far. It is named here and
# nowhere else in the project -- src/ssh/ssh_session_libssh.cpp is the one
# file allowed to include its headers, which is what keeps the
# libssh-vs-libssh2 decision (project.md sec 4) genuinely reversible.
# Vendored libvterm (project.md sec 7): the parser is proven and assumes no
# PTY, so this project owns only the rendering and the input on top of it.
# Built by the top-level Makefile into a static archive -- `make`, not a
# bare qmake, is what produces a working build.
INCLUDEPATH += $$PWD/vterm/include

# The on-screen keyboard is softkeys, vendored as a submodule (project.md
# sec 6.2): its .pri adds its sources, its headers for moc, and its
# include/ so "softkeys/keyboard.h" resolves. Not listed here a second
# time, so a file softkeys adds needs no edit in this tree.
include($$PWD/softkeys/softkeys.pri)

# qtkit, the Qt Widgets pieces the private GUIs share, vendored the same way
# (project.md sec 6.4): compiled in, and what is not called is dropped.
include($$PWD/qtkit/qtkit.pri)

# One archive per target: the host build is x86_64 and cannot go into an
# arm64 library, which the first Android link demonstrated at length.
android {
    BSSH_VTERM_LIB = $$PWD/build-vterm-android/$$QT_ARCH/libvterm.a
} else:isEmpty(BSSH_VTERM_LIB) {
    # The Makefile names it (the package build keeps its own, build-deb/);
    # the default is for qmake run by hand.
    BSSH_VTERM_LIB = $$PWD/build-vterm/libvterm.a
}
# forkpty(3) for the local shell transport (sec 2, sec 3). glibc puts it
# in libutil; bionic has it in libc, so Android needs nothing and linking
# -lutil there fails.
!android:!macx:!win32: LIBS += -lutil

# Windows (sec 1, best-effort) has no forkpty and no SCM_RIGHTS: the local
# shell is ConPTY there (ssh/conpty_session.cpp), and the session handoff
# between processes is left out, the Windows half of
# model/handoff_point.cpp saying so. Headers with them: moc would otherwise
# write code for a class nobody compiled.
win32 {
    # One build, in build/ as everywhere else, not release/ and debug/.
    CONFIG -= debug_and_release debug_and_release_target
    SOURCES -= src/ssh/pty_session.cpp src/model/handoff_wire.cpp
    HEADERS -= src/ssh/pty_session.h src/model/handoff_wire.h
    SOURCES += src/ssh/conpty_session.cpp
}

LIBS += $$BSSH_VTERM_LIB
PRE_TARGETDEPS += $$BSSH_VTERM_LIB

# The one platform conditional, and everything platform-shaped lives inside
# it: the implementation of bssh_platform, the secret-store backends and
# their selector, and where the third-party libraries come from. A second
# conditional appearing elsewhere in this file is the same smell as an
# #ifdef in the sources (project.md sec 3, core principle 3).
android {
    SOURCES += \
        src/platform/platform_android.cpp \
        src/platform/android_surface_guard.cpp \
        src/platform/range_source_android.cpp \
        src/platform/secret_store_file.cpp \
        src/platform/secret_store_keystore.cpp \
        src/platform/secret_store_select_android.cpp
    HEADERS += src/platform/range_source_android.h \
        src/platform/android_surface_guard.h

    # Cross-compiled, not system: an NDK sysroot has none of these.
    # tool/build-deps-android.sh builds them into deps/android/<abi>.
    BSSH_ANDROID_DEPS = $$PWD/deps/android/$$QT_ARCH
    INCLUDEPATH += $$BSSH_ANDROID_DEPS/include
    LIBS += -L$$BSSH_ANDROID_DEPS/lib -lssh -lssl -lcrypto
    # A rebuilt libssh relinks the app: libssh carries this tree's patches
    # (sec 8.4), and an app linked against the archive before a patch
    # landed would run without it and say nothing.
    PRE_TARGETDEPS += $$BSSH_ANDROID_DEPS/lib/libssh.a

    # Fails HERE, naming the fix, rather than as a pile of missing symbols
    # at link time -- which is what the first Android build would otherwise
    # produce and spend an afternoon on.
    !exists($$BSSH_ANDROID_DEPS/lib/libssh.a) {
        error("Android dependencies are missing. Run: tool/build-deps-android.sh $$QT_ARCH")
    }

    # Sixel is NOT built for Android yet: libsixel needs its own cross
    # build, and inline images are the least of what a first device build
    # has to prove. bssh_parse_sixel declines when it is absent, which is
    # the same honest path it took before libsixel existed at all.
    DEFINES += BSSH_NO_SIXEL

    # The web-based updater's build (sec 19.8) reads a copy of android/
    # with its permission, URL and provider added; `make android-update`.
    isEmpty(BSSH_PACKAGE_SOURCE): ANDROID_PACKAGE_SOURCE_DIR = $$PWD/android
    else: ANDROID_PACKAGE_SOURCE_DIR = $$BSSH_PACKAGE_SOURCE
    # Play rejects any upload whose versionCode is not strictly greater
    # than the last one it accepted, so a hardcoded number is fine for the
    # first upload and blocks every update after it -- which is most of
    # the point of being on a store.
    #
    # The number is computed by the Makefile from VERSION and passed in
    # (major*10000 + minor*100 + patch, so 0.1.0 is 100 and 1.2.3 is
    # 10203). It is done there rather than here because qmake has no
    # arithmetic: num_add exists and multiply does not, and building the
    # digits as a padded string yields "00100", which is not an integer
    # any manifest should carry.
    #
    # The fallback matters. A qmake run without the Makefile -- opening
    # this in Qt Creator, say -- must still produce something installable,
    # and 1 is the value that was hardcoded here before.
    isEmpty(BSSH_VERSION_CODE): BSSH_VERSION_CODE = 1
    ANDROID_VERSION_CODE = $$BSSH_VERSION_CODE
    ANDROID_VERSION_NAME = $$BSSH_VERSION

    # Set here rather than as <uses-sdk> in the manifest: the Gradle
    # plugin takes these from the build file and warns about (or
    # overrides) a manifest that also declares them. project.md sec 2:
    # minSdk 28, for fuzznet's getrandom(), and kept equal to the
    # Makefile's ANDROID_API; targetSdk 36 -- Play's floor for new apps
    # and updates since 2026-08-31, and android-play-check refuses a
    # bundle below it.
    ANDROID_MIN_SDK_VERSION = 28
    ANDROID_TARGET_SDK_VERSION = 36

    # Deploy exactly these, and nothing else.
    #
    # Left to scan for itself, androiddeployqt bundles Qt's virtual
    # keyboard plugin, which pulls in QtQuick, QtQml, Lottie and
    # QuickShapes: seven megabytes of QML runtime in a Widgets-only app
    # that project.md sec 2 forbids from using QML at all. Android's soft
    # keyboard is the system IME, reached through the qtforandroid
    # platform plugin, so Qt's own on-screen keyboard is not merely
    # unused here, it is the wrong component.
    #
    # The cost of this list is that a genuinely needed plugin left out of
    # it fails at RUNTIME rather than at link time. Each line below says
    # what needs it.
    ANDROID_DEPLOYMENT_DEPENDENCIES = \
        jar/Qt6Android.jar \
        jar/Qt6AndroidNetwork.jar \
        jar/Qt6AndroidNetworkInformationBackend.jar \
        lib/libQt6Core_$${QT_ARCH}.so \
        lib/libQt6Gui_$${QT_ARCH}.so \
        lib/libQt6Widgets_$${QT_ARCH}.so \
        lib/libQt6Network_$${QT_ARCH}.so \
        plugins/platforms/libplugins_platforms_qtforandroid_$${QT_ARCH}.so \
        plugins/styles/libplugins_styles_qandroidstyle_$${QT_ARCH}.so \
        plugins/imageformats/libplugins_imageformats_qjpeg_$${QT_ARCH}.so \
        plugins/networkinformation/libplugins_networkinformation_qandroidnetworkinformation_$${QT_ARCH}.so

    # jar/Qt6Android          QtActivityBase and friends. Left out of the
    #                         first attempt, which is how this list taught
    #                         that it governs Qt's JARS as well as its
    #                         shared objects: the build failed with twelve
    #                         javac errors about missing Qt classes.
    # jar/Qt6AndroidNetwork    QtNetwork's Java side
    # jar/Qt6AndroidNetwork-  the networkinformation plugin's Java side, and
    #   InformationBackend    the plugin is useless without it: it loads,
    #                         fails to find its class, and Qt falls back to
    #                         a "dummy" backend that reports nothing. That
    #                         is silent -- no error, no missing feature,
    #                         just a signal that never fires -- and only a
    #                         device showed it.
    # platforms/qtforandroid  the platform plugin; nothing runs without it
    # styles/qandroidstyle    native-looking widgets rather than Fusion
    # imageformats/qjpeg      inline images (sec 7.1); PNG is inside QtGui
    # networkinformation/     sec 5.3's network-change reconnect. This is
    #   qandroidnetwork...    ConnectivityManager underneath, which is what
    #                         sec 5.3 asks for by name, so no JNI and no
    #                         second Java file are needed. It is exactly the
    #                         cost this list warns about: QNetworkInformation
    #                         compiles and links without it and simply finds
    #                         no backend at runtime, so a Wi-Fi-to-mobile
    #                         handover waits out the backoff in silence.

    # snurra, the in-app player (project.md sec 6.4, *Playing a file*):
    # FFmpeg as Qt's kit ships it, and what that FFmpeg links. Left off
    # this list, the first media build linked against them and packaged
    # none, so the app would have died loading its own library.
    # avformat/avcodec/avutil  decoding (avcodec is 14 of the 19 MB)
    # swresample              resampling to the output's rate
    # FFmpegStub-ssl/-crypto  avformat's NEEDED: Qt's stand-ins for
    #                         OpenSSL, which load the real one if present
    # Multimedia, Concurrent  what the stubs link, and snurra's QAudioSink
    #                         output; its Java side with it. Its media
    #                         plugins are not deployed: snurra plays
    #                         through AAudio first, and QAudioSink is the
    #                         fallback the plugin would serve.
    equals(BSSH_MEDIA, 1) {
        ANDROID_DEPLOYMENT_DEPENDENCIES += \
            jar/Qt6AndroidMultimedia.jar \
            lib/libQt6FFmpegStub-ssl_$${QT_ARCH}.so \
            lib/libQt6FFmpegStub-crypto_$${QT_ARCH}.so \
            lib/libQt6Multimedia_$${QT_ARCH}.so \
            lib/libQt6Concurrent_$${QT_ARCH}.so
        # FFmpeg's own libraries carry no ABI suffix, and androiddeployqt
        # took them on the list above without packaging them (2026-11-13):
        # a library that is not Qt's goes by path, as an extra.
        for(lib, $$list(avformat avcodec avutil swresample)): \
            ANDROID_EXTRA_LIBS += $$[QT_INSTALL_LIBS]/lib$${lib}.so
    }
} else {
    SOURCES += \
        src/platform/platform_desktop.cpp \
        src/platform/secret_store_file.cpp \
        src/platform/secret_store_libsecret.cpp \
        src/platform/secret_store_select_desktop.cpp

    CONFIG += link_pkgconfig
    PKGCONFIG += libsixel libcrypto libsecret-1
    include($$PWD/libssh.pri)

    # The X server, asked which window is under the pointer during the
    # app's own session drag (project.md sec 8.4): the one way to tell a
    # drop on another BeerSSH from a drop on the desktop. Not on Windows,
    # which has no X server; the code asks QT_CONFIG(xcb) and steps aside.
    !win32: PKGCONFIG += xcb
}

# A host reached over fuzznet, on both front doors: the Makefile hands the
# archives in where fuzznet builds -- Linux, and Android at the floor sec 2
# raised for it. The stream the client link carries comes with it; the
# tests compile it already.
include($$PWD/fuzznet.pri)
!isEmpty(BSSH_FUZZNET_LIB): SOURCES += src/session/stream.c

# Header dependencies from the compiler: tool/qmake-deps.mk says why.
QMAKE_CFLAGS   += -MMD -MP
QMAKE_CXXFLAGS += -MMD -MP
QMAKE_CLEAN    += *.d

# The media build (`make media`, project.md sec 6.4 *Playing a file*):
# snurra compiled in from its submodule, and BeerSSH's glue to its
# embedding facade switched on. Off unless asked: the default build
# needs nothing of snurra's, which is far from done and grows into place.
equals(BSSH_MEDIA, 1) {
    DEFINES += BSSH_MEDIA
    # The parts of snurra built: snurra.config says which are left out.
    SNURRA_CONFIG = $$PWD/snurra.config
    include(snurra/snurra.pri)
    # Objects beside their sources' paths, not in one directory: snurra's
    # src/wire.cpp and BeerSSH's src/session/wire.c are both wire.o there,
    # and the second replaced the first -- duplicate symbols and missing
    # ones at the link (2026-11-12). tool/qmake-deps.mk reads the .d files
    # this puts in subdirectories.
    CONFIG += object_parallel_to_source
}

# Headers are looked for along INCLUDEPATH as the compiler does. Without
# this qmake tries each entry one level too high first, so with a sibling
# project checked out beside this tree its headers were the ones watched
# and not the vendored copy's (reported by claude-guidelines, 2026-12-10).
# Last, after every INCLUDEPATH.
CONFIG -= depend_includepath
DEPENDPATH += $$INCLUDEPATH
