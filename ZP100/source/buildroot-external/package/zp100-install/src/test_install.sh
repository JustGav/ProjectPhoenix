#!/bin/sh
# Host tests for zp100-install against a mock NAND file.
set -eu
SRC=$(CDPATH= cd -- "$(dirname "$0")" && pwd)
make -C "$SRC" clean all
BIN="$SRC/zp100-install"
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT

python3 - "$TMP" <<'PY'
import hashlib, sys
from pathlib import Path

tmp = Path(sys.argv[1])
payload = tmp / "payload"
payload.mkdir()
kernel = b"K" * 1024
rootfs = b"R" * 2048
(payload / "zp100-uart-kernel.bin").write_bytes(kernel)
(payload / "zp100-uart-rootfs.bin").write_bytes(rootfs)
plan = (
    "layout=spare_p1\n"
    "pt_magic=0x653503e4\n"
    "ptf_rel=1\n"
    "part=0,DIAGS,1,0,16\n"
    "part=1,KERNEL0,16,16,128\n"
    "part=2,ROOT0,17,144,320\n"
    "part=3,JFFS,64,464,1101\n"
    "part=4,KERNEL1,16,1565,128\n"
    "part=5,ROOT1,17,1693,320\n"
    "section0=1,2\n"
    "section1=4,5\n"
    "kernel_slot_bytes=2097152\n"
    "root_slot_bytes=5242880\n"
    "kernel_usable=2096640\n"
    "root_usable=5242368\n"
)
(payload / "partition-plan.txt").write_text(plan, encoding="utf-8")
(payload / "manifest.txt").write_text(
    "layout=spare_p1\n"
    f"kernel_len={len(kernel)}\n"
    f"kernel_sha256={hashlib.sha256(kernel).hexdigest()}\n"
    f"root_len={len(rootfs)}\n"
    f"root_sha256={hashlib.sha256(rootfs).hexdigest()}\n"
    f"partition_plan_sha256={hashlib.sha256(plan.encode('utf-8')).hexdigest()}\n",
    encoding="utf-8",
)
nand = bytearray(b"\xff" * 34603008)
# MDP page 0
nand[0:4] = (0xCE10E47D).to_bytes(4, "little")
# bad block 123 marker OOB[5]
off = 123 * 32 * 528 + 512
nand[off + 5] = 0x00
(tmp / "nand.bin").write_bytes(nand)
(tmp / "mdp0.bin").write_bytes(bytes(nand[0:528]))
(tmp / "nand-before-missing-plan.bin").write_bytes(nand)
PY

pass=0
fail=0
check() {
  name=$1
  shift
  if "$@"; then
    echo "PASS $name"
    pass=$((pass + 1))
  else
    echo "FAIL $name"
    fail=$((fail + 1))
  fi
}

if "$BIN" --mock-nand "$TMP/nand.bin" --payload "$TMP/payload" --no-reboot >"$TMP/write.out" 2>&1; then
  if grep -q "install ok" "$TMP/write.out"; then
    echo "PASS write_ok"
    pass=$((pass + 1))
  else
    echo "FAIL write_ok missing install ok"
    fail=$((fail + 1))
  fi
else
  echo "FAIL write_ok"
  cat "$TMP/write.out"
  fail=$((fail + 1))
fi

if python3 - "$TMP" <<'PY'
import sys
from pathlib import Path
tmp = Path(sys.argv[1])
nand = (tmp / "nand.bin").read_bytes()
mdp0 = (tmp / "mdp0.bin").read_bytes()
assert nand[0:528] == mdp0, "MDP page 0 changed"
# logical block 1 is physical 1 because block 123 is later
page = 1 * 32
off = page * 528
assert nand[off:off+4] == (0x653503E4).to_bytes(4, "little"), "table magic missing"
# bad block 123 still marked
bb = 123 * 32 * 528 + 512
assert nand[bb + 5] == 0x00, "bad block 123 unmarked"
print("nand checks ok")
PY
then
  echo "PASS nand_checks"
  pass=$((pass + 1))
else
  echo "FAIL nand_checks"
  fail=$((fail + 1))
fi

# oversized kernel
python3 - "$TMP" <<'PY'
import hashlib, sys
from pathlib import Path
tmp = Path(sys.argv[1])
payload = tmp / "payload"
kernel = b"K" * 2096641
(payload / "zp100-uart-kernel.bin").write_bytes(kernel)
text = (payload / "manifest.txt").read_text(encoding="utf-8").splitlines()
root_len = [l for l in text if l.startswith("root_len=")][0]
root_sha = [l for l in text if l.startswith("root_sha256=")][0]
plan_sha = [l for l in text if l.startswith("partition_plan_sha256=")][0]
(payload / "manifest.txt").write_text(
    "layout=spare_p1\n"
    f"kernel_len={len(kernel)}\n"
    f"kernel_sha256={hashlib.sha256(kernel).hexdigest()}\n"
    f"{root_len}\n{root_sha}\n{plan_sha}\n",
    encoding="utf-8",
)
PY
if "$BIN" --mock-nand "$TMP/nand.bin" --payload "$TMP/payload" --no-reboot >"$TMP/oversize.out" 2>&1; then
  echo "FAIL oversize accepted"
  fail=$((fail + 1))
else
  if grep -q "install ok" "$TMP/oversize.out"; then
    echo "FAIL oversize printed install ok"
    fail=$((fail + 1))
  else
    echo "PASS oversize refused"
    pass=$((pass + 1))
  fi
fi

# hash mismatch
python3 - "$TMP" <<'PY'
import hashlib, sys
from pathlib import Path
tmp = Path(sys.argv[1])
payload = tmp / "payload"
kernel = b"K" * 1024
rootfs = b"R" * 2048
(payload / "zp100-uart-kernel.bin").write_bytes(kernel)
(payload / "zp100-uart-rootfs.bin").write_bytes(rootfs)
plan = (payload / "partition-plan.txt").read_bytes()
(payload / "manifest.txt").write_text(
    "layout=spare_p1\n"
    f"kernel_len={len(kernel)}\n"
    "kernel_sha256=" + ("00" * 32) + "\n"
    f"root_len={len(rootfs)}\n"
    f"root_sha256={hashlib.sha256(rootfs).hexdigest()}\n"
    f"partition_plan_sha256={hashlib.sha256(plan).hexdigest()}\n",
    encoding="utf-8",
)
PY
if "$BIN" --mock-nand "$TMP/nand.bin" --payload "$TMP/payload" --no-reboot >"$TMP/hash.out" 2>&1; then
  echo "FAIL hash mismatch accepted"
  fail=$((fail + 1))
else
  if grep -q "install ok" "$TMP/hash.out"; then
    echo "FAIL hash mismatch printed install ok"
    fail=$((fail + 1))
  else
    echo "PASS hash mismatch refused"
    pass=$((pass + 1))
  fi
fi

# missing partition-plan.txt must refuse before NAND write
python3 - "$TMP" <<'PY'
import hashlib, sys
from pathlib import Path
tmp = Path(sys.argv[1])
payload = tmp / "payload"
kernel = b"K" * 1024
rootfs = b"R" * 2048
(payload / "zp100-uart-kernel.bin").write_bytes(kernel)
(payload / "zp100-uart-rootfs.bin").write_bytes(rootfs)
plan_path = payload / "partition-plan.txt"
plan = plan_path.read_bytes()
(payload / "manifest.txt").write_text(
    "layout=spare_p1\n"
    f"kernel_len={len(kernel)}\n"
    f"kernel_sha256={hashlib.sha256(kernel).hexdigest()}\n"
    f"root_len={len(rootfs)}\n"
    f"root_sha256={hashlib.sha256(rootfs).hexdigest()}\n"
    f"partition_plan_sha256={hashlib.sha256(plan).hexdigest()}\n",
    encoding="utf-8",
)
plan_path.unlink()
# restore original mock NAND so a write would be visible
(tmp / "nand.bin").write_bytes((tmp / "nand-before-missing-plan.bin").read_bytes())
PY
if "$BIN" --mock-nand "$TMP/nand.bin" --payload "$TMP/payload" --no-reboot >"$TMP/missing-plan.out" 2>&1; then
  echo "FAIL missing plan accepted"
  fail=$((fail + 1))
else
  if grep -q "install ok" "$TMP/missing-plan.out"; then
    echo "FAIL missing plan printed install ok"
    fail=$((fail + 1))
  elif ! cmp -s "$TMP/nand.bin" "$TMP/nand-before-missing-plan.bin"; then
    echo "FAIL missing plan changed mock NAND"
    fail=$((fail + 1))
  else
    echo "PASS missing plan refused"
    pass=$((pass + 1))
  fi
fi

# Restore a complete Task 1 payload, including ready.txt, for HTTP fetch tests.
python3 - "$TMP" <<'PY'
import hashlib, sys
from pathlib import Path

tmp = Path(sys.argv[1])
payload = tmp / "payload"
payload.mkdir(exist_ok=True)
kernel = b"K" * 1024
rootfs = b"R" * 2048
(payload / "zp100-uart-kernel.bin").write_bytes(kernel)
(payload / "zp100-uart-rootfs.bin").write_bytes(rootfs)
plan = (
    "layout=spare_p1\n"
    "pt_magic=0x653503e4\n"
    "ptf_rel=1\n"
    "part=0,DIAGS,1,0,16\n"
    "part=1,KERNEL0,16,16,128\n"
    "part=2,ROOT0,17,144,320\n"
    "part=3,JFFS,64,464,1101\n"
    "part=4,KERNEL1,16,1565,128\n"
    "part=5,ROOT1,17,1693,320\n"
    "section0=1,2\n"
    "section1=4,5\n"
    "kernel_slot_bytes=2097152\n"
    "root_slot_bytes=5242880\n"
    "kernel_usable=2096640\n"
    "root_usable=5242368\n"
)
(payload / "partition-plan.txt").write_text(plan, encoding="utf-8")
(payload / "manifest.txt").write_text(
    "layout=spare_p1\n"
    f"kernel_len={len(kernel)}\n"
    f"kernel_sha256={hashlib.sha256(kernel).hexdigest()}\n"
    f"root_len={len(rootfs)}\n"
    f"root_sha256={hashlib.sha256(rootfs).hexdigest()}\n"
    f"partition_plan_sha256={hashlib.sha256(plan.encode('utf-8')).hexdigest()}\n",
    encoding="utf-8",
)
(payload / "ready.txt").write_bytes(b"ready\n")
chip = bytearray(b"\xff" * 34603008)
chip[0:4] = (0xCE10E47D).to_bytes(4, "little")
chip[123 * 32 * 528 + 512 + 5] = 0x00
(tmp / "nand-http.bin").write_bytes(chip)
(tmp / "nand-http-before.bin").write_bytes(chip)
PY

if python3 - "$TMP" "$BIN" <<'PY'
import http.server, os, socketserver, subprocess, sys, threading
from pathlib import Path

tmp = Path(sys.argv[1])
binary = sys.argv[2]
payload = tmp / "payload"
os.chdir(payload)

class Handler(http.server.SimpleHTTPRequestHandler):
    def log_message(self, fmt, *args):
        pass

httpd = socketserver.TCPServer(("127.0.0.1", 0), Handler)
port = httpd.server_address[1]
thread = threading.Thread(target=httpd.serve_forever, daemon=True)
thread.start()
nand = tmp / "nand-http.bin"
nand.write_bytes((tmp / "nand-http-before.bin").read_bytes())
proc = subprocess.run(
    [binary, "--mock-nand", str(nand), "--host", f"http://127.0.0.1:{port}/", "--no-reboot"],
    check=False,
    capture_output=True,
    text=True,
)
httpd.shutdown()
out = proc.stdout + proc.stderr
if proc.returncode != 0 or "install ok" not in proc.stdout:
    sys.stderr.write(out)
    raise SystemExit("http fetch install failed")
print("PASS http fetch install")
PY
then
  pass=$((pass + 1))
else
  echo "FAIL http fetch install"
  fail=$((fail + 1))
fi

if python3 - "$TMP" "$BIN" <<'PY'
import http.server, os, socketserver, subprocess, sys, threading
from pathlib import Path

tmp = Path(sys.argv[1])
binary = sys.argv[2]
payload = tmp / "payload"
ready = payload / "ready.txt"
if ready.exists():
    ready.unlink()
os.chdir(payload)

class Handler(http.server.SimpleHTTPRequestHandler):
    def log_message(self, fmt, *args):
        pass

httpd = socketserver.TCPServer(("127.0.0.1", 0), Handler)
port = httpd.server_address[1]
thread = threading.Thread(target=httpd.serve_forever, daemon=True)
thread.start()
nand = tmp / "nand-http.bin"
before = (tmp / "nand-http-before.bin").read_bytes()
nand.write_bytes(before)
proc = subprocess.run(
    [binary, "--mock-nand", str(nand), "--host", f"http://127.0.0.1:{port}/", "--no-reboot"],
    check=False,
    capture_output=True,
    text=True,
)
httpd.shutdown()
out = proc.stdout + proc.stderr
after = nand.read_bytes()
if proc.returncode == 0 or "install ok" in out or after != before:
    sys.stderr.write(out)
    raise SystemExit("missing ready.txt was not refused before NAND")
print("PASS missing ready refused")
PY
then
  pass=$((pass + 1))
else
  echo "FAIL missing ready refused"
  fail=$((fail + 1))
fi

if python3 - "$TMP" "$BIN" <<'PY'
import http.server, os, socketserver, subprocess, sys, threading
from pathlib import Path

tmp = Path(sys.argv[1])
binary = sys.argv[2]
payload = tmp / "payload"
(payload / "ready.txt").write_bytes(b"not-ready\n")
os.chdir(payload)

class Handler(http.server.SimpleHTTPRequestHandler):
    def log_message(self, fmt, *args):
        pass

httpd = socketserver.TCPServer(("127.0.0.1", 0), Handler)
port = httpd.server_address[1]
thread = threading.Thread(target=httpd.serve_forever, daemon=True)
thread.start()
nand = tmp / "nand-http.bin"
before = (tmp / "nand-http-before.bin").read_bytes()
nand.write_bytes(before)
proc = subprocess.run(
    [binary, "--mock-nand", str(nand), "--host", f"http://127.0.0.1:{port}/", "--no-reboot"],
    check=False,
    capture_output=True,
    text=True,
)
httpd.shutdown()
out = proc.stdout + proc.stderr
after = nand.read_bytes()
if proc.returncode == 0 or "install ok" in out or after != before:
    sys.stderr.write(out)
    raise SystemExit("not-ready host was not refused before NAND")
print("PASS not ready refused")
PY
then
  pass=$((pass + 1))
else
  echo "FAIL not ready refused"
  fail=$((fail + 1))
fi

if python3 - "$TMP" "$BIN" <<'PY'
import os, socket, subprocess, sys, threading, time
from pathlib import Path

tmp = Path(sys.argv[1])
binary = sys.argv[2]
nand = tmp / "nand-http.bin"
before = (tmp / "nand-http-before.bin").read_bytes()
nand.write_bytes(before)

srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
srv.bind(("127.0.0.1", 0))
srv.listen(1)
port = srv.getsockname()[1]
held = []

def silent():
    conn, _addr = srv.accept()
    held.append(conn)
    time.sleep(120)

thread = threading.Thread(target=silent, daemon=True)
thread.start()
env = os.environ.copy()
# Shorter than the production 30s inactivity timeout so the host test
# finishes quickly while still proving a silent peer cannot hang forever.
env["ZP100_HTTP_CONNECT_TIMEOUT"] = "2"
env["ZP100_HTTP_IO_TIMEOUT"] = "2"
try:
    proc = subprocess.run(
        [binary, "--mock-nand", str(nand), "--host", f"http://127.0.0.1:{port}/", "--no-reboot"],
        check=False,
        capture_output=True,
        text=True,
        timeout=8,
        env=env,
    )
except subprocess.TimeoutExpired as exc:
    sys.stderr.write("silent server hung the installer\n")
    if exc.stdout:
        sys.stderr.write(exc.stdout if isinstance(exc.stdout, str) else exc.stdout.decode())
    if exc.stderr:
        sys.stderr.write(exc.stderr if isinstance(exc.stderr, str) else exc.stderr.decode())
    raise SystemExit("silent server fetch did not fail")
finally:
    for conn in held:
        try:
            conn.close()
        except OSError:
            pass
    srv.close()

out = proc.stdout + proc.stderr
after = nand.read_bytes()
if proc.returncode == 0 or "install ok" in out or after != before:
    sys.stderr.write(out)
    raise SystemExit("silent server fetch was not refused before NAND")
print("PASS silent server refused")
PY
then
  pass=$((pass + 1))
else
  echo "FAIL silent server refused"
  fail=$((fail + 1))
fi

if python3 "$SRC/test_jobs.py" >"$TMP/jobs.out" 2>&1; then
  echo "PASS job mode"
  pass=$((pass + 1))
else
  echo "FAIL job mode"
  cat "$TMP/jobs.out"
  fail=$((fail + 1))
fi

echo "passed=$pass failed=$fail"
[ "$fail" -eq 0 ]
echo ALL_ZP100_INSTALL_TESTS_PASSED
