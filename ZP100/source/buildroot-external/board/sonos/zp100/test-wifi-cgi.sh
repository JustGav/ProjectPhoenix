#!/bin/sh
# Host test for /www/cgi-bin/wifi enable, disable, and disabled scan/connect.
set -eu

ROOT="$(CDPATH= cd -- "$(dirname "$0")" && pwd)"
CGI="$ROOT/rootfs-overlay/www/cgi-bin/wifi"
WORKDIR="${TMPDIR:-/tmp}/zp100-wifi-cgi-test"
rm -rf "$WORKDIR"
mkdir -p "$WORKDIR"

SET="$WORKDIR/wifi.conf"
INIT="$WORKDIR/init-wifi"
LOG="$WORKDIR/init.log"
WPA="$WORKDIR/wpa_cli"

# Fake wpa_cli: the supplicant "runs" while $WORKDIR/wpa.up exists; scan answers $WORKDIR/scan.reply.
cat > "$WPA" <<EOF
#!/bin/sh
case "\$3" in
	status) printf 'wpa_state=DISCONNECTED\\n' ;;
	scan_results) printf 'bssid / frequency / signal level / flags / ssid\\naa:bb:cc:dd:ee:ff\\t2437\\t-52\\t[WPA2-PSK-CCMP][ESS]\\tHomeNet\\n' ;;
	ping) [ -f "$WORKDIR/wpa.up" ] && echo PONG || exit 1 ;;
	scan) [ -f "$WORKDIR/wpa.up" ] || exit 1; cat "$WORKDIR/scan.reply" 2>/dev/null || echo OK ;;
	*) exit 0 ;;
esac
EOF
chmod +x "$WPA"

cat > "$INIT" <<EOF
#!/bin/sh
echo "\$1" >> "$LOG"
[ "\$1" = start ] && touch "$WORKDIR/wpa.up"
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
	if [ -n "$body" ]; then
		printf '%s' "$body" | REQUEST_METHOD="$method" CONTENT_LENGTH="$len" \
			HTTP_HOST="zp100.test" HTTP_ORIGIN="$origin" \
			WPA_CLI_BIN="$WPA" WIFI_SET="$SET" WIFI_INIT="$INIT" \
			"$CGI"
	else
		REQUEST_METHOD="$method" CONTENT_LENGTH=0 \
			HTTP_HOST="zp100.test" HTTP_ORIGIN="$origin" \
			WPA_CLI_BIN="$WPA" WIFI_SET="$SET" WIFI_INIT="$INIT" \
			"$CGI"
	fi
}

[ -x "$CGI" ] || fail "CGI missing: $CGI"

out=$(run_cgi GET)
printf '%s\n' "$out" | grep -q '"enabled":true' || fail "GET default enabled: $out"
printf '%s\n' "$out" | grep -q '"state":"DISCONNECTED"' || fail "GET default state: $out"
pass "GET defaults enabled"

: > "$LOG"
out=$(run_cgi POST 'action=disable')
printf '%s\n' "$out" | grep -q '"enabled":false' || fail "disable not reported: $out"
grep -q '^enabled=0$' "$SET" || fail "enabled=0 not saved"
grep -q '^stop$' "$LOG" || fail "wifi was not stopped"
pass "POST disable"

out=$(run_cgi GET)
printf '%s\n' "$out" | grep -q '"enabled":false' || fail "GET disabled: $out"
printf '%s\n' "$out" | grep -q '"state":"DISABLED"' || fail "GET disabled state: $out"
pass "GET disabled"

out=$(run_cgi POST 'action=scan')
printf '%s\n' "$out" | grep -q 'wifi_disabled' || fail "scan allowed while disabled: $out"
pass "reject scan while disabled"

: > "$LOG"
out=$(run_cgi POST 'action=enable')
printf '%s\n' "$out" | grep -q '"enabled":true' || fail "enable not reported: $out"
grep -q '^enabled=1$' "$SET" || fail "enabled=1 not saved"
grep -q '^start$' "$LOG" || fail "wifi was not started"
pass "POST enable"

out=$(run_cgi GET)
printf '%s\n' "$out" | grep -q '"ssid":"HomeNet"' || fail "scan results not listed: $out"
printf '%s\n' "$out" | grep -q '"rssi":-52' || fail "scan rssi: $out"
pass "GET lists scan results"

: > "$LOG"
rm -f "$WORKDIR/wpa.up"
out=$(run_cgi POST 'action=scan')
printf '%s\n' "$out" | grep -q '"result":"OK"' || fail "scan with supplicant down: $out"
grep -q '^start$' "$LOG" || fail "scan did not start the supplicant"
pass "scan starts a stopped supplicant"

: > "$LOG"
out=$(run_cgi POST 'action=scan')
printf '%s\n' "$out" | grep -q '"result":"OK"' || fail "scan: $out"
[ -s "$LOG" ] && fail "scan restarted a running supplicant"
pass "scan with the supplicant running"

echo FAIL-BUSY > "$WORKDIR/scan.reply"
out=$(run_cgi POST 'action=scan')
printf '%s\n' "$out" | grep -q 'scan_failed' || fail "failed scan reported ok: $out"
rm -f "$WORKDIR/scan.reply"
pass "scan failure is reported"

echo "ALL_WIFI_CGI_TESTS_PASSED"
