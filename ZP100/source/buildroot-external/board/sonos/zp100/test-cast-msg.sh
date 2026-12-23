#!/bin/sh
set -eu
ROOT="$(CDPATH= cd -- "$(dirname "$0")" && pwd)"
SRC="$ROOT/../../../package/zp100-cast/src"
BIN="${TMPDIR:-/tmp}/zp100-cast-msg-test"
fail() { echo "FAIL: $*" >&2; exit 1; }
pass() { echo "PASS: $*"; }

[ -f "$SRC/cast_msg.c" ] && [ -f "$SRC/cast_msg.h" ] || fail "codec missing"

make -C "$SRC" HOST=1 zp100-cast-msg-test
cp "$SRC/zp100-cast-msg-test" "$BIN"

"$BIN" || fail "PING encode/decode or truncated reject"
pass "PING encode/decode roundtrip"
pass "reject truncated buffer"

echo "ALL_CAST_MSG_TESTS_PASSED"
