#!/bin/sh
set -eu
ROOT="$(CDPATH= cd -- "$(dirname "$0")" && pwd)"
SRC="$ROOT/../../../package/zp100-airplay/src"
WORKDIR="${TMPDIR:-/tmp}/zp100-airplay-daemon-test"
BIN="$WORKDIR/zp100-airplay"
PORT=15000
# Static host mbedTLS 3.6.7 (built from the Buildroot tarball); override with MBEDTLS_HOST.
MBEDTLS_HOST="${MBEDTLS_HOST:-$HOME/.local/zp100-mbedtls/host}"
[ -f "$MBEDTLS_HOST/lib/libmbedtls.a" ] || { echo "FAIL: host mbedTLS missing at $MBEDTLS_HOST" >&2; exit 1; }
fail() { echo "FAIL: $*" >&2; exit 1; }
pass() { echo "PASS: $*"; }

cleanup() {
	if [ -n "${DPID:-}" ]; then
		kill "$DPID" 2>/dev/null || true
		wait "$DPID" 2>/dev/null || true
	fi
	if [ -n "${ZPID:-}" ]; then
		kill "$ZPID" 2>/dev/null || true
		wait "$ZPID" 2>/dev/null || true
	fi
	if [ -n "${KPID:-}" ]; then
		kill "$KPID" 2>/dev/null || true
		wait "$KPID" 2>/dev/null || true
	fi
	if [ -n "${CPID:-}" ]; then
		kill "$CPID" 2>/dev/null || true
		wait "$CPID" 2>/dev/null || true
	fi
	if [ -n "${HPID:-}" ]; then
		kill "$HPID" 2>/dev/null || true
		wait "$HPID" 2>/dev/null || true
	fi
	if [ -n "${CKPID:-}" ]; then
		kill "$CKPID" 2>/dev/null || true
		wait "$CKPID" 2>/dev/null || true
	fi
	if [ -n "${SPID:-}" ]; then
		kill "$SPID" 2>/dev/null || true
		wait "$SPID" 2>/dev/null || true
	fi
	if [ -n "${SSPID:-}" ]; then
		kill "$SSPID" 2>/dev/null || true
		wait "$SSPID" 2>/dev/null || true
	fi
}
trap cleanup EXIT

rm -rf "$WORKDIR"
mkdir -p "$WORKDIR/mdns" "$WORKDIR/run" "$WORKDIR/settings"
make -C "$SRC" HOST=1 clean
MBEDTLS_CFLAGS="-I$MBEDTLS_HOST/include" \
MBEDTLS_LIBS="-L$MBEDTLS_HOST/lib -lmbedtls -lmbedx509 -lmbedcrypto" \
	make -C "$SRC" HOST=1 zp100-airplay
cp "$SRC/zp100-airplay" "$BIN"

printf 'enabled=0\n' > "$WORKDIR/settings/airplay.conf"
printf 'enabled=0\nname=Project Phoenix\n' > "$WORKDIR/settings/cast.conf"
printf 'order=sendspin,airplay,cast,sonos,linein\n' > "$WORKDIR/settings/priority.conf"
printf 'sink=null\n' > "$WORKDIR/settings/sendspin.conf"

AIRPLAY_CONF="$WORKDIR/settings/airplay.conf" \
CAST_CONF="$WORKDIR/settings/cast.conf" \
	"$BIN" >"$WORKDIR/disabled.log" 2>&1 || fail "disabled exit $?"
pass "exit when disabled"

printf 'enabled=1\n' > "$WORKDIR/settings/airplay.conf"

export AIRPLAY_CONF="$WORKDIR/settings/airplay.conf"
export CAST_CONF="$WORKDIR/settings/cast.conf"
export PRIORITY_CONF="$WORKDIR/settings/priority.conf"
export SENDSPIN_CONF="$WORKDIR/settings/sendspin.conf"
# The sink is not a setting (always "auto"); this test hook points it at a file.
export ZP100_SINK_FILE="$WORKDIR/settings/sendspin.conf"
export AIRPLAY_STATUS="$WORKDIR/run/zp100-airplay.status"
export AIRPLAY_PIDFILE="$WORKDIR/run/zp100-airplay.pid"
export AIRPLAY_MDNS_DIR="$WORKDIR/mdns"
export AIRPLAY_KEY="$WORKDIR/airplay-key.pem"
export AIRPLAY_PORT="$PORT"
export CAST_STATUS="$WORKDIR/run/zp100-cast.status"
export SONOS_STATUS="$WORKDIR/run/zp100-sonos.status"
export SENDSPIN_STATUS="$WORKDIR/run/zp100-sendspin.status"
export ZP100D_SOCK="$WORKDIR/run/zp100d.sock"

"$BIN" >"$WORKDIR/daemon.log" 2>&1 &
DPID=$!
i=0
while [ "$i" -lt 50 ]; do
	[ -f "$AIRPLAY_STATUS" ] && grep -q '^running=1$' "$AIRPLAY_STATUS" && break
	i=$((i + 1))
	sleep 0.1
done
[ -f "$AIRPLAY_STATUS" ] || fail "status missing"
grep -q '^running=1$' "$AIRPLAY_STATUS" || fail "running!=1"
grep -q '^playing=0$' "$AIRPLAY_STATUS" || fail "playing!=0 at start"
[ -f "$WORKDIR/mdns/airplay.service" ] || fail "airplay.service missing"
[ -f "$WORKDIR/mdns/raop.service" ] || fail "raop.service missing"
grep -q '^type _airplay._tcp$' "$WORKDIR/mdns/airplay.service" || fail "airplay type"
grep -q '^type _raop._tcp$' "$WORKDIR/mdns/raop.service" || fail "raop type"
grep -q "^port $PORT$" "$WORKDIR/mdns/airplay.service" || fail "airplay port"
grep -q 'Project Phoenix' "$WORKDIR/mdns/airplay.service" || fail "shared name"
pass "listen, status, mdns"

python3 - "$PORT" "$WORKDIR/rtsp.sock" <<'PY' &
import os, socket, sys, struct
port = int(sys.argv[1])
path = sys.argv[2]
try:
    os.unlink(path)
except FileNotFoundError:
    pass
rtsp = None

def ensure():
    global rtsp
    if rtsp is None:
        rtsp = socket.create_connection(("127.0.0.1", port), 2)
        rtsp.settimeout(2)
    return rtsp

def read_resp(s):
    data = b""
    while b"\r\n\r\n" not in data:
        chunk = s.recv(4096)
        if not chunk:
            break
        data += chunk
    headers, _, rest = data.partition(b"\r\n\r\n")
    clen = 0
    for line in headers.split(b"\r\n"):
        if line.lower().startswith(b"content-length:"):
            clen = int(line.split(b":", 1)[1].strip() or b"0")
    need = clen - len(rest)
    while need > 0:
        chunk = s.recv(need)
        if not chunk:
            break
        rest += chunk
        need = clen - len(rest)
    return headers + b"\r\n\r\n" + rest

def recvn(sock, n):
    data = b""
    while len(data) < n:
        chunk = sock.recv(n - len(data))
        if not chunk:
            break
        data += chunk
    return data

u = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
u.bind(path)
u.listen(8)
while True:
    c, _ = u.accept()
    cmd = recvn(c, 4)
    if cmd == b"QUIT":
        if rtsp is not None:
            rtsp.close()
        c.sendall(b"OK")
        c.close()
        break
    if cmd == b"CLOS":
        if rtsp is not None:
            rtsp.close()
            rtsp = None
        c.sendall(b"OK")
        c.close()
        continue
    n = struct.unpack(">I", recvn(c, 4))[0]
    req = recvn(c, n)
    try:
        s = ensure()
        s.sendall(req)
        resp = read_resp(s)
    except Exception as e:
        resp = ("ERR " + str(e)).encode()
    c.sendall(struct.pack(">I", len(resp)) + resp)
    c.close()
u.close()
try:
    os.unlink(path)
except FileNotFoundError:
    pass
PY
KPID=$!
i=0
while [ "$i" -lt 50 ]; do
	[ -S "$WORKDIR/rtsp.sock" ] && break
	i=$((i + 1))
	sleep 0.1
done
[ -S "$WORKDIR/rtsp.sock" ] || fail "rtsp keeper missing"

rtsp_file() {
	reqfile="$WORKDIR/rtsp.req"
	python3 - "$WORKDIR/rtsp.sock" "$reqfile" <<'PY'
import socket, sys, struct
path, reqfile = sys.argv[1], sys.argv[2]
req = open(reqfile, "rb").read()
s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
s.connect(path)
s.sendall(b"REQ ")
s.sendall(struct.pack(">I", len(req)) + req)
n = struct.unpack(">I", s.recv(4))[0]
data = b""
while len(data) < n:
    chunk = s.recv(n - len(data))
    if not chunk:
        break
    data += chunk
sys.stdout.buffer.write(data)
s.close()
PY
}

rtsp_close() {
	python3 - "$WORKDIR/rtsp.sock" <<'PY'
import socket, sys
s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
s.connect(sys.argv[1])
s.sendall(b"CLOS")
s.recv(8)
s.close()
PY
}

printf 'OPTIONS * RTSP/1.0\r\nCSeq: 1\r\nApple-Challenge: AAAAAAAAAAAAAAAAAAAAAA==\r\n\r\n' > "$WORKDIR/rtsp.req"
out=$(rtsp_file)
printf '%s\n' "$out" | grep -q 'RTSP/1.0 200' || fail "OPTIONS: $out"
printf '%s\n' "$out" | grep -qi 'Apple-Response:' || fail "Apple-Response missing: $out"
printf '%s\n' "$out" | grep -q 'CSeq: 1' || fail "OPTIONS CSeq: $out"
pass "OPTIONS and unofficial Apple-Challenge"

# pyatv probes GET /info first: answer 400 but keep the connection for ANNOUNCE
printf 'GET /info RTSP/1.0\r\nCSeq: 7\r\nUser-Agent: AirPlay/550.10\r\n\r\n' > "$WORKDIR/rtsp.req"
out=$(rtsp_file)
printf '%s\n' "$out" | grep -q 'RTSP/1.0 400' || fail "GET /info: $out"
printf '%s\n' "$out" | grep -q 'CSeq: 7' || fail "GET /info CSeq: $out"
pass "unimplemented GET /info answered, connection kept"

printf 'ANNOUNCE rtsp://127.0.0.1/1 RTSP/1.0\r\nCSeq: 2\r\nContent-Type: application/sdp\r\nContent-Length: 95\r\n\r\nv=0\r\no=iTunes 1 0 IN IP4 127.0.0.1\r\ns=iTunes\r\nc=IN IP4 127.0.0.1\r\nt=0 0\r\nm=audio 0 RTP/AVP 96\r\n' > "$WORKDIR/rtsp.req"
out=$(rtsp_file)
printf '%s\n' "$out" | grep -q 'RTSP/1.0 200' || fail "ANNOUNCE: $out"
pass "ANNOUNCE"

printf 'SETUP rtsp://127.0.0.1/1 RTSP/1.0\r\nCSeq: 3\r\nTransport: RTP/AVP/UDP;unicast;mode=record;control_port=16001;timing_port=16002\r\n\r\n' > "$WORKDIR/rtsp.req"
out=$(rtsp_file)
printf '%s\n' "$out" | grep -q 'RTSP/1.0 200' || fail "SETUP: $out"
printf '%s\n' "$out" | grep -qi 'Transport:' || fail "SETUP Transport: $out"
printf '%s\n' "$out" | grep -qi 'Session:' || fail "SETUP Session: $out"
SPORT=$(printf '%s\n' "$out" | sed -n 's/.*server_port=\([0-9][0-9]*\).*/\1/p' | head -n 1)
[ -n "$SPORT" ] || fail "SETUP server_port missing: $out"
STIME=$(printf '%s\n' "$out" | sed -n 's/.*timing_port=\([0-9][0-9]*\).*/\1/p' | head -n 1)
SCTRL=$(printf '%s\n' "$out" | sed -n 's/.*control_port=\([0-9][0-9]*\).*/\1/p' | head -n 1)
[ -n "$STIME" ] || fail "SETUP timing_port missing: $out"
[ -n "$SCTRL" ] || fail "SETUP control_port missing: $out"
python3 - "$STIME" <<'PY'
import socket, sys, time
server_timing = int(sys.argv[1])
rx = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
rx.bind(("127.0.0.1", 16002))
rx.settimeout(2)
tx = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
tx.bind(("127.0.0.1", 0))
req = bytearray(32)
req[0] = 0x80
req[1] = 0x52
req[2] = 0
req[3] = 1
tx.sendto(req, ("127.0.0.1", server_timing))
try:
    data, addr = rx.recvfrom(64)
except socket.timeout:
    raise SystemExit("timing reply did not arrive on client timing_port 16002")
if len(data) < 8 or data[1] not in (0x53, 0xd3):
    raise SystemExit("bad timing reply: %r" % data[:8])
rx.close()
tx.close()
PY
pass "SETUP stores client timing_port"
pass "SETUP"

printf 'RECORD rtsp://127.0.0.1/1 RTSP/1.0\r\nCSeq: 4\r\nSession: 1\r\n\r\n' > "$WORKDIR/rtsp.req"
out=$(rtsp_file)
printf '%s\n' "$out" | grep -q 'RTSP/1.0 200' || fail "RECORD: $out"
grep -q '^playing=1$' "$AIRPLAY_STATUS" || fail "playing after RECORD"
pass "RECORD takes amp when idle"

printf 'sink=%s\n' "$WORKDIR/out.pcm" > "$WORKDIR/settings/sendspin.conf"
python3 - "$SPORT" <<'PY'
import socket, struct, sys
port = int(sys.argv[1])
# Uncompressed stereo ALAC frame of 1 sample: CPE, hassize=1, wasted=0,
# escape=1, frames=1, then samples 0x1111 and 0x2222.
bits = []
def put(val, n):
    for i in range(n - 1, -1, -1):
        bits.append((val >> i) & 1)
put(1, 3)
put(0, 4)
put(0, 12)
put(1, 1)
put(0, 2)
put(1, 1)
put(1, 32)
put(0x1111, 16)
put(0x2222, 16)
while len(bits) % 8:
    bits.append(0)
payload = bytearray()
for i in range(0, len(bits), 8):
    b = 0
    for bit in bits[i:i+8]:
        b = (b << 1) | bit
    payload.append(b)
pkt = bytes([0x80, 0x60, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01]) + payload
s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
s.sendto(pkt, ("127.0.0.1", port))
s.close()
PY
i=0
while [ "$i" -lt 20 ]; do
	[ -s "$WORKDIR/out.pcm" ] && break
	i=$((i + 1))
	sleep 0.1
done
[ -s "$WORKDIR/out.pcm" ] || fail "PCM sink empty after RTP"
python3 - "$WORKDIR/out.pcm" <<'PY'
import sys
got = open(sys.argv[1], "rb").read()
if got[:4] != bytes([0x11, 0x11, 0x22, 0x22]):
    raise SystemExit("uncompressed ALAC samples mismatch: %r" % (got[:4],))
PY
pass "RTP decode writes PCM when sink is not null"

# Compressed stereo ALAC: known PCM must appear in the sink.
python3 - "$SPORT" "$WORKDIR" <<'PY'
import json, os, socket, struct, subprocess, sys
port = int(sys.argv[1])
workdir = sys.argv[2]
n = 352
pcm = bytearray()
for i in range(n):
    left = (i * 37) % 20000 - 10000
    right = (i * 91) % 18000 - 9000
    pcm += struct.pack("<hh", left, right)
raw = os.path.join(workdir, "alac-in.pcm")
m4a = os.path.join(workdir, "alac-in.m4a")
open(raw, "wb").write(pcm)
subprocess.check_call([
    "ffmpeg", "-y", "-hide_banner", "-loglevel", "error",
    "-f", "s16le", "-ar", "44100", "-ac", "2", "-i", raw,
    "-c:a", "alac", m4a,
])
info = json.loads(subprocess.check_output([
    "ffprobe", "-hide_banner", "-show_packets", "-print_format", "json", m4a,
]))
pktinfo = info["packets"][0]
blob = open(m4a, "rb").read()
payload = blob[int(pktinfo["pos"]):int(pktinfo["pos"]) + int(pktinfo["size"])]
if len(payload) < 8:
    raise SystemExit("compressed ALAC payload too small")
# CPE tag, hassize=1, uncompressed/escape bit clear.
bits = "".join(f"{b:08b}" for b in payload[:8])
if int(bits[0:3], 2) != 1:
    raise SystemExit("expected stereo CPE ALAC frame")
if bits[22] != "0":
    raise SystemExit("fixture is not compressed ALAC")
open(os.path.join(workdir, "alac-expect.pcm"), "wb").write(pcm)
open(os.path.join(workdir, "alac-payload.bin"), "wb").write(payload)
try:
    os.unlink(os.path.join(workdir, "out.pcm"))
except FileNotFoundError:
    pass
rtp = bytes([0x80, 0x60, 0x00, 0x02, 0x00, 0x00, 0x00, 0x00,
             0x00, 0x00, 0x00, 0x01]) + payload
s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
s.sendto(rtp, ("127.0.0.1", port))
s.close()
PY
i=0
while [ "$i" -lt 30 ]; do
	[ -s "$WORKDIR/out.pcm" ] && break
	i=$((i + 1))
	sleep 0.1
done
[ -s "$WORKDIR/out.pcm" ] || fail "compressed ALAC sink empty"
python3 - "$WORKDIR/out.pcm" "$WORKDIR/alac-expect.pcm" <<'PY'
import sys
got = open(sys.argv[1], "rb").read()
exp = open(sys.argv[2], "rb").read()
if len(got) < 8 or len(exp) < 8:
    raise SystemExit("compressed PCM too short: got %d expect %d" % (len(got), len(exp)))
if got[:8] != exp[:8]:
    raise SystemExit("compressed ALAC samples mismatch: got %r expect %r" % (got[:8], exp[:8]))
if got[:len(exp)] != exp:
    raise SystemExit("compressed ALAC frame mismatch: got %d bytes expect %d" % (len(got), len(exp)))
PY
pass "compressed ALAC RTP writes expected PCM samples"

python3 - "$SCTRL" <<'PY'
import socket, sys
server_ctrl = int(sys.argv[1])
rx = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
rx.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
rx.bind(("127.0.0.1", 16001))
rx.settimeout(2)
tx = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
req = bytes([0x80, 0x55, 0x00, 0x01, 0x00, 0x02, 0x00, 0x01])
tx.sendto(req, ("127.0.0.1", server_ctrl))
try:
    data, addr = rx.recvfrom(2048)
except socket.timeout:
    raise SystemExit("retransmit reply did not arrive on client control_port 16001")
if len(data) < 4 or (data[1] & 0x7f) != 0x56:
    raise SystemExit("bad retransmit reply: %r" % data[:8])
rx.close()
tx.close()
PY
pass "SETUP stores client control_port"
printf 'sink=null\n' > "$WORKDIR/settings/sendspin.conf"

printf 'PAUSE rtsp://127.0.0.1/1 RTSP/1.0\r\nCSeq: 5\r\nSession: 1\r\n\r\n' > "$WORKDIR/rtsp.req"
out=$(rtsp_file)
printf '%s\n' "$out" | grep -q 'RTSP/1.0 200' || fail "PAUSE: $out"
pass "PAUSE"

printf 'FLUSH rtsp://127.0.0.1/1 RTSP/1.0\r\nCSeq: 6\r\nSession: 1\r\n\r\n' > "$WORKDIR/rtsp.req"
out=$(rtsp_file)
printf '%s\n' "$out" | grep -q 'RTSP/1.0 200' || fail "FLUSH: $out"
pass "FLUSH"

printf 'SET_PARAMETER rtsp://127.0.0.1/1 RTSP/1.0\r\nCSeq: 7\r\nSession: 1\r\nContent-Length: 17\r\n\r\nvolume: -15.000\r\n' > "$WORKDIR/rtsp.req"
out=$(rtsp_file)
printf '%s\n' "$out" | grep -q 'RTSP/1.0 200' || fail "SET_PARAMETER: $out"
pass "SET_PARAMETER"

printf 'GET_PARAMETER rtsp://127.0.0.1/1 RTSP/1.0\r\nCSeq: 8\r\nSession: 1\r\n\r\n' > "$WORKDIR/rtsp.req"
out=$(rtsp_file)
printf '%s\n' "$out" | grep -q 'RTSP/1.0 200' || fail "GET_PARAMETER: $out"
pass "GET_PARAMETER"

printf 'TEARDOWN rtsp://127.0.0.1/1 RTSP/1.0\r\nCSeq: 9\r\nSession: 1\r\n\r\n' > "$WORKDIR/rtsp.req"
out=$(rtsp_file)
printf '%s\n' "$out" | grep -q 'RTSP/1.0 200' || fail "TEARDOWN: $out"
grep -q '^playing=0$' "$AIRPLAY_STATUS" || fail "playing after TEARDOWN"
kill -0 "$DPID" 2>/dev/null || fail "daemon exited on TEARDOWN"
[ -f "$WORKDIR/mdns/airplay.service" ] || fail "mdns removed on TEARDOWN"
pass "TEARDOWN releases amp and keeps daemon"
rtsp_close

# TCP close ends the session.
printf 'ANNOUNCE rtsp://127.0.0.1/1 RTSP/1.0\r\nCSeq: 20\r\nContent-Type: application/sdp\r\nContent-Length: 95\r\n\r\nv=0\r\no=iTunes 1 0 IN IP4 127.0.0.1\r\ns=iTunes\r\nc=IN IP4 127.0.0.1\r\nt=0 0\r\nm=audio 0 RTP/AVP 96\r\n' > "$WORKDIR/rtsp.req"
out=$(rtsp_file)
printf '%s\n' "$out" | grep -q 'RTSP/1.0 200' || fail "ANNOUNCE before close: $out"
printf 'SETUP rtsp://127.0.0.1/1 RTSP/1.0\r\nCSeq: 21\r\nTransport: RTP/AVP/UDP;unicast;mode=record;control_port=16001;timing_port=16002\r\n\r\n' > "$WORKDIR/rtsp.req"
out=$(rtsp_file)
printf '%s\n' "$out" | grep -q 'RTSP/1.0 200' || fail "SETUP before close: $out"
printf 'RECORD rtsp://127.0.0.1/1 RTSP/1.0\r\nCSeq: 22\r\nSession: 1\r\n\r\n' > "$WORKDIR/rtsp.req"
out=$(rtsp_file)
printf '%s\n' "$out" | grep -q 'RTSP/1.0 200' || fail "RECORD before close: $out"
grep -q '^playing=1$' "$AIRPLAY_STATUS" || fail "playing before TCP close"
rtsp_close
i=0
while [ "$i" -lt 20 ]; do
	grep -q '^playing=0$' "$AIRPLAY_STATUS" && break
	i=$((i + 1))
	sleep 0.1
done
grep -q '^playing=0$' "$AIRPLAY_STATUS" || fail "playing after TCP close"
kill -0 "$DPID" 2>/dev/null || fail "daemon exited on TCP close"
[ -f "$WORKDIR/mdns/airplay.service" ] || fail "mdns removed on TCP close"
pass "TCP close ends session and keeps daemon"

# Second RTSP client ends the first session.
printf 'ANNOUNCE rtsp://127.0.0.1/1 RTSP/1.0\r\nCSeq: 23\r\nContent-Type: application/sdp\r\nContent-Length: 95\r\n\r\nv=0\r\no=iTunes 1 0 IN IP4 127.0.0.1\r\ns=iTunes\r\nc=IN IP4 127.0.0.1\r\nt=0 0\r\nm=audio 0 RTP/AVP 96\r\n' > "$WORKDIR/rtsp.req"
out=$(rtsp_file)
printf 'SETUP rtsp://127.0.0.1/1 RTSP/1.0\r\nCSeq: 24\r\nTransport: RTP/AVP/UDP;unicast;mode=record;control_port=16001;timing_port=16002\r\n\r\n' > "$WORKDIR/rtsp.req"
out=$(rtsp_file)
printf 'RECORD rtsp://127.0.0.1/1 RTSP/1.0\r\nCSeq: 25\r\nSession: 1\r\n\r\n' > "$WORKDIR/rtsp.req"
out=$(rtsp_file)
grep -q '^playing=1$' "$AIRPLAY_STATUS" || fail "playing before second client"
python3 - "$PORT" <<'PY'
import socket, sys
s = socket.create_connection(("127.0.0.1", int(sys.argv[1])), 2)
s.sendall(b"OPTIONS * RTSP/1.0\r\nCSeq: 26\r\n\r\n")
s.settimeout(2)
s.recv(4096)
s.close()
PY
i=0
while [ "$i" -lt 20 ]; do
	grep -q '^playing=0$' "$AIRPLAY_STATUS" && break
	i=$((i + 1))
	sleep 0.1
done
grep -q '^playing=0$' "$AIRPLAY_STATUS" || fail "playing after second client"
rtsp_close
pass "second RTSP client ends session"

# L16 with payload type 96.
SDP='v=0\r\no=iTunes 1 0 IN IP4 127.0.0.1\r\ns=iTunes\r\nc=IN IP4 127.0.0.1\r\nt=0 0\r\nm=audio 0 RTP/AVP 96\r\na=rtpmap:96 L16/44100/2\r\n'
LEN=$(printf "$SDP" | wc -c)
printf "ANNOUNCE rtsp://127.0.0.1/1 RTSP/1.0\r\nCSeq: 27\r\nContent-Type: application/sdp\r\nContent-Length: $LEN\r\n\r\n$SDP" > "$WORKDIR/rtsp.req"
out=$(rtsp_file)
printf '%s\n' "$out" | grep -q 'RTSP/1.0 200' || fail "L16 ANNOUNCE: $out"
printf 'SETUP rtsp://127.0.0.1/1 RTSP/1.0\r\nCSeq: 28\r\nTransport: RTP/AVP/UDP;unicast;mode=record;control_port=16001;timing_port=16002\r\n\r\n' > "$WORKDIR/rtsp.req"
out=$(rtsp_file)
SPORT=$(printf '%s\n' "$out" | sed -n 's/.*server_port=\([0-9][0-9]*\).*/\1/p' | head -n 1)
printf 'RECORD rtsp://127.0.0.1/1 RTSP/1.0\r\nCSeq: 29\r\nSession: 1\r\n\r\n' > "$WORKDIR/rtsp.req"
out=$(rtsp_file)
printf '%s\n' "$out" | grep -q 'RTSP/1.0 200' || fail "L16 RECORD: $out"
printf 'sink=%s\n' "$WORKDIR/l16.pcm" > "$WORKDIR/settings/sendspin.conf"
python3 - "$SPORT" <<'PY'
import socket, struct, sys
port = int(sys.argv[1])
payload = struct.pack(">hhhh", 0x1111, 0x2222, 0x3333, 0x4444)
pkt = bytes([0x80, 0x60, 0x00, 0x03, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01]) + payload
s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
s.sendto(pkt, ("127.0.0.1", port))
s.close()
PY
i=0
while [ "$i" -lt 20 ]; do
	[ -s "$WORKDIR/l16.pcm" ] && break
	i=$((i + 1))
	sleep 0.1
done
[ -s "$WORKDIR/l16.pcm" ] || fail "L16 sink empty"
python3 - "$WORKDIR/l16.pcm" <<'PY'
import sys
got = open(sys.argv[1], "rb").read()
# Daemon writes s16le.
expect = bytes([0x11, 0x11, 0x22, 0x22, 0x33, 0x33, 0x44, 0x44])
if got[:8] != expect:
    raise SystemExit("L16 samples mismatch: got %r expect %r" % (got[:8], expect))
PY
pass "L16 PT 96 writes expected PCM samples"
printf 'TEARDOWN rtsp://127.0.0.1/1 RTSP/1.0\r\nCSeq: 30\r\nSession: 1\r\n\r\n' > "$WORKDIR/rtsp.req"
out=$(rtsp_file)
rtsp_close
printf 'sink=null\n' > "$WORKDIR/settings/sendspin.conf"

# Higher source yields the amp while AirPlay owns it.
printf 'order=cast,airplay,sendspin,sonos,linein\n' > "$WORKDIR/settings/priority.conf"
printf 'ANNOUNCE rtsp://127.0.0.1/1 RTSP/1.0\r\nCSeq: 31\r\nContent-Type: application/sdp\r\nContent-Length: 95\r\n\r\nv=0\r\no=iTunes 1 0 IN IP4 127.0.0.1\r\ns=iTunes\r\nc=IN IP4 127.0.0.1\r\nt=0 0\r\nm=audio 0 RTP/AVP 96\r\n' > "$WORKDIR/rtsp.req"
out=$(rtsp_file)
printf 'SETUP rtsp://127.0.0.1/1 RTSP/1.0\r\nCSeq: 32\r\nTransport: RTP/AVP/UDP;unicast;mode=record;control_port=16001;timing_port=16002\r\n\r\n' > "$WORKDIR/rtsp.req"
out=$(rtsp_file)
printf 'RECORD rtsp://127.0.0.1/1 RTSP/1.0\r\nCSeq: 33\r\nSession: 1\r\n\r\n' > "$WORKDIR/rtsp.req"
out=$(rtsp_file)
printf '%s\n' "$out" | grep -q 'RTSP/1.0 200' || fail "RECORD before yield: $out"
grep -q '^playing=1$' "$AIRPLAY_STATUS" || fail "playing before yield"
printf 'playing=1\n' > "$CAST_STATUS"
i=0
while [ "$i" -lt 20 ]; do
	grep -q '^playing=0$' "$AIRPLAY_STATUS" && break
	i=$((i + 1))
	sleep 0.1
done
grep -q '^playing=0$' "$AIRPLAY_STATUS" || fail "AirPlay did not yield to Cast"
pass "yield amp when higher source becomes active"
printf 'TEARDOWN rtsp://127.0.0.1/1 RTSP/1.0\r\nCSeq: 34\r\nSession: 1\r\n\r\n' > "$WORKDIR/rtsp.req"
out=$(rtsp_file)
rtsp_close
rm -f "$CAST_STATUS"
printf 'order=sendspin,airplay,cast,sonos,linein\n' > "$WORKDIR/settings/priority.conf"

# SendSpin starting later must preempt AirPlay on the default order.
printf 'ANNOUNCE rtsp://127.0.0.1/1 RTSP/1.0\r\nCSeq: 40\r\nContent-Type: application/sdp\r\nContent-Length: 95\r\n\r\nv=0\r\no=iTunes 1 0 IN IP4 127.0.0.1\r\ns=iTunes\r\nc=IN IP4 127.0.0.1\r\nt=0 0\r\nm=audio 0 RTP/AVP 96\r\n' > "$WORKDIR/rtsp.req"
out=$(rtsp_file)
printf 'SETUP rtsp://127.0.0.1/1 RTSP/1.0\r\nCSeq: 41\r\nTransport: RTP/AVP/UDP;unicast;mode=record;control_port=16001;timing_port=16002\r\n\r\n' > "$WORKDIR/rtsp.req"
out=$(rtsp_file)
printf 'RECORD rtsp://127.0.0.1/1 RTSP/1.0\r\nCSeq: 42\r\nSession: 1\r\n\r\n' > "$WORKDIR/rtsp.req"
out=$(rtsp_file)
printf '%s\n' "$out" | grep -q 'RTSP/1.0 200' || fail "RECORD before SendSpin yield: $out"
grep -q '^playing=1$' "$AIRPLAY_STATUS" || fail "playing before SendSpin yield"
printf 'playing=1\n' > "$SENDSPIN_STATUS"
i=0
while [ "$i" -lt 20 ]; do
	grep -q '^playing=0$' "$AIRPLAY_STATUS" && break
	i=$((i + 1))
	sleep 0.1
done
grep -q '^playing=0$' "$AIRPLAY_STATUS" || fail "AirPlay did not yield to SendSpin"
pass "yield amp when SendSpin starts later"
printf 'TEARDOWN rtsp://127.0.0.1/1 RTSP/1.0\r\nCSeq: 43\r\nSession: 1\r\n\r\n' > "$WORKDIR/rtsp.req"
out=$(rtsp_file)
rtsp_close
printf 'playing=0\n' > "$SENDSPIN_STATUS"

# Truncated ALAC after RECORD ends the session.
printf 'ANNOUNCE rtsp://127.0.0.1/1 RTSP/1.0\r\nCSeq: 44\r\nContent-Type: application/sdp\r\nContent-Length: 95\r\n\r\nv=0\r\no=iTunes 1 0 IN IP4 127.0.0.1\r\ns=iTunes\r\nc=IN IP4 127.0.0.1\r\nt=0 0\r\nm=audio 0 RTP/AVP 96\r\n' > "$WORKDIR/rtsp.req"
out=$(rtsp_file)
printf 'SETUP rtsp://127.0.0.1/1 RTSP/1.0\r\nCSeq: 45\r\nTransport: RTP/AVP/UDP;unicast;mode=record;control_port=16001;timing_port=16002\r\n\r\n' > "$WORKDIR/rtsp.req"
out=$(rtsp_file)
SPORT=$(printf '%s\n' "$out" | sed -n 's/.*server_port=\([0-9][0-9]*\).*/\1/p' | head -n 1)
[ -n "$SPORT" ] || fail "SETUP server_port missing before decode fail: $out"
printf 'RECORD rtsp://127.0.0.1/1 RTSP/1.0\r\nCSeq: 46\r\nSession: 1\r\n\r\n' > "$WORKDIR/rtsp.req"
out=$(rtsp_file)
printf '%s\n' "$out" | grep -q 'RTSP/1.0 200' || fail "RECORD before decode fail: $out"
grep -q '^playing=1$' "$AIRPLAY_STATUS" || fail "playing before decode fail"
python3 - "$SPORT" <<'PY'
import socket, sys
port = int(sys.argv[1])
# Valid RTP header with a truncated ALAC payload.
pkt = bytes([0x80, 0x60, 0x00, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x20])
s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
s.sendto(pkt, ("127.0.0.1", port))
s.close()
PY
i=0
while [ "$i" -lt 20 ]; do
	grep -q '^playing=0$' "$AIRPLAY_STATUS" && break
	i=$((i + 1))
	sleep 0.1
done
grep -q '^playing=0$' "$AIRPLAY_STATUS" || fail "playing after ALAC decode failure"
grep -q '^error=$' "$AIRPLAY_STATUS" && fail "error empty after ALAC decode failure"
grep -q '^error=.\+' "$AIRPLAY_STATUS" || fail "error missing after ALAC decode failure"
kill -0 "$DPID" 2>/dev/null || fail "daemon exited on decode failure"
[ -f "$WORKDIR/mdns/airplay.service" ] || fail "mdns removed on decode failure"
pass "ALAC decode failure ends session"
printf 'TEARDOWN rtsp://127.0.0.1/1 RTSP/1.0\r\nCSeq: 47\r\nSession: 1\r\n\r\n' > "$WORKDIR/rtsp.req"
out=$(rtsp_file)
rtsp_close

# AirPlay taking the amp from Cast must mute/stop Cast.
python3 - "$ZP100D_SOCK" "$WORKDIR/zp.cmds" <<'PY' &
import os, socket, sys, time
path, log = sys.argv[1], sys.argv[2]
try:
    os.unlink(path)
except FileNotFoundError:
    pass
s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
s.bind(path)
s.listen(8)
s.settimeout(20)
deadline = time.time() + 15
open(log, "w").close()
while time.time() < deadline:
    try:
        c, _ = s.accept()
    except socket.timeout:
        break
    data = c.recv(256)
    if data.startswith(b"status"):
        c.sendall(b'{"ok":true,"linein_connected":false,"input":"sendspin","playing":false,"input_playing":"","mute":false}\n')
    else:
        with open(log, "a") as fp:
            fp.write(data.decode("utf-8", "replace"))
        c.sendall(b'{"ok":true}\n')
    c.close()
s.close()
PY
ZPID=$!
sleep 0.2
printf 'playing=1\n' > "$CAST_STATUS"
printf 'ANNOUNCE rtsp://127.0.0.1/1 RTSP/1.0\r\nCSeq: 35\r\nContent-Type: application/sdp\r\nContent-Length: 95\r\n\r\nv=0\r\no=iTunes 1 0 IN IP4 127.0.0.1\r\ns=iTunes\r\nc=IN IP4 127.0.0.1\r\nt=0 0\r\nm=audio 0 RTP/AVP 96\r\n' > "$WORKDIR/rtsp.req"
out=$(rtsp_file)
printf 'SETUP rtsp://127.0.0.1/1 RTSP/1.0\r\nCSeq: 36\r\nTransport: RTP/AVP/UDP;unicast;mode=record;control_port=16001;timing_port=16002\r\n\r\n' > "$WORKDIR/rtsp.req"
out=$(rtsp_file)
printf 'RECORD rtsp://127.0.0.1/1 RTSP/1.0\r\nCSeq: 37\r\nSession: 1\r\n\r\n' > "$WORKDIR/rtsp.req"
out=$(rtsp_file)
printf '%s\n' "$out" | grep -q 'RTSP/1.0 200' || fail "RECORD take from Cast: $out"
grep -q 'set_mute 1' "$WORKDIR/zp.cmds" || fail "take_amp did not mute Cast: $(cat "$WORKDIR/zp.cmds")"
pass "take_amp mutes Cast owner"
printf 'TEARDOWN rtsp://127.0.0.1/1 RTSP/1.0\r\nCSeq: 38\r\nSession: 1\r\n\r\n' > "$WORKDIR/rtsp.req"
out=$(rtsp_file)
rtsp_close
kill "$ZPID" 2>/dev/null || true
wait "$ZPID" 2>/dev/null || true
ZPID=""
rm -f "$CAST_STATUS"

# Taking the amp from a live Cast session on a non-null sink must stop Cast.
CAST_SRC="$ROOT/../../../package/zp100-cast/src"
CAST_BIN="$WORKDIR/zp100-cast"
make -C "$CAST_SRC" HOST=1 clean
MBEDTLS_CFLAGS="-I$MBEDTLS_HOST/include" \
MBEDTLS_LIBS="-L$MBEDTLS_HOST/lib -lmbedtls -lmbedx509 -lmbedcrypto" \
	make -C "$CAST_SRC" HOST=1 zp100-cast
cp "$CAST_SRC/zp100-cast" "$CAST_BIN"
printf 'enabled=1\nname=Project Phoenix\n' > "$WORKDIR/settings/cast.conf"
printf 'sink=%s\n' "$WORKDIR/cast.pcm" > "$WORKDIR/settings/sendspin.conf"
mkdir -p "$WORKDIR/cast-mdns" "$WORKDIR/cast-settings" "$WORKDIR/www"
python3 - "$ZP100D_SOCK" "$WORKDIR/zp-cast.cmds" "$CAST_STATUS" <<'PY' &
import os, socket, sys, time
path, log, cast_status = sys.argv[1], sys.argv[2], sys.argv[3]
try:
    os.unlink(path)
except FileNotFoundError:
    pass
s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
s.bind(path)
s.listen(8)
s.settimeout(60)
deadline = time.time() + 55
open(log, "w").close()
while time.time() < deadline:
    try:
        c, _ = s.accept()
    except socket.timeout:
        break
    data = c.recv(256)
    cmd = data.decode("utf-8", "replace").strip()
    playing = "0"
    try:
        for line in open(cast_status):
            if line.startswith("playing="):
                playing = line.split("=", 1)[1].strip()
                break
    except FileNotFoundError:
        playing = "0"
    if data.startswith(b"status"):
        c.sendall(b'{"ok":true,"linein_connected":false,"input":"sendspin","playing":false,"input_playing":"","mute":false}\n')
    else:
        with open(log, "a") as fp:
            fp.write("%s cast_playing=%s\n" % (cmd, playing))
        c.sendall(b'{"ok":true}\n')
    c.close()
s.close()
PY
ZPID=$!
sleep 0.2
python3 - "$WORKDIR/www/tone.wav" <<'PY'
import struct, sys, wave
path = sys.argv[1]
rate = 44100
n = rate * 8
with wave.open(path, "wb") as w:
    w.setnchannels(2)
    w.setsampwidth(2)
    w.setframerate(rate)
    frames = bytearray()
    for i in range(n):
        frames += struct.pack("<hh", 1000, -1000)
    w.writeframes(frames)
PY
python3 -m http.server 18081 --bind 127.0.0.1 --directory "$WORKDIR/www" >"$WORKDIR/http.log" 2>&1 &
HPID=$!
sleep 0.2
CAST_CONF="$WORKDIR/settings/cast.conf" \
CAST_SETTINGS="$WORKDIR/cast-settings" \
CAST_STATUS="$CAST_STATUS" \
CAST_PIDFILE="$WORKDIR/run/zp100-cast.pid" \
CAST_MDNS_DIR="$WORKDIR/cast-mdns" \
CAST_PORT=18009 \
CAST_MEDIA="$WORKDIR/cast-media" \
PRIORITY_CONF="$WORKDIR/settings/priority.conf" \
SENDSPIN_CONF="$WORKDIR/settings/sendspin.conf" \
AIRPLAY_STATUS="$AIRPLAY_STATUS" \
ZP100D_SOCK="$ZP100D_SOCK" \
	"$CAST_BIN" >"$WORKDIR/cast.log" 2>&1 &
CPID=$!
i=0
while [ "$i" -lt 80 ]; do
	[ -f "$CAST_STATUS" ] && grep -q '^running=1$' "$CAST_STATUS" && break
	i=$((i + 1))
	sleep 0.1
done
[ -f "$CAST_STATUS" ] || fail "Cast status missing: $(cat "$WORKDIR/cast.log")"
grep -q '^running=1$' "$CAST_STATUS" || fail "Cast running!=1: $(cat "$WORKDIR/cast.log")"
python3 - 18009 "http://127.0.0.1:18081/tone.wav" "$WORKDIR/cast.sock" <<'PY' &
import json, os, socket, ssl, struct, sys, time
port = int(sys.argv[1])
url = sys.argv[2]
path = sys.argv[3]

def varint(v):
    out = bytearray()
    while v >= 0x80:
        out.append((v & 0x7f) | 0x80)
        v >>= 7
    out.append(v)
    return bytes(out)

def put_str(field, s):
    b = s.encode()
    return varint((field << 3) | 2) + varint(len(b)) + b

def encode(src, dst, ns, payload):
    body = varint((1 << 3) | 0) + varint(0)
    body += put_str(2, src)
    body += put_str(3, dst)
    body += put_str(4, ns)
    body += varint((5 << 3) | 0) + varint(0)
    body += put_str(6, payload)
    return struct.pack(">I", len(body)) + body

ctx = ssl._create_unverified_context()
raw = socket.create_connection(("127.0.0.1", port), 5)
s = ctx.wrap_socket(raw)
s.settimeout(0.5)

def send(ns, payload):
    s.sendall(encode("sender-0", "receiver-0", ns, payload))

send("urn:x-cast:com.google.cast.tp.connection", '{"type":"CONNECT"}')
send("urn:x-cast:com.google.cast.receiver", '{"type":"LAUNCH","requestId":1,"appId":"CC1AD845"}')
load = {
    "type": "LOAD",
    "requestId": 2,
    "autoplay": True,
    "media": {
        "contentId": url,
        "contentType": "audio/wav",
        "streamType": "BUFFERED",
    },
}
send("urn:x-cast:com.google.cast.media", json.dumps(load))
u = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
try:
    os.unlink(path)
except FileNotFoundError:
    pass
u.bind(path)
u.listen(1)
open(path + ".ready", "w").write("1")
while True:
    try:
        s.recv(4096)
    except Exception:
        pass
    u.settimeout(0.2)
    try:
        c, _ = u.accept()
        cmd = c.recv(8)
        c.sendall(b"OK")
        c.close()
        if cmd == b"QUIT":
            break
    except socket.timeout:
        pass
s.close()
u.close()
try:
    os.unlink(path)
except FileNotFoundError:
    pass
PY
CKPID=$!
i=0
while [ "$i" -lt 50 ]; do
	[ -f "$WORKDIR/cast.sock.ready" ] && break
	i=$((i + 1))
	sleep 0.1
done
[ -f "$WORKDIR/cast.sock.ready" ] || fail "Cast client keeper missing"
i=0
while [ "$i" -lt 50 ]; do
	grep -q '^playing=1$' "$CAST_STATUS" && [ -s "$WORKDIR/cast.pcm" ] && break
	i=$((i + 1))
	sleep 0.1
done
grep -q '^playing=1$' "$CAST_STATUS" || fail "Cast not playing before AirPlay take: $(cat "$CAST_STATUS") $(cat "$WORKDIR/cast.log")"
[ -s "$WORKDIR/cast.pcm" ] || fail "Cast sink empty before AirPlay take"
printf 'ANNOUNCE rtsp://127.0.0.1/1 RTSP/1.0\r\nCSeq: 50\r\nContent-Type: application/sdp\r\nContent-Length: 95\r\n\r\nv=0\r\no=iTunes 1 0 IN IP4 127.0.0.1\r\ns=iTunes\r\nc=IN IP4 127.0.0.1\r\nt=0 0\r\nm=audio 0 RTP/AVP 96\r\n' > "$WORKDIR/rtsp.req"
out=$(rtsp_file)
printf 'SETUP rtsp://127.0.0.1/1 RTSP/1.0\r\nCSeq: 51\r\nTransport: RTP/AVP/UDP;unicast;mode=record;control_port=16001;timing_port=16002\r\n\r\n' > "$WORKDIR/rtsp.req"
out=$(rtsp_file)
CMD0=$(wc -l < "$WORKDIR/zp-cast.cmds")
printf 'RECORD rtsp://127.0.0.1/1 RTSP/1.0\r\nCSeq: 52\r\nSession: 1\r\n\r\n' > "$WORKDIR/rtsp.req"
out=$(rtsp_file)
printf '%s\n' "$out" | grep -q 'RTSP/1.0 200' || fail "RECORD take from live Cast: $out"
grep -q '^playing=1$' "$AIRPLAY_STATUS" || fail "AirPlay playing after take from Cast"
SZR1=$(wc -c < "$WORKDIR/cast.pcm")
sleep 0.4
SZR2=$(wc -c < "$WORKDIR/cast.pcm")
[ "$SZR1" = "$SZR2" ] || fail "Cast sink grew after AirPlay RECORD: $SZR1 -> $SZR2"
python3 - "$WORKDIR/zp-cast.cmds" "$CMD0" "$CAST_STATUS" <<'PY'
import sys, time
log, start, cast_status = sys.argv[1], int(sys.argv[2]), sys.argv[3]
deadline = time.time() + 1.0
saw_playing = False
while time.time() < deadline:
    playing = "0"
    try:
        for line in open(cast_status):
            if line.startswith("playing="):
                playing = line.split("=", 1)[1].strip()
                break
    except FileNotFoundError:
        playing = "0"
    cmds = open(log).read().splitlines()[start:]
    unmuted_while_cast = [c for c in cmds if c.startswith("set_mute 0") and "cast_playing=1" in c]
    if unmuted_while_cast:
        raise SystemExit("zp100d unmuted while Cast still playing=1: %s" % unmuted_while_cast)
    if playing == "1":
        saw_playing = True
        if any(c.startswith("set_mute 0") for c in cmds):
            raise SystemExit("zp100d unmuted while Cast still playing=1: %s" % cmds)
    elif saw_playing or playing == "0":
        break
    time.sleep(0.05)
cmds = open(log).read().splitlines()[start:]
unmuted_while_cast = [c for c in cmds if c.startswith("set_mute 0") and "cast_playing=1" in c]
if unmuted_while_cast:
    raise SystemExit("zp100d unmuted while Cast still playing=1: %s" % unmuted_while_cast)
PY
i=0
while [ "$i" -lt 30 ]; do
	grep -q '^playing=0$' "$CAST_STATUS" && break
	i=$((i + 1))
	sleep 0.1
done
grep -q '^playing=0$' "$CAST_STATUS" || fail "Cast still playing after AirPlay took amp: $(cat "$CAST_STATUS")"
SZ1=$(wc -c < "$WORKDIR/cast.pcm")
sleep 0.4
SZ2=$(wc -c < "$WORKDIR/cast.pcm")
[ "$SZ1" = "$SZ2" ] || fail "Cast still writing after AirPlay took amp: $SZ1 -> $SZ2"
pass "take_amp stops Cast on non-null sink"
pass "AirPlay stays muted until Cast yields"
printf 'TEARDOWN rtsp://127.0.0.1/1 RTSP/1.0\r\nCSeq: 53\r\nSession: 1\r\n\r\n' > "$WORKDIR/rtsp.req"
out=$(rtsp_file)
rtsp_close
python3 - "$WORKDIR/cast.sock" <<'PY'
import socket, sys
s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
s.connect(sys.argv[1])
s.sendall(b"QUIT")
s.recv(8)
s.close()
PY
kill "$CKPID" 2>/dev/null || true
wait "$CKPID" 2>/dev/null || true
CKPID=""
kill "$CPID" 2>/dev/null || true
wait "$CPID" 2>/dev/null || true
CPID=""
kill "$HPID" 2>/dev/null || true
wait "$HPID" 2>/dev/null || true
HPID=""
kill "$ZPID" 2>/dev/null || true
wait "$ZPID" 2>/dev/null || true
ZPID=""
rm -f "$CAST_STATUS"
printf 'sink=null\n' > "$WORKDIR/settings/sendspin.conf"
printf 'enabled=0\nname=Project Phoenix\n' > "$WORKDIR/settings/cast.conf"

printf 'name=Kitchen\n' > "$WORKDIR/settings/cast.conf"
i=0
while [ "$i" -lt 30 ]; do
	grep -q 'Kitchen' "$WORKDIR/mdns/airplay.service" && break
	i=$((i + 1))
	sleep 0.2
done
grep -q 'Kitchen' "$WORKDIR/mdns/airplay.service" || fail "mDNS name not rewritten"
pass "rewrite mDNS when shared name changes"

python3 - "$ZP100D_SOCK" <<'PY' &
import os, socket, sys, time
path = sys.argv[1]
try:
    os.unlink(path)
except FileNotFoundError:
    pass
s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
s.bind(path)
s.listen(8)
s.settimeout(30)
deadline = time.time() + 25
while time.time() < deadline:
    try:
        c, _ = s.accept()
    except socket.timeout:
        break
    data = c.recv(256)
    if data.startswith(b"status"):
        c.sendall(b'{"ok":true,"linein_connected":false,"input":"sendspin","playing":true,"input_playing":"sendspin","mute":false}\n')
    else:
        c.sendall(b'{"ok":true}\n')
    c.close()
s.close()
PY
ZPID=$!
sleep 0.2

printf 'RECORD rtsp://127.0.0.1/1 RTSP/1.0\r\nCSeq: 10\r\nSession: 1\r\n\r\n' > "$WORKDIR/rtsp.req"
out=$(rtsp_file)
printf '%s\n' "$out" | grep -q 'RTSP/1.0 453' || fail "priority refuse: $out"
grep -q '^playing=0$' "$AIRPLAY_STATUS" || fail "playing after 453"
pass "RECORD refused when SendSpin owns amp"

kill "$ZPID" 2>/dev/null || true
wait "$ZPID" 2>/dev/null || true
ZPID=""

python3 - "$WORKDIR/rtsp.sock" <<'PY'
import socket, sys
s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
s.connect(sys.argv[1])
s.sendall(b"QUIT")
s.recv(8)
s.close()
PY
kill "$KPID" 2>/dev/null || true
wait "$KPID" 2>/dev/null || true
KPID=""

kill "$DPID"
wait "$DPID" 2>/dev/null || true
DPID=""
[ ! -f "$WORKDIR/mdns/airplay.service" ] || fail "airplay.service left after SIGTERM"
[ ! -f "$WORKDIR/mdns/raop.service" ] || fail "raop.service left after SIGTERM"
pass "SIGTERM removes mdns"

echo "ALL_AIRPLAY_DAEMON_TESTS_PASSED"
