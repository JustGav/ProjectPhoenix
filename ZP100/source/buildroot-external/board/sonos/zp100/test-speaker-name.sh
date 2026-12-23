#!/bin/sh
# Host test for /usr/sbin/pp-speaker-name: one shared speaker name, PP###### until one is saved.
set -eu
ROOT="$(CDPATH= cd -- "$(dirname "$0")" && pwd)"
TOOL="$ROOT/rootfs-overlay/usr/sbin/pp-speaker-name"
W="${TMPDIR:-/tmp}/zp100-speaker-name-test"
rm -rf "$W"
mkdir -p "$W"
fail() { echo "FAIL: $*" >&2; exit 1; }
pass() { echo "PASS: $*"; }
run() { PP_SETTINGS="$W" sh "$TOOL" "$@"; }

[ -x "$TOOL" ] || fail "tool missing or not executable: $TOOL"

# Fresh install: no cast.conf, SendSpin still carries the old default
printf 'name=Sonos ZP100\nport=8927\nenabled=1\n' > "$W/sendspin.conf"
n=$(run)
printf '%s' "$n" | grep -Eqx 'PP[0-9]{6}' || fail "fresh name is not PP######: $n"
grep -qx "name=$n" "$W/cast.conf" || fail "cast.conf not given the name"
grep -qx 'enabled=0' "$W/cast.conf" || fail "new cast.conf must start disabled"
grep -qx "name=$n" "$W/sendspin.conf" || fail "SendSpin not synced: $(cat "$W/sendspin.conf")"
grep -qx 'port=8927' "$W/sendspin.conf" || fail "SendSpin settings lost"
[ "$(run)" = "$n" ] || fail "default changed on the next boot"
pass "fresh install gets one stable PP###### name"

# Two installs should not share a name (random source differs)
rm -f "$W/cast.conf"
printf '\001\002\003\004' > "$W/rand1"; printf '\011\022\033\044' > "$W/rand2"
a=$(PP_RANDOM_SRC="$W/rand1" run); rm -f "$W/cast.conf"
b=$(PP_RANDOM_SRC="$W/rand2" run)
[ "$a" != "$b" ] || fail "different random input gave the same name: $a"
pass "the six digits come from the random source"

# Shipped defaults are replaced until a name is saved
for old in 'Project Phoenix' 'Sonos ZP100'; do
	printf 'enabled=1\nname=%s\n' "$old" > "$W/cast.conf"
	n=$(run)
	printf '%s' "$n" | grep -Eqx 'PP[0-9]{6}' || fail "old default '$old' kept: $n"
	grep -qx 'enabled=1' "$W/cast.conf" || fail "cast enabled flag lost"
done
pass "shipped default names are replaced"

# A custom name from before the marker existed is kept and synced
printf 'enabled=0\nname=Kitchen\n' > "$W/cast.conf"
[ "$(run)" = "Kitchen" ] || fail "custom name replaced"
grep -qx 'name=Kitchen' "$W/sendspin.conf" || fail "custom name not synced to SendSpin"
pass "an existing custom name is kept"

# --set saves the name and marks it, so even an old default is then kept
[ "$(run --set 'Project Phoenix')" = "Project Phoenix" ] || fail "--set output"
[ -e "$W/name.set" ] || fail "--set did not mark the name"
[ "$(run)" = "Project Phoenix" ] || fail "a saved name was replaced"
grep -qx 'name=Project Phoenix' "$W/sendspin.conf" || fail "--set did not sync SendSpin"
[ "$(grep -c '^name=' "$W/cast.conf")" = 1 ] || fail "duplicate name lines"
pass "--set saves and keeps the chosen name"

# No sendspin.conf yet: nothing is created for it
rm -f "$W/sendspin.conf"
run >/dev/null
[ ! -e "$W/sendspin.conf" ] || fail "created sendspin.conf"
pass "missing SendSpin config is left alone"

echo "ALL_SPEAKER_NAME_TESTS_PASSED"
