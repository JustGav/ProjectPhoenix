#!/usr/bin/env bash
# board/sonos/zp100/post-image.sh — Buildroot post-image hook for Sonos ZP100 (SH-4)
# Reports artifact sizes against the selected ZP100 A/B NAND budget and builds
# ZP100OTA v1 bundles. Default layout remains stock_printed. Set
# ZP100_OTA_LAYOUT=spare_p1 to package the candidate spare-chip P1 table.
# Format accepted by zp100-ota: "ZP100OTA" + u32le(hdr_len) + UTF-8 kv header + ROOT + KERNEL.
set -euo pipefail

BINARIES_DIR="${1:-${BINARIES_DIR:-}}"
[ -d "$BINARIES_DIR" ] || { echo "post-image.sh: BINARIES_DIR not found: $BINARIES_DIR" >&2; exit 1; }

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
LAYOUT_CONF="${ZP100_LAYOUT_CONF:-${SCRIPT_DIR}/rootfs-overlay/etc/zp100-layout.conf}"
OTA_LAYOUT="${ZP100_OTA_LAYOUT:-stock_printed}"
OTA_VERSION="${ZP100_OTA_VERSION:-0.2.0-sh4}"

echo "=== ZP100 SH-4 post-image summary ==="
echo "  layout=${OTA_LAYOUT} conf=${LAYOUT_CONF}"
for f in zImage rootfs.squashfs rootfs.ext2; do
  if [ -f "${BINARIES_DIR}/${f}" ]; then
    sz=$(stat -c %s "${BINARIES_DIR}/${f}")
    printf "  %-18s %10d bytes (%d KiB)\n" "$f" "$sz" $(( (sz + 1023) / 1024 ))
  fi
done

# Create rootfs.img copy for QEMU CF IDE launcher (emu/run-zp100.sh & emu/test-ota-ab.sh)
if [ -f "${BINARIES_DIR}/rootfs.ext2" ]; then
  cp -f "${BINARIES_DIR}/rootfs.ext2" "${BINARIES_DIR}/rootfs.img"
fi

# Package ZP100OTA v1 bundles (ROOT payload first, then KERNEL payload)
if [ -f "${BINARIES_DIR}/zImage" ] && [ -f "${BINARIES_DIR}/rootfs.squashfs" ]; then
  python3 - "${BINARIES_DIR}" "${OTA_LAYOUT}" "${OTA_VERSION}" "${LAYOUT_CONF}" <<'PY'
import hashlib, os, struct, sys

bdir, primary_layout, version, layout_conf = sys.argv[1:5]
with open(os.path.join(bdir, "zImage"), "rb") as f:
    kdata = f.read()
with open(os.path.join(bdir, "rootfs.squashfs"), "rb") as f:
    rdata = f.read()

ksha = hashlib.sha256(kdata).hexdigest()
rsha = hashlib.sha256(rdata).hexdigest()

def load_profile(path, want):
    section = None
    vals = {}
    profiles = set()
    with open(path, encoding="utf-8") as f:
        for raw in f:
            line = raw.split("#", 1)[0].strip()
            if not line:
                continue
            if line.startswith("[") and line.endswith("]"):
                section = line[1:-1].strip()
                profiles.add(section)
                continue
            if section != want or "=" not in line:
                continue
            k, v = line.split("=", 1)
            vals[k.strip()] = v.strip()
    return profiles, vals

profiles, prof = load_profile(layout_conf, primary_layout)
if primary_layout not in profiles:
    raise SystemExit(f"post-image.sh: layout profile {primary_layout!r} not in {layout_conf}")

def slot_usable(vals, key, fallback):
    raw = int(vals.get(key, fallback))
    return raw - 512  # last page reserved for the end tag

def write_bundle(filename, layout):
    hdr = (
        "format=1\n"
        "hw=rincon-zp100\n"
        f"layout={layout}\n"
        f"version={version}\n"
        f"root_len={len(rdata)}\n"
        f"root_sha256={rsha}\n"
        f"kernel_len={len(kdata)}\n"
        f"kernel_sha256={ksha}\n"
    ).encode("utf-8")
    prefix = b"ZP100OTA" + struct.pack("<I", len(hdr))
    out = os.path.join(bdir, filename)
    with open(out, "wb") as f:
        f.write(prefix)
        f.write(hdr)
        f.write(rdata)
        f.write(kdata)
    total = len(prefix) + len(hdr) + len(rdata) + len(kdata)
    print(f"  {filename:34s} {total:10d} bytes (ZP100OTA v1, layout={layout}, kernel={len(kdata)}B, rootfs={len(rdata)}B)")

write_bundle("zp100-firmware.ota", primary_layout)
named = f"zp100-firmware-{primary_layout}.ota"
if named != "zp100-firmware.ota":
    write_bundle(named, primary_layout)
if primary_layout == "stock_printed":
    write_bundle("zp100-firmware-nandsim_32m.ota", "nandsim_32m")
elif primary_layout != "nandsim_32m" and "nandsim_32m" in profiles:
    write_bundle("zp100-firmware-nandsim_32m.ota", "nandsim_32m")

kern_usable = slot_usable(prof, "kernel_slot_bytes", 786432)
root_usable = slot_usable(prof, "root_slot_bytes", 4194304)
print(f"  {primary_layout} usable slots: kernel={kern_usable}B root={root_usable}B")
if len(kdata) > kern_usable:
    print(f"  WARNING: zImage ({len(kdata)}B) exceeds {primary_layout} KERNEL usable cap ({kern_usable}B) by {len(kdata)-kern_usable}B")
else:
    print(f"  zImage fits {primary_layout} KERNEL slot with {kern_usable-len(kdata)}B spare")
if len(rdata) > root_usable:
    print(f"  WARNING: rootfs.squashfs ({len(rdata)}B) exceeds {primary_layout} ROOT usable cap ({root_usable}B) by {len(rdata)-root_usable}B")
else:
    print(f"  rootfs.squashfs fits {primary_layout} ROOT slot with {root_usable-len(rdata)}B spare")
PY
fi

# Copy the release into the ProjectPhoenix checkout (public repo submodule), if present.
PHOENIX_DIR="${PHOENIX_DIR:-${SCRIPT_DIR}/../../../../../ProjectPhoenix}"
if [ "${ZP100_PUBLISH:-1}" != 0 ] && [ -e "${PHOENIX_DIR}/.git" ]; then
  if [ -n "${TARGET_DIR:-}" ] && [ -f "${TARGET_DIR}/etc/pp-release" ]; then
    sh "${SCRIPT_DIR}/publish-phoenix.sh" "${BINARIES_DIR}" "${TARGET_DIR}" "${PHOENIX_DIR}"
  fi
fi
