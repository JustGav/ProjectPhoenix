#!/bin/sh
# Host test for /usr/sbin/pp-app and /www/cgi-bin/apps: per-app updates on /apps.
set -eu
ROOT="$(CDPATH= cd -- "$(dirname "$0")" && pwd)"
CGI="$ROOT/rootfs-overlay/www/cgi-bin/apps"
TOOL="$ROOT/rootfs-overlay/usr/sbin/pp-app"
W="${TMPDIR:-/tmp}/zp100-apps-test"
rm -rf "$W"
mkdir -p "$W/apps" "$W/init" "$W/run" "$W/factory/usr/bin" "$W/factory/usr/sbin" "$W/tmp"
fail() { echo "FAIL: $*" >&2; cleanup; exit 1; }
pass() { echo "PASS: $*"; }
cleanup() { for p in "$W"/run/*.pid; do [ -s "$p" ] && kill "$(cat "$p")" 2>/dev/null; done; return 0; }

# A fake SH-4 ELF: header bytes the tool checks, then a marker the fake init reads.
elf() { printf '\177ELF\001\001\001\000\000\000\000\000\000\000\000\000\002\000\052\000%s\n' "$2" > "$1"; chmod 755 "$1"; }

for n in zp100-sendspin zp100-cast zp100-airplay zp100-sonos; do elf "$W/factory/usr/bin/$n" "GOOD-factory"; done
elf "$W/factory/usr/sbin/zp100d" "GOOD-factory"

# Fake init scripts: run the uploaded copy if present, else the factory one. A GOOD
# binary stays up (sleep); a BAD one exits at once. cast is "disabled".
mkinit() {
	cat > "$W/init/$1" <<EOF
#!/bin/sh
name=$2
bin="$W/apps/bin/\$name"; [ -x "\$bin" ] || bin="$W/factory$3"
pid="$W/run/\$name.pid"
echo "\$1 \$(tail -c 13 "\$bin" | tr -d '\n')" >> "$W/init.log"
case "\$1" in
start)
	[ "\$name" = zp100-cast ] && { echo "Starting: disabled"; exit 0; }
	if grep -q GOOD "\$bin"; then sleep 60 & else sh -c 'exit 1' & fi
	echo \$! > "\$pid"; echo OK ;;
stop) [ -s "\$pid" ] && kill "\$(cat "\$pid")" 2>/dev/null; rm -f "\$pid"; echo OK ;;
esac
EOF
	chmod 755 "$W/init/$1"
}
mkinit S70sendspin zp100-sendspin /usr/bin/zp100-sendspin
mkinit S72cast zp100-cast /usr/bin/zp100-cast
mkinit S73airplay zp100-airplay /usr/bin/zp100-airplay
mkinit S74sonos zp100-sonos /usr/bin/zp100-sonos
mkinit S50zp100d zp100d /usr/sbin/zp100d

export PP_APPS_DIR="$W/apps" PP_INIT_DIR="$W/init" PP_RUN_DIR="$W/run" PP_FACTORY_ROOT="$W/factory" \
	PP_APP_HEALTH_WAIT=1 PP_APP_BIN="$TOOL" PP_APP_TMP="$W/tmp"

run() { # method query [bodyfile] [origin]
	body=${3:-/dev/null}
	len=$(wc -c < "$body" | tr -d ' ')
	REQUEST_METHOD="$1" QUERY_STRING="$2" CONTENT_LENGTH="$len" HTTP_HOST=zp100.test \
		HTTP_ORIGIN="${4:-http://zp100.test}" sh "$CGI" < "$body"
}

[ -x "$CGI" ] && [ -x "$TOOL" ] || fail "CGI or tool missing"
"$W/init/S70sendspin" start >/dev/null

out=$(run GET "")
printf '%s' "$out" | grep -q '"partition":true' || fail "partition not seen: $out"
printf '%s' "$out" | grep -q '"name":"zp100-sendspin","source":"factory"' || fail "factory source: $out"
printf '%s' "$out" | grep -q '"name":"zp100d"' || fail "zp100d listed: $out"
printf '%s' "$out" | grep -Eq '"sha256":"[0-9a-f]{64}"' || fail "sha256 shown: $out"
pass "GET lists every app from factory with its sha256"

elf "$W/new-ss" "GOOD-upload1"
: > "$W/init.log"
out=$(run POST "app=zp100-sendspin&action=upload" "$W/new-ss")
printf '%s' "$out" | grep -q '"ok":true' || fail "upload: $out"
printf '%s' "$out" | grep -q '"state":"running"' || fail "not running after upload: $out"
[ "$(sed -n 1p "$W/init.log")" = "stop GOOD-factory" ] || fail "factory not stopped first: $(cat "$W/init.log")"
[ "$(sed -n 2p "$W/init.log")" = "start GOOD-upload1" ] || fail "upload not started: $(cat "$W/init.log")"
cmp -s "$W/new-ss" "$W/apps/bin/zp100-sendspin" || fail "binary not installed"
[ ! -e "$W/apps/prev/zp100-sendspin" ] || fail "factory copy should not be in prev"
run GET "" | grep -q '"name":"zp100-sendspin","source":"uploaded"' || fail "source not uploaded"
[ "$(sh "$TOOL" path zp100-sendspin)" = "$W/apps/bin/zp100-sendspin" ] || fail "path"
pass "upload stops the app, installs it and restarts it"

elf "$W/new-ss2" "GOOD-upload2"
run POST "app=zp100-sendspin&action=upload" "$W/new-ss2" | grep -q '"ok":true' || fail "second upload"
grep -q GOOD-upload1 "$W/apps/prev/zp100-sendspin" || fail "previous upload not kept"
pass "a second upload keeps the previous one"

elf "$W/bad-ss" "BAD-upload3!"
: > "$W/init.log"
out=$(run POST "app=zp100-sendspin&action=upload" "$W/bad-ss")
printf '%s' "$out" | grep -q '"error":"app_did_not_start"' || fail "bad binary accepted: $out"
printf '%s' "$out" | grep -q '"rolled_back":true' || fail "no rollback: $out"
printf '%s' "$out" | grep -q '"state":"running"' || fail "previous not running again: $out"
grep -q GOOD-upload2 "$W/apps/bin/zp100-sendspin" || fail "previous binary not restored"
tail -n 1 "$W/init.log" | grep -q 'start GOOD-upload2' || fail "previous not restarted: $(cat "$W/init.log")"
pass "a binary that does not stay up is rolled back to the previous one"

: > "$W/init.log"
elf "$W/bad-sonos" "BAD-sonos000"
"$W/init/S74sonos" start >/dev/null
out=$(run POST "app=zp100-sonos&action=upload" "$W/bad-sonos")
printf '%s' "$out" | grep -q '"rolled_back":true' || fail "sonos rollback: $out"
[ ! -e "$W/apps/bin/zp100-sonos" ] || fail "bad first upload left in place"
tail -n 1 "$W/init.log" | grep -q 'start GOOD-factory' || fail "factory not restarted"
pass "a bad first upload falls back to the factory copy"

elf "$W/cast" "GOOD-cast001"
out=$(run POST "app=zp100-cast&action=upload" "$W/cast")
printf '%s' "$out" | grep -q '"state":"disabled"' || fail "disabled app: $out"
pass "a disabled app is installed without being started"

out=$(run POST "app=zp100-sendspin&action=reset")
printf '%s' "$out" | grep -q '"ok":true' || fail "reset: $out"
[ ! -e "$W/apps/bin/zp100-sendspin" ] || fail "reset left the upload"
run GET "" | grep -q '"name":"zp100-sendspin","source":"factory"' || fail "not back on factory"
pass "reset returns the app to the factory copy"

printf 'not an elf at all' > "$W/txt"
run POST "app=zp100-airplay&action=upload" "$W/txt" | grep -q 'not_sh4_binary' || fail "non-ELF accepted"
printf '\177ELF\001\001\001\000\000\000\000\000\000\000\000\000\002\000\076\000x' > "$W/x86"
run POST "app=zp100-airplay&action=upload" "$W/x86" | grep -q 'not_sh4_binary' || fail "x86-64 ELF accepted"
run POST "app=zp100-evil&action=upload" "$W/cast" | grep -q 'unknown_app' || fail "unknown app accepted"
run POST "app=../etc&action=upload" "$W/cast" | grep -q 'unknown_app' || fail "path app accepted"
run POST "app=zp100-cast&action=upload" "$W/cast" http://evil.test | grep -q 'origin_check_failed' || fail "cross-origin"
run POST "app=zp100-cast&action=upload" /dev/null | grep -q 'empty_upload' || fail "empty upload"
PP_APP_MAX_BYTES=10 run POST "app=zp100-cast&action=upload" "$W/cast" | grep -q 'bad_size' || fail "oversize"
[ ! -e "$W/apps/bin/zp100-airplay" ] || fail "rejected upload installed"
pass "rejects non-SH-4 files, unknown apps, cross-origin, empty and oversize uploads"

mkdir "$W/run/pp-app.lock"
run POST "app=zp100-sonos&action=reset" | grep -q '"error":"busy"' || fail "lock ignored"
rmdir "$W/run/pp-app.lock"
pass "one update at a time"

PP_APPS_DIR="$W/nope" run GET "" | grep -q '"partition":false' || fail "missing partition"
PP_APPS_DIR="$W/nope" run POST "app=zp100-cast&action=upload" "$W/cast" | grep -q 'no_apps_partition' || fail "upload without partition"
pass "without an APPS partition, uploads are refused and factory apps run"

# ---- updates from a repository index (pp-fetch replaced by a local copy) ----
mkdir -p "$W/repo/apps/bin" "$W/settings"
cat > "$W/fake-fetch" <<EOF
#!/bin/sh
while [ \$# -gt 2 ]; do shift; done
echo "\$1" >> "$W/fetch.log"
[ -n "\${FAKE_FETCH_RC:-}" ] && { echo "fake failure" >&2; exit \$FAKE_FETCH_RC; }
case "\$1" in https://raw.githubusercontent.com/JustGav/ProjectPhoenix/main/ZP100/*) ;; *) echo "HTTP 404" >&2; exit 5 ;; esac
f="$W/repo/\${1#*/ZP100/}"
[ -f "\$f" ] || { echo "HTTP 404" >&2; exit 5; }
cp "\$f" "\$2"
EOF
chmod 755 "$W/fake-fetch"
export PP_FETCH_BIN="$W/fake-fetch" PP_SETTINGS="$W/settings" PP_FACTORY_VERSIONS="$W/versions" PP_RELEASE_FILE="$W/release"
sha() { sha256sum "$1" | cut -d' ' -f1; }
echo 2026.12.23 > "$W/release"
: > "$W/versions"
for n in zp100-sendspin zp100-cast zp100-airplay zp100-sonos; do
	echo "$n 0.1.0+aaaa $(sha "$W/factory/usr/bin/$n") 30" >> "$W/versions"
done
echo "zp100d 0.1.0+bbbb $(sha "$W/factory/usr/sbin/zp100d") 30" >> "$W/versions"
elf "$W/repo/apps/bin/zp100-sendspin" "GOOD-repo002"
{
	echo "format=1"
	echo "image=2026.12.23"
	echo "zp100-sendspin 0.2.0+cccc $(sha "$W/repo/apps/bin/zp100-sendspin") $(wc -c < "$W/repo/apps/bin/zp100-sendspin") bin/zp100-sendspin"
	echo "zp100d 0.1.0+bbbb $(sha "$W/factory/usr/sbin/zp100d") 30 bin/zp100d"
	echo "zp100-airplay 9.9.9 $(sha "$W/repo/apps/bin/zp100-sendspin") 30 ../../etc/passwd"
} > "$W/repo/apps/index.txt"

out=$(sh "$TOOL" repo)
printf '%s' "$out" | grep -q '"repo":"JustGav/ProjectPhoenix","default":"JustGav/ProjectPhoenix","is_default":true' || fail "default repo: $out"
printf '%s' "$out" | grep -q '"base":"https://raw.githubusercontent.com/JustGav/ProjectPhoenix/main/ZP100"' || fail "default base: $out"
run GET "" | grep -q '"repo":"JustGav/ProjectPhoenix","release":"2026.12.23"' || fail "list repo/release"
run GET "" | grep -q '"name":"zp100d","source":"factory","version":"0.1.0+bbbb"' || fail "factory version from the versions file"
pass "defaults to the JustGav/ProjectPhoenix repository and shows factory versions"

printf 'repo=someone%%2Ffork%%40dev' > "$W/form"
out=$(run POST "action=repo" "$W/form")
printf '%s' "$out" | grep -q '"repo":"someone/fork@dev"' || fail "set repo: $out"
printf '%s' "$out" | grep -q '"base":"https://raw.githubusercontent.com/someone/fork/dev/ZP100"' || fail "branch base: $out"
[ "$(cat "$W/settings/apps-repo")" = "someone/fork@dev" ] || fail "repo not saved"
printf 'repo=https%%3A%%2F%%2Fmirror.example%%2Fpp%%2FZP100%%2F' > "$W/form"
run POST "action=repo" "$W/form" | grep -q '"base":"https://mirror.example/pp/ZP100"' || fail "https base"
for bad in 'repo=http%3A%2F%2Fplain.example%2FZP100' 'repo=a%2Fb%3Brm+-rf' 'repo=onlyname' 'repo=a%2F..%2Fb' 'repo=a%2Fb%2Fc'; do
	printf '%s' "$bad" > "$W/form"
	out=$(run POST "action=repo" "$W/form")
	printf '%s' "$out" | grep -q '"error":"bad_repo"' || fail "accepted $bad: $out"
done
grep -q 'mirror.example' "$W/settings/apps-repo" || fail "a refused value replaced the saved one"
run POST "action=repo" "$W/form" http://evil.test | grep -q origin_check_failed || fail "repo cross-origin"
: > "$W/form"
run POST "action=repo" "$W/form" | grep -q '"is_default":true' || fail "empty did not reset"
[ ! -e "$W/settings/apps-repo" ] || fail "reset left the setting"
pass "the repository can be changed, is validated, and empty goes back to the default"

out=$(run GET "action=check")
printf '%s' "$out" | grep -q '"ok":true' || fail "check: $out"
printf '%s' "$out" | grep -q '"image":"2026.12.23","release":"2026.12.23"' || fail "image/release: $out"
printf '%s' "$out" | grep -q '"name":"zp100-sendspin","installed":"0.1.0+aaaa","available":"0.2.0+cccc","size":[0-9]*,"update":true' || fail "sendspin update: $out"
printf '%s' "$out" | grep -q '"name":"zp100d","installed":"0.1.0+bbbb","available":"0.1.0+bbbb","size":30,"update":false' || fail "zp100d current: $out"
printf '%s' "$out" | grep -q '"name":"zp100-airplay","installed":"0.1.0+aaaa","available":"","size":0,"update":false' || fail "bad path entry not ignored: $out"
printf '%s' "$out" | grep -q '"name":"zp100-cast","installed":"custom","available":""' || fail "missing app (cast was uploaded by hand above): $out"
pass "check compares installed and published versions and ignores unsafe entries"

"$W/init/S70sendspin" start >/dev/null
: > "$W/init.log"
out=$(run POST "app=zp100-sendspin&action=update")
printf '%s' "$out" | grep -q '"ok":true,"name":"zp100-sendspin","version":"0.2.0+cccc"' || fail "update: $out"
cmp -s "$W/repo/apps/bin/zp100-sendspin" "$W/apps/bin/zp100-sendspin" || fail "update not installed"
tail -n 1 "$W/init.log" | grep -q 'start GOOD-repo002' || fail "update not started"
run GET "" | grep -q '"name":"zp100-sendspin","source":"uploaded","version":"0.2.0+cccc"' || fail "version not recorded"
run GET "action=check" | grep -q '"name":"zp100-sendspin","installed":"0.2.0+cccc","available":"0.2.0+cccc","size":[0-9]*,"update":false' || fail "still offered after update"
pass "update downloads, checks, installs and restarts the app and records its version"

run POST "app=zp100-airplay&action=update" | grep -q '"error":"not_in_index"' || fail "unsafe path installed"
run POST "app=zp100-cast&action=update" | grep -q '"error":"not_in_index"' || fail "unlisted app"
cp "$W/repo/apps/bin/zp100-sendspin" "$W/good-copy"
elf "$W/repo/apps/bin/zp100-sendspin" "GOOD-tamper3"
out=$(run POST "app=zp100-sendspin&action=update")
printf '%s' "$out" | grep -q '"error":"checksum_mismatch"' || fail "tampered binary accepted: $out"
cmp -s "$W/good-copy" "$W/apps/bin/zp100-sendspin" || fail "tampered binary installed"
pass "refuses unlisted apps, unsafe paths and binaries whose checksum does not match"

out=$(FAKE_FETCH_RC=8 run GET "action=check")
printf '%s' "$out" | grep -q '"error":"clock_not_set"' || fail "clock: $out"
FAKE_FETCH_RC=4 run GET "action=check" | grep -q '"error":"certificate_rejected"' || fail "cert"
FAKE_FETCH_RC=3 run GET "action=check" | grep -q '"error":"fetch_failed","detail":"fake failure"' || fail "network"
printf 'repo=nobody%%2Fmissing' > "$W/form"; run POST "action=repo" "$W/form" >/dev/null
run GET "action=check" | grep -q '"error":"not_found"' || fail "missing repo"
grep -q 'https://raw.githubusercontent.com/nobody/missing/main/ZP100/apps/index.txt' "$W/fetch.log" || fail "index URL"
FAKE_FETCH_RC=8 REQUEST_METHOD=GET QUERY_STRING=action=check sh "$CGI" | grep -q '^Status: 502' || fail "502 for fetch errors"
pass "reports clock, certificate, network and missing-repository errors"

# ---- automatic updates at startup ----
printf 'repo=' > "$W/form"; run POST "action=repo" "$W/form" >/dev/null
run GET "" | grep -q '"auto":true' || fail "auto not on by default"
# The repository publishes an equal release: nothing changes.
out=$(sh "$TOOL" autoupdate)
printf '%s' "$out" | grep -q '"ok":true,"auto":true,"image":"2026.12.23","reset":\["zp100-cast"\],"updated":\[\]' || fail "equal release updated: $out"
# (the Cast upload above has no recorded release, so it counts as older than the image)
[ -e "$W/apps/bin/zp100-cast" ] && fail "stale cast upload kept"
# A newer release: sendspin (uploaded from 2026.12.23) and sonos (factory) update.
elf "$W/repo/apps/bin/zp100-sendspin" "GOOD-repo003"
elf "$W/repo/apps/bin/zp100-sonos" "GOOD-repo004"
{
	echo "format=1"
	echo "image=2026.12.24-0100"
	echo "zp100-sendspin 0.3.0+dddd $(sha "$W/repo/apps/bin/zp100-sendspin") $(wc -c < "$W/repo/apps/bin/zp100-sendspin") bin/zp100-sendspin"
	echo "zp100-sonos 0.2.0+eeee $(sha "$W/repo/apps/bin/zp100-sonos") $(wc -c < "$W/repo/apps/bin/zp100-sonos") bin/zp100-sonos"
	echo "zp100d 0.1.0+bbbb $(sha "$W/factory/usr/sbin/zp100d") 30 bin/zp100d"
} > "$W/repo/apps/index.txt"
run GET "action=check" | grep -q '"name":"zp100-sonos","installed":"0.1.0+aaaa","available":"0.2.0+eeee","size":[0-9]*,"update":true,"newer":true' || fail "check newer flag"
out=$(sh "$TOOL" autoupdate)
printf '%s' "$out" | grep -q '"name":"zp100-sendspin","result":{"ok":true,"name":"zp100-sendspin","version":"0.3.0+dddd"' || fail "sendspin auto: $out"
printf '%s' "$out" | grep -q '"name":"zp100-sonos","result":{"ok":true' || fail "sonos auto: $out"
printf '%s' "$out" | grep -q 'zp100d' && fail "unchanged zp100d touched: $out"
grep -q 'GOOD-repo004' "$W/apps/bin/zp100-sonos" || fail "sonos not installed"
[ "$(cat "$W/apps/bin/zp100-sonos.version" | cut -d' ' -f1,3)" = "0.2.0+eeee 2026.12.24-0100" ] || fail "release not recorded"
pass "startup update installs apps from a newer image release and records it"
# The same release again, and an older repository than the running image: no downgrade.
sh "$TOOL" autoupdate | grep -q '"updated":\[\]' || fail "same release reinstalled"
echo 2026.12.25-0000 > "$W/release"
elf "$W/repo/apps/bin/zp100-airplay" "GOOD-repo005"
echo "zp100-airplay 0.0.9+ffff $(sha "$W/repo/apps/bin/zp100-airplay") $(wc -c < "$W/repo/apps/bin/zp100-airplay") bin/zp100-airplay" >> "$W/repo/apps/index.txt"
out=$(sh "$TOOL" autoupdate)
printf '%s' "$out" | grep -q '"updated":\[\]' || fail "downgraded from an older release: $out"
[ -e "$W/apps/bin/zp100-airplay" ] && fail "factory airplay replaced by an older build"
pass "never installs an app from an older or equal image release"
# The uploads from 2026.12.24 are now older than the 2026.12.25 image: back to factory.
printf '%s' "$out" | grep -q '"reset":\["zp100-sendspin","zp100-sonos"\]' || fail "stale uploads kept: $out"
[ -e "$W/apps/bin/zp100-sendspin" ] || [ -e "$W/apps/bin/zp100-sonos" ] && fail "stale upload still active"
tail -n 1 "$W/init.log" | grep -q 'start GOOD-factory' || fail "factory copy not restarted"
pass "uploads older than a newly installed image give way to the image's copy"
# Off: nothing is fetched.
printf 'auto=0' > "$W/form"
run POST "action=auto" "$W/form" | grep -q '"ok":true,"auto":false' || fail "auto off"
printf 'auto=0' > "$W/form"; run POST "action=auto" "$W/form" http://evil.test | grep -q origin_check_failed || fail "auto cross-origin"
printf 'auto=2' > "$W/form"; run POST "action=auto" "$W/form" | grep -q bad_value || fail "auto bad value"
echo 2026.12.20-0000 > "$W/release"
: > "$W/fetch.log"
sh "$TOOL" autoupdate | grep -q '"ok":true,"auto":false,"updated":\[\]' || fail "ran while off"
[ -s "$W/fetch.log" ] && fail "fetched while off"
run GET "" | grep -q '"auto":false' || fail "list auto off"
printf 'auto=1' > "$W/form"; run POST "action=auto" "$W/form" | grep -q '"auto":true' || fail "auto on"
pass "automatic updates can be turned off and on from the dashboard"

ls "$W/tmp" | grep -q . && fail "upload temp files left behind"
grep -q 'rejected zp100-sendspin' "$W/apps/update.log" || fail "update log"
cleanup
echo "ALL_APPS_CGI_TESTS_PASSED"
