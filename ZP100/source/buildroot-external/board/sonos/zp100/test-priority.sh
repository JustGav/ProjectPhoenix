#!/bin/sh
set -eu
ROOT="$(CDPATH= cd -- "$(dirname "$0")" && pwd)"
SRC="$ROOT/../../../package/zp100-cast/src"
BIN="${TMPDIR:-/tmp}/zp100-priority-test"
fail() { echo "FAIL: $*" >&2; exit 1; }
pass() { echo "PASS: $*"; }

make -C "$SRC" HOST=1 zp100-priority
cp "$SRC/zp100-priority" "$BIN"

"$BIN" parse 'sendspin,airplay,cast,sonos,linein' || fail "default order rejected"
pass "parse default order"
"$BIN" parse 'cast,cast,sendspin,airplay,sonos' && fail "duplicate accepted" || true
pass "reject duplicate"
"$BIN" parse 'linein,cast,sendspin' && fail "old three-name order accepted" || true
pass "reject old three-name order"
"$BIN" parse 'sendspin,airplay,cast,sonos' && fail "short order accepted" || true
pass "reject short order"

[ "$("$BIN" rank 'sendspin,airplay,cast,sonos,linein' sendspin)" = 0 ] || fail "sendspin rank"
[ "$("$BIN" rank 'sendspin,airplay,cast,sonos,linein' linein)" = 4 ] || fail "linein rank"
pass "rank default order"

[ "$("$BIN" may-take 'sendspin,airplay,cast,sonos,linein' airplay sendspin)" = 1 ] || fail "sendspin should override airplay"
[ "$("$BIN" may-take 'sendspin,airplay,cast,sonos,linein' sendspin airplay)" = 0 ] || fail "airplay should not override sendspin"
[ "$("$BIN" may-take 'sendspin,airplay,cast,sonos,linein' linein sonos)" = 1 ] || fail "sonos should override linein"
[ "$("$BIN" may-take 'sendspin,airplay,cast,sonos,linein' '' airplay)" = 1 ] || fail "idle amp should accept airplay"
pass "may-take rules"

echo "ALL_PRIORITY_TESTS_PASSED"
