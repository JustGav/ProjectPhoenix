#!/bin/sh
# zp100d <-> fake M16/R8 over the stock Sonos ("rincon") framing.
set -eu

ZP100D_BIN="${1:-./zp100d}"
FAKE="${2:-$(dirname "$0")/fake-m16-rincon.py}"
WORKDIR="${3:-/tmp/zp100-rincon-test}"

rm -rf "$WORKDIR"
mkdir -p "$WORKDIR"
LINK="$WORKDIR/link.sock"
CTL="$WORKDIR/ctl.sock"
ZP_SOCK="$WORKDIR/zp100d.sock"

python3 "$FAKE" --link "$LINK" --ctl "$CTL" &
FAKE_PID=$!
ZP_PID=""
cleanup() {
	kill "$ZP_PID" "$FAKE_PID" 2>/dev/null || true
	wait "$ZP_PID" "$FAKE_PID" 2>/dev/null || true
}
trap cleanup EXIT
for _ in 1 2 3 4 5 6 7 8 9 10; do [ -S "$LINK" ] && break; sleep 0.1; done

DSP_PROC="$WORKDIR/dsp-proc"	# stands in for /proc/driver/audio/dsp; absent = no driver
ZP100_DSP_PROC="$DSP_PROC" "$ZP100D_BIN" --sock "$ZP_SOCK" --m16-unix-connect "$LINK" --m16-proto rincon &
ZP_PID=$!
sleep 0.8

zp() { "$ZP100D_BIN" --sock "$ZP_SOCK" --ctl "$@"; }
fake() {
	python3 - "$CTL" "$*" <<'PY'
import socket, sys
s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
s.connect(sys.argv[1]); s.sendall((sys.argv[2] + "\n").encode())
print(s.recv(65536).decode().strip()); s.close()
PY
}
check() { python3 -c "import json,sys; d=json.loads(sys.argv[1]); f=json.loads(sys.argv[2]) if len(sys.argv)>2 and sys.argv[2] else {}; assert $1, (d, f)" "$2" "${3:-}"; }

echo "[1/8] Link up: versions read, rincon proto, amp starts in standby"
ST=$(zp status)
check 'd["m16_connected"] and d["m16_proto"]=="rincon" and d["m16_version"]=="3.4-12" and d["r8_version"]=="1.2-3" and d["amp_power"] is False and d["hw_volume"] is False' "$ST"
F=$(fake state)
check 'f["amp_pwr"]==0 and f["amp_mute"]==1 and f["codec_mute"]==[1,1,1]' "$ST" "$F"

echo "[2/8] Frames on the wire: amp power, amp mute and codec mute as decoded"
check '[0,"m16",28,[0]]==[0]+f["log"][[i for i,e in enumerate(f["log"]) if e[1]==28][0]] and ["m16",16,[2,1]] in f["log"] and ["r8",3,[]] in f["log"] and ["r8",17,[1]*8] in f["log"]' "$ST" "$F"

echo "[3/8] set_amp 1 then set_mute 0 -> fake amp on, unmuted, codecs open"
zp set_amp 1 >/dev/null
zp set_mute 0 >/dev/null
F=$(fake state)
check 'f["amp_pwr"]==1 and f["amp_mute"]==0 and f["codec_mute"]==[0,0,0]' "$ST" "$F"

echo "[4/8] Front-panel Vol+ (R8 key event + 0x7F) -> volume 35 -> 40"
fake press volup >/dev/null
sleep 0.6
ST=$(zp status)
check 'd["volume"]==40' "$ST"

echo "[5/8] Front-panel Mute -> mute=true, fake amp muted"
fake press mute >/dev/null
sleep 0.6
ST=$(zp status)
F=$(fake state)
check 'd["mute"] is True and f["amp_mute"]==1 and f["codec_mute"]==[1,1,1]' "$ST" "$F"
zp set_mute 0 >/dev/null

echo "[6/8] Sub + line-in jacks via M16 status (cmd 27) -> status follows"
fake jack sub 1 >/dev/null
fake jack linein 1 >/dev/null
sleep 1.3
ST=$(zp status)
check 'd["sub_connected"] and d["linein_connected"] and d["hw_status"] & 0x1800 == 0x1800' "$ST"

echo "[7/8] m16_raw debug command reaches the M16"
R=$(zp m16_raw m16 29)
check 'd["ok"] and d["valid"] and bytes(d["data"])==b"3.4-12"' "$R"
R=$(zp m16_raw bogus 29)
check 'd["ok"] is False' "$R"

echo "[7b] DSP driver: stopped before amp power-off, reset+enabled+booted on power-on"
zp set_amp 1 >/dev/null
: > "$DSP_PROC"
sleep 0.3	# the line-in monitor state is sent as soon as the driver appears
: > "$DSP_PROC"
zp set_amp 0 >/dev/null
F=$(fake state)
[ "$(cat "$DSP_PROC")" = "stop" ] || { echo "FAIL: driver not stopped before amp off: '$(cat "$DSP_PROC")'"; exit 1; }
check 'f["amp_pwr"]==0' "{}" "$F"
zp set_amp 1 >/dev/null
F=$(fake state)
[ "$(cat "$DSP_PROC")" = "boot" ] || { echo "FAIL: DSP not rebooted on amp on: '$(cat "$DSP_PROC")'"; exit 1; }
check 'f["amp_pwr"]==1 and ["m16",19,[]] in f["log"] and ["m16",20,[]] in f["log"] and [e for e in f["log"] if e[1] in (19,20)][-2:]==[["m16",19,[]],["m16",20,[]]]' "{}" "$F"
: > "$DSP_PROC"
zp set_amp 1 >/dev/null
[ ! -s "$DSP_PROC" ] || { echo "FAIL: amp already on must not reboot the DSP"; exit 1; }
zp dsp_power 0 >/dev/null
[ "$(cat "$DSP_PROC")" = "stop" ] || { echo "FAIL: dsp_power 0 did not stop the driver first"; exit 1; }
rm -f "$DSP_PROC"

echo "[7c] Mute key held: amp off while playing, stays off for the next track, held again: on"
amp() { check "d['amp_power'] is $1 and d['mute'] is $2 and f['amp_pwr']==$3" "$(zp status)" "$(fake state)"; }
zp set_amp 1 >/dev/null
zp set_mute 0 >/dev/null
zp audio_active 1 >/dev/null
fake down mute >/dev/null
sleep 0.9
amp True False 1			# held, but not for long enough yet
sleep 1.2
amp False False 0			# off while still held
fake up mute >/dev/null
sleep 0.5
amp False False 0			# the release must not mute
zp audio_active 1 >/dev/null		# players repeat this every second
amp False False 0
zp audio_active 0 >/dev/null
sleep 1
zp audio_active 1 >/dev/null		# next track
sleep 0.3
amp False False 0
zp set_mute 1 >/dev/null
fake down mute >/dev/null
sleep 2.1
fake up mute >/dev/null
sleep 0.5
amp True False 1			# on, and not muted

echo "[7d] A release that never arrives counts as a short press, not a hold"
fake down mute >/dev/null
sleep 0.4
fake lostup mute >/dev/null
sleep 1.8
amp True True 1
zp set_mute 0 >/dev/null

echo "[7e] Line-in and capture do not undo a manual off; new playback after a pause does"
zp audio_active 0 >/dev/null
zp set_input linein >/dev/null
zp capture_active 1 >/dev/null
sleep 0.3
zp set_amp 0 >/dev/null
sleep 1.3
zp capture_active 1 >/dev/null
amp False False 0
sleep 9.5
amp False False 0
zp audio_active 1 >/dev/null
amp True False 1
zp audio_active 0 >/dev/null
zp capture_active 0 >/dev/null
zp set_input sendspin >/dev/null

echo "[8/8] Standby: idle timeout powers the amp down; silent MCU -> link down"
zp audio_active 0 >/dev/null
zp set_standby 1 >/dev/null
sleep 1.6
F=$(fake state)
ST=$(zp status)
check 'd["amp_power"] is False and f["amp_pwr"]==0 and f["amp_mute"]==1' "$ST" "$F"
fake silent 1 >/dev/null
sleep 2.5
ST=$(zp status)
check 'd["m16_connected"] is False' "$ST"

echo "ALL_ZP100D_RINCON_TESTS_PASSED"
