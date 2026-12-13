#ifndef BSSH_DEVICE_TOOLS_H
#define BSSH_DEVICE_TOOLS_H

#include <QByteArray>
#include <QList>

/*
 * What adb's shell answered for, answered by beersshd on the phone instead
 * (project.md sec 19.8, the holder 2026-12-12: beersshd for "adb-style
 * functionality and reading everything", since the phone's debugging is
 * off for BankID). Android's own tools, run from /system/bin by execv --
 * never through a shell -- for exactly these command lines, word for word:
 *
 *   logcat [-d] [-b BUFFER]... [-v FORMAT] [-t N | -T N] [TAG:LEVEL]...
 *   dumpsys [WORD]...
 *   getprop [NAME]
 *
 * and `install PATH`, which is not a program run (bssh_install_request).
 *
 * Nothing that writes: logcat's -c, -f, -G, -P and the rest are refused,
 * and every word must be plain. What logcat shows of other apps is what
 * READ_LOGS allows, which adb grants once (`pm grant`) and keeps through
 * debugging being switched off again; dumpsys likewise with DUMP.
 */

/*
 * The program and its arguments (the first is argv[0]) for `command`, or
 * false, leaving both alone, for anything else.
 */
bool bssh_device_tool(const QByteArray &command, QByteArray *program, QList<QByteArray> *arguments);

/*
 * `install PATH`, adb's own word: an APK in the served folder, handed to
 * the phone's installer by the app rather than run as a program (sec
 * 19.8). PATH is as an SFTP client names it, from the folder's top
 * whether or not it starts with "/", plain characters only, ending in
 * ".apk"; it must be a file there once links are followed. The file's
 * full path, or false and `apk` left alone.
 */
bool bssh_install_request(const QByteArray &command, const QString &root, QString *apk);

#endif
