#!/bin/sh
# Live integration test: zp100d <-> emu/mock-m16.py over ZPXL v1 UNIX socket
set -eu

ZP100D_BIN="${1:-./zp100d}"
MOCK_M16="${2:-../../../../../emu/mock-m16.py}"
WORKDIR="${3:-/tmp/zp100-p2-test/zp100d-run}"

rm -rf "$WORKDIR"
mkdir -p "$WORKDIR"

M16_SOCK="$WORKDIR/m16.sock"
M16_CTL="$WORKDIR/m16-ctl.sock"
ZP_SOCK="$WORKDIR/zp100d.sock"

printf '# test profile\npreset=custom\nbass=7\ntreble=-25\nloudness=1\neq60=4\npeq2=2000:2.5:1.4\npeq3=30:3:1\npeq4=junk\npeq5=16000:15:0.3\nprocessor=quad2\ndest=bw683s2\n' > "$WORKDIR/dsp.conf"
ZP100D_DSP_VOICING="${ZP100D_DSP_VOICING:-../../../board/sonos/zp100/rootfs-overlay/etc/dsp-voicing.conf}" \
	ZP100D_DSP_CONF="$WORKDIR/dsp.conf" "$ZP100D_BIN" --sock "$ZP_SOCK" --m16-unix-listen "$M16_SOCK" &
ZP_PID=$!

cleanup() {
	kill "$M16_PID" "$ZP_PID" 2>/dev/null || true
	wait "$M16_PID" "$ZP_PID" 2>/dev/null || true
}
M16_PID=""
trap cleanup EXIT

sleep 0.2
python3 "$MOCK_M16" --qemu-sock "$M16_SOCK" --ctl-sock "$M16_CTL" --audio-out "$WORKDIR/out.wav" >/dev/null 2>&1 &
M16_PID=$!
sleep 0.4

m16_ctl() {
	python3 - "$M16_CTL" "$1" <<'PY'
import socket, sys
s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
s.connect(sys.argv[1])
s.sendall((sys.argv[2] + "\n").encode())
print(s.recv(4096).decode().strip())
s.close()
PY
}

echo "[1/5] Initial status (m16_connected=true, vol=35)"
ST=$("$ZP100D_BIN" --sock "$ZP_SOCK" --ctl status)
echo "$ST"
python3 -c 'import json,sys; d=json.loads(sys.argv[1]); assert d["ok"] and d["m16_connected"] and d["volume"]==35' "$ST"

echo "[2/5] Inject Vol+ button press on mock-m16 -> expect vol=40"
m16_ctl "vol+" >/dev/null
sleep 0.3
ST=$("$ZP100D_BIN" --sock "$ZP_SOCK" --ctl status)
echo "$ST"
python3 -c 'import json,sys; d=json.loads(sys.argv[1]); assert d["volume"]==40' "$ST"

echo "[3/5] Inject Mute button press on mock-m16 -> expect mute=true"
m16_ctl "mute" >/dev/null
sleep 0.3
ST=$("$ZP100D_BIN" --sock "$ZP_SOCK" --ctl status)
echo "$ST"
python3 -c 'import json,sys; d=json.loads(sys.argv[1]); assert d["mute"] is True and d["amp_mute"] is True' "$ST"

echo "[4/5] Plug sub & line-in on mock-m16 -> expect sub_connected=true, linein_connected=true"
m16_ctl "plug sub" >/dev/null
m16_ctl "plug linein" >/dev/null
sleep 0.2
ST=$("$ZP100D_BIN" --sock "$ZP_SOCK" --ctl status)
echo "$ST"
python3 -c 'import json,sys; d=json.loads(sys.argv[1]); assert d["sub_connected"] is True and d["linein_connected"] is True' "$ST"

echo "[5/6] Unmute via ctl, then inject thermal fault -> expect auto_muted=true & amp_mute=true"
"$ZP100D_BIN" --sock "$ZP_SOCK" --ctl set_mute 0 >/dev/null
sleep 0.1
m16_ctl "fault thermal" >/dev/null
sleep 0.2
ST=$("$ZP100D_BIN" --sock "$ZP_SOCK" --ctl status)
echo "$ST"
python3 -c 'import json,sys; d=json.loads(sys.argv[1]); assert d["thermal"]==1 and d["auto_muted"] is True and d["amp_mute"] is True' "$ST"

echo "[6/6] Select input sendspin/linein -> expect input and linein_passthrough to follow"
ST=$("$ZP100D_BIN" --sock "$ZP_SOCK" --ctl status)
python3 -c 'import json,sys; d=json.loads(sys.argv[1]); assert d["input"]=="sendspin" and d["linein_passthrough"] is False' "$ST"
ST=$("$ZP100D_BIN" --sock "$ZP_SOCK" --ctl set_input linein)
echo "$ST"
python3 -c 'import json,sys; d=json.loads(sys.argv[1]); assert d["ok"] and d["input"]=="linein" and d["linein_passthrough"] is True' "$ST"
ST=$("$ZP100D_BIN" --sock "$ZP_SOCK" --ctl set_input sendspin)
python3 -c 'import json,sys; d=json.loads(sys.argv[1]); assert d["ok"] and d["input"]=="sendspin" and d["linein_passthrough"] is False' "$ST"
ST=$("$ZP100D_BIN" --sock "$ZP_SOCK" --ctl set_input optical || true)
python3 -c 'import json,sys; d=json.loads(sys.argv[1]); assert d["ok"] is False' "$ST"

echo "[dsp] dsp_sync reads bass/treble (clamped to -10..10) and loudness from dsp.conf; no DSP on the host"
ST=$("$ZP100D_BIN" --sock "$ZP_SOCK" --ctl dsp_sync || true)
echo "$ST"
python3 -c 'import json,sys; d=json.loads(sys.argv[1]); assert d["bass"]==7 and d["treble"]==-10 and d["loudness"]==1, d' "$ST"

echo "[peq] old band = 60 Hz +6 dB; parametric parsed; out of range and junk off; too strong a boost reported"
python3 -c 'import json,sys; d=json.loads(sys.argv[1]); p=d["peq"]; assert p[0]=="60:6.0:0.70" and p[1]=="2000:2.5:1.40" and p[2].split(":")[1]=="0.0" and p[3].split(":")[1]=="0.0" and p[4]=="16000:15.0:0.30" and d["eq_skipped"]==16 and d["eq_full"]==0 and d["eq_used"]==8 and d["dest"]=="bw683s2" and d["processor"]=="quad2", d' "$ST"

echo "[voices] speaker 4 + amplifier 2 + 5 of our own = 11: the last one has no room; unknown names add nothing"
printf 'peq1=60:1:1\npeq2=100:1:1\npeq3=500:1:1\npeq4=1000:1:1\npeq5=5000:1:1\nprocessor=quad2\ndest=bw683s2\n' > "$WORKDIR/dsp.conf"
ST=$("$ZP100D_BIN" --sock "$ZP_SOCK" --ctl dsp_sync || true)
python3 -c 'import json,sys; d=json.loads(sys.argv[1]); assert d["eq_used"]==10 and d["eq_full"]==16 and d["eq_skipped"]==0, d' "$ST"
printf 'peq1=60:1:1\nprocessor=nope\ndest=none\n' > "$WORKDIR/dsp.conf"
ST=$("$ZP100D_BIN" --sock "$ZP_SOCK" --ctl dsp_sync || true)
python3 -c 'import json,sys; d=json.loads(sys.argv[1]); assert d["eq_used"]==1 and d["eq_full"]==0, d' "$ST"

echo "[warm] only the w choices have valve warmth; their tone filters still load"
for p in mc275w:205,98,328 quad2w:246,131,459 marantz8bw:131,229,197 st70w:180,328,492 mc275:0,0,0 st70:0,0,0 nope:0,0,0; do
	printf 'processor=%s\ndest=none\n' "${p%%:*}" > "$WORKDIR/dsp.conf"
	ST=$("$ZP100D_BIN" --sock "$ZP_SOCK" --ctl dsp_sync || true)
	python3 -c 'import json,sys; d=json.loads(sys.argv[1]); assert d["warm_k"]==[int(x) for x in sys.argv[2].split(",")] and d["eq_used"]==(0 if d["processor"]=="nope" else 2), d' "$ST" "${p#*:}"
done

echo "ALL_ZP100D_LIVE_TESTS_PASSED"
