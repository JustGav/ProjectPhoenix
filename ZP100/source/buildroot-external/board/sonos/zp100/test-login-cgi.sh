#!/bin/sh
# Host test for /www/cgi-bin/login and /www/cgi-bin/passwd.
set -eu

ROOT="$(CDPATH= cd -- "$(dirname "$0")" && pwd)"
LOGIN="$ROOT/rootfs-overlay/www/cgi-bin/login"
PASSWD="$ROOT/rootfs-overlay/www/cgi-bin/passwd"
WORKDIR="${TMPDIR:-/tmp}/zp100-login-cgi-test"
rm -rf "$WORKDIR"
mkdir -p "$WORKDIR"
PASSFILE="$WORKDIR/admin.pass"

fail() { echo "FAIL: $*" >&2; exit 1; }

run_cgi() {
	script="$1"
	body="$2"
	REQUEST_METHOD=POST \
	CONTENT_LENGTH=${#body} \
	CONTENT_TYPE=application/x-www-form-urlencoded \
	HTTP_HOST=zp100.test \
	HTTP_ORIGIN=http://zp100.test \
	ADMIN_PASS_FILE="$PASSFILE" \
	"$script" <<EOF
$body
EOF
}

json_ok() {
	printf '%s' "$1" | grep -q '"ok":true'
}

# Default login
out=$(printf 'username=admin&password=phoenix' | run_cgi "$LOGIN" 'username=admin&password=phoenix')
json_ok "$out" || fail "default login rejected: $out"

out=$(printf 'username=admin&password=wrong' | run_cgi "$LOGIN" 'username=admin&password=wrong')
printf '%s' "$out" | grep -q 'invalid_login' || fail "bad password accepted: $out"

# Change password
out=$(run_cgi "$PASSWD" 'current=phoenix&new=secret1&confirm=secret1')
json_ok "$out" || fail "password change failed: $out"
[ -r "$PASSFILE" ] || fail "password file missing"

out=$(run_cgi "$LOGIN" 'username=admin&password=phoenix')
printf '%s' "$out" | grep -q 'invalid_login' || fail "old password still worked: $out"

out=$(run_cgi "$LOGIN" 'username=admin&password=secret1')
json_ok "$out" || fail "new password rejected: $out"

out=$(run_cgi "$PASSWD" 'current=wrong&new=secret2&confirm=secret2')
printf '%s' "$out" | grep -q 'invalid_current_password' || fail "wrong current password accepted: $out"

out=$(run_cgi "$PASSWD" 'current=secret1&new=secret2&confirm=nope')
printf '%s' "$out" | grep -q 'password_mismatch' || fail "mismatch accepted: $out"

echo "ALL_ZP100_LOGIN_CGI_TESTS_PASSED"
