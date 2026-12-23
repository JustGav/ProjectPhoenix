#!/bin/sh
set -eu
ROOT="$(CDPATH= cd -- "$(dirname "$0")" && pwd)"
CGI="$ROOT/rootfs-overlay/www/cgi-bin/priority"
WORKDIR="${TMPDIR:-/tmp}/zp100-priority-cgi-test"
rm -rf "$WORKDIR"
mkdir -p "$WORKDIR"
CONF="$WORKDIR/priority.conf"
fail() { echo "FAIL: $*" >&2; exit 1; }
pass() { echo "PASS: $*"; }

run_cgi() {
	method="$1"
	body="${2:-}"
	origin="${3:-http://zp100.test}"
	len=0
	[ -n "$body" ] && len=$(printf '%s' "$body" | wc -c | tr -d ' ')
	printf '%s' "$body" | REQUEST_METHOD="$method" CONTENT_LENGTH="$len" \
		HTTP_HOST="zp100.test" HTTP_ORIGIN="$origin" \
		PRIORITY_CONF="$CONF" "$CGI"
}

[ -x "$CGI" ] || fail "CGI missing: $CGI"

out=$(run_cgi GET)
printf '%s\n' "$out" | grep -q '"order":\["sendspin","airplay","cast","sonos","linein"\]' || fail "GET default: $out"
pass "GET default order"

out=$(run_cgi POST 'order=airplay,sendspin,cast,sonos,linein')
printf '%s\n' "$out" | grep -q '"ok":true' || fail "POST save: $out"
grep -q '^order=airplay,sendspin,cast,sonos,linein$' "$CONF" || fail "saved order"
pass "POST save order"

out=$(run_cgi POST 'order=cast,cast,sendspin,airplay,sonos')
printf '%s\n' "$out" | grep -q 'invalid_order' || fail "duplicate accepted: $out"
grep -q '^order=airplay,sendspin,cast,sonos,linein$' "$CONF" || fail "invalid POST changed conf"
pass "reject duplicate order"

out=$(run_cgi POST 'order=linein,cast,sendspin')
printf '%s\n' "$out" | grep -q 'invalid_order' || fail "old three-name order accepted: $out"
pass "reject old three-name order"

out=$(run_cgi POST 'order=sendspin,airplay,cast,sonos,linein' 'http://evil.test')
printf '%s\n' "$out" | grep -q 'origin_check_failed' || fail "cross-origin allowed: $out"
pass "reject cross-origin POST"

echo "ALL_PRIORITY_CGI_TESTS_PASSED"
