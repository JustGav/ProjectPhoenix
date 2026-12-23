#!/bin/sh
set -eu
ROOT="$(CDPATH= cd -- "$(dirname "$0")" && pwd)"
CGI="$ROOT/rootfs-overlay/www/cgi-bin/cast"
WORKDIR="${TMPDIR:-/tmp}/zp100-cast-cgi-test"
rm -rf "$WORKDIR"
mkdir -p "$WORKDIR"
CONF="$WORKDIR/cast.conf"
INIT="$WORKDIR/init-cast"
LOG="$WORKDIR/init.log"
BIN="$WORKDIR/zp100-cast"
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
		CAST_CONF="$CONF" CAST_INIT="$INIT" CAST_BIN="$BIN" \
		CAST_PIDFILE="$WORKDIR/cast.pid" CAST_STATUS="$WORKDIR/cast.status" \
		"$CGI"
}

[ -x "$CGI" ] || fail "CGI missing: $CGI"

out=$(run_cgi GET)
printf '%s\n' "$out" | grep -q '"enabled":false' || fail "GET default enabled: $out"
printf '%s\n' "$out" | grep -q '"name":"Project Phoenix"' || fail "GET default name: $out"
printf '%s\n' "$out" | grep -q '"running":false' || fail "GET default running: $out"
printf '%s\n' "$out" | grep -q '"keys":false' || fail "GET keys before keygen: $out"
pass "GET defaults"
printf 'k\n' > "$WORKDIR/cast-key.pem"; printf 'c\n' > "$WORKDIR/cast-cert.pem"
run_cgi GET | grep -q '"keys":true' || fail "GET keys after keygen"
rm -f "$WORKDIR/cast-key.pem" "$WORKDIR/cast-cert.pem"
pass "GET reports whether the keys exist"

: > "$LOG"
out=$(run_cgi POST 'enabled=1&name=Lounge')
printf '%s\n' "$out" | grep -q '"enabled":true' || fail "enable: $out"
grep -q '^enabled=1$' "$CONF" || fail "enabled=1 not saved"
grep -q '^name=Lounge$' "$CONF" || fail "name not saved"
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

echo "ALL_CAST_CGI_TESTS_PASSED"
