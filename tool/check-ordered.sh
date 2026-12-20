#!/bin/bash
# An ordered window driven from a shell (project.md sec 8.1a).
#
# Real programs on a private X server: the window and the command line that
# changes its list are two processes, and the terminals are real screen
# sessions, so neither a test in one process nor a stand-in can show that
# they meet. Ten names make two workspaces; one removed leaves its session
# running and the rest moved up; one ended leaves by itself; the window
# killed and started again has the same list, in the same sessions; and a
# new version takes the window over with its terminals as they are.
#
# Not part of `check`: it needs Xvfb, xdotool, screen and dbus-run-session.
# BSSH_SHOT=file.png keeps a picture of the filled window (needs import).
#
# Bounded: every wait has a ceiling, the whole run is under timeout, and the
# trap ends what it can name -- the windows on this display, the screens in
# this directory, the X server -- and removes the directory.
set -u

cd "$(dirname "$0")/.." || exit 1
BIN=${BSSH_BIN:-build/beerssh}

for tool in Xvfb xdotool screen dbus-run-session; do
	if ! command -v "$tool" >/dev/null 2>&1; then
		echo "check-ordered: $tool is not installed, so nothing was checked" >&2
		exit 1
	fi
done
if [ ! -x "$BIN" ]; then
	echo "check-ordered: no $BIN -- build it first (make)" >&2
	exit 1
fi
BIN=$(readlink -f "$BIN")

if [ -z "${BSSH_CHECK_ORDERED_INNER:-}" ]; then
	BSSH_CHECK_ORDERED_INNER=1 exec timeout 300 dbus-run-session -- "$0" "$@"
fi

SCRATCH=$(mktemp -d "${TMPDIR:-/tmp}/bssh-ordered.XXXXXX") || exit 1
XVFB=
D=
windows() { [ -n "$D" ] && xdotool search --onlyvisible --name "wall: " 2>/dev/null; }
pids() { for w in $(windows); do xdotool getwindowpid "$w" 2>/dev/null; done | sort -u; }
sessions() { screen -ls 2>/dev/null | awk '/^\t/ { print $1 }'; }
cleanup() {
	if [ -n "$D" ]; then
		for p in $(pids); do kill "$p" 2>/dev/null; done
	fi
	if [ -n "${SCREENDIR:-}" ]; then
		for s in $(sessions); do screen -S "$s" -X quit >/dev/null 2>&1; done
	fi
	sleep 1
	if [ -n "$D" ]; then
		for p in $(pids); do kill -9 "$p" 2>/dev/null; done
	fi
	[ -n "$XVFB" ] && kill "$XVFB" 2>/dev/null
	case "$SCRATCH" in "${TMPDIR:-/tmp}"/bssh-ordered.*) rm -rf "$SCRATCH" ;; esac
}
trap cleanup EXIT

for n in 90 91 92 93 94 95 96 97 98 99; do
	[ -e "/tmp/.X11-unix/X$n" ] || { D=:$n; break; }
done
[ -n "$D" ] || { echo "check-ordered: no free display :90-:99" >&2; exit 1; }
Xvfb "$D" -screen 0 1600x1000x24 -nolisten tcp >/dev/null 2>&1 & XVFB=$!
sleep 2
export DISPLAY=$D HOME=$SCRATCH XDG_CONFIG_HOME=$SCRATCH/config XDG_DATA_HOME=$SCRATCH/data
export XDG_RUNTIME_DIR=$SCRATCH/run SCREENDIR=$SCRATCH/screen SHELL=/bin/sh PS1='$ '
unset STY TMUX WAYLAND_DISPLAY
mkdir -m 700 "$XDG_RUNTIME_DIR" "$SCREENDIR"

FAILED=0
# expect WHAT SECONDS COMMAND... -- the command true within so many seconds
expect() {
	local what=$1 left=$(($2 * 5)); shift 2
	while ! "$@"; do
		left=$((left - 1))
		if [ "$left" -le 0 ]; then
			echo "FAIL $what"
			echo "  list:     $("$BIN" --ordered wall --list | tr '\n' ' ')"
			echo "  sessions: $(sessions | tr '\n' ' ')"
			FAILED=1
			return 1
		fi
		sleep 0.2
	done
	echo "ok   $what"
}
listed() { [ "$("$BIN" --ordered wall --list | tr '\n' ' ')" = "$* " ]; }
attached() {   # each of these has a session with a terminal on it
	local name
	for name in "$@"; do screen -ls 2>/dev/null | grep -q "[0-9]\.$name	.*(Attached)" || return 1; done
}
detached() { screen -ls 2>/dev/null | grep -q "[0-9]\.$1	.*(Detached)"; }
gone() { ! screen -ls 2>/dev/null | grep -q "[0-9]\.$1	"; }
cells() { screen -S "$1" -Q info 2>/dev/null | grep -o '/([0-9]*,[0-9]*)'; }
one_window() { [ "$(windows | wc -l)" = 1 ]; }

"$BIN" --ordered wall --grid 3x3 --add t1 >"$SCRATCH/first.log" 2>&1 &
expect "adding to a window that is not open opens it" 20 attached t1
for n in 2 3 4 5 6 7 8 9 10; do
	timeout 10 "$BIN" --ordered wall --add "t$n" || { echo "FAIL --add t$n did not return"; FAILED=1; }
done
expect "ten added from a shell are ten sessions" 20 attached t1 t2 t3 t4 t5 t6 t7 t8 t9 t10
expect "in one window" 5 one_window
expect "in the order they were added" 2 listed t1 t2 t3 t4 t5 t6 t7 t8 t9 t10

for n in 1 2 3 4 5 6 7 8 9; do screen -S "t$n" -p 0 -X stuff "clear; echo this is t$n\r"; done
if [ -n "${BSSH_SHOT:-}" ]; then
	timeout 10 "$BIN" --ordered wall --add t1
	sleep 2
	import -window root "$BSSH_SHOT"
fi

WIDE=$(cells t5)
"$BIN" --ordered wall --remove t2
expect "one removed goes on running, unattached" 10 detached t2
expect "and is out of the list" 2 listed t1 t3 t4 t5 t6 t7 t8 t9 t10
expect "the ones that moved up are still attached" 5 attached t3 t4 t5 t10
if [ -n "$WIDE" ] && [ "$(cells t5)" = "$WIDE" ]; then
	echo "ok   and are the size they were"
else
	echo "FAIL one that moved up changed size"; FAILED=1
fi

screen -S t4 -p 0 -X stuff 'exit\r'
expect "one ended is gone" 10 gone t4
expect "and leaves the list by itself" 10 listed t1 t3 t5 t6 t7 t8 t9 t10

if "$BIN" --ordered wall --remove nothing 2>/dev/null; then echo "FAIL removing what is not there succeeded"; FAILED=1; fi

OLD=$(pids)
"$BIN" --adopt-from "$XDG_RUNTIME_DIR/beerssh/handoff-$OLD.sock" >"$SCRATCH/second.log" 2>&1 &
NEW=$!
newer() { [ "$(pids)" = "$NEW" ]; }
if [ -S "$XDG_RUNTIME_DIR/beerssh/handoff-$OLD.sock" ]; then
	expect "a new version takes the window over" 20 newer
	expect "with its terminals as they were" 5 attached t1 t3 t5 t6 t7 t8 t9 t10
	expect "and its list" 2 listed t1 t3 t5 t6 t7 t8 t9 t10
	timeout 10 "$BIN" --ordered wall --add t11
	expect "which it goes on following" 10 attached t11
else
	echo "FAIL no hand-off socket of $OLD in $XDG_RUNTIME_DIR: $(find "$XDG_RUNTIME_DIR" -name '*sock*' | tr '\n' ' ')"; FAILED=1
fi

for p in $(pids); do kill -9 "$p"; done
expect "killed, its sessions live" 10 detached t1
"$BIN" >"$SCRATCH/third.log" 2>&1 & PLAIN=$!
expect "a plain start brings it back, in the same sessions" 20 attached t1 t3 t5 t6 t7 t8 t9 t10 t11
expect "with its list" 2 listed t1 t3 t5 t6 t7 t8 t9 t10 t11
kill "$PLAIN" 2>/dev/null

if [ "$FAILED" = 0 ]; then
	echo "check-ordered: passed"
else
	for log in "$SCRATCH"/*.log; do echo "--- ${log##*/}"; tail -20 "$log"; done
fi
exit "$FAILED"
