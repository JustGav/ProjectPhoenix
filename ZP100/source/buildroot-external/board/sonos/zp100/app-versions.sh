#!/bin/sh
# app-versions.sh TARGET_DIR - one line per updatable app in a built rootfs:
#   NAME VERSION SHA256 SIZE PATH
# VERSION is the package version plus the first 8 hex digits of the binary's
# sha256, so two builds of the same package version never look the same.
# Used by post-build.sh (/etc/pp-apps.versions) and publish-phoenix.sh (index).
set -eu
T=${1:?usage: app-versions.sh TARGET_DIR}
PKG="$(CDPATH= cd -- "$(dirname "$0")/../../../package" && pwd)"

mkver() { sed -n "s/^$1_VERSION *= *v\{0,1\}//p" "$PKG/$2" | head -n 1; }

for row in \
	"zp100-sendspin usr/bin/zp100-sendspin SENDSPIN_CPP sendspin-cpp/sendspin-cpp.mk" \
	"zp100-cast usr/bin/zp100-cast ZP100_CAST zp100-cast/zp100-cast.mk" \
	"zp100-airplay usr/bin/zp100-airplay ZP100_AIRPLAY zp100-airplay/zp100-airplay.mk" \
	"zp100-sonos usr/bin/zp100-sonos ZP100_SONOS zp100-sonos/zp100-sonos.mk" \
	"zp100d usr/sbin/zp100d ZP100D zp100d/zp100d.mk"; do
	set -- $row
	f="$T/$2"
	[ -f "$f" ] || continue
	sha=$(sha256sum "$f" | cut -d' ' -f1)
	v=$(mkver "$3" "$4")
	printf '%s %s+%s %s %s %s\n' "$1" "${v:-0}" "$(printf '%s' "$sha" | cut -c1-8)" "$sha" "$(wc -c < "$f" | tr -d ' ')" "$2"
done
