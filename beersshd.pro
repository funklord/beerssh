# =============================================================================
# beersshd.pro -- qmake project for beersshd, the SFTP-only server
#
# A separate program from BeerSSH, in the same tree (project.md sec 19):
# it shares the libssh build and the gates, and links none of the
# terminal. On the desktop it is a command line, which is what lets the
# server be tested here before it reaches a phone.
#
# Built through the top-level Makefile (`make beersshd`), not by hand.
# =============================================================================

TEMPLATE = app
TARGET = beersshd

isEmpty(BSSH_VERSION): BSSH_VERSION = 0.1.0
DEFINES += BSSH_VERSION_STRING=\\\"$$BSSH_VERSION\\\"

CONFIG += c++17
CONFIG -= app_bundle

QMAKE_CXXFLAGS_RELEASE -= -O2
QMAKE_CXXFLAGS_RELEASE += -Os
# Strict aliasing off, for Qt 6.8's headers, as beerssh.pro explains.
QMAKE_CXXFLAGS_RELEASE += -fno-strict-aliasing

# Unused code goes at the link, as beerssh.pro explains.
QMAKE_CFLAGS_RELEASE   += -ffunction-sections -fdata-sections
QMAKE_CXXFLAGS_RELEASE += -ffunction-sections -fdata-sections
!macx: QMAKE_LFLAGS_RELEASE += -Wl,--gc-sections
macx:  QMAKE_LFLAGS_RELEASE += -Wl,-dead_strip

INCLUDEPATH += $$PWD/src

# Not the project root either, which qmake adds by itself: macOS reads
# paths without case, so the root's VERSION answered libc++'s <version>.
CONFIG += no_include_pwd

SOURCES += \
    src/sshd/helper_channel.cpp \
    src/sshd/device_tools.cpp \
    src/sshd/root_path.cpp \
    src/sshd/reverse.cpp \
    src/sshd/sftp_handler.cpp \
    src/sshd/sshd.cpp \
    src/ssh/tcp_keepalive.cpp

HEADERS += \
    src/sshd/helper_channel.h \
    src/sshd/device_tools.h \
    src/sshd/root_path.h \
    src/sshd/sftp_handler.h \
    src/sshd/login_throttle.h \
    src/sshd/reverse.h \
    src/sshd/sshd.h \
    src/ssh/tcp_keepalive.h

# The one platform conditional. The desktop program is a command line
# over Qt Core; the Android one is a window, since a launcher has no
# arguments to give it. The window is not desktop-only code wearing an
# Android hat: it builds in the desktop test suite over a platform the
# tests control (test/sshd_window_test.cpp).
android {
    # core-private for QAndroidService, which a QtService's main must use
    # (src/sshd/main_android.cpp says why), and both for the surface guard.
    QT = core core-private gui-private gui widgets network

    SOURCES += \
        src/sshd/main_android.cpp \
        src/sshd/sshd_demo.cpp \
        src/sshd/sshd_keeper.cpp \
        src/sshd/sshd_platform.cpp \
        src/sshd/sshd_remote.cpp \
        src/sshd/sshd_platform_android.cpp \
        src/platform/android_surface_guard.cpp \
        src/sshd/sshd_window.cpp \
        src/sshd/fuzznet_pair.cpp
    HEADERS += \
        src/platform/android_surface_guard.h \
        src/sshd/sshd_platform.h \
        src/sshd/sshd_control.h \
        src/sshd/sshd_demo.h \
        src/sshd/sshd_keeper.h \
        src/sshd/sshd_remote.h \
        src/sshd/sshd_window.h

    # The same cross-compiled libssh BeerSSH links, built with its server
    # half by tool/build-deps-android.sh.
    BSSH_ANDROID_DEPS = $$PWD/deps/android/$$QT_ARCH
    INCLUDEPATH += $$BSSH_ANDROID_DEPS/include
    LIBS += -L$$BSSH_ANDROID_DEPS/lib -lssh -lssl -lcrypto
    # A rebuilt libssh relinks the app: libssh carries this tree's patches
    # (sec 8.4), and an app linked against the archive before a patch
    # landed would run without it and say nothing.
    PRE_TARGETDEPS += $$BSSH_ANDROID_DEPS/lib/libssh.a
    !exists($$BSSH_ANDROID_DEPS/lib/libssh.a) {
        error("Android dependencies are missing. Run: tool/build-deps-android.sh $$QT_ARCH")
    }

    isEmpty(BSSH_PACKAGE_SOURCE): ANDROID_PACKAGE_SOURCE_DIR = $$PWD/android-sshd
    else: ANDROID_PACKAGE_SOURCE_DIR = $$BSSH_PACKAGE_SOURCE

    # The session helper (src/sshd/sshd_platform_android.cpp) and the
    # fuzznet host (src/sshd/fuzznet_main.c), built by the Makefile for this
    # ABI and passed in; named lib*.so so that they land in the native
    # library directory, where the app may run them. Installed beside the
    # app's own library rather than listed in ANDROID_EXTRA_LIBS: that list
    # becomes libs.xml's bundled_libs, which Qt's loader dlopen()s at start,
    # and these are static executables -- "unexpected e_type: 2", and the
    # app exited before its window (API 36 emulator, 2026-11-18). Every
    # route to a package -- apk, a signed apk, aab -- runs Qt's
    # apk_install_target, which is this install into android-build, and
    # androiddeployqt leaves android-build/libs alone.
    !isEmpty(BSSH_SESSION_HELPER)|!isEmpty(BSSH_FUZZNET_NODE) {
        native_programs.path = /libs/$$QT_ARCH
        native_programs.files = $$BSSH_SESSION_HELPER $$BSSH_FUZZNET_NODE
        INSTALLS += native_programs
    }

    isEmpty(BSSH_VERSION_CODE): BSSH_VERSION_CODE = 1
    ANDROID_VERSION_CODE = $$BSSH_VERSION_CODE
    ANDROID_VERSION_NAME = $$BSSH_VERSION

    # Android 11, not BeerSSH's 8: "All files access" is an Android 11
    # permission, and below it shared storage is a different permission
    # model this app would need a second path for.
    ANDROID_MIN_SDK_VERSION = 30
    ANDROID_TARGET_SDK_VERSION = 36

    # Exactly these, for beerssh.pro's reason: left to scan, androiddeployqt
    # bundles Qt's virtual keyboard and the QML runtime under it.
    ANDROID_DEPLOYMENT_DEPENDENCIES = \
        jar/Qt6Android.jar \
        jar/Qt6AndroidNetwork.jar \
        lib/libQt6Core_$${QT_ARCH}.so \
        lib/libQt6Gui_$${QT_ARCH}.so \
        lib/libQt6Widgets_$${QT_ARCH}.so \
        lib/libQt6Network_$${QT_ARCH}.so \
        plugins/platforms/libplugins_platforms_qtforandroid_$${QT_ARCH}.so \
        plugins/styles/libplugins_styles_qandroidstyle_$${QT_ARCH}.so
} else {
    QT = core
    CONFIG += console

    SOURCES += src/sshd/main.cpp

    CONFIG += link_pkgconfig
    # libcrypto for the password's PBKDF2 (project.md sec 19); Android links
    # it with libssh above.
    PKGCONFIG += libcrypto
    include($$PWD/libssh.pri)
}

# beersshd as a fuzznet host (src/sshd/fuzznet_node.h): the vendored
# fuzznet's libfuzznetd.a, built by the Makefile, which passes these in. Its
# headers for the one C file that includes them alone -- fuzznet has a
# session/ and a version/ of its own, which the C++ must not find.
!isEmpty(BSSH_FUZZNET_LIB) {
    DEFINES += BSSH_FUZZNET
    SOURCES += src/sshd/fuzznet_pair.cpp \
               src/sshd/fuzznet_node.c \
               src/sshd/fuzznet_users.c \
               src/session/stream.c \
               src/session/generated/frame.c \
               src/session/generated/situ.c
    HEADERS += src/sshd/fuzznet_pair.h \
               src/sshd/fuzznet_node.h \
               src/sshd/fuzznet_users.h \
               src/session/stream.h
    QMAKE_CFLAGS += -I$$BSSH_FUZZNET_DIR -I$$BSSH_FUZZNET_DIR/node -I$$BSSH_FUZZNET_DIR/wire/generated
    QMAKE_CFLAGS_RELEASE -= -O2
    QMAKE_CFLAGS_RELEASE += -Os
    LIBS += $$BSSH_FUZZNET_LIB
    PRE_TARGETDEPS += $$BSSH_FUZZNET_LIB
}

# Header dependencies from the compiler: tool/qmake-deps.mk says why.
QMAKE_CFLAGS   += -MMD -MP
QMAKE_CXXFLAGS += -MMD -MP
QMAKE_CLEAN    += *.d

# Headers are looked for along INCLUDEPATH as the compiler does. Without
# this qmake tries each entry one level too high first, so with a sibling
# project checked out beside this tree its headers were the ones watched
# and not the vendored copy's (reported by claude-guidelines, 2026-12-10).
# Last, after every INCLUDEPATH.
CONFIG -= depend_includepath
DEPENDPATH += $$INCLUDEPATH
