#!/bin/sh
# Standby timer and playing-input tests for zp100d.
set -eu

ZP100D_BIN="${1:-./zp100d}"
WORKDIR="${2:-/tmp/zp100-standby-test}"

rm -rf "$WORKDIR"
mkdir -p "$WORKDIR"
ZP_SOCK="$WORKDIR/zp100d.sock"

"$ZP100D_BIN" --sock "$ZP_SOCK" &
ZP_PID=$!
cleanup() {
	kill "$ZP_PID" 2>/dev/null || true
	wait "$ZP_PID" 2>/dev/null || true
}
trap cleanup EXIT
sleep 0.2

fail() { echo "FAIL: $*" >&2; exit 1; }
ctl() { "$ZP100D_BIN" --sock "$ZP_SOCK" --ctl "$@"; }

echo "[1/5] Default status is idle SendSpin input, amp on, standby 300s"
ST=$(ctl status)
echo "$ST"
python3 -c 'import json,sys; d=json.loads(sys.argv[1]); assert d["standby_timeout_s"]==300; assert d["playing"] is False; assert d["input_playing"]=="idle"; assert d["amp_power"] is True' "$ST"

echo "[2/5] audio_active 1 marks SendSpin as playing"
ST=$(ctl audio_active 1)
echo "$ST"
python3 -c 'import json,sys; d=json.loads(sys.argv[1]); assert d["playing"] is True; assert d["input_playing"]=="sendspin"; assert d["amp_power"] is True' "$ST"

echo "[3/5] Idle timeout turns the amp off"
ctl audio_active 0 >/dev/null
ctl set_standby 1 >/dev/null
sleep 1.4
ST=$(ctl status)
echo "$ST"
python3 -c 'import json,sys; d=json.loads(sys.argv[1]); assert d["playing"] is False; assert d["input_playing"]=="idle"; assert d["amp_power"] is False; assert d["standby_timeout_s"]==1' "$ST"

echo "[4/5] SendSpin audio_active 1 turns the amp back on"
ST=$(ctl audio_active 1)
echo "$ST"
python3 -c 'import json,sys; d=json.loads(sys.argv[1]); assert d["amp_power"] is True; assert d["playing"] is True; assert d["input_playing"]=="sendspin"' "$ST"

echo "[5/5] Reject bad standby values"
ST=$(ctl set_standby 90000 || true)
python3 -c 'import json,sys; d=json.loads(sys.argv[1]); assert d["ok"] is False' "$ST"

echo "ALL_ZP100D_STANDBY_TESTS_PASSED"
