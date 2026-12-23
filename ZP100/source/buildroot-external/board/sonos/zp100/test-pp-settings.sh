#!/bin/sh
# Host checks: JFFS mount at /jffs and app settings under /jffs/pp-settings.
set -eu

ROOT="$(CDPATH= cd -- "$(dirname "$0")" && pwd)"
OVER="$ROOT/rootfs-overlay"
fail() { echo "FAIL: $*" >&2; exit 1; }
pass() { echo "PASS: $*"; }

need() {
	[ -e "$1" ] || fail "missing $1"
}

need "$OVER/etc/init.d/S40jffs"
need "$OVER/jffs"
grep -q ' /jffs ' "$OVER/etc/init.d/S40jffs" || fail "S40jffs does not mount /jffs"
grep -q 'jffs2' "$OVER/etc/init.d/S40jffs" || fail "S40jffs does not mount jffs2"
grep -q '/jffs/pp-settings' "$OVER/etc/init.d/S40jffs" || fail "S40jffs does not create /jffs/pp-settings"
pass "S40jffs mounts /jffs and creates pp-settings"

for f in \
	www/cgi-bin/sendspin \
	www/cgi-bin/apikey \
	www/cgi-bin/api \
	www/cgi-bin/login \
	www/cgi-bin/passwd \
	www/cgi-bin/dsp \
	www/cgi-bin/wifi \
	www/cgi-bin/priority \
	www/cgi-bin/cast \
	www/cgi-bin/airplay \
	www/cgi-bin/sonos \
	www/cgi-bin/name \
	etc/init.d/S70sendspin \
	etc/init.d/S72cast \
	etc/init.d/S73airplay \
	etc/init.d/S74sonos \
	etc/init.d/S45wifi
do
	grep -q '/jffs/pp-settings' "$OVER/$f" || fail "$f does not use /jffs/pp-settings"
	if grep -q '/etc/sendspin.conf\|/etc/zp100-api.key\|/etc/zp100-admin.pass' "$OVER/$f"; then
		fail "$f still defaults to /etc settings"
	fi
done
pass "app settings default to /jffs/pp-settings"

grep -q 'CONFIG_JFFS2_FS=y' "$ROOT/linux.config" || fail "linux.config does not enable JFFS2"
pass "kernel config enables JFFS2"

echo "ALL_ZP100_PP_SETTINGS_TESTS_PASSED"
