#!/bin/sh
# Run the SSH transport against a real sshd (project.md sec 12.3).
#
# Everything in test/ otherwise runs against bssh_fake_ssh_session, which
# is what makes the suite runnable with no server -- and what leaves the
# libssh binding itself unexercised. A fake proves the emulator handles
# bytes; it cannot prove an option reached libssh, or that libssh did what
# the option name suggests. IdentityFile was wired up, shipped, and given
# a widget on both front doors before anything checked that a named key
# actually authenticates.
#
# Everything here is thrown away: its own host key, its own user key, its
# own HOME, and an sshd on a spare port bound to loopback that accepts
# that one key and no password. Nobody's real ~/.ssh is read or written.

set -eu

# The Makefile passes this, and there is deliberately no default any
# more. There was one, it said ./build-test/beerssh_test, and the build
# directory is build-tests -- so from 2026-08-25 until 2026-09-07 this
# script told everyone who ran it to `make test` and then failed again
# for the same reason, in a circle. `make check-ssh` could not run at
# all for thirteen days and nothing said so, because this check is in
# neither `make test` nor check-ci.
#
# The singular-directory pass that day rewrote `tests` to `test` and
# reached into `build-tests`, which is a build output directory the
# Makefile names and that pass did not own. Its commit message cites
# `make style` and `make test` both passing, which is true and says
# nothing about a check that runs under neither.
#
# So the path is written once, in the Makefile, and this refuses rather
# than guessing a second copy of it.
BIN=${BSSH_TEST_BIN:-}

if [ -z "$BIN" ]; then
	echo "check-ssh: BSSH_TEST_BIN is not set, and this no longer guesses." >&2
	echo "check-ssh:   Run: make check-ssh" >&2
	echo "check-ssh:   or:  BSSH_TEST_BIN=./build-tests/beerssh_test $0" >&2
	exit 1
fi

if [ ! -x "$BIN" ]; then
	echo "check-ssh: $BIN is not built. Run: make test" >&2
	exit 1
fi

SSHD=""
for candidate in /usr/sbin/sshd /usr/local/sbin/sshd "$(command -v sshd 2>/dev/null || true)"; do
	if [ -n "$candidate" ] && [ -x "$candidate" ]; then SSHD=$candidate; break; fi
done

if [ -z "$SSHD" ]; then
	echo "check-ssh: no sshd found, so there is nothing real to test against." >&2
	echo "check-ssh:   install openssh-server, or skip this check." >&2
	exit 1
fi

DIR=$(mktemp -d)
PORT=$(python3 -c 'import socket; s=socket.socket(); s.bind(("127.0.0.1",0)); print(s.getsockname()[1]); s.close()')

# The kept shells this run's tests started (sec 5.6): a session outlives
# its connection by design, so killing sshd leaves it running, and once
# $DIR is gone nothing can reach it again. 114 of them were found on the
# ml350 on 2026-12-15, two and three days old, each holding a login
# shell. Found by the program they run, our copy in $DIR/bin, read again
# just before the signal; their shells hang up with the pty.
our_sessions() {
	for exe in /proc/[0-9]*/exe; do
		[ "$(readlink "$exe" 2>/dev/null)" = "$DIR/bin/beerssh-session" ] || continue
		pid=${exe#/proc/}
		echo "${pid%/exe}"
	done
}

end_sessions() {
	ended=0
	for pid in $(our_sessions); do kill "$pid" 2>/dev/null && ended=$((ended + 1)); done
	echo "check-ssh: ended $ended kept session(s) this run started"
	waited=0
	while [ $waited -lt 50 ] && [ -n "$(our_sessions)" ]; do
		waited=$((waited + 1))
		sleep 0.1
	done
	left=$(our_sessions | wc -l)
	if [ "$left" -ne 0 ]; then
		echo "check-ssh: $left kept session(s) of this run would not end:" $(our_sessions) >&2
		return 1
	fi
}

cleanup() {
	sessions_ended=0
	end_sessions || sessions_ended=1
	if [ -f "$DIR/sshd.pid" ]; then kill "$(cat "$DIR/sshd.pid")" 2>/dev/null || true; fi
	if [ -f "$DIR/old.pid" ]; then kill "$(cat "$DIR/old.pid")" 2>/dev/null || true; fi
	if [ -s "$DIR/agent.pid" ]; then kill "$(cat "$DIR/agent.pid")" 2>/dev/null || true; fi
	rm -rf "$DIR"
	# A run that leaves a session behind fails, whatever its tests said.
	if [ "$sessions_ended" -ne 0 ]; then exit 1; fi
}
trap cleanup EXIT INT TERM

mkdir -p "$DIR/home/.ssh"
ssh-keygen -q -t ed25519 -f "$DIR/hostkey" -N ''
ssh-keygen -q -t ed25519 -f "$DIR/home/.ssh/id_test" -N '' -C bssh-check-ssh
chmod 700 "$DIR/home/.ssh"
chmod 600 "$DIR/home/.ssh/id_test"
cp "$DIR/home/.ssh/id_test.pub" "$DIR/authorized_keys"
chmod 600 "$DIR/authorized_keys"

# Keys the server does not know and an authority it trusts has signed: one
# locked, and one of RSA, whose signatures go by other names than the key.
ssh-keygen -q -t ed25519 -f "$DIR/ca" -N ''
for signed in "id_signed:" "id_signed_locked:open sesame" "id_signed_rsa:"; do
	kind=ed25519
	case $signed in *rsa*) kind=rsa ;; esac
	ssh-keygen -q -t $kind -f "$DIR/home/.ssh/${signed%%:*}" -N "${signed#*:}"
	ssh-keygen -q -s "$DIR/ca" -I check-ssh -n "$(id -un)" "$DIR/home/.ssh/${signed%%:*}.pub"
done

# Loopback only, this key only, no passwords: the "without the key" test
# is only meaningful if there is genuinely no other way in.
cat > "$DIR/sshd_config" <<EOF
Port $PORT
ListenAddress 127.0.0.1
HostKey $DIR/hostkey
PidFile $DIR/sshd.pid
AuthorizedKeysFile $DIR/authorized_keys
TrustedUserCAKeys $DIR/ca.pub
PasswordAuthentication no
KbdInteractiveAuthentication no
PubkeyAuthentication yes
UsePAM no
StrictModes no
Subsystem sftp internal-sftp
SetEnv PATH=$DIR/bin:/usr/bin:/bin XDG_RUNTIME_DIR=$DIR/run HOME=$DIR/remote
AcceptEnv LANG LC_* COLORTERM
EOF

# The program a kept session runs on the host (sec 5.6), found by PATH as it
# would be anywhere, with its sockets in this run's own directory.
# And a home for what a test leaves on the host, the account's own being real.
mkdir -p "$DIR/bin" "$DIR/run" "$DIR/remote"
chmod 700 "$DIR/run"
if [ -n "${BSSH_SESSION_BIN:-}" ]; then cp "$BSSH_SESSION_BIN" "$DIR/bin/beerssh-session"; fi

echo "check-ssh: sshd on 127.0.0.1:$PORT, one generated key, no passwords"
"$SSHD" -f "$DIR/sshd_config" -E "$DIR/sshd.log"

# Wait for the listener rather than sleeping a guessed interval.
wait_for_port() {
	i=0
	while [ $i -lt 50 ]; do
		if python3 -c "
import socket,sys
s=socket.socket()
s.settimeout(0.2)
sys.exit(0 if s.connect_ex(('127.0.0.1',$PORT))==0 else 1)"; then return 0; fi
		i=$((i + 1))
		sleep 0.1
	done

	echo "check-ssh: sshd never came up on $PORT; its log follows." >&2
	cat "$DIR/sshd.log" >&2
	exit 1
}

wait_for_port

# HOME and XDG_DATA_HOME are both the throwaway tree: the tilde test must
# address the generated key, and the trust-on-first-use tests must write
# their known-hosts into a store made for this run rather than into the
# one belonging to whoever is running it.
run_phase() {
	phase=$1
	shift
	BSSH_TEST_SSH_PORT=$PORT \
	BSSH_TEST_SSH_KEY="$DIR/home/.ssh/id_test" \
	BSSH_TEST_SSH_SIGNED="$DIR/home/.ssh/id_signed" \
	BSSH_TEST_SSH_PHASE="$phase" \
	BSSH_TEST_SESSION_DIR="$DIR/run/beerssh-session" \
	BSSH_TEST_SESSION_BIN="$DIR/bin/beerssh-session" \
	BSSH_TEST_REMOTE_HOME="$DIR/remote" \
	BSSH_TEST_SSH_READY="${BSSH_TEST_SSH_READY:-}" \
	BSSH_TEST_SSH_NOTICED="${BSSH_TEST_SSH_NOTICED:-}" \
	BSSH_TEST_OPENSSH_KNOWN_HOSTS="${BSSH_TEST_OPENSSH_KNOWN_HOSTS:-}" \
	BSSH_TEST_OPENSSH_SNAPSHOT="${BSSH_TEST_OPENSSH_SNAPSHOT:-}" \
	HOME="$DIR/home" \
	XDG_DATA_HOME="$DIR/home/.local/share" \
	XDG_CONFIG_HOME="$DIR/home/.config" \
	QT_QPA_PLATFORM="${BSSH_TEST_PLATFORM:-offscreen}" \
		${BSSH_TEST_WRAP:-} "$BIN_ABS" --live-ssh "$@"
}

BIN_ABS="$(cd "$(dirname "$BIN")" && pwd)/$(basename "$BIN")"

# Let OpenSSH record this host in its own format -- hashed, because that
# is what the system default does -- so the read-only consultation can be
# checked against a file this app did not write.
OPENSSH_KH="$DIR/home/.ssh/known_hosts"
ssh -i "$DIR/home/.ssh/id_test" -p "$PORT" \
    -o UserKnownHostsFile="$OPENSSH_KH" \
    -o StrictHostKeyChecking=accept-new \
    -o IdentitiesOnly=yes 127.0.0.1 true >/dev/null 2>&1 || true

if [ -s "$OPENSSH_KH" ]; then
	echo "check-ssh: OpenSSH recorded the host ($(grep -c '^|1|' "$OPENSSH_KH") hashed entries)"
	BSSH_TEST_OPENSSH_KNOWN_HOSTS="$OPENSSH_KH"
	BSSH_TEST_OPENSSH_SNAPSHOT="$(cat "$OPENSSH_KH")"
	export BSSH_TEST_OPENSSH_KNOWN_HOSTS BSSH_TEST_OPENSSH_SNAPSHOT
fi

# Old equipment, as far as today's sshd can play it (sec 4): nothing but
# SHA-1 key exchange, ssh-rsa and a CBC cipher. Its keys are renewed every
# 256K, so that a session moved to another process has to renew them there.
ssh-keygen -q -t rsa -b 2048 -f "$DIR/old_hostkey" -N ''
ssh-keygen -q -t rsa -b 2048 -f "$DIR/home/.ssh/id_old" -N ''
OLD_PORT=$(python3 -c 'import socket; s=socket.socket(); s.bind(("127.0.0.1",0)); print(s.getsockname()[1]); s.close()')
cat > "$DIR/old_config" <<EOF
Port $OLD_PORT
ListenAddress 127.0.0.1
HostKey $DIR/old_hostkey
PidFile $DIR/old.pid
AuthorizedKeysFile $DIR/home/.ssh/id_old.pub
PasswordAuthentication no
KbdInteractiveAuthentication no
UsePAM no
StrictModes no
KexAlgorithms diffie-hellman-group14-sha1
HostKeyAlgorithms ssh-rsa
PubkeyAcceptedAlgorithms ssh-rsa
Ciphers aes128-cbc
MACs hmac-sha1
RekeyLimit 256K
EOF
"$SSHD" -f "$DIR/old_config" -E "$DIR/old.log"

# An agent with a key of its own, for forwarding (sec 11, *Agent
# forwarding*). Its variables are read, not evaluated, so that nothing else
# here is run with it; its pid is written first, so the trap ends it.
if command -v ssh-agent >/dev/null 2>&1 && command -v ssh-add >/dev/null 2>&1; then
	ssh-keygen -q -t ed25519 -f "$DIR/id_agent" -N '' -C bssh-agent-key
	agent_said=$(ssh-agent -s -a "$DIR/agent.sock")
	printf '%s\n' "$agent_said" | sed -n 's/^SSH_AGENT_PID=\([0-9]*\);.*/\1/p' >"$DIR/agent.pid"
	SSH_AUTH_SOCK="$DIR/agent.sock" ssh-add -q "$DIR/id_agent"
	BSSH_TEST_SSH_AGENT="$DIR/agent.sock"
	export BSSH_TEST_SSH_AGENT
else
	echo "check-ssh: no ssh-agent here, so agent forwarding is not checked"
fi

echo "check-ssh: phase 1 -- authentication, and trusting this host key"
BSSH_TEST_SSH_OLD_PORT=$OLD_PORT BSSH_TEST_SSH_OLD_KEY="$DIR/home/.ssh/id_old" run_phase trust

# The two tests that need a desktop's plumbing: the file panel's XDS drag
# on a real X server, and its Ark drag over a session bus (project.md
# sec 6.4) -- on a virtual server and a private bus, with the phase's
# trust in place. Said, not skipped in silence, where either tool is
# missing; each test also says why it skipped.
if command -v xvfb-run >/dev/null 2>&1; then
	wrap="xvfb-run -a"
	command -v dbus-run-session >/dev/null 2>&1 && wrap="$wrap dbus-run-session --" ||
		echo "check-ssh: no dbus-run-session here, so the Ark drag is not checked"
	echo "check-ssh: phase 1 under a virtual X server -- the XDS and Ark drags"
	(export BSSH_TEST_PLATFORM=xcb BSSH_TEST_WRAP="$wrap" BSSH_TEST_CLASSES=live_ssh_test
	 run_phase trust a_file_dragged_out_is_saved_where_the_file_manager_says \
	                 a_file_dragged_out_is_saved_where_dolphin_says)
else
	echo "check-ssh: no xvfb-run here, so the XDS and Ark drags are not checked"
fi

# The decisive check on what beerssh wrote: ssh(1) itself, in a mode
# that prompts for nothing, so it can only succeed on a match. This has
# to happen BEFORE the host key is swapped below -- afterwards ssh would
# refuse for the right reason and prove nothing about the entry.
if [ -s "$OPENSSH_KH" ]; then
	echo "check-ssh: asking ssh(1) to trust the entry beerssh wrote"
	if ssh -i "$DIR/home/.ssh/id_test" -p "$PORT" \
	       -o UserKnownHostsFile="$OPENSSH_KH" \
	       -o StrictHostKeyChecking=yes \
	       -o IdentitiesOnly=yes 127.0.0.1 true >/dev/null 2>&1; then
		echo "check-ssh: ssh(1) accepted it"
	else
		echo "check-ssh: ssh(1) would not use the entry beerssh wrote" >&2
		exit 1
	fi
fi

# ---- the jump host dies under a live session ------------------------
# Killing this sshd kills both ends -- it is bastion and target at once --
# and that is the case worth constructing: the news has to CROSS the
# tunnel. A session that cannot be told apart from a healthy one is worse
# than one that failed, and that is what this was before the pump learned
# to shut its local end down on the way out.
#
# It goes here because it needs a live server and established trust, and
# because the key swap below has to restart the server anyway.
echo "check-ssh: phase 3 -- the jump host dies while a session is up"
READY="$DIR/ready"
NOTICED="$DIR/noticed"
rm -f "$READY" "$NOTICED"
export BSSH_TEST_SSH_READY="$READY" BSSH_TEST_SSH_NOTICED="$NOTICED"

run_phase tunnel_drop > "$DIR/tunnel_drop.log" 2>&1 &
DROP_APP=$!

waited=0
while [ $waited -lt 300 ] && [ ! -f "$READY" ]; do
	waited=$((waited + 1))
	sleep 0.1
done

if [ ! -f "$READY" ]; then
	echo "check-ssh: the tunnelled session never came up" >&2
	cat "$DIR/tunnel_drop.log" >&2
	kill $DROP_APP 2>/dev/null || true
	exit 1
fi

# The CHILDREN first, and that is the whole trick: sshd forks a process
# per connection, so killing the listener alone leaves every established
# session running -- including the one this phase is about. The first
# version of this did exactly that and "proved" a session survives its
# jump host dying, when nothing had died at all.
echo "check-ssh: session up through the jump host; killing the server"
LISTENER=$(cat "$DIR/sshd.pid")
pkill -P "$LISTENER" 2>/dev/null || true
kill "$LISTENER" 2>/dev/null || true

wait $DROP_APP || true
cat "$DIR/tunnel_drop.log"
# A positive PASS count, not just "0 failed".
#
# NOTE: this script body is a single-quoted argument, so nothing here may
# contain an apostrophe. The first version of this note did and ended the
# quote early; bash -n caught it, as it did for the same mistake in
# check-deb.sh two hours earlier.
#
# The old pattern was "^Totals: .* 0 failed", which a run where every
# case skipped satisfies: QtTest prints "0 passed, 0 failed, 1 skipped"
# and the grep matches. The gate could pass having verified nothing --
# evidence.md on a tally and a status being halves of one result, neither
# of them the answer alone.
#
# Skips are NORMAL here and stay allowed: each phase runs a filtered
# subset, so the cases belonging to other phases skip. Measured on a real
# run -- 18 passed with 5 skipped, then 8 with 15, then 3 with 20 --
# which is why this does not forbid them. Requiring zero skipped would
# have reddened a working gate for something that is not a defect.
#
# Stronger still would be a minimum count per phase, catching a phase
# that silently runs fewer cases than it used to. That needs expected
# numbers which drift, so it is not done here.
grep -qE "^Totals: [1-9][0-9]* passed, 0 failed" "$DIR/tunnel_drop.log"

# The server is already down, so the swap below only has to give it a new
# identity and start it again.
echo "check-ssh: giving the server a new host key and restarting"

# A host key can only be seen to CHANGE across a restart on the SAME port:
# a different port is a different known-hosts entry and would be merely
# unknown. So the server is stopped, given a new identity, and put back.
wait_gone=0
while [ $wait_gone -lt 50 ] && [ -f "$DIR/sshd.pid" ] && kill -0 "$(cat "$DIR/sshd.pid")" 2>/dev/null; do
	wait_gone=$((wait_gone + 1))
	sleep 0.1
done

rm -f "$DIR/hostkey" "$DIR/hostkey.pub"
ssh-keygen -q -t ed25519 -f "$DIR/hostkey" -N ''
"$SSHD" -f "$DIR/sshd_config" -E "$DIR/sshd.log"
wait_for_port

echo "check-ssh: phase 2 -- the same host, a different key"
run_phase rekeyed

echo "check-ssh: the transport authenticates, and refuses a changed host key"
