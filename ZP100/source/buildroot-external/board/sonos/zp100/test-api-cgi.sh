#!/bin/sh
# Host test for the keyed ZP100 HTTP API.
set -eu

ROOT="$(CDPATH= cd -- "$(dirname "$0")" && pwd)"
API="$ROOT/rootfs-overlay/www/cgi-bin/api"
KEYCGI="$ROOT/rootfs-overlay/www/cgi-bin/apikey"
WORKDIR="${TMPDIR:-/tmp}/zp100-api-cgi-test"
rm -rf "$WORKDIR"
mkdir -p "$WORKDIR"

KEYFILE="$WORKDIR/api.key"
STATE="$WORKDIR/audio.json"
SSCONF="$WORKDIR/sendspin.conf"
DSPCONF="$WORKDIR/dsp.conf"
DSPPRESETS="$WORKDIR/dsp-presets"
ZP="$WORKDIR/zp100d"

printf '%s\n' '{"ok":true,"volume":35,"mute":false,"amp_power":true,"amp_mute":false,"sub_enabled":true,"lineout_mode":"variable","linein_passthrough":false,"input":"sendspin","playing":false,"input_playing":"idle","standby_timeout_s":300,"amp_temp_c":30.0,"cpu_temp_c":35.0}' > "$STATE"
printf '%s\n' 'name=Sonos ZP100' 'port=8927' 'url=' 'sink=null' 'unpaired=0' > "$SSCONF"

cat > "$ZP" <<EOF
#!/bin/sh
# Minimal zp100d --ctl stub
cmd=""
arg=""
while [ \$# -gt 0 ]; do
	case "\$1" in
		--sock) shift 2 ;;
		--ctl) shift ;;
		*) if [ -z "\$cmd" ]; then cmd="\$1"; else arg="\$1"; fi; shift ;;
	esac
done
python3 - "\$cmd" "\$arg" "$STATE" <<'PY'
import json, sys
cmd, arg, path = sys.argv[1:4]
st = json.load(open(path))
if cmd == "status":
    print(json.dumps(st, separators=(",", ":")))
    raise SystemExit(0)
if cmd == "set_volume":
    st["volume"] = int(arg)
elif cmd == "set_mute":
    st["mute"] = arg == "1"
elif cmd == "set_amp":
    st["amp_power"] = arg == "1"
elif cmd == "set_sub":
    st["sub_enabled"] = arg == "1"
elif cmd == "set_linein":
    st["linein_passthrough"] = arg == "1"
    st["input"] = "linein" if arg == "1" else "sendspin"
elif cmd == "set_input":
    if arg not in ("sendspin", "linein"):
        print('{"ok":false,"error":"bad_input"}')
        raise SystemExit(0)
    st["input"] = arg
    st["linein_passthrough"] = arg == "linein"
elif cmd == "set_lineout":
    st["lineout_mode"] = arg
elif cmd == "set_standby":
    try:
        n = int(arg)
    except ValueError:
        print('{"ok":false,"error":"bad_standby"}')
        raise SystemExit(0)
    if n < 0 or n > 86400:
        print('{"ok":false,"error":"bad_standby"}')
        raise SystemExit(0)
    st["standby_timeout_s"] = n
elif cmd == "audio_active":
    st["playing"] = arg == "1"
    st["input_playing"] = (st.get("input") or "sendspin") if arg == "1" else "idle"
    if arg == "1":
        st["amp_power"] = True
else:
    print('{"ok":false,"error":"unknown"}')
    raise SystemExit(0)
json.dump(st, open(path, "w"), separators=(",", ":"))
print(json.dumps(st, separators=(",", ":")))
PY
EOF
chmod +x "$ZP"

fail() { echo "FAIL: $*" >&2; exit 1; }
pass() { echo "PASS: $*"; }

run_api() {
	method="$1"
	path="$2"
	key="${3:-}"
	body="${4:-}"
	len=0
	[ -n "$body" ] && len=$(printf '%s' "$body" | wc -c | tr -d ' ')
	printf '%s' "$body" | REQUEST_METHOD="$method" PATH_INFO="$path" CONTENT_LENGTH="$len" \
		CONTENT_TYPE="application/x-www-form-urlencoded" \
		HTTP_X_API_KEY="$key" \
		API_KEY_FILE="$KEYFILE" ZP100D_BIN="$ZP" SENDSPIN_CONF="$SSCONF" \
		SENDSPIN_INIT=/bin/true DSP_CONF="$DSPCONF" DSP_PRESET_DIR="$DSPPRESETS" \
		DSP_VOICING="$ROOT/rootfs-overlay/etc/dsp-voicing.conf" DSP_CGI="$ROOT/rootfs-overlay/www/cgi-bin/dsp" \
		"$API"
}

[ -x "$API" ] || fail "API CGI missing: $API"
[ -x "$KEYCGI" ] || fail "apikey CGI missing: $KEYCGI"

# No key configured: API refuses
out=$(run_api GET /volume)
printf '%s\n' "$out" | grep -q 'api_key_not_set' || fail "missing key not refused: $out"
pass "refuse when key unset"

printf '%s\n' 'test-key-123' > "$KEYFILE"

out=$(run_api GET /volume wrong-key)
printf '%s\n' "$out" | grep -q 'invalid_api_key' || fail "wrong key accepted: $out"
pass "reject wrong key"

out=$(run_api GET /volume test-key-123)
printf '%s\n' "$out" | grep -q '"volume":35' || fail "GET volume: $out"
pass "GET volume"

out=$(run_api POST /volume test-key-123 'value=42')
printf '%s\n' "$out" | grep -q '"volume":42' || fail "POST volume: $out"
pass "POST volume"

out=$(run_api POST /amp test-key-123 'value=0')
printf '%s\n' "$out" | grep -q '"amp_power":false' || fail "POST amp: $out"
pass "POST amp off"

out=$(run_api POST /volume test-key-123 'value=140')
printf '%s\n' "$out" | grep -q 'invalid_volume' || fail "bad volume accepted: $out"
pass "reject invalid volume"

out=$(run_api GET / test-key-123)
printf '%s\n' "$out" | grep -q '/cgi-bin/api/amp' || fail "index missing amp: $out"
printf '%s\n' "$out" | grep -q '/cgi-bin/api/volume' || fail "index missing volume: $out"
pass "GET endpoint index"

echo 'ui-key-456' > "$KEYFILE"
out=$(run_api GET /mute ui-key-456)
printf '%s\n' "$out" | grep -q '"mute":false' || fail "updated key not accepted: $out"
pass "accept key after change"

out=$(run_api GET /input ui-key-456)
printf '%s\n' "$out" | grep -q '"input":"sendspin"' || fail "GET input: $out"
pass "GET input"

out=$(run_api POST /input ui-key-456 'value=linein')
printf '%s\n' "$out" | grep -q '"input":"linein"' || fail "POST input linein: $out"
printf '%s\n' "$out" | grep -q '"linein_passthrough":true' || fail "POST input did not enable line-in: $out"
pass "POST input linein"

out=$(run_api POST /input ui-key-456 'value=sendspin')
printf '%s\n' "$out" | grep -q '"input":"sendspin"' || fail "POST input sendspin: $out"
pass "POST input sendspin"

out=$(run_api POST /input ui-key-456 'value=optical')
printf '%s\n' "$out" | grep -q 'invalid_input' || fail "bad input accepted: $out"
pass "reject invalid input"

out=$(run_api GET / ui-key-456)
printf '%s\n' "$out" | grep -q '/cgi-bin/api/input' || fail "index missing input: $out"
pass "GET endpoint index includes input"

out=$(run_api GET /standby ui-key-456)
printf '%s\n' "$out" | grep -q '"standby_timeout_s":300' || fail "GET standby: $out"
pass "GET standby"

out=$(run_api POST /standby ui-key-456 'value=120')
printf '%s\n' "$out" | grep -q '"standby_timeout_s":120' || fail "POST standby: $out"
pass "POST standby"

out=$(run_api POST /standby ui-key-456 'value=90000')
printf '%s\n' "$out" | grep -q 'invalid_standby' || fail "bad standby accepted: $out"
pass "reject invalid standby"

out=$(run_api GET /status ui-key-456)
printf '%s\n' "$out" | grep -q '"input_playing":"idle"' || fail "GET status playing: $out"
pass "GET status includes input playing"

out=$(run_api GET / ui-key-456)
printf '%s\n' "$out" | grep -q '/cgi-bin/api/standby' || fail "index missing standby: $out"
pass "GET endpoint index includes standby"

out=$(run_api GET /dsp ui-key-456)
printf '%s\n' "$out" | grep -q '"ok":true' || fail "GET dsp: $out"
printf '%s\n' "$out" | grep -q '"applied":false' || fail "GET dsp applied: $out"
printf '%s\n' "$out" | grep -q '"preset":"flat"' || fail "GET dsp default preset: $out"
printf '%s\n' "$out" | grep -q '"bass":0' || fail "GET dsp default bass: $out"
pass "GET dsp profile"

out=$(run_api POST /dsp/preset ui-key-456 'value=night')
printf '%s\n' "$out" | grep -q '"preset":"night"' || fail "POST dsp preset: $out"
printf '%s\n' "$out" | grep -q '"bass":-3' || fail "POST dsp preset bass: $out"
printf '%s\n' "$out" | grep -q '"shaper":40' || fail "POST dsp preset shaper: $out"
pass "POST dsp preset"

out=$(run_api GET /dsp/bass ui-key-456)
printf '%s\n' "$out" | grep -q '"bass":-3' || fail "GET dsp bass: $out"
pass "GET dsp bass"

out=$(run_api POST /dsp/bass ui-key-456 'value=4')
printf '%s\n' "$out" | grep -q '"bass":4' || fail "POST dsp bass: $out"
pass "POST dsp bass"

out=$(run_api POST /dsp/shaper ui-key-456 'value=12')
printf '%s\n' "$out" | grep -q '"shaper":12' || fail "POST dsp shaper: $out"
pass "POST dsp shaper"

out=$(run_api POST /dsp/loudness ui-key-456 'value=0')
printf '%s\n' "$out" | grep -q '"loudness":false' || fail "POST dsp loudness: $out"
pass "POST dsp loudness"

out=$(run_api POST /dsp/bass ui-key-456 'value=99')
printf '%s\n' "$out" | grep -q 'invalid_bass' || fail "bad dsp bass accepted: $out"
pass "reject invalid dsp bass"

out=$(run_api POST /dsp/peq2 ui-key-456 'value=2000:2.5:1.4')
printf '%s\n' "$out" | grep -q '"peq2":"2000:2.5:1.40"' || fail "POST dsp peq2: $out"
out=$(run_api GET /dsp/peq2 ui-key-456)
printf '%s\n' "$out" | grep -q '"peq2":"2000:2.5:1.40"' || fail "GET dsp peq2: $out"
pass "dsp parametric filter"

out=$(run_api POST /dsp/dest ui-key-456 'value=bronze50')
printf '%s\n' "$out" | grep -q '"dest":"bronze50"' || fail "POST dsp dest: $out"
out=$(run_api POST /dsp/processor ui-key-456 'value=st70')
printf '%s\n' "$out" | grep -q '"processor":"st70","dest":"bronze50"' || fail "POST dsp processor: $out"
out=$(run_api GET /dsp/processor ui-key-456)
printf '%s\n' "$out" | grep -q '{"ok":true,"processor":"st70"}' || fail "GET dsp processor: $out"
out=$(run_api POST /dsp/dest ui-key-456 'value=nope')
printf '%s\n' "$out" | grep -q 'invalid_dest' || fail "bad dsp dest accepted: $out"
pass "dsp processor and destination"

out=$(run_api POST /dsp/save_as ui-key-456 'value=Living+Room')
printf '%s\n' "$out" | grep -q 'Living Room' || fail "POST dsp save_as: $out"
out=$(run_api GET /dsp/presets ui-key-456)
printf '%s\n' "$out" | grep -q 'Living Room' || fail "GET dsp presets: $out"
pass "save and list custom dsp preset"

out=$(run_api GET / ui-key-456)
printf '%s\n' "$out" | grep -q '/cgi-bin/api/dsp' || fail "index missing dsp: $out"
pass "GET endpoint index includes dsp"

out=$(run_api GET /sendspin ui-key-456)
printf '%s\n' "$out" | grep -q '"enabled":true' || fail "GET sendspin enabled: $out"
pass "GET sendspin enabled"

out=$(run_api POST /sendspin/enabled ui-key-456 'value=0')
printf '%s\n' "$out" | grep -q '"enabled":false' || fail "POST sendspin disable: $out"
grep -q '^enabled=0$' "$SSCONF" || fail "API disable not saved"
pass "POST sendspin disable"

out=$(run_api POST /sendspin/enabled ui-key-456 'value=1')
printf '%s\n' "$out" | grep -q '"enabled":true' || fail "POST sendspin enable: $out"
pass "POST sendspin enable"

# Low delay, and saving through the API keeps the settings it does not show
echo 'pairing=1' >> "$SSCONF"
out=$(run_api POST /sendspin/lowdelay ui-key-456 'value=1')
printf '%s\n' "$out" | grep -q '"lowdelay":true' || fail "POST lowdelay: $out"
out=$(run_api GET /sendspin/lowdelay ui-key-456)
printf '%s\n' "$out" | grep -q '"lowdelay":true' || fail "GET lowdelay: $out"
run_api POST /sendspin/unpaired ui-key-456 'value=1' >/dev/null
grep -q '^lowdelay=1$' "$SSCONF" || fail "API save dropped lowdelay: $(cat "$SSCONF")"
grep -q '^pairing=1$' "$SSCONF" || fail "API save dropped pairing: $(cat "$SSCONF")"
pass "sendspin lowdelay, pairing kept"

echo "ALL_API_CGI_TESTS_PASSED"

