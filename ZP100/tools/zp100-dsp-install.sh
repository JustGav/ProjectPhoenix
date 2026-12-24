#!/bin/bash
# zp100-dsp-install.sh - put your DSP code on a ZP100 after an install, and start the DSP
#
#   zp100-dsp-install.sh [options] SPEAKER
#
#   SPEAKER          the speaker's address or name, e.g. 192.168.1.60 or pp123456.local
#   --dsp FILE       the DSP code (default: backups/dsp/zp100-dsp.bin in this repo,
#                    or ./zp100-dsp.bin). Make it from your own unit's stock
#                    audiodev.o with tools/zp100-dsp-extract.py.
#   --key FILE       SSH private key whose public half is in the dashboard's
#                    SSH Access card (default: ssh's own choice)
#   --wait SECONDS   how long to keep trying SSH (default 600)
#   --forget-host    drop the speaker's saved host key first. Needed after every
#                    full install, because install0 erases /jffs and the speaker
#                    makes a new host key.
#
# After install0 the speaker has no settings, so add your public key in the
# dashboard's SSH Access card first; this script waits until SSH lets it in.
# It copies the file only if the speaker's copy differs, then starts the DSP
# (restarting it if a different file was already running) and prints its state.
# The DSP code is Sonos code: keep it on your own machines, never publish it.
set -euo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
DSP=""
KEY=""
WAIT=600
FORGET=0
SPEAKER=""
KNOWN="${ZP100_KNOWN_HOSTS:-$HOME/.ssh/zp100_known_hosts}"
REMOTE=/jffs/firmware/zp100-dsp.bin

die() { echo "zp100-dsp-install: $*" >&2; exit 1; }
say() { echo "zp100-dsp-install: $*"; }

while [ $# -gt 0 ]; do
	case "$1" in
		--dsp) DSP="${2:?}"; shift 2 ;;
		--key) KEY="${2:?}"; shift 2 ;;
		--wait) WAIT="${2:?}"; shift 2 ;;
		--forget-host) FORGET=1; shift ;;
		-h|--help) sed -n '2,20p' "$0" | sed 's/^# \{0,1\}//'; exit 0 ;;
		-*) die "unknown option $1" ;;
		*) [ -z "$SPEAKER" ] || die "one speaker at a time"; SPEAKER="$1"; shift ;;
	esac
done
[ -n "$SPEAKER" ] || die "usage: zp100-dsp-install.sh [--dsp FILE] [--key FILE] [--wait S] [--forget-host] SPEAKER"

if [ -z "$DSP" ]; then
	for f in "$HERE/../backups/dsp/zp100-dsp.bin" ./zp100-dsp.bin; do
		[ -f "$f" ] && { DSP="$f"; break; }
	done
fi
[ -n "$DSP" ] && [ -f "$DSP" ] || die "no DSP file; pass --dsp FILE (see tools/zp100-dsp-extract.py)"
size=$(wc -c < "$DSP" | tr -d ' ')
# Same check as the driver: "ZPDSPFW1", then code words, volume and loudness
# table lengths (LE), and exactly that much data (tools/zp100-dsp-extract.py).
[ "$(head -c 8 "$DSP")" = ZPDSPFW1 ] || die "$DSP is not a ZP100 DSP file (no ZPDSPFW1 header; make it with tools/zp100-dsp-extract.py)"
read -r words vn ln <<< "$(od -An -v -t u4 -j 8 -N 4 --endian=little "$DSP") $(od -An -v -t u2 -j 12 -N 4 --endian=little "$DSP")"
need=$(( 16 + 2 * (words + vn + 2 * ln) ))
[ "$size" -eq "$need" ] || die "$DSP is $size bytes but its header says $need; the file is damaged"
sum=$(sha256sum "$DSP" | cut -d' ' -f1)
say "DSP file $DSP ($size bytes, sha256 ${sum:0:16}...)"

mkdir -p "$(dirname "$KNOWN")"
[ "$FORGET" = 1 ] && ssh-keygen -q -f "$KNOWN" -R "$SPEAKER" >/dev/null 2>&1 || true
opts=(-o BatchMode=yes -o ConnectTimeout=10 -o StrictHostKeyChecking=accept-new -o "UserKnownHostsFile=$KNOWN")
[ -n "$KEY" ] && opts+=(-i "$KEY" -o IdentitiesOnly=yes)
rsh() { ssh "${opts[@]}" "root@$SPEAKER" "$@"; }

end=$(( $(date +%s) + WAIT ))
said=0
until err=$(rsh true 2>&1); do
	if printf '%s' "$err" | grep -q 'REMOTE HOST IDENTIFICATION HAS CHANGED'; then
		die "the speaker has a new host key (after an install that is expected); run again with --forget-host"
	fi
	[ "$(date +%s)" -lt "$end" ] || die "no SSH to root@$SPEAKER after ${WAIT}s: $err"
	if [ "$said" = 0 ]; then
		say "waiting for SSH to root@$SPEAKER (add your public key in the dashboard's SSH Access card)"
		said=1
	fi
	sleep 5
done

remote_sum=$(rsh "sha256sum $REMOTE 2>/dev/null | cut -d' ' -f1" || true)
if [ "$remote_sum" = "$sum" ]; then
	say "the speaker already has this DSP file"
	action=start
else
	say "copying it to $REMOTE"
	rsh "mkdir -p ${REMOTE%/*} && cat > $REMOTE.new && chmod 600 $REMOTE.new && mv $REMOTE.new $REMOTE && sync" < "$DSP"
	got=$(rsh "sha256sum $REMOTE | cut -d' ' -f1")
	[ "$got" = "$sum" ] || die "the copy on the speaker does not match (sha256 ${got:0:16}...)"
	# A DSP that is running has the old code loaded: restart it on the new file.
	action=start
	[ -n "$remote_sum" ] && action=restart
fi

rsh "/etc/init.d/S55dsp $action" | sed 's/^/  speaker: /'
state=$(rsh "sed -n 's/^state=//p' /proc/driver/audio/dsp 2>/dev/null" || true)
eq=$(rsh "sed -n 's/^eq=//p' /proc/driver/audio/dsp 2>/dev/null" || true)
[ "$state" = running ] || die "the DSP is not running (state=${state:-none}); see the speaker's console"
say "DSP running on $SPEAKER (eq=${eq:-?})"
