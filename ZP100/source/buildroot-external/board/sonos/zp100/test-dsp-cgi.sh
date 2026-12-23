#!/bin/sh
# Host test for /www/cgi-bin/dsp: defaults, save, presets, custom profiles, and the zp100d
# dsp_sync call that sends bass/treble to the DSP.
set -eu

ROOT="$(CDPATH= cd -- "$(dirname "$0")" && pwd)"
CGI="$ROOT/rootfs-overlay/www/cgi-bin/dsp"
WORKDIR="${TMPDIR:-/tmp}/zp100-dsp-cgi-test"
rm -rf "$WORKDIR"
mkdir -p "$WORKDIR"

CONF="$WORKDIR/dsp.conf"
PRESETS="$WORKDIR/dsp-presets"

FAKE_ZP="$WORKDIR/zp100d"
# Fake zp100d: records its arguments; answers ok unless $WORKDIR/dsp-down exists.
cat > "$FAKE_ZP" <<EOF
#!/bin/sh
echo "\$*" >> "$WORKDIR/zp100d.args"
if [ -e "$WORKDIR/dsp-down" ]; then echo '{"ok":false,"error":"dsp_unavailable"}'; else echo '{"ok":true}'; fi
EOF
chmod +x "$FAKE_ZP"

fail() { echo "FAIL: $*" >&2; exit 1; }
pass() { echo "PASS: $*"; }

run_cgi() {
	method="$1"
	body="${2:-}"
	origin="${3:-http://zp100.test}"
	if [ -n "$body" ]; then
		len=$(printf '%s' "$body" | wc -c | tr -d ' ')
	else
		len=0
	fi
	if [ -n "$body" ]; then
		printf '%s' "$body" | REQUEST_METHOD="$method" CONTENT_LENGTH="$len" \
			HTTP_HOST="zp100.test" HTTP_ORIGIN="$origin" \
			DSP_CONF="$CONF" DSP_PRESET_DIR="$PRESETS" ZP100D_BIN="$FAKE_ZP" ZP100D_SOCK="$WORKDIR/zp.sock" \
			"$CGI"
	else
		REQUEST_METHOD="$method" CONTENT_LENGTH=0 \
			HTTP_HOST="zp100.test" HTTP_ORIGIN="$origin" \
			DSP_CONF="$CONF" DSP_PRESET_DIR="$PRESETS" ZP100D_BIN="$FAKE_ZP" ZP100D_SOCK="$WORKDIR/zp.sock" \
			"$CGI"
	fi
}

[ -x "$CGI" ] || fail "CGI missing: $CGI"

out=$(run_cgi GET)
printf '%s\n' "$out" | grep -q 'Content-Type: application/json' || fail "GET missing JSON content type"
printf '%s\n' "$out" | grep -q '"ok":true' || fail "GET not ok: $out"
printf '%s\n' "$out" | grep -q '"applied":false' || fail "GET should report applied false: $out"
printf '%s\n' "$out" | grep -q '"preset":"flat"' || fail "GET default preset: $out"
printf '%s\n' "$out" | grep -q '"bass":0' || fail "GET default bass: $out"
printf '%s\n' "$out" | grep -q '"eq1k":0' || fail "GET default eq1k: $out"
printf '%s\n' "$out" | grep -q '"shaper":0' || fail "GET default shaper: $out"
printf '%s\n' "$out" | grep -q '"loudness":false' || fail "GET default loudness: $out"
pass "GET defaults"

body='action=save&preset=custom&bass=3&treble=-2&loudness=1&eq60=4&eq250=1&eq1k=0&eq4k=-1&eq12k=2&shaper=25'
out=$(run_cgi POST "$body")
printf '%s\n' "$out" | grep -q '"ok":true' || fail "POST save not ok: $out"
grep -q '^bass=3$' "$CONF" || fail "saved bass: $(cat "$CONF")"
grep -q '^treble=-2$' "$CONF" || fail "saved treble"
grep -q '^loudness=1$' "$CONF" || fail "saved loudness"
grep -q '^eq60=4$' "$CONF" || fail "saved eq60"
grep -q '^shaper=25$' "$CONF" || fail "saved shaper"
printf '%s\n' "$out" | grep -q '"applied":true' || fail "save should report applied: $out"
grep -qx -- "--sock $WORKDIR/zp.sock --ctl dsp_sync" "$WORKDIR/zp100d.args" || fail "zp100d dsp_sync not run: $(cat "$WORKDIR/zp100d.args")"
pass "POST save applies through zp100d dsp_sync"

touch "$WORKDIR/dsp-down"
out=$(run_cgi POST "$body")
printf '%s\n' "$out" | grep -q '"ok":true' || fail "save with DSP down not ok: $out"
printf '%s\n' "$out" | grep -q '"applied":false' || fail "DSP down should report applied false: $out"
grep -q '^bass=3$' "$CONF" || fail "save with DSP down lost the profile"
rm -f "$WORKDIR/dsp-down"
pass "DSP down: profile saved, applied false"

out=$(run_cgi GET)
printf '%s\n' "$out" | grep -q '"bass":3' || fail "GET saved bass: $out"
printf '%s\n' "$out" | grep -q '"loudness":true' || fail "GET saved loudness: $out"
printf '%s\n' "$out" | grep -q '"shaper":25' || fail "GET saved shaper: $out"
pass "GET saved values"

out=$(run_cgi POST 'action=load&name=bass')
printf '%s\n' "$out" | grep -q '"ok":true' || fail "load bass preset not ok: $out"
printf '%s\n' "$out" | grep -q '"preset":"bass"' || fail "load bass preset name: $out"
printf '%s\n' "$out" | grep -q '"applied":true' || fail "load should apply: $out"
grep -q '^preset=bass$' "$CONF" || fail "bass preset not written"
pass "load built-in preset"

out=$(run_cgi POST 'action=save_as&name=Living+Room')
printf '%s\n' "$out" | grep -q '"ok":true' || fail "save_as not ok: $out"
[ -f "$PRESETS/Living Room.conf" ] || fail "custom preset file missing"
out=$(run_cgi GET)
printf '%s\n' "$out" | grep -q 'Living Room' || fail "GET missing custom preset: $out"
pass "save custom preset"

out=$(run_cgi POST 'action=load&name=flat')
printf '%s\n' "$out" | grep -q '"preset":"flat"' || fail "reload flat: $out"
out=$(run_cgi POST 'action=load&name=Living+Room')
printf '%s\n' "$out" | grep -q '"ok":true' || fail "load custom not ok: $out"
printf '%s\n' "$out" | grep -q '"preset":"Living Room"' || fail "load custom name: $out"
pass "load custom preset"

out=$(run_cgi POST 'action=save&preset=custom&bass=99&treble=0&loudness=0&eq60=0&eq250=0&eq1k=0&eq4k=0&eq12k=0&shaper=0')
printf '%s\n' "$out" | grep -q '"ok":false' || fail "invalid bass accepted: $out"
pass "reject invalid bass"

out=$(run_cgi POST 'action=save_as&name=Bad/Name' 'http://zp100.test')
printf '%s\n' "$out" | grep -q '"ok":false' || fail "invalid preset name accepted: $out"
pass "reject invalid preset name"

out=$(run_cgi POST 'action=save&preset=custom&bass=1&treble=0&loudness=0&eq60=0&eq250=0&eq1k=0&eq4k=0&eq12k=0&shaper=0' 'http://evil.test')
printf '%s\n' "$out" | grep -q 'origin_check_failed' || fail "cross-origin POST allowed: $out"
pass "reject cross-origin POST"

out=$(run_cgi POST 'action=delete&name=Living+Room')
printf '%s\n' "$out" | grep -q '"ok":true' || fail "delete custom not ok: $out"
[ ! -f "$PRESETS/Living Room.conf" ] || fail "custom preset file still present"
pass "delete custom preset"

echo "ALL_DSP_CGI_TESTS_PASSED"
