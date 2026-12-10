#!/bin/sh
# BeerSSH logging in to a real OpenSSH whose PAM asks for a password and then
# a one-time code (project.md sec 11): the wrong code first, then the right
# one, to a shell; and the same server as a jump host to itself. The suite's login_test says the same against a scripted
# server; this is the server people have.
#
# What stops it: sshd inside the container exits after 300 s whatever happens,
# the client has a deadline on every wait and a timeout around it, and the
# trap removes the container by name. A killed script leaves
# `docker ps -a --filter name=bssh-login-check`.
set -eu

: "${BSSH_TEST_BIN:?check-login: run make check-login}"
name=bssh-login-check-$$
port=$((20000 + $$ % 20000))
home=$(mktemp -d)

finish() {
	docker rm -f "$name" >/dev/null 2>&1 || true
	rm -rf "${home:?}"
}
trap finish EXIT INT TERM

# libpam-google-authenticator reads its secret and its scratch codes from the
# account's home; a scratch code works once and needs no clock.
# The host's network, since a bridge here may have no way out to fetch the
# packages; the server listens on loopback and nowhere else.
docker run -d --name "$name" --network host -e PORT="$port" debian:trixie-slim sh -c '
	set -e
	export DEBIAN_FRONTEND=noninteractive
	apt-get update -qq >/dev/null
	apt-get install -qq -y --no-install-recommends openssh-server libpam-google-authenticator >/dev/null
	useradd -m -s /bin/sh alice
	echo "alice:sesame" | chpasswd
	printf "%s\n" JBSWY3DPEHPK3PXP "\" DISALLOW_REUSE" "\" TOTP_AUTH" 12345678 23456789 34567890 45678901 > /home/alice/.google_authenticator
	chown alice /home/alice/.google_authenticator
	chmod 400 /home/alice/.google_authenticator
	sed -i "/^@include common-auth/a auth required pam_google_authenticator.so" /etc/pam.d/sshd
	printf "%s\n" "KbdInteractiveAuthentication yes" "PasswordAuthentication no" "UsePAM yes" \
	       "ListenAddress 127.0.0.1" "Port $PORT" "Banner /etc/issue.net" \
	       > /etc/ssh/sshd_config.d/login.conf
	mkdir -p /run/sshd
	touch /tmp/ready
	exec timeout 300 /usr/sbin/sshd -D -e' >/dev/null

# Fifteen minutes, by the clock: the packages are fetched and installed
# first, and on a loaded machine that alone has passed three.
deadline=$(($(date +%s) + 900))
while ! docker exec "$name" test -e /tmp/ready 2>/dev/null; do
	if [ "$(date +%s)" -gt "$deadline" ] ||
	   [ "$(docker inspect -f '{{.State.Running}}' "$name")" != true ]; then
		echo "check-login: the server never came up" >&2
		docker logs "$name" >&2 || true
		exit 1
	fi
	sleep 2
done

# No agent: a key of whoever runs this is not what is being asked about.
status=0
env -u SSH_AUTH_SOCK HOME="$home" XDG_DATA_HOME="$home/data" XDG_CONFIG_HOME="$home/config" \
    BSSH_TEST_LOGIN_PORT="$port" BSSH_TEST_LOGIN_PASSWORD=sesame \
    BSSH_TEST_LOGIN_CODES=12345678,23456789,34567890,45678901 QT_QPA_PLATFORM=offscreen \
    QTEST_DISABLE_STACK_DUMP=1 timeout 180 "$BSSH_TEST_BIN" --live-ssh \
    a_real_sshd_takes_a_password_and_a_code a_real_jump_host_takes_a_password_and_a_code > "$home/log" 2>&1 || status=$?
cat "$home/log"

# Passed by name: a run that skipped it exits 0 too.
if [ "$status" = 0 ] && [ "$(grep -c '^PASS.*a_real_[a-z_]*_takes_a_password_and_a_code' "$home/log")" = 2 ]; then
	echo "check-login: passed"
	exit 0
fi
docker logs "$name" 2>&1 | tail -20 >&2 || true
echo "check-login: FAILED" >&2
exit 1
