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

#endif
