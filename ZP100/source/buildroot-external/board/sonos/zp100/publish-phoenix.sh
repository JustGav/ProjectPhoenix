#!/bin/sh
# publish-phoenix.sh - copy a finished build into the ProjectPhoenix checkout
# (the public repository, a submodule at ProjectPhoenix/ in this repo).
#
#   publish-phoenix.sh [BINARIES_DIR [TARGET_DIR [PHOENIX_DIR]]]
#
# post-image.sh runs it after every hardware build when the submodule is
# checked out (ZP100_PUBLISH=0 turns that off). It only writes files into the
# checkout; committing and pushing are left to a person.
#
#   ZP100/images/    kernel + rootfs for install0, release.txt, SHA256SUMS
#   ZP100/apps/      one binary per app + index.txt (what pp-app reads)
#   ZP100/firmware/  install0.bin (bare-metal NAND installer)
#   ZP100/esp32/     classic ESP32 H-UDI probe firmware
#   ZP100/tools/     payload server, install0 config/boot tools, layout, DSP extract
#   ZP100/source/    what the GPL needs: Buildroot external tree, kernel patches
#                    and configs, BusyBox config, package versions
#
# Nothing from Sonos is published: the DSP code is extracted by each owner
# from their own unit (tools/zp100-dsp-extract.py) and lives on /jffs.
set -eu

HERE="$(CDPATH= cd -- "$(dirname "$0")" && pwd)"
REPO="$(CDPATH= cd -- "$HERE/../../../../.." && pwd)"
BIN="${1:-${BINARIES_DIR:-}}"
TGT="${2:-${TARGET_DIR:-}}"
P="${3:-${PHOENIX_DIR:-$REPO/ProjectPhoenix}}"
Z="$P/ZP100"

die() { echo "publish-phoenix: $*" >&2; exit 1; }
note() { echo "publish-phoenix: $*"; }

[ -d "$BIN" ] || die "BINARIES_DIR not found: $BIN"
[ -d "$TGT" ] || die "TARGET_DIR not found: $TGT"
[ -d "$P" ] || die "ProjectPhoenix checkout not found: $P"
[ -f "$BIN/zImage" ] && [ -f "$BIN/rootfs.squashfs" ] || die "zImage or rootfs.squashfs missing in $BIN"
[ -f "$TGT/etc/pp-release" ] || die "$TGT/etc/pp-release missing (post-build.sh did not run)"
release=$(head -n 1 "$TGT/etc/pp-release")

sums() { (cd "$1" && find . -type f ! -name SHA256SUMS | sed 's|^\./||' | LC_ALL=C sort | xargs sha256sum > SHA256SUMS); }

# ---- images ----
mkdir -p "$Z/images"
rm -f "$Z/images/"*
cp "$BIN/zImage" "$Z/images/zp100-uart-kernel.bin"
cp "$BIN/rootfs.squashfs" "$Z/images/zp100-uart-rootfs.bin"
{
	echo "release=$release"
	echo "layout=stage3ab"
	echo "kernel=zp100-uart-kernel.bin $(wc -c < "$BIN/zImage" | tr -d ' ') bytes"
	echo "rootfs=zp100-uart-rootfs.bin $(wc -c < "$BIN/rootfs.squashfs" | tr -d ' ') bytes"
	echo "built=$(date -u +%Y-%m-%dT%H:%MZ)"
} > "$Z/images/release.txt"
sums "$Z/images"
note "images: release $release"

# ---- apps ----
mkdir -p "$Z/apps"
rm -rf "$Z/apps/bin"
mkdir -p "$Z/apps/bin"
{
	echo "# ProjectPhoenix ZP100 apps. Read by pp-app on the speaker (Apps card, Check for updates)."
	echo "# NAME VERSION SHA256 SIZE PATH   (PATH is relative to this folder)"
	echo "format=1"
	echo "image=$release"
	sh "$HERE/app-versions.sh" "$TGT" | while read -r name ver sha size path; do
		cp "$TGT/$path" "$Z/apps/bin/$name"
		echo "$name $ver $sha $size bin/$name"
	done
} > "$Z/apps/index.txt"
note "apps: $(grep -c '^zp100' "$Z/apps/index.txt") listed in apps/index.txt"

# ---- firmware: install0 ----
mkdir -p "$Z/firmware"
I0="$REPO/firmware/zp100-stage0/build/install0.bin"
if [ -f "$I0" ]; then
	newer=$(find "$REPO/firmware/zp100-stage0/src" "$REPO/firmware/zp100-stage0/include" -newer "$I0" -type f | head -n 1)
	[ -z "$newer" ] || note "WARNING: install0.bin is older than $newer; run make -C firmware/zp100-stage0 install0"
	cp "$I0" "$Z/firmware/install0.bin"
	sums "$Z/firmware"
	note "firmware: install0.bin $(wc -c < "$I0" | tr -d ' ') bytes"
else
	note "WARNING: $I0 not built; firmware/ left as it was"
fi

# ---- esp32: classic ESP32 H-UDI probe ----
E="$REPO/firmware/esp32c3-hudi/build-esp32"
if [ -f "$E/zp100_hudi_c3.bin" ]; then
	mkdir -p "$Z/esp32"
	rm -f "$Z/esp32/"*
	cp "$E/bootloader/bootloader.bin" "$Z/esp32/bootloader.bin"
	cp "$E/partition_table/partition-table.bin" "$Z/esp32/partition-table.bin"
	cp "$E/zp100_hudi_c3.bin" "$Z/esp32/zp100-hudi-esp32.bin"
	sed -e 's|bootloader/bootloader.bin|bootloader.bin|' -e 's|partition_table/partition-table.bin|partition-table.bin|' \
		-e 's|zp100_hudi_c3.bin|zp100-hudi-esp32.bin|' "$E/flash_args" > "$Z/esp32/flash_args"
	sums "$Z/esp32"
	note "esp32: probe firmware from $E"
else
	note "WARNING: no ESP32 build in $E; esp32/ left as it was"
fi

# ---- tools ----
mkdir -p "$Z/tools"
for f in emu/zp100-install-serve.py emu/stage0-config.py emu/zp100-install0-boot.py emu/zp100-layout.conf \
	tools/zp100-dsp-extract.py tools/zp100-dsp-install.sh; do
	[ -f "$REPO/$f" ] && cp "$REPO/$f" "$Z/tools/"
done
chmod 755 "$Z/tools/"*.py "$Z/tools/"*.sh 2>/dev/null || true

# ---- source (GPL) ----
S="$Z/source"
rm -rf "$S"
mkdir -p "$S/buildroot-external"
# Every tracked or new (not ignored) file of the external tree, minus build products.
list_tree() {
	# git knows what is source; without it (e.g. in the build container), take the
	# tree and leave out what .gitignore would (build products, caches).
	if (cd "$REPO" && git -c safe.directory='*' rev-parse --git-dir >/dev/null 2>&1); then
		(cd "$REPO" && git -c safe.directory='*' ls-files --cached --others --exclude-standard build/buildroot)
	else
		(cd "$REPO" && find build/buildroot -type f ! -path '*/__pycache__/*' ! -name '*.pyc' ! -name '*.orig' ! -name '*.rej')
	fi
}
list_tree | while read -r f; do
	[ -f "$REPO/$f" ] || continue
	case "$f" in *.o|*.a|*.so) continue ;; esac
	head -c 4 "$REPO/$f" | grep -q 'ELF' && continue
	mkdir -p "$S/buildroot-external/$(dirname "${f#build/buildroot/}")"
	cp -p "$REPO/$f" "$S/buildroot-external/${f#build/buildroot/}"
done
BUILD_DIR="${BUILD_DIR:-$(dirname "$BIN")/build}"
BASE_DIR="${BASE_DIR:-$(dirname "$BIN")}"
for bb in "$BUILD_DIR"/busybox-*/.config; do [ -f "$bb" ] && cp "$bb" "$S/busybox.config"; done
for lk in "$BUILD_DIR"/linux-[0-9]*/.config; do [ -f "$lk" ] && cp "$lk" "$S/linux.config"; done
{
	echo "# Versions in ProjectPhoenix ZP100 release $release"
	grep -m1 '^# Buildroot' "$BASE_DIR/.config" 2>/dev/null | sed 's/^# //' || true
	echo "Upstream sources: https://buildroot.org/downloads/ and each project's own release archive."
	echo "Kernel patches and the Buildroot external tree used are in buildroot-external/."
	echo
	ls "$BUILD_DIR" 2>/dev/null | grep -E -- '-[0-9v][0-9.]*' | grep -v '^host-' | grep -v '^buildroot-' | LC_ALL=C sort
} > "$S/VERSIONS.txt"
note "source: $(find "$S" -type f | wc -l) files"

note "done. Review, then commit and push from $P"
