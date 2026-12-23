#!/bin/sh
# Host test for /etc/init.d/S45wifi: starts wpa_supplicant and udhcpc when enabled, replaces
# the unsafe stock config, keeps a saved network, and stops both when disabled.
set -eu
ROOT="$(CDPATH= cd -- "$(dirname "$0")" && pwd)"
INIT="$ROOT/rootfs-overlay/etc/init.d/S45wifi"
W="${TMPDIR:-/tmp}/zp100-wifi-init-test"
rm -rf "$W"
mkdir -p "$W/run" "$W/net/wlan0" "$W/bin"
fail() { echo "FAIL: $*" >&2; exit 1; }
pass() { echo "PASS: $*"; }

# Fakes: record their arguments and leave a live process behind their pid file.
for b in wpa_supplicant udhcpc; do
	{
		echo '#!/bin/sh'
		echo "echo \"\$*\" >> \"$W/$b.args\""
		echo 'pf=""'
		echo 'while [ $# -gt 0 ]; do case "$1" in -P|-p) pf="$2"; shift ;; esac; shift; done'
		echo 'sleep 300 >/dev/null 2>&1 &'
		echo 'echo $! > "$pf"'
	} > "$W/bin/$b"
	chmod +x "$W/bin/$b"
done
printf '#!/bin/sh\nexit 0\n' > "$W/bin/wpa_cli"
printf '#!/bin/sh\necho "$*" >> "%s/pp-ethernet.args"\n' "$W" > "$W/bin/pp-ethernet"
chmod +x "$W/bin/wpa_cli" "$W/bin/pp-ethernet"

run() {
	PP_ETHERNET_BIN="$W/bin/pp-ethernet" \
	WIFI_SET="$W/wifi.conf" WPA_CONF="$W/wpa.conf" WPA_SUPPLICANT_BIN="$W/bin/wpa_supplicant" \
	WPA_CLI_BIN="$W/bin/wpa_cli" UDHCPC_BIN="$W/bin/udhcpc" WIFI_RUN_DIR="$W/run" \
	WIFI_SYS_NET="$W/net" sh "$INIT" "$1"
}
cleanup() {
	for f in "$W"/run/*.pid; do [ -f "$f" ] && kill "$(cat "$f")" 2>/dev/null; done
	true
}
trap cleanup EXIT

# The stock config's SSID-less open network must not survive
printf 'ctrl_interface=/var/run/wpa_supplicant\nap_scan=1\n\nnetwork={\n  key_mgmt=NONE\n}\n' > "$W/wpa.conf"
echo enabled=1 > "$W/wifi.conf"
out=$(run start)
[ "$out" = "Starting Wi-Fi: OK" ] || fail "start output: $out"
grep -q 'network=' "$W/wpa.conf" && fail "unsafe open network kept"
grep -q '^update_config=1$' "$W/wpa.conf" || fail "config not writable by save_config"
grep -q -- "-i wlan0 -c $W/wpa.conf" "$W/wpa_supplicant.args" || fail "supplicant args: $(cat "$W/wpa_supplicant.args")"
grep -q -- '-i wlan0' "$W/udhcpc.args" || fail "no DHCP client on wlan0"
pass "start runs the supplicant and DHCP, replaces the stock config"

run start >/dev/null
[ "$(wc -l < "$W/wpa_supplicant.args")" -eq 1 ] || fail "second start ran a second supplicant"
[ "$(wc -l < "$W/udhcpc.args")" -eq 1 ] || fail "second start ran a second DHCP client"
pass "start is idempotent"

run stop >/dev/null
[ -e "$W/run/wpa_supplicant.wlan0.pid" ] && fail "supplicant pid left after stop"
[ -e "$W/run/udhcpc.wlan0.pid" ] && fail "DHCP pid left after stop"
grep -qx 'wifi-down' "$W/pp-ethernet.args" 2>/dev/null || fail "stop did not bring Ethernet back"
pass "stop ends both and brings Ethernet back"

printf 'ctrl_interface=/var/run/wpa_supplicant\nupdate_config=1\n\nnetwork={\n  ssid="HomeNet"\n  psk="secret12"\n}\n' > "$W/wpa.conf"
run start >/dev/null
grep -q 'ssid="HomeNet"' "$W/wpa.conf" || fail "saved network was replaced"
run stop >/dev/null
pass "a saved network is kept"

echo enabled=0 > "$W/wifi.conf"
: > "$W/wpa_supplicant.args"
out=$(run start)
[ "$out" = "Starting Wi-Fi: disabled" ] || fail "disabled start output: $out"
[ -s "$W/wpa_supplicant.args" ] && fail "supplicant started while disabled"
pass "disabled starts nothing"

rmdir "$W/net/wlan0"
echo enabled=1 > "$W/wifi.conf"
out=$(run start)
[ "$out" = "Starting Wi-Fi: no wlan0" ] || fail "missing interface output: $out"
pass "no interface is not an error"

echo "ALL_WIFI_INIT_TESTS_PASSED"
