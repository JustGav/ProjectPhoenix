#!/bin/sh
# Host test for /www/cgi-bin/sendspin: read defaults, save/apply, reject bad input.
set -eu

ROOT="$(CDPATH= cd -- "$(dirname "$0")" && pwd)"
CGI="$ROOT/rootfs-overlay/www/cgi-bin/sendspin"
WORKDIR="${TMPDIR:-/tmp}/zp100-sendspin-cgi-test"
rm -rf "$WORKDIR"
mkdir -p "$WORKDIR"

CONF="$WORKDIR/sendspin.conf"
INIT="$WORKDIR/init-sendspin"
LOG="$WORKDIR/init.log"
BIN="$WORKDIR/zp100-sendspin"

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
	if [ -n "$body" ]; then
		len=$(printf '%s' "$body" | wc -c | tr -d ' ')
	else
		len=0
	fi
	REQUEST_METHOD="$method" \
	CONTENT_LENGTH="$len" \
	HTTP_HOST="zp100.test" \
	HTTP_ORIGIN="$origin" \
	SENDSPIN_CONF="$CONF" \
	SENDSPIN_INIT="$INIT" \
	SENDSPIN_BIN="$BIN" \
	SENDSPIN_STATE_DIR="$WORKDIR/state" \
		"$CGI" <<EOF
$body
EOF
}

[ -x "$CGI" ] || fail "CGI missing: $CGI"

# GET with no config file returns defaults and running=false
out=$(run_cgi GET)
printf '%s\n' "$out" | grep -q 'Content-Type: application/json' || fail "GET missing JSON content type"
printf '%s\n' "$out" | grep -q '"ok":true' || fail "GET not ok: $out"
printf '%s\n' "$out" | grep -q '"name":"Sonos ZP100"' || fail "GET default name: $out"
printf '%s\n' "$out" | grep -q '"port":8927' || fail "GET default port: $out"
printf '%s\n' "$out" | grep -q '"sink"' && fail "GET still reports a sink: $out"
printf '%s\n' "$out" | grep -q '"unpaired":true' || fail "GET default unpaired: $out"
printf '%s\n' "$out" | grep -q '"enabled":true' || fail "GET default enabled: $out"
printf '%s\n' "$out" | grep -q '"playing":false' || fail "GET default playing: $out"
pass "GET defaults"

# A running player that has written playing=1 reports playing:true
sleep 60 & SLEEPER=$!
echo "$SLEEPER" > "$WORKDIR/player.pid"
echo "playing=1" > "$WORKDIR/player.status"
out=$(SENDSPIN_PIDFILE="$WORKDIR/player.pid" SENDSPIN_STATUS="$WORKDIR/player.status" run_cgi GET)
kill "$SLEEPER" 2>/dev/null || true
printf '%s\n' "$out" | grep -q '"running":true' || fail "running player: $out"
printf '%s\n' "$out" | grep -q '"playing":true' || fail "playing player: $out"
echo "playing=0" > "$WORKDIR/player.status"
out=$(SENDSPIN_PIDFILE="$WORKDIR/player.pid" SENDSPIN_STATUS="$WORKDIR/player.status" run_cgi GET)
printf '%s\n' "$out" | grep -q '"playing":false' || fail "stopped player still playing: $out"
pass "GET reports playing"

# Pairing defaults off and hides the code; turning it on shows the code and restarts
sleep 60 & SLEEPER=$!
echo "$SLEEPER" > "$WORKDIR/player.pid"
printf '%s\n' playing=0 pairing_state=off > "$WORKDIR/player.status"
export SENDSPIN_PIDFILE="$WORKDIR/player.pid" SENDSPIN_STATUS="$WORKDIR/player.status"
out=$(run_cgi GET)
printf '%s\n' "$out" | grep -q '"pairing":false' || fail "GET default pairing: $out"
printf '%s\n' "$out" | grep -q '"pairing_code":""' || fail "code shown while pairing off: $out"
: > "$LOG"
printf '%s\n' playing=0 pairing_state=code pairing_code=123456 > "$WORKDIR/player.status"
out=$(run_cgi POST 'pairing=1')
kill "$SLEEPER" 2>/dev/null || true
unset SENDSPIN_PIDFILE SENDSPIN_STATUS
printf '%s\n' "$out" | grep -q '"pairing":true' || fail "POST pairing on: $out"
printf '%s\n' "$out" | grep -q '"pairing_code":"123456"' || fail "code hidden while pairing on: $out"
grep -q '^pairing=1$' "$CONF" || fail "pairing not saved"
grep -q '^unpaired=1$' "$CONF" || fail "pairing toggle changed unpaired"
grep -q restart "$LOG" || fail "pairing toggle did not restart the player"
out=$(run_cgi POST 'unpaired=0')
grep -q '^unpaired=0$' "$CONF" || fail "unpaired toggle not saved"
grep -q '^pairing=1$' "$CONF" || fail "unpaired toggle changed pairing"
out=$(run_cgi POST 'pairing=2')
printf '%s\n' "$out" | grep -q 'invalid_pairing' || fail "bad pairing value accepted: $out"
run_cgi POST 'pairing=0&unpaired=1' >/dev/null
rm -f "$CONF"
pass "pairing and unpaired toggles"

# Low delay defaults off, is saved with a restart and leaves the other settings alone
out=$(run_cgi GET)
printf '%s\n' "$out" | grep -q '"lowdelay":false' || fail "GET default lowdelay: $out"
run_cgi POST 'pairing=1' >/dev/null
: > "$LOG"
out=$(run_cgi POST 'lowdelay=1')
printf '%s\n' "$out" | grep -q '"lowdelay":true' || fail "POST lowdelay on: $out"
grep -q '^lowdelay=1$' "$CONF" || fail "lowdelay not saved"
grep -q '^pairing=1$' "$CONF" || fail "lowdelay toggle changed pairing"
grep -q restart "$LOG" || fail "lowdelay toggle did not restart the player"
run_cgi POST 'unpaired=0' >/dev/null
grep -q '^lowdelay=1$' "$CONF" || fail "unpaired toggle changed lowdelay"
out=$(run_cgi POST 'lowdelay=2')
printf '%s\n' "$out" | grep -q 'invalid_lowdelay' || fail "bad lowdelay value accepted: $out"
rm -f "$CONF"
pass "low delay toggle"

# POST saves config and restarts the player
body='name=Living+Room&port=8928&url=ws%3A%2F%2F10.0.2.2%3A8927%2Fsendspin&sink=%2Ftmp%2Fplayer.pcm&unpaired=1'
out=$(printf '%s' "$body" | REQUEST_METHOD=POST CONTENT_LENGTH=$(printf '%s' "$body" | wc -c | tr -d ' ') \
	HTTP_HOST=zp100.test HTTP_ORIGIN=http://zp100.test \
	SENDSPIN_CONF="$CONF" SENDSPIN_INIT="$INIT" SENDSPIN_BIN="$BIN" \
	"$CGI")
printf '%s\n' "$out" | grep -q '"ok":true' || fail "POST save not ok: $out"
grep -q '^name=Living Room$' "$CONF" || fail "saved name: $(cat "$CONF")"
grep -q '^port=8928$' "$CONF" || fail "saved port"
grep -q '^url=ws://10.0.2.2:8927/sendspin$' "$CONF" || fail "saved url"
grep -q '^sink=' "$CONF" && fail "sink must not be saved: $(cat "$CONF")"
grep -q '^unpaired=1$' "$CONF" || fail "saved unpaired"
grep -q '^enabled=1$' "$CONF" || fail "saved enabled default"
grep -q '^restart$' "$LOG" || fail "player was not restarted"
pass "POST save and restart"

# The dashboard card posts no name: port/url/unpaired still apply, name kept
body='port=8930&url=ws%3A%2F%2F10.0.2.2%3A8927%2Fsendspin&unpaired=1&enabled=1'
out=$(printf '%s' "$body" | REQUEST_METHOD=POST CONTENT_LENGTH=$(printf '%s' "$body" | wc -c | tr -d ' ') \
	HTTP_HOST=zp100.test HTTP_ORIGIN=http://zp100.test \
	SENDSPIN_CONF="$CONF" SENDSPIN_INIT="$INIT" SENDSPIN_BIN="$BIN" \
	"$CGI")
printf '%s\n' "$out" | grep -q '"ok":true' || fail "POST without name not ok: $out"
grep -q '^name=Living Room$' "$CONF" || fail "name lost: $(cat "$CONF")"
grep -q '^port=8930$' "$CONF" || fail "port not applied without name"
grep -q '^url=ws://10.0.2.2:8927/sendspin$' "$CONF" || fail "url lost without name"
grep -q '^unpaired=1$' "$CONF" || fail "unpaired lost without name"
pass "POST without name applies the other fields"

# GET after save returns the stored values
out=$(run_cgi GET)
printf '%s\n' "$out" | grep -q '"name":"Living Room"' || fail "GET saved name: $out"
printf '%s\n' "$out" | grep -q '"port":8930' || fail "GET saved port: $out"
printf '%s\n' "$out" | grep -q '"unpaired":true' || fail "GET saved unpaired: $out"
pass "GET saved values"

# POST enabled=0 stops the player and keeps the other settings
: > "$LOG"
body='enabled=0'
out=$(printf '%s' "$body" | REQUEST_METHOD=POST CONTENT_LENGTH=$(printf '%s' "$body" | wc -c | tr -d ' ') \
	HTTP_HOST=zp100.test HTTP_ORIGIN=http://zp100.test \
	SENDSPIN_CONF="$CONF" SENDSPIN_INIT="$INIT" SENDSPIN_BIN="$BIN" \
	"$CGI")
printf '%s\n' "$out" | grep -q '"enabled":false' || fail "disable not reported: $out"
grep -q '^enabled=0$' "$CONF" || fail "enabled=0 not saved"
grep -q '^name=Living Room$' "$CONF" || fail "disable changed name"
grep -q '^stop$' "$LOG" || fail "player was not stopped"
pass "POST disable stops player"

# POST enabled=1 starts the player again
: > "$LOG"
body='enabled=1'
out=$(printf '%s' "$body" | REQUEST_METHOD=POST CONTENT_LENGTH=$(printf '%s' "$body" | wc -c | tr -d ' ') \
	HTTP_HOST=zp100.test HTTP_ORIGIN=http://zp100.test \
	SENDSPIN_CONF="$CONF" SENDSPIN_INIT="$INIT" SENDSPIN_BIN="$BIN" \
	"$CGI")
printf '%s\n' "$out" | grep -q '"enabled":true' || fail "enable not reported: $out"
grep -q '^enabled=1$' "$CONF" || fail "enabled=1 not saved"
grep -q '^restart$' "$LOG" || fail "player was not restarted after enable"
pass "POST enable restarts player"

# Invalid port is rejected and does not rewrite config
body='name=Bad&port=99999&url=&sink=null&unpaired=0'
out=$(printf '%s' "$body" | REQUEST_METHOD=POST CONTENT_LENGTH=$(printf '%s' "$body" | wc -c | tr -d ' ') \
	HTTP_HOST=zp100.test HTTP_ORIGIN=http://zp100.test \
	SENDSPIN_CONF="$CONF" SENDSPIN_INIT="$INIT" SENDSPIN_BIN="$BIN" \
	"$CGI")
printf '%s\n' "$out" | grep -q '"ok":false' || fail "invalid port accepted: $out"
grep -q '^port=8930$' "$CONF" || fail "invalid POST changed config"
pass "reject invalid port"

# Cross-origin POST is refused
body='name=Nope&port=8927&url=&sink=null&unpaired=0'
out=$(printf '%s' "$body" | REQUEST_METHOD=POST CONTENT_LENGTH=$(printf '%s' "$body" | wc -c | tr -d ' ') \
	HTTP_HOST=zp100.test HTTP_ORIGIN=http://evil.test \
	SENDSPIN_CONF="$CONF" SENDSPIN_INIT="$INIT" SENDSPIN_BIN="$BIN" \
	"$CGI")
printf '%s\n' "$out" | grep -q 'origin_check_failed' || fail "cross-origin POST allowed: $out"
grep -q '^name=Living Room$' "$CONF" || fail "cross-origin POST changed config"
pass "reject cross-origin POST"

echo "ALL_SENDSPIN_CGI_TESTS_PASSED"
