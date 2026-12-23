#!/bin/sh
set -eu
ROOT="$(CDPATH= cd -- "$(dirname "$0")" && pwd)"
SRC="$ROOT/../../../package/zp100-airplay/src"
BIN="${TMPDIR:-/tmp}/zp100-airplay-rtsp-test"
fail() { echo "FAIL: $*" >&2; exit 1; }
pass() { echo "PASS: $*"; }

[ -f "$SRC/airplay_rtsp.c" ] || fail "parser missing"
make -C "$SRC" HOST=1 zp100-airplay-rtsp-test
cp "$SRC/zp100-airplay-rtsp-test" "$BIN"

printf 'OPTIONS * RTSP/1.0\r\nCSeq: 1\r\n\r\n' | "$BIN" | grep -q 'method=OPTIONS cseq=1' || fail "OPTIONS parse"
pass "OPTIONS parse"
printf 'ANNOUNCE rtsp://x RTSP/1.0\r\nCSeq: 2\r\n\r\n' | "$BIN" | grep -q 'method=ANNOUNCE cseq=2' || fail "ANNOUNCE parse"
pass "ANNOUNCE parse"
printf 'GET /info RTSP/1.0\r\nCSeq: 0\r\n\r\n' | "$BIN" | grep -q 'method=GET cseq=0' || fail "GET /info parse"
pass "unimplemented method parses (GET /info)"
printf 'get / RTSP/1.0\r\nCSeq: 4\r\n\r\n' | "$BIN" && fail "lower-case method accepted" || true
pass "reject malformed method"
printf 'OPTIONS * RTSP/1.0\r\nCSeq: 3\r\n' | "$BIN" && fail "truncated accepted" || true
pass "reject truncated"
echo "ALL_AIRPLAY_RTSP_TESTS_PASSED"
