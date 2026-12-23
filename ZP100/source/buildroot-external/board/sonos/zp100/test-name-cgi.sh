#!/bin/sh
# Host test for /www/cgi-bin/name: one speaker name for every player.
set -eu

ROOT="$(CDPATH= cd -- "$(dirname "$0")" && pwd)"
CGI="$ROOT/rootfs-overlay/www/cgi-bin/name"
WORKDIR="${TMPDIR:-/tmp}/zp100-name-cgi-test"
rm -rf "$WORKDIR"
mkdir -p "$WORKDIR"
CAST="$WORKDIR/cast.conf"
SS="$WORKDIR/sendspin.conf"
INIT="$WORKDIR/init-sendspin"
LOG="$WORKDIR/init.log"

cat > "$INIT" <<EOF
#!/bin/sh
echo "\$1" >> "$LOG"
EOF
chmod +x "$INIT"

fail() { echo "FAIL: $*" >&2; exit 1; }
pass() { echo "PASS: $*"; }

run() {
	method=$1 body=${2:-} origin=${3:-http://zp100.test}
	printf '%s' "$body" | REQUEST_METHOD="$method" CONTENT_LENGTH=$(printf '%s' "$body" | wc -c | tr -d ' ') \
		HTTP_HOST=zp100.test HTTP_ORIGIN="$origin" \
		CAST_CONF="$CAST" SENDSPIN_CONF="$SS" SENDSPIN_INIT="$INIT" \
		PP_SPEAKER_NAME_BIN="$ROOT/rootfs-overlay/usr/sbin/pp-speaker-name" "$CGI"
}

[ -x "$CGI" ] || fail "CGI missing or not executable: $CGI"

printf '%s\n' 'name=Sonos ZP100' 'port=8927' 'url=' 'sink=null' 'enabled=1' > "$SS"
out=$(run GET)
printf '%s\n' "$out" | grep -Eq '"name":"PP[0-9]{6}"' || fail "default name: $out"
pp=$(printf '%s\n' "$out" | sed -n 's/.*"name":"\(PP[0-9]*\)".*/\1/p')
grep -qx "name=$pp" "$CAST" || fail "default not saved in cast.conf"
grep -qx "name=$pp" "$SS" || fail "SendSpin not given the default: $(cat "$SS")"
grep -qx 'enabled=0' "$CAST" || fail "new cast.conf must default disabled"
out=$(run GET)
printf '%s\n' "$out" | grep -q "\"name\":\"$pp\"" || fail "default changed between reads: $out"
pass "GET makes one PP###### default for every player"

printf '%s\n' '# cast' 'enabled=1' 'name=Kitchen' > "$CAST"
out=$(run POST 'name=Living+Room+%26+Den')
printf '%s\n' "$out" | grep -q '"ok":true' || fail "POST not ok: $out"
printf '%s\n' "$out" | grep -q '"name":"Living Room & Den"' || fail "POST name echo: $out"
printf '%s\n' "$out" | grep -q '"restarted":true' || fail "SendSpin not reported restarted: $out"
grep -qx 'name=Living Room & Den' "$CAST" || fail "cast.conf name: $(cat "$CAST")"
grep -qx 'enabled=1' "$CAST" || fail "cast.conf lost enabled: $(cat "$CAST")"
grep -qx 'name=Living Room & Den' "$SS" || fail "sendspin.conf name: $(cat "$SS")"
grep -qx 'port=8927' "$SS" || fail "sendspin.conf lost port"
[ "$(grep -c '^name=' "$SS")" = 1 ] || fail "duplicate name lines"
grep -qx restart "$LOG" || fail "SendSpin was not restarted"
[ -e "$WORKDIR/name.set" ] || fail "saved name not marked as set"
pass "POST renames every player and restarts SendSpin"

out=$(run POST 'name=Project+Phoenix')
out=$(run GET)
printf '%s\n' "$out" | grep -q '"name":"Project Phoenix"' || fail "a chosen default-looking name was replaced: $out"
pass "a saved name is kept even if it matches an old default"

: > "$LOG"
sed -i 's/^enabled=1$/enabled=0/' "$SS"
out=$(run POST 'name=Study')
printf '%s\n' "$out" | grep -q '"restarted":false' || fail "disabled SendSpin restarted: $out"
[ ! -s "$LOG" ] || fail "init called for disabled SendSpin"
pass "disabled SendSpin is renamed but not restarted"

rm -f "$CAST"
out=$(run POST 'name=Fresh')
grep -qx 'enabled=0' "$CAST" || fail "new cast.conf must default disabled: $(cat "$CAST")"
grep -qx 'name=Fresh' "$CAST" || fail "new cast.conf name"
pass "creates cast.conf disabled when missing"

for bad in 'name=' 'name=a%22b' 'name=a%5Cb' 'name=two%0Alines' \
	"name=$(printf 'x%.0s' $(seq 1 65))"; do
	out=$(run POST "$bad")
	printf '%s\n' "$out" | grep -q 'invalid_name' || fail "accepted $bad: $out"
done
grep -qx 'name=Fresh' "$CAST" || fail "bad POST changed the name"
pass "rejects empty, quotes, backslash, newline and >64 chars"

out=$(run POST 'name=Evil' http://evil.test)
printf '%s\n' "$out" | grep -q 'origin_check_failed' || fail "cross-origin accepted: $out"
pass "rejects cross-origin POST"

echo "ALL_NAME_CGI_TESTS_PASSED"
