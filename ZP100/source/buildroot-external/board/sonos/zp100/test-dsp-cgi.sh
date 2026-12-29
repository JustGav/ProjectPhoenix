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
			DSP_VOICING="$ROOT/rootfs-overlay/etc/dsp-voicing.conf" DSP_CONF="$CONF" DSP_PRESET_DIR="$PRESETS" ZP100D_BIN="$FAKE_ZP" ZP100D_SOCK="$WORKDIR/zp.sock" \
			"$CGI"
	else
		REQUEST_METHOD="$method" CONTENT_LENGTH=0 \
			HTTP_HOST="zp100.test" HTTP_ORIGIN="$origin" \
			DSP_VOICING="$ROOT/rootfs-overlay/etc/dsp-voicing.conf" DSP_CONF="$CONF" DSP_PRESET_DIR="$PRESETS" ZP100D_BIN="$FAKE_ZP" ZP100D_SOCK="$WORKDIR/zp.sock" \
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
printf '%s\n' "$out" | grep -q '"peq3":"1000:0.0:0.70"' || fail "GET default peq3: $out"
printf '%s\n' "$out" | grep -q '"shaper":0' || fail "GET default shaper: $out"
printf '%s\n' "$out" | grep -q '"loudness":false' || fail "GET default loudness: $out"
pass "GET defaults"

body='action=save&preset=custom&bass=3&treble=-2&loudness=1&peq1=60:6:0.7&peq2=250:1.5:0.7&peq3=2000:-2.5:1.4&peq4=4000:0:0.7&peq5=12000:3:1&shaper=25'
out=$(run_cgi POST "$body")
printf '%s\n' "$out" | grep -q '"ok":true' || fail "POST save not ok: $out"
grep -q '^bass=3$' "$CONF" || fail "saved bass: $(cat "$CONF")"
grep -q '^treble=-2$' "$CONF" || fail "saved treble"
grep -q '^loudness=1$' "$CONF" || fail "saved loudness"
grep -q '^peq1=60:6.0:0.70$' "$CONF" || fail "saved peq1"
grep -q '^peq3=2000:-2.5:1.40$' "$CONF" || fail "saved peq3"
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

out=$(run_cgi GET)
printf '%s\n' "$out" | sed '1,/^.\{0,1\}$/d' > "$WORKDIR/get.json"
for id in flat mc275 mc275w quad2 quad2w marantz8b marantz8bw st70 st70w none bw683s2 bronze50 radius90hd; do
	grep -q "{\"id\":\"$id\",\"label\":\"[^\"]*\",\"eq\":\"[0-9.: -]*\"}" "$WORKDIR/get.json" || fail "voicing $id not listed: $out"
done
printf '%s\n' "$out" | grep -q '"processor":"flat","dest":"none"' || fail "default voicing: $out"
out=$(run_cgi POST 'action=voice&processor=mc275&dest=bw683s2')
printf '%s\n' "$out" | grep -q '"processor":"mc275","dest":"bw683s2"' || fail "set voicing: $out"
printf '%s\n' "$out" | grep -q '"applied":true' || fail "voicing should apply: $out"
printf '%s\n' "$out" | grep -q '"preset":"bass"' || fail "voicing changed the preset: $out"
out=$(run_cgi POST 'action=voice&processor=quad2')
printf '%s\n' "$out" | grep -q '"processor":"quad2","dest":"bw683s2"' || fail "set processor alone: $out"
for bad in processor=bw683s2 dest=mc275 processor=nope 'dest=.*' 'dest=a|b'; do
	out=$(run_cgi POST "action=voice&$bad")
	printf '%s\n' "$out" | grep -q '"error":"invalid_' || fail "bad voicing $bad accepted: $out"
done
out=$(run_cgi POST "$body")
printf '%s\n' "$out" | grep -q '"processor":"quad2","dest":"bw683s2"' || fail "save lost the voicing: $out"
out=$(run_cgi POST 'action=load&name=flat')
printf '%s\n' "$out" | grep -q '"processor":"quad2","dest":"bw683s2"' || fail "loading a preset lost the voicing: $out"
grep -qx processor=quad2 "$CONF" && grep -qx dest=bw683s2 "$CONF" || fail "voicing not saved: $(cat "$CONF")"
pass "audio processor and destination"

out=$(run_cgi POST 'action=save_as&name=Living+Room')
printf '%s\n' "$out" | grep -q '"ok":true' || fail "save_as not ok: $out"
[ -f "$PRESETS/Living Room.conf" ] || fail "custom preset file missing"
grep -q "^processor=\|^dest=" "$PRESETS/Living Room.conf" && fail "custom preset stores the voicing"
out=$(run_cgi GET)
printf '%s\n' "$out" | grep -q 'Living Room' || fail "GET missing custom preset: $out"
pass "save custom preset"

out=$(run_cgi POST 'action=load&name=flat')
printf '%s\n' "$out" | grep -q '"preset":"flat"' || fail "reload flat: $out"
out=$(run_cgi POST 'action=load&name=Living+Room')
printf '%s\n' "$out" | grep -q '"ok":true' || fail "load custom not ok: $out"
printf '%s\n' "$out" | grep -q '"preset":"Living Room"' || fail "load custom name: $out"
printf '%s\n' "$out" | grep -q '"processor":"quad2","dest":"bw683s2"' || fail "custom preset lost the voicing: $out"
pass "load custom preset"

out=$(run_cgi POST 'action=save&preset=custom&bass=99&treble=0&loudness=0&peq1=1000:0:1&peq2=1000:0:1&peq3=1000:0:1&peq4=1000:0:1&peq5=1000:0:1&shaper=0')
printf '%s\n' "$out" | grep -q '"ok":false' || fail "invalid bass accepted: $out"
pass "reject invalid bass"

for bad in 40:1:1 17000:1:1 1000:16:1 1000:1:0.2 1000:1:11 1000:1 'x:1:1' '' '1000:1:1+1000:1:1' '1000:1:1;id'; do
	out=$(run_cgi POST "action=save&preset=custom&bass=0&treble=0&loudness=0&peq1=60:0:1&peq2=$bad&peq3=1000:0:1&peq4=1000:0:1&peq5=1000:0:1&shaper=0")
	printf '%s\n' "$out" | grep -q 'invalid_peq' || fail "bad filter '$bad' accepted: $out"
done
pass "reject invalid filters"

printf 'preset=Old\nbass=2\neq60=5\neq250=-3\neq1k=0\neq4k=1\neq12k=-10\n' > "$PRESETS/Old.conf"
out=$(run_cgi POST 'action=load&name=Old')
for want in peq1=60:7.5:0.70 peq2=250:-4.5:0.70 peq3=1000:0.0:0.70 peq4=4000:1.5:0.70 peq5=12000:-15.0:1.00; do
	grep -qx -- "$want" "$CONF" || fail "old profile $want: $(cat "$CONF")"
done
rm -f "$PRESETS/Old.conf"
pass "old fixed-band profile converts"

cp "$CONF" "$WORKDIR/keep.conf"
printf 'preset=bw683s2\npeq1=60:0.0:0.70\npeq2=2000:2.5:1.40\npeq3=3700:-1.5:2.50\npeq4=6000:1.5:2.50\npeq5=10000:-2.0:2.00\n' > "$CONF"
out=$(run_cgi POST 'action=voice&processor=mc275')
printf '%s\n' "$out" | grep -q '"preset":"flat"' || fail "speaker preset kept: $out"
printf '%s\n' "$out" | grep -q '"processor":"mc275","dest":"bw683s2"' || fail "speaker preset not moved to dest: $out"
grep -qx 'peq2=250:0.0:0.70' "$CONF" || fail "speaker filters applied twice: $(cat "$CONF")"
mv "$WORKDIR/keep.conf" "$CONF"
pass "speaker preset of 1348 becomes the destination"

out=$(run_cgi POST 'action=save_as&name=Bad/Name' 'http://zp100.test')
printf '%s\n' "$out" | grep -q '"ok":false' || fail "invalid preset name accepted: $out"
pass "reject invalid preset name"

out=$(run_cgi POST 'action=save&preset=custom&bass=1&treble=0&loudness=0&peq1=1000:0:1&peq2=1000:0:1&peq3=1000:0:1&peq4=1000:0:1&peq5=1000:0:1&shaper=0' 'http://evil.test')
printf '%s\n' "$out" | grep -q 'origin_check_failed' || fail "cross-origin POST allowed: $out"
pass "reject cross-origin POST"

out=$(run_cgi POST 'action=delete&name=Living+Room')
printf '%s\n' "$out" | grep -q '"ok":true' || fail "delete custom not ok: $out"
[ ! -f "$PRESETS/Living Room.conf" ] || fail "custom preset file still present"
pass "delete custom preset"

echo "ALL_DSP_CGI_TESTS_PASSED"
