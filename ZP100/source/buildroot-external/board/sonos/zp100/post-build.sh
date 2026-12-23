#!/bin/sh
# board/sonos/zp100/post-build.sh - Buildroot post-build hook (after stripping,
# before the rootfs image is made).
#   /etc/pp-release        the firmware release, ZP100_RELEASE or the UTC build time
#   /etc/pp-apps.versions  the factory version of each updatable app (pp-app)
set -eu
TARGET_DIR=${1:?TARGET_DIR}
HERE="$(CDPATH= cd -- "$(dirname "$0")" && pwd)"
echo "${ZP100_RELEASE:-$(date -u +%Y.%m.%d-%H%M)}" > "$TARGET_DIR/etc/pp-release"
sh "$HERE/app-versions.sh" "$TARGET_DIR" | awk '{ print $1, $2, $3, $4 }' > "$TARGET_DIR/etc/pp-apps.versions"
echo "post-build: release $(cat "$TARGET_DIR/etc/pp-release"), $(wc -l < "$TARGET_DIR/etc/pp-apps.versions") apps versioned"
