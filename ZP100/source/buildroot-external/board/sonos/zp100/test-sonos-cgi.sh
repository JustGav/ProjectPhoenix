#!/bin/sh
set -eu
ROOT="$(CDPATH= cd -- "$(dirname "$0")" && pwd)"
CGI="$ROOT/rootfs-overlay/www/cgi-bin/sonos"
WORKDIR="${TMPDIR:-/tmp}/zp100-sonos-cgi-test"
rm -rf "$WORKDIR"
mkdir -p "$WORKDIR"
CONF="$WORKDIR/sonos.conf"
CAST="$WORKDIR/cast.conf"
INIT="$WORKDIR/init-sonos"
LOG="$WORKDIR/init.log"
BIN="$WORKDIR/zp100-sonos"
printf 'enabled=0\nname=Project Phoenix\n' > "$CAST"
cat > "$BIN" <<'EOF'
#!/bin/sh
exit 0
EOF
chmod +x "$BIN"
cat > "$INIT" <<EOF
#!/bin/sh
echo "\$1" >> "$LOG"
exit 0
EOF
chmod +x "$INIT"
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
		SONOS_CONF="$CONF" CAST_CONF="$CAST" SONOS_INIT="$INIT" \
		SONOS_BIN="$BIN" SONOS_PIDFILE="$WORKDIR/sonos.pid" \
		SONOS_STATUS="$WORKDIR/sonos.status" \
		"$CGI"
}

[ -x "$CGI" ] || fail "CGI missing: $CGI"

out=$(run_cgi GET)
printf '%s\n' "$out" | grep -q '"enabled":false' || fail "GET default enabled: $out"
printf '%s\n' "$out" | grep -q '"name":"Project Phoenix"' || fail "GET default name: $out"
printf '%s\n' "$out" | grep -q '"running":false' || fail "GET default running: $out"
pass "GET defaults"

: > "$LOG"
out=$(run_cgi POST 'enabled=1&name=Lounge')
printf '%s\n' "$out" | grep -q '"enabled":true' || fail "enable: $out"
grep -q '^enabled=1$' "$CONF" || fail "enabled=1 not saved"
grep -q '^name=Lounge$' "$CAST" || fail "shared name not saved"
grep -q '^start$' "$LOG" || fail "daemon not started"
pass "POST enable"

: > "$LOG"
out=$(run_cgi POST 'enabled=0')
printf '%s\n' "$out" | grep -q '"enabled":false' || fail "disable: $out"
grep -q '^stop$' "$LOG" || fail "daemon not stopped"
pass "POST disable"

out=$(run_cgi POST 'enabled=1&name=bad"name')
printf '%s\n' "$out" | grep -q 'invalid_name' || fail "bad name accepted: $out"
pass "reject invalid name"

out=$(run_cgi POST 'enabled=1&name=Nope' 'http://evil.test')
printf '%s\n' "$out" | grep -q 'origin_check_failed' || fail "cross-origin allowed: $out"
pass "reject cross-origin POST"


printf 'running=0\nplaying=0\nerror=\n' > "$WORKDIR/sonos.status"
sleep 30 & echo $! > "$WORKDIR/sonos.pid"
out=$(run_cgi GET)
printf '%s\n' "$out" | grep -q '"running":true,"ready":false' || fail "starting state: $out"
printf 'running=1\nplaying=1\nerror=\n' > "$WORKDIR/sonos.status"
out=$(run_cgi GET)
printf '%s\n' "$out" | grep -q '"running":true,"ready":true,"playing":true' || fail "ready state: $out"
kill "$(cat "$WORKDIR/sonos.pid")" 2>/dev/null || true
pass "ready only after the daemon reports running=1"

echo "ALL_SONOS_CGI_TESTS_PASSED"
