#!/bin/sh
# Host test for /usr/sbin/pp-ethernet and its udhcpc hook (Wi-Fi first): a Wi-Fi lease takes
# eth0 down (DHCP client stopped, address flushed, DNS lines dropped); losing the lease brings
# it back with ifup; other interfaces and events are ignored.
set -eu
ROOT="$(CDPATH= cd -- "$(dirname "$0")" && pwd)"
OVER="$ROOT/rootfs-overlay"
TOOL="$OVER/usr/sbin/pp-ethernet"
HOOK="$OVER/usr/share/udhcpc/default.script.d/50-pp-wifi-first"
W="${TMPDIR:-/tmp}/zp100-pp-ethernet-test"
rm -rf "$W"
mkdir -p "$W/run" "$W/net/eth0" "$W/bin"
fail() { echo "FAIL: $*" >&2; exit 1; }
pass() { echo "PASS: $*"; }

[ -x "$TOOL" ] || fail "pp-ethernet is not executable"
[ -x "$HOOK" ] || fail "udhcpc hook is not executable (default.script skips it)"

# Fake ip: record calls; "link set eth0 down" clears IFF_UP in the flags file.
cat > "$W/bin/ip" <<EOF
#!/bin/sh
echo "\$*" >> "$W/ip.args"
[ "\$*" = "link set eth0 down" ] && echo 0x1002 > "$W/net/eth0/flags"
exit 0
EOF
cat > "$W/bin/ifup" <<EOF
#!/bin/sh
echo "\$*" >> "$W/ifup.args"
EOF
printf '#!/bin/sh\nexit 0\n' > "$W/bin/logger"
chmod +x "$W/bin/ip" "$W/bin/ifup" "$W/bin/logger"

env_run() {
	PP_NET_RUN_DIR="$W/run" PP_SYS_NET="$W/net" PP_RESOLV_CONF="$W/resolv.conf" \
	PP_IP_BIN="$W/bin/ip" PP_IFUP_BIN="$W/bin/ifup" PP_LOGGER_BIN="$W/bin/logger" \
	PP_ETHERNET_BIN="$TOOL" "$@"
}
cleanup() { [ -s "$W/run/udhcpc.eth0.pid" ] && kill "$(cat "$W/run/udhcpc.eth0.pid")" 2>/dev/null; true; }
trap cleanup EXIT

reset_eth_up() {
	echo 0x1003 > "$W/net/eth0/flags"
	sleep 300 >/dev/null 2>&1 &
	echo $! > "$W/run/udhcpc.eth0.pid"
	printf 'nameserver 192.168.200.1 # eth0\nnameserver 192.168.200.1 # wlan0\n' > "$W/resolv.conf"
	: > "$W/ip.args"; : > "$W/ifup.args"
}

# A Wi-Fi lease takes Ethernet down
reset_eth_up
dpid=$(cat "$W/run/udhcpc.eth0.pid")
env_run env interface=wlan0 "$HOOK" bound
sleep 0.2
kill -0 "$dpid" 2>/dev/null && fail "eth0 DHCP client still running"
[ -e "$W/run/udhcpc.eth0.pid" ] && fail "eth0 DHCP pid file left"
grep -q '^addr flush dev eth0$' "$W/ip.args" || fail "eth0 address not flushed: $(cat "$W/ip.args")"
grep -q '^link set eth0 down$' "$W/ip.args" || fail "eth0 not taken down"
grep -q '# eth0' "$W/resolv.conf" && fail "eth0 DNS line kept"
grep -q '# wlan0' "$W/resolv.conf" || fail "wlan0 DNS line lost"
[ "$(env_run "$TOOL" status)" = "eth0 down" ] || fail "status after wifi-up"
pass "a Wi-Fi lease takes eth0 down"

# udhcpc's deconfig sets the link up as it exits: wifi-up must wait for it first
reset_eth_up
kill "$(cat "$W/run/udhcpc.eth0.pid")" 2>/dev/null || true
cat > "$W/bin/slow-dhcp" <<EOF
#!/bin/sh
trap 'sleep 0.5; echo 0x1003 > "$W/net/eth0/flags"; exit 0' TERM
while :; do sleep 0.1; done
EOF
chmod +x "$W/bin/slow-dhcp"
"$W/bin/slow-dhcp" &
echo $! > "$W/run/udhcpc.eth0.pid"
sleep 0.2
env_run "$TOOL" wifi-up
sleep 0.8
[ "$(env_run "$TOOL" status)" = "eth0 down" ] || fail "the DHCP client's exit set eth0 up again"
pass "wifi-up waits for eth0's DHCP client to exit"

# A renewal with eth0 already down does nothing
: > "$W/ip.args"
env_run env interface=wlan0 "$HOOK" renew
[ -s "$W/ip.args" ] && fail "renew touched eth0 again: $(cat "$W/ip.args")"
pass "renew is a no-op while eth0 is down"

# Losing the Wi-Fi lease brings Ethernet back
env_run env interface=wlan0 "$HOOK" leasefail
sleep 0.2
grep -q -- '-f eth0' "$W/ifup.args" || fail "eth0 not brought back: $(cat "$W/ifup.args" 2>/dev/null)"
pass "a Wi-Fi lease failure brings eth0 back"

# leasefail while eth0 is up does nothing (udhcpc repeats it while Wi-Fi is out of range)
reset_eth_up
env_run env interface=wlan0 "$HOOK" leasefail
sleep 0.2
[ -s "$W/ifup.args" ] && fail "ifup run while eth0 was up"
pass "leasefail is a no-op while eth0 is up"

# Events on eth0 itself, and other events, are ignored
env_run env interface=eth0 "$HOOK" bound
env_run env interface=wlan0 "$HOOK" deconfig
[ -s "$W/ip.args" ] && fail "hook acted on eth0's own lease or on deconfig"
[ "$(env_run "$TOOL" status)" = "eth0 up" ] || fail "status after ignored events"
pass "eth0 events and deconfig are ignored"

# No eth0 at all (QEMU without the NIC, or a renamed interface) is not an error
rm -rf "$W/net/eth0"
env_run "$TOOL" wifi-up || fail "wifi-up without eth0"
env_run "$TOOL" wifi-down || fail "wifi-down without eth0"
pass "no eth0 is not an error"

env_run "$TOOL" bogus 2>/dev/null && fail "unknown command accepted"
pass "unknown commands are refused"

echo "ALL_PP_ETHERNET_TESTS_PASSED"
