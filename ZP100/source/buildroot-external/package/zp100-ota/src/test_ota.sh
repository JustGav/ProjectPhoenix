#!/bin/sh
# Unit & regression test suite for zp100-ota against a real 32 MiB + 1 MiB OOB mock NAND image
set -eu

OTA_BIN="${1:-./zp100-ota}"
LAYOUT="${2:-../../../board/sonos/zp100/rootfs-overlay/etc/zp100-layout.conf}"
WORKDIR="${3:-/tmp/zp100-p2-test/ota-run}"

rm -rf "$WORKDIR"
mkdir -p "$WORKDIR"

NAND="$WORKDIR/mock-32mb.nand"
BUNDLE="$WORKDIR/fw-v2.zp100.ota"
BAD_KERN="$WORKDIR/fw-corrupt-kern.zp100.ota"
BAD_ROOT="$WORKDIR/fw-corrupt-root.zp100.ota"
TRUNC_ROOT="$WORKDIR/fw-trunc-root.zp100.ota"
TRUNC_KERN="$WORKDIR/fw-trunc-kern.zp100.ota"
BAD_HDR="$WORKDIR/fw-bad-hdr.zp100.ota"

python3 - "$NAND" "$BUNDLE" "$BAD_KERN" "$BAD_ROOT" "$TRUNC_ROOT" "$TRUNC_KERN" "$BAD_HDR" <<'PY'
import hashlib, struct, sys

nand_p, good_p, bad_k_p, bad_r_p, trunc_r_p, trunc_k_p, bad_h_p = sys.argv[1:8]
PAGE = 512
OOB = 16
PPB = 32
BLOCKS = 2048

# 1. Create erased 32 MiB + 1 MiB OOB mock NAND (34,603,008 bytes)
buf = bytearray(b"\xff" * (BLOCKS * PPB * (PAGE + OOB)))

def write_page(blk, pg, data, tag0, tag1, gen, bbm=0xFF):
    off = (blk * PPB + pg) * (PAGE + OOB)
    buf[off:off+PAGE] = data.ljust(PAGE, b"\xff")[:PAGE]
    oob = bytearray(b"\xff" * OOB)
    oob[5] = bbm
    oob[8] = tag0
    oob[9] = tag1
    oob[10] = gen & 0xFF
    oob[11] = (gen >> 8) & 0xFF
    buf[off+PAGE:off+PAGE+OOB] = oob

def seed_section(k_start, k_n, r_start, r_n, gen):
    for start, nb, tag_data in ((k_start, k_n, b"KERN0"), (r_start, r_n, b"ROOT0")):
        for b in range(start, start + nb):
            for p in range(PPB):
                is_last = (b == start + nb - 1 and p == PPB - 1)
                if is_last:
                    write_page(b, p, b"\xff" * PAGE, 0x74, 0x19, gen)
                else:
                    write_page(b, p, tag_data, 0x19, 0x74, gen)

# Seed Section 0 (KERNEL0=16..63, ROOT0=64..319) with gen=1; Section 1 erased (invalid)
seed_section(16, 48, 64, 256, 1)
with open(nand_p, "wb") as f:
    f.write(buf)

# 2. Build valid .zp100.ota bundle (ROOT first, then KERNEL)
root_data = (b"SQSH_ROOT_V2_" * 2000)[:24576]   # 24 KiB
kern_data = (b"ZIMG_KERN_V2_" * 1000)[:12288]   # 12 KiB
root_sha = hashlib.sha256(root_data).hexdigest()
kern_sha = hashlib.sha256(kern_data).hexdigest()

hdr = (
    "format=1\n"
    "hw=rincon-zp100\n"
    "layout=stock_printed\n"
    "version=0.2.0-test\n"
    f"root_len={len(root_data)}\n"
    f"root_sha256={root_sha}\n"
    f"kernel_len={len(kern_data)}\n"
    f"kernel_sha256={kern_sha}\n"
).encode()

prefix = b"ZP100OTA" + struct.pack("<I", len(hdr)) + hdr
with open(good_p, "wb") as f:
    f.write(prefix + root_data + kern_data)

# 3. Corrupt kernel checksum (flip 1 byte in kernel payload)
bad_kern = bytearray(kern_data)
bad_kern[100] ^= 0xFF
with open(bad_k_p, "wb") as f:
    f.write(prefix + root_data + bytes(bad_kern))

# 4. Corrupt rootfs checksum (flip 1 byte in root payload)
bad_root = bytearray(root_data)
bad_root[200] ^= 0xFF
with open(bad_r_p, "wb") as f:
    f.write(prefix + bytes(bad_root) + kern_data)

# 5. Truncated mid-root
with open(trunc_r_p, "wb") as f:
    f.write(prefix + root_data[:4096])

# 6. Truncated mid-kernel
with open(trunc_k_p, "wb") as f:
    f.write(prefix + root_data + kern_data[:4096])

# 7. Bad header (wrong magic ZPOT)
with open(bad_h_p, "wb") as f:
    f.write(b"ZPOT" + struct.pack("<III", 1, len(kern_data), len(root_data)) + b"\x00" * 112 + root_data + kern_data)
PY

sec_sha() {
    python3 -c '
import hashlib, sys
p, b0, nb = sys.argv[1], int(sys.argv[2]), int(sys.argv[3])
with open(p, "rb") as f:
    f.seek(b0 * 32 * 528)
    print(hashlib.sha256(f.read(nb * 32 * 528)).hexdigest())
' "$1" "$2" "$3"
}

echo "[1/11] Initial status --json (Section 0 active gen=1, Section 1 erased)"
ST1=$("$OTA_BIN" --json --layout "$LAYOUT" --mock-nand "$NAND" --active-slot 0 status)
echo "$ST1"
python3 -c 'import json,sys; d=json.loads(sys.argv[1]); assert d["active"]==0 and d["selected"]==0 and d["g_next"]==2 and d["pending_commit"] is False and d["sections"][0]["valid"] and d["sections"][0]["gen"]==1 and not d["sections"][1]["valid"]' "$ST1"

# Helper: run one negative bundle test on a fresh copy of initial NAND (Sec0=1, Sec1=erased),
# assert rc=4, Sec0 data+OOB unchanged, Sec1 NOT bootable & pending_commit=false & g_next=2,
# then install valid bundle and assert gen==2 (exact baseline without failure).
run_neg_case() {
    label="$1"
    bad_file="$2"
    mode="$3"   # file | pipe | scrub
    case_nand="$WORKDIR/neg-${label}.nand"
    cp "$NAND" "$case_nand"
    s0_before=$(sec_sha "$case_nand" 16 304)
    s1_before=$(sec_sha "$case_nand" 1709 304)

    # --dry-run must also reject bad bundle with rc=4
    set +e
    "$OTA_BIN" --json --layout "$LAYOUT" --mock-nand "$case_nand" --active-slot 0 flash "$bad_file" --dry-run >/dev/null
    drc=$?
    set -e
    [ "$drc" -eq 4 ] || { echo "FAIL [$label]: --dry-run expected rc=4, got $drc"; exit 1; }

    set +e
    if [ "$mode" = "file" ]; then
        "$OTA_BIN" --json --layout "$LAYOUT" --mock-nand "$case_nand" --active-slot 0 flash "$bad_file" >/dev/null
        rc=$?
    elif [ "$mode" = "pipe" ]; then
        cat "$bad_file" | "$OTA_BIN" --json --layout "$LAYOUT" --mock-nand "$case_nand" --active-slot 0 flash - >/dev/null
        rc=$?
    else
        cat "$bad_file" | TMPDIR=/nonexistent "$OTA_BIN" --json --layout "$LAYOUT" --mock-nand "$case_nand" --active-slot 0 flash - >/dev/null
        rc=$?
    fi
    set -e
    [ "$rc" -eq 4 ] || { echo "FAIL [$label/$mode]: expected rc=4, got $rc"; exit 1; }

    st_after=$("$OTA_BIN" --json --layout "$LAYOUT" --mock-nand "$case_nand" --active-slot 0 status)
    python3 -c '
import json, sys
d = json.loads(sys.argv[1])
assert d["selected"] == 0, f"selected changed: {d}"
assert d["g_next"] == 2, f"g_next shifted from baseline 2: {d}"
assert d["pending_commit"] is False, f"pending_commit must be False: {d}"
assert not d["sections"][1]["valid"], f"Section 1 must NOT be bootable: {d}"
' "$st_after"

    s0_after=$(sec_sha "$case_nand" 16 304)
    [ "$s0_before" = "$s0_after" ] || { echo "FAIL [$label/$mode]: active Section 0 data/OOB modified!"; exit 1; }
    if [ "$mode" != "scrub" ]; then
        s1_after=$(sec_sha "$case_nand" 1709 304)
        [ "$s1_before" = "$s1_after" ] || { echo "FAIL [$label/$mode]: inactive Section 1 was erased before bundle verification!"; exit 1; }
    fi

    # Follow immediately with valid install (no reseed) -> must land on baseline gen=2
    fl=$("$OTA_BIN" --json --layout "$LAYOUT" --mock-nand "$case_nand" --active-slot 0 flash "$BUNDLE")
    python3 -c 'import json,sys; d=json.loads(sys.argv[1]); assert d["target"]==1 and d["g_next"]==2 and d["committed"] is True, d' "$fl"
    s0_final=$(sec_sha "$case_nand" 16 304)
    [ "$s0_before" = "$s0_final" ] || { echo "FAIL [$label/$mode]: active Section 0 modified during follow-up valid install!"; exit 1; }
    echo "  -> [$label/$mode] rejected (rc=4), active untouched, inactive unbootable, follow-up install gen=2 (baseline)"
}

echo "[2/11] Regression: corrupt kernel checksum (file + pipe)"
run_neg_case "corrupt-kern-file" "$BAD_KERN" "file"
run_neg_case "corrupt-kern-pipe" "$BAD_KERN" "pipe"

echo "[3/11] Regression: corrupt rootfs checksum (file + pipe)"
run_neg_case "corrupt-root-file" "$BAD_ROOT" "file"
run_neg_case "corrupt-root-pipe" "$BAD_ROOT" "pipe"

echo "[4/11] Regression: truncated bundle (mid-root + mid-kernel)"
run_neg_case "trunc-root" "$TRUNC_ROOT" "file"
run_neg_case "trunc-kern" "$TRUNC_KERN" "pipe"

echo "[5/11] Regression: bad header (wrong magic ZPOT)"
run_neg_case "bad-hdr" "$BAD_HDR" "file"

echo "[6/11] Regression: mid-stream scrub fallback (pipe + unavailable TMPDIR)"
run_neg_case "scrub-kern" "$BAD_KERN" "scrub"
run_neg_case "scrub-trunc" "$TRUNC_KERN" "scrub"

echo "[7/11] Streaming flash of valid bundle via stdin pipe into inactive Section 1"
SEC0_BEFORE=$(sec_sha "$NAND" 16 304)
FL=$(cat "$BUNDLE" | "$OTA_BIN" --json --layout "$LAYOUT" --mock-nand "$NAND" --active-slot 0 flash -)
echo "$FL"
python3 -c 'import json,sys; d=json.loads(sys.argv[1]); assert d["target"]==1 and d["g_next"]==2 and d["committed"] is True' "$FL"

ST2=$("$OTA_BIN" --json --layout "$LAYOUT" --mock-nand "$NAND" --active-slot 0 status)
python3 -c '
import json,sys
d=json.loads(sys.argv[1])
assert d["selected"]==1 and d["sections"][1]["valid"] and d["sections"][1]["gen"]==2
assert d["sections"][1]["kernel"]["first_tag"]=="0x1974" and d["sections"][1]["kernel"]["last_tag"]=="0x7419"
assert d["sections"][1]["root"]["first_tag"]=="0x1974" and d["sections"][1]["root"]["last_tag"]=="0x7419"
' "$ST2"
SEC0_AFTER=$(sec_sha "$NAND" 16 304)
[ "$SEC0_BEFORE" = "$SEC0_AFTER" ] || { echo "FAIL: Section 0 was modified!"; exit 1; }
echo "  -> Section 0 untouched, Section 1 valid at gen=2 with exact OOB tags"
python3 - "$NAND" <<'PY'
import sys
nand = open(sys.argv[1], "rb").read()
PAGE, RAW = 512, 528

def hamming256(dat):
    rp = [0] * 16
    cp = [0] * 6
    for i, b in enumerate(dat):
        p = b
        p ^= p >> 4
        p ^= p >> 2
        p ^= p >> 1
        if p & 1:
            if i & 0x01: rp[1] ^= 1
            else: rp[0] ^= 1
            if i & 0x02: rp[3] ^= 1
            else: rp[2] ^= 1
            if i & 0x04: rp[5] ^= 1
            else: rp[4] ^= 1
            if i & 0x08: rp[7] ^= 1
            else: rp[6] ^= 1
            if i & 0x10: rp[9] ^= 1
            else: rp[8] ^= 1
            if i & 0x20: rp[11] ^= 1
            else: rp[10] ^= 1
            if i & 0x40: rp[13] ^= 1
            else: rp[12] ^= 1
            if i & 0x80: rp[15] ^= 1
            else: rp[14] ^= 1
        cp[0] ^= bin(b & 0x55).count("1") & 1
        cp[1] ^= bin(b & 0xAA).count("1") & 1
        cp[2] ^= bin(b & 0x33).count("1") & 1
        cp[3] ^= bin(b & 0xCC).count("1") & 1
        cp[4] ^= bin(b & 0x0F).count("1") & 1
        cp[5] ^= bin(b & 0xF0).count("1") & 1
    e0 = (~((rp[15] << 7) | (rp[14] << 6) | (rp[13] << 5) | (rp[12] << 4) |
            (rp[11] << 3) | (rp[10] << 2) | (rp[9] << 1) | rp[8])) & 0xFF
    e1 = (~((rp[7] << 7) | (rp[6] << 6) | (rp[5] << 5) | (rp[4] << 4) |
            (rp[3] << 3) | (rp[2] << 2) | (rp[1] << 1) | rp[0])) & 0xFF
    e2 = (((~((cp[5] << 7) | (cp[4] << 6) | (cp[3] << 5) | (cp[2] << 4) |
              (cp[1] << 3) | (cp[0] << 2))) & 0xFC) | 0x03) & 0xFF
    return bytes((e0, e1, e2))

# Section 1 starts at physical block 1709 in the stock_printed test layout.
checked = 0
for off in range(1709 * 32 * RAW, len(nand), RAW):
    page = nand[off:off + PAGE]
    oob = nand[off + PAGE:off + RAW]
    if oob[8] not in (0x19, 0x74):
        continue
    stored = bytes((oob[0], oob[1], oob[2], oob[3], oob[6], oob[7]))
    calc = hamming256(page[:256]) + hamming256(page[256:])
    if stored != calc:
        raise SystemExit(f"FAIL: stock Hamming mismatch at page {off // RAW}: stored {stored.hex()} calc {calc.hex()}")
    checked += 1
    if checked >= 8:
        break
if checked < 1:
    raise SystemExit("FAIL: no flashed Section 1 page found for ECC check")
print(f"  -> stock Hamming ECC matched on {checked} flashed pages")
PY

echo "[8/11] Rollback & swap from Section 1 (gen=2) -> Section 0 (gen=3) -> Section 1 (gen=4)"
RB=$("$OTA_BIN" --json --layout "$LAYOUT" --mock-nand "$NAND" --active-slot 1 rollback)
echo "$RB"
python3 -c 'import json,sys; d=json.loads(sys.argv[1]); assert d["action"]=="rollback" and d["target"]==0 and d["g_next"]==3' "$RB"
SW=$("$OTA_BIN" --json --layout "$LAYOUT" --mock-nand "$NAND" --active-slot 0 swap)
echo "$SW"
python3 -c 'import json,sys; d=json.loads(sys.argv[1]); assert d["action"]=="swap" and d["target"]==1 and d["g_next"]==4' "$SW"

echo "[9/11] Generation limit 0xFFFF refused (exit 6)"
cp "$NAND" "$WORKDIR/maxgen.nand"
python3 - "$WORKDIR/maxgen.nand" <<'PY'
import sys
p = sys.argv[1]
with open(p, "r+b") as f:
    for blk, pg in ((16, 0), (63, 31), (64, 0), (319, 31)):
        off = (blk * 32 + pg) * 528 + 512 + 10
        f.seek(off)
        f.write(b"\xff\xff")
PY
set +e
"$OTA_BIN" --json --layout "$LAYOUT" --mock-nand "$WORKDIR/maxgen.nand" --active-slot 0 flash "$BUNDLE"
RC=$?
set -e
[ "$RC" -eq 6 ] || { echo "FAIL: expected exit 6 at 0xFFFF, got $RC"; exit 1; }
echo "  -> 0xFFFF cap refused (rc=6)"

echo "[10/11] Unmappable inactive partition refused"
cp "$NAND" "$WORKDIR/badlast.nand"
python3 - "$WORKDIR/badlast.nand" <<'PY'
import sys
p = sys.argv[1]
with open(p, "r+b") as f:
    for blk in range(1756, 2048):
        off = (blk * 32 + 0) * 528 + 512 + 5
        f.seek(off)
        f.write(b"\x00")
PY
set +e
"$OTA_BIN" --json --layout "$LAYOUT" --mock-nand "$WORKDIR/badlast.nand" --active-slot 0 flash "$BUNDLE"
RC=$?
set -e
[ "$RC" -ne 0 ] || { echo "FAIL: expected refusal when inactive partition cannot be mapped, got $RC"; exit 1; }
echo "  -> Unmappable inactive partition refused (rc=$RC)"

echo "[11/11] Bad block inside a PTF_REL partition still selects the inactive slot"
python3 - "$WORKDIR/bad123.nand" "$LAYOUT" <<'PY'
import sys
sys.path.insert(0, "/home/gavan/Gits/Sonos-SendSpin/emu")
import rincon_nand as rn
layout = rn.Layout.load(sys.argv[2], "stock_printed")
chip = rn.make_seed(layout, 9, 8, bad_blocks=(123,))
chip.n.save(sys.argv[1])
PY
STB=$("$OTA_BIN" --json --layout "$LAYOUT" --mock-nand "$WORKDIR/bad123.nand" --active-slot 0 status)
echo "$STB"
python3 -c 'import json,sys; d=json.loads(sys.argv[1]); assert d["sections"][0]["valid"] and d["sections"][0]["gen"]==9 and d["inactive"]==1' "$STB"
"$OTA_BIN" --json --layout "$LAYOUT" --mock-nand "$WORKDIR/bad123.nand" --active-slot 0 --skip-backup-gate flash "$BUNDLE"
STA=$("$OTA_BIN" --json --layout "$LAYOUT" --mock-nand "$WORKDIR/bad123.nand" --active-slot 0 status)
python3 -c 'import json,sys; d=json.loads(sys.argv[1]); assert d["sections"][1]["valid"] and d["sections"][1]["gen"]==10 and d["sections"][0]["gen"]==9' "$STA"
echo "  -> Bad block 123 kept Section 0 valid and flashed Section 1 gen 10"

echo "ALL_ZP100_OTA_TESTS_PASSED"
