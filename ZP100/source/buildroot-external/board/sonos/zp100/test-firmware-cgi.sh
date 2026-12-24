#!/bin/sh
# Host test for /usr/sbin/pp-firmware, /www/cgi-bin/firmware and S96fwhealth: A/B
# whole-firmware updates on the stage3ab layout. Uses the real zp100-ota (built for the
# host, --mock-nand) on a chip written by install0's own code (emu/install0-host.c).
set -eu
ROOT="$(CDPATH= cd -- "$(dirname "$0")" && pwd)"
REPO="$(CDPATH= cd -- "$ROOT/../../../../.." && pwd)"
OV="$ROOT/rootfs-overlay"
TOOL="$OV/usr/sbin/pp-firmware"
CGI="$OV/www/cgi-bin/firmware"
W="${TMPDIR:-/tmp}/zp100-firmware-test"
rm -rf "$W"
mkdir -p "$W/run" "$W/settings" "$W/apps" "$W/tmp" "$W/repo/images" "$W/payload"
fail() { echo "FAIL: $*" >&2; exit 1; }
pass() { echo "PASS: $*"; }
sha() { sha256sum "$1" | cut -d' ' -f1; }

# ---- tools: zp100-ota and install0 for the host ----
S="$REPO/build/buildroot/package/zp100-ota/src"
gcc -Wall -Wextra -Werror -O2 -o "$W/zp100-ota" "$S/zp100-ota.c" "$S/sha256.c"
( cd "$REPO/firmware/zp100-stage0" &&
  gcc -std=gnu11 -O2 -DSTAGE0_HOST -Iinclude -Isrc -Itest -o "$W/install0-host" "$REPO/emu/install0-host.c" \
      src/install0_prog.c src/nand.c src/sha256.c src/libc.c 2>/dev/null )

# ---- a blank chip (MDP magic only), installed with stage3ab ----
python3 - "$W/blank.nand" <<'PY'
import sys
b = bytearray(b"\xff" * (65536 * 528))
b[0:4] = (0xCE10E47D).to_bytes(4, "little")
open(sys.argv[1], "wb").write(b)
PY
head -c 3000 /dev/urandom > "$W/payload/zp100-uart-kernel.bin"
head -c 50000 /dev/urandom > "$W/payload/zp100-uart-rootfs.bin"
python3 "$REPO/emu/zp100-install-serve.py" --payload "$W/payload" --layout "$REPO/emu/zp100-layout.conf" \
    --profile stage3ab --write-manifest >/dev/null
"$W/install0-host" "$W/blank.nand" "$W/chip.nand" "$W/payload" | grep -q 'install0 ok' || fail "install0"

# ---- the repository: release.txt + SHA256SUMS + kernel + rootfs ----
publish() { # RELEASE
	head -c 3100 /dev/urandom > "$W/repo/images/zp100-uart-kernel.bin"
	head -c 52000 /dev/urandom > "$W/repo/images/zp100-uart-rootfs.bin"
	{
		echo "release=$1"
		echo "layout=stage3"
		echo "kernel=zp100-uart-kernel.bin $(wc -c < "$W/repo/images/zp100-uart-kernel.bin" | tr -d ' ') bytes"
		echo "rootfs=zp100-uart-rootfs.bin $(wc -c < "$W/repo/images/zp100-uart-rootfs.bin" | tr -d ' ') bytes"
	} > "$W/repo/images/release.txt"
	( cd "$W/repo/images" && sha256sum zp100-uart-kernel.bin zp100-uart-rootfs.bin release.txt > SHA256SUMS )
}
cat > "$W/pp-app" <<'EOF'
#!/bin/sh
[ "$1" = repo ] && echo '{"ok":true,"repo":"JustGav/ProjectPhoenix","base":"https://raw.githubusercontent.com/JustGav/ProjectPhoenix/main/ZP100"}'
EOF
cat > "$W/pp-fetch" <<EOF
#!/bin/sh
while [ \$# -gt 2 ]; do shift; done
echo "\$1" >> "$W/fetch.log"
[ -n "\${FAKE_FETCH_RC:-}" ] && { echo "fake failure" >&2; exit \$FAKE_FETCH_RC; }
f="$W/repo/\${1#*/ZP100/}"
[ -f "\$f" ] || { echo "HTTP 404" >&2; exit 5; }
cp "\$f" "\$2"
EOF
cat > "$W/reboot" <<EOF
#!/bin/sh
echo reboot >> "$W/reboots"
EOF
chmod 755 "$W/pp-app" "$W/pp-fetch" "$W/reboot"
printf 'dev:    size   erasesize  name\nmtd0: 00180000 00004000 "KERNEL0"\nmtd1: 00600000 00004000 "ROOT0"\nmtd2: 00200000 00004000 "JFFS"\nmtd3: 00180000 00004000 "KERNEL1"\nmtd4: 00600000 00004000 "ROOT1"\nmtd5: 00800000 00004000 "APPS"\nmtd6: 00600000 00004000 "rootfs"\n' > "$W/mtd-ab"
printf 'dev:    size   erasesize  name\nmtd0: 00180000 00004000 "KERNEL0"\nmtd1: 00600000 00004000 "ROOT0"\nmtd2: 00200000 00004000 "JFFS"\nmtd3: 00010000 00004000 "RECOVERY"\nmtd4: 00800000 00004000 "APPS"\n' > "$W/mtd-s3"
echo "MemAvailable:   65536 kB" > "$W/meminfo"
echo 2026.12.23-1941 > "$W/release"
echo 0 > "$W/boot_section"

export PP_SETTINGS="$W/settings" PP_RUN_DIR="$W/run" PP_OTA_BIN="$W/zp100-ota" \
	PP_OTA_ARGS="--layout $REPO/emu/zp100-layout.conf --profile stage3ab --mock-nand $W/chip.nand --skip-backup-gate" \
	ZP100_BOOT_SECTION_FILE="$W/boot_section" PP_BOOT_SECTION="$W/boot_section" \
	PP_APP_BIN="$W/pp-app" PP_FETCH_BIN="$W/pp-fetch" PP_RELEASE_FILE="$W/release" PP_PROC_MTD="$W/mtd-ab" \
	PP_MEMINFO="$W/meminfo" PP_APPS_DIR="$W/apps" PP_FW_TMP="$W/tmp" PP_REBOOT_CMD="$W/reboot" \
	PP_FIRMWARE_BIN="$TOOL" PP_FW_HEALTH_WAIT=1

run() { # method query [origin]
	REQUEST_METHOD="$1" QUERY_STRING="$2" CONTENT_LENGTH=0 HTTP_HOST=zp100.test \
		HTTP_ORIGIN="${3:-http://zp100.test}" sh "$CGI" < /dev/null
}

# ---- status ----
out=$(sh "$TOOL" status)
printf '%s' "$out" | grep -q '"layout":"stage3ab","ab":true,"running":0,"release":"2026.12.23-1941"' || fail "status: $out"
printf '%s' "$out" | grep -q '"sections":\[{"section":0,"valid":true,"gen":2,"release":"2026.12.23-1941"},{"section":1,"valid":false,"gen":0,"release":""}\]' || fail "sections: $out"
printf '%s' "$out" | grep -q '"reboot_pending":false' || fail "reboot_pending: $out"
run GET "" | grep -q '^Status: 200' || fail "CGI GET"
pass "status reports the stage3ab layout, the running section and both sections"

# ---- check ----
publish 2026.12.23-1941
sh "$TOOL" check | grep -q '"available":"2026.12.23-1941","newer":false' || fail "equal release"
publish 2026.12.24-0900
out=$(run GET "action=check")
printf '%s' "$out" | grep -q '"available":"2026.12.24-0900","newer":true' || fail "check: $out"
pass "check compares the repository's release with the running one"

# ---- a tampered download changes nothing ----
cp "$W/chip.nand" "$W/chip.before"
printf 'x' >> "$W/repo/images/zp100-uart-rootfs.bin"
out=$(sh "$TOOL" update --no-reboot || true)
printf '%s' "$out" | grep -q '"error":"checksum_mismatch"' || fail "tampered: $out"
cmp -s "$W/chip.nand" "$W/chip.before" || fail "NAND written after a checksum mismatch"
[ -e "$W/settings/firmware-trial" ] && fail "trial after a failed download"
ls "$W/tmp" | grep -q . && fail "download left in tmp"
pass "a download that does not match SHA256SUMS is refused before NAND is touched"

# ---- update: section 1 at generation 3, trial, reboot pending ----
publish 2026.12.24-0900
out=$(sh "$TOOL" update --no-reboot)
printf '%s' "$out" | grep -q '"ok":true,"release":"2026.12.24-0900","section":1,"gen":3,"reboot":false' || fail "update: $out"
out=$(sh "$TOOL" status)
printf '%s' "$out" | grep -q '"reboot_pending":true' || fail "reboot pending: $out"
printf '%s' "$out" | grep -q '{"section":1,"valid":true,"gen":3,"release":"2026.12.24-0900"}' || fail "section 1: $out"
printf '%s' "$out" | grep -q '"trial":{"section":1,"release":"2026.12.24-0900","boots":0}' || fail "trial: $out"
ls "$W/tmp" | grep -q . && fail "download left in tmp"
pass "update writes the other section at the next generation and starts a trial"

# ---- reboot into it; S96fwhealth counts the boot and confirms it ----
echo 1 > "$W/boot_section"; echo 2026.12.24-0900 > "$W/release"
PP_FW_TRIAL="$W/settings/firmware-trial" sh "$OV/etc/init.d/S96fwhealth" start | grep -q 'trial boot 1 of 3' || fail "boot-check"
sh "$TOOL" status | grep -q '"boots":1' || fail "boots not counted"
sh "$TOOL" confirm | grep -q '"trial":false' || fail "confirm"
[ -e "$W/settings/firmware-trial" ] && fail "trial kept after confirm"
sh "$TOOL" status | grep -q '"running":1,"release":"2026.12.24-0900"' || fail "running 1"
pass "the new section boots on trial and a healthy boot keeps it"

# ---- a new release that never settles: three trial boots, then rollback ----
publish 2026.12.25-0900
sh "$TOOL" update --no-reboot | grep -q '"section":0,"gen":4' || fail "second update"
echo 0 > "$W/boot_section"; echo 2026.12.25-0900 > "$W/release"
for n in 1 2 3; do sh "$TOOL" boot-check | grep -q "trial boot $n of 3" || fail "trial boot $n"; done
: > "$W/reboots"
out=$(sh "$TOOL" boot-check)
printf '%s' "$out" | grep -q 'rolling back' || fail "no rollback after three boots: $out"
grep -q reboot "$W/reboots" || fail "rollback did not reboot"
[ -e "$W/settings/firmware-trial" ] && fail "trial kept after rollback"
st=$("$W/zp100-ota" $PP_OTA_ARGS --json status)
printf '%s' "$st" | grep -q '"selected":1' || fail "rollback did not make section 1 boot: $st"
printf '%s' "$st" | grep -q '{"id":1,"valid":true,"gen":5' || fail "section 1 generation: $st"
grep -q 'rebooted 3 times without settling; rolling back' "$W/apps/firmware.log" || fail "log"
pass "a release that never settles rolls back to the previous section after three boots"

# ---- the trial section never booted (Rincon refused it) ----
printf 'section=0\nrelease=x\nfrom=1\nboots=0\n' > "$W/settings/firmware-trial"
echo 1 > "$W/boot_section"
sh "$TOOL" boot-check | grep -q 'did not boot' || fail "refused section"
[ -e "$W/settings/firmware-trial" ] && fail "trial kept for a section that did not boot"
pass "a trial whose section did not boot is dropped"

# ---- no boot_section attribute: zp100-ota's detection stands in ----
PP_BOOT_SECTION="$W/none" sh "$TOOL" status | grep -q '"running":1' || fail "fallback running section"
pass "without the kernel's boot_section attribute the running section still comes from zp100-ota"

# ---- rollback from the dashboard; refusals ----
out=$(run POST "action=rollback")
printf '%s' "$out" | grep -q '"ok":true,"section":0' || fail "CGI rollback: $out"
run POST "action=rollback" http://evil.test | grep -q origin_check_failed || fail "cross-origin"
run POST "action=update" http://evil.test | grep -q origin_check_failed || fail "cross-origin update"
sh "$TOOL" update --no-reboot | grep -q '"error":"not_newer"' || fail "not newer"
FAKE_FETCH_RC=8 sh "$TOOL" check | grep -q clock_not_set || fail "clock"
PP_PROC_MTD="$W/mtd-s3" sh "$TOOL" status | grep -q '"layout":"stage3","ab":false' || fail "stage3 status"
PP_PROC_MTD="$W/mtd-s3" sh "$TOOL" update --no-reboot | grep -q needs_ab_layout || fail "stage3 update"
out=$(PP_PROC_MTD="$W/mtd-s3" run POST "action=update")
printf '%s' "$out" | grep -q '^Status: 400' || fail "CGI stage3 update: $out"
pass "rollback works from the dashboard; cross-origin, stale, offline and stage3 requests are refused"

# ---- the CGI runs the update in the background ----
publish 2026.12.26-0900
echo 0 > "$W/boot_section"; echo 2026.12.25-0900 > "$W/release"
: > "$W/reboots"
run POST "action=update" | grep -q '"started":true' || fail "CGI update"
for _ in $(seq 60); do grep -q reboot "$W/reboots" 2>/dev/null && break; sleep 0.5; done
grep -q reboot "$W/reboots" || fail "background update did not finish: $(cat "$W/run/pp-firmware.result")"
grep -q '"release":"2026.12.26-0900","section":1' "$W/run/pp-firmware.result" || fail "result: $(cat "$W/run/pp-firmware.result")"
pass "the dashboard starts the update in the background and it reboots when done"

echo "ALL_FIRMWARE_CGI_TESTS_PASSED"
