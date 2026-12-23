#!/bin/sh
set -eu
ROOT="$(CDPATH= cd -- "$(dirname "$0")" && pwd)"
SRC="$ROOT/../../../package/zp100-sonos/src"
BIN="${TMPDIR:-/tmp}/zp100-sonos-upnp-test"
fail() { echo "FAIL: $*" >&2; exit 1; }
pass() { echo "PASS: $*"; }

[ -f "$SRC/sonos_upnp.c" ] || fail "helper missing"
make -C "$SRC" HOST=1 zp100-sonos-upnp-test
cp "$SRC/zp100-sonos-upnp-test" "$BIN"

printf 'M-SEARCH * HTTP/1.1\r\nST: urn:schemas-upnp-org:device:ZonePlayer:1\r\n\r\n' | "$BIN" search | grep -q '^yes$' || fail "ZonePlayer search rejected"
pass "ZonePlayer M-SEARCH"
printf 'SOAPACTION: "urn:schemas-upnp-org:service:AVTransport:1#Play"\r\n' | "$BIN" soap | grep -q '^Play$' || fail "Play action"
pass "SOAP Play"
printf 'SOAPACTION: "urn:schemas-upnp-org:service:RenderingControl:1#SetVolume"\r\n' | "$BIN" soap | grep -q '^SetVolume$' || fail "SetVolume action"
pass "SOAP SetVolume"
printf 'SOAPACTION: "urn:schemas-upnp-org:service:AVTransport:1#Nope"\r\n' | "$BIN" soap && fail "unknown action accepted" || true
pass "reject unknown action"
printf 'M-SEARCH * HTTP/1.1\r\nMAN: "ssdp:discover"\r\nST: uuid:RINCON_000E58AABBCC01400\r\n\r\n' | "$BIN" match RINCON_000E58AABBCC01400 | grep -q '^uuid:RINCON_000E58AABBCC01400$' || fail "own uuid search"
printf 'M-SEARCH * HTTP/1.1\r\nMAN: "ssdp:discover"\r\nST: uuid:RINCON_OTHER01400\r\n\r\n' | "$BIN" match RINCON_000E58AABBCC01400 && fail "other uuid answered" || true
printf 'M-SEARCH * HTTP/1.1\r\nST: urn:dial-multiscreen-org:service:dial:1\r\n\r\n' | "$BIN" search | grep -q '^no$' || fail "DIAL search answered"
pass "SSDP targets"
printf 'SOAPACTION: "urn:schemas-upnp-org:service:ZoneGroupTopology:1#GetZoneGroupState"\r\n' | "$BIN" svc | grep -q '^ZoneGroupTopology$' || fail "ZGT service"
pass "SOAP service name"
printf '<s:Body><u:SetAVTransportURI><InstanceID>0</InstanceID><CurrentURI>http://h/a.wav?x=1&amp;y=2</CurrentURI><CurrentURIMetaData></CurrentURIMetaData></u:SetAVTransportURI></s:Body>' | "$BIN" arg CurrentURI | grep -qx 'http://h/a.wav?x=1&y=2' || fail "arg unescape"
printf '<CurrentURIMetaData/>' | "$BIN" arg CurrentURIMetaData | grep -qx '' || fail "empty arg"
pass "SOAP argument parse"
printf 'a<b>&"c' | "$BIN" escape | grep -qx 'a&lt;b&gt;&amp;&quot;c' || fail "escape"
pass "XML escape"
echo "ALL_SONOS_UPNP_TESTS_PASSED"
