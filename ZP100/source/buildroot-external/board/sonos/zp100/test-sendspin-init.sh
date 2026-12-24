#!/bin/sh
# Host test for S70sendspin's mDNS advert: it waits for the port, repeats with a
# new id while no server is connected, starts again when a server goes away or the
# address changes (DHCP hook), and stops with the player.
set -eu

ROOT="$(CDPATH= cd -- "$(dirname "$0")" && pwd)"
INIT="$ROOT/rootfs-overlay/etc/init.d/S70sendspin"
W=$(mktemp -d)
fail() { echo "FAIL: $*" >&2; exit 1; }
pass() { echo "PASS: $*"; }

mkdir "$W/bin" "$W/mdns"
printf '#!/bin/sh\necho "$*" > "%s/args"\nexec sleep 60\n' "$W" > "$W/bin/player"
printf '#!/bin/sh\necho "$*" >> "%s/hup"\n' "$W" > "$W/bin/killall"
# Some BusyBox builds have no start-stop-daemon; the script only uses -K -p FILE.
command -v start-stop-daemon >/dev/null 2>&1 || {
	printf '#!/bin/sh\nkill "$(cat "$3")"\n' > "$W/bin/start-stop-daemon"
	chmod +x "$W/bin/start-stop-daemon"
}
# The real script uses a fixed PIDFILE; run a copy with it moved.
sed "s|^PIDFILE=.*|PIDFILE=$W/player.pid|; s|mkdir -p /var/run /var/log|:|" "$INIT" > "$W/init"
chmod +x "$W/bin/player" "$W/bin/killall" "$W/init"
printf 'name=Test\nport=8927\nenabled=1\n' > "$W/conf"

export PATH="$W/bin:$PATH" SENDSPIN_BIN="$W/bin/player" SENDSPIN_CONF="$W/conf" \
	SENDSPIN_MDNS_DIR="$W/mdns" SENDSPIN_ANNOUNCE_PID="$W/ann.pid" SENDSPIN_NET_TCP="$W/tcp" \
	SENDSPIN_REPEATS="1 1" SENDSPIN_TICK=1 PP_SPEAKER_NAME_BIN=/bin/false
trap '"$W/init" stop >/dev/null 2>&1; rm -rf "$W"' EXIT
AD="$W/mdns/sendspin.service"
HDR='  sl  local_address rem_address   st'
LISTEN='   0: 00000000:22DF 00000000:0000 0A 0'
CONN='   1: AEC8A8C0:22DF EAC8A8C0:A410 01 0'
OTHER='   2: AEC8A8C0:0050 EAC8A8C0:22DF 01 0'
adid() { sed -n 's/^txt id=//p' "$AD"; }

printf '%s\n%s\n' "$HDR" "$OTHER" > "$W/tcp"
out=$("$W/init" start)	# would hang here if the announcer kept stdout open
case "$out" in *OK*) ;; *) fail "start: $out" ;; esac
sleep 1.2
[ ! -f "$AD" ] || fail "advertised before the port was listening"
pass "no advert before the port listens"
grep -q -- " -L " "$W/args" && fail "low delay passed while off: $(cat "$W/args")"

printf '%s\n%s\n%s\n' "$HDR" "$OTHER" "$LISTEN" > "$W/tcp"
sleep 0.9
[ -f "$AD" ] || fail "no advert once the port listens"
grep -qx 'port 8927' "$AD" && grep -qx 'txt path=/sendspin' "$AD" || fail "advert: $(cat "$AD")"
a=$(adid); [ -n "$a" ] || fail "advert has no id"
grep -q 'HUP mdnsd' "$W/hup" || fail "mdnsd not reloaded"
pass "advert once the port listens"

sleep 1.2
b=$(adid); [ "$a" != "$b" ] || fail "no repeat advert with a new id"
pass "repeat advert with a new id while nothing is connected"

printf '%s\n%s\n%s\n%s\n' "$HDR" "$OTHER" "$LISTEN" "$CONN" > "$W/tcp"
b=$(adid); sleep 1.4
[ "$b" = "$(adid)" ] || fail "advert repeated while connected"
pass "no repeats while a server is connected"

printf '%s\n%s\n%s\n' "$HDR" "$OTHER" "$LISTEN" > "$W/tcp"
sleep 2.4
c=$(adid); [ "$b" != "$c" ] || fail "no advert after the server went away"
sleep 2.4
[ "$c" != "$(adid)" ] || fail "adverts stop once the schedule runs out"
pass "adverts resume when the server goes away, and keep going"

printf '%s\n%s\n%s\n%s\n' "$HDR" "$OTHER" "$LISTEN" "$CONN" > "$W/tcp"
sleep 1.2
HOOK="$ROOT/rootfs-overlay/usr/share/udhcpc/default.script.d/60-pp-sendspin"
hook() { ip=$2 SENDSPIN_INIT="$W/init" PP_LAST_IP_FILE="$W/ip" sh "$HOOK" "$1"; sleep 0.6; }
b=$(adid); hook bound 10.0.0.1
c=$(adid); [ "$b" != "$c" ] || fail "no advert for a new address"
hook renew 10.0.0.1; hook deconfig 10.0.0.9
[ "$c" = "$(adid)" ] || fail "advert repeated for the same address"
hook bound 10.0.0.2
[ "$c" != "$(adid)" ] || fail "no advert for a changed address"
pass "DHCP hook advertises again only for a changed address"

printf '%s\n' "$HDR" > "$W/tcp"
p=$(cat "$W/player.pid")
"$W/init" restart >/dev/null
kill -0 "$p" 2>/dev/null && fail "old player still running after restart"
n=$(cat "$W/ann.pid"); kill -0 "$n" 2>/dev/null || fail "no announcer after restart"
"$W/init" stop >/dev/null
sleep 0.2
kill -0 "$n" 2>/dev/null && fail "announcer survived stop"
[ ! -f "$AD" ] || fail "advert left after stop"
hook bound 10.0.0.3
[ ! -f "$AD" ] || fail "hook advertised a stopped player"
pass "stop ends the player, the announcer and the advert"

echo 'url=ws://server.test/sendspin' >> "$W/conf"
printf '%s\n%s\n' "$HDR" "$LISTEN" > "$W/tcp"
"$W/init" start >/dev/null; sleep 0.8
[ ! -f "$AD" ] || fail "advertised with a server URL set"
pass "no advert with a server URL"

"$W/init" stop >/dev/null
printf 'name=Test\nport=8927\nlowdelay=1\nenabled=1\n' > "$W/conf"
"$W/init" start >/dev/null; sleep 0.3
grep -q -- ' -L 150$' "$W/args" || fail "low delay not passed: $(cat "$W/args")"
pass "low delay asks the player for a 150 ms buffer"

echo "ALL_SENDSPIN_INIT_TESTS_PASSED"
