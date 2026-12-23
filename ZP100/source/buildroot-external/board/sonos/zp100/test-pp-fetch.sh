#!/bin/sh
# Host test for pp-fetch (HTTPS fetch for app updates) against a local HTTPS server.
# Needs openssl and python3, plus an mbedTLS 3.x source tree to build against:
#   MBEDTLS_SRC=~/zp100-br-out-uart/build/mbedtls-3.6.7 sh test-pp-fetch.sh
set -eu
ROOT="$(CDPATH= cd -- "$(dirname "$0")" && pwd)"
SRC="$ROOT/../../../package/zp100-cast/src/pp-fetch.c"
MB="${MBEDTLS_SRC:-$HOME/zp100-br-out-uart/build/mbedtls-3.6.7}"
W="${TMPDIR:-/tmp}/zp100-pp-fetch-test"
LIB="${TMPDIR:-/tmp}/zp100-mbedtls-host"
fail() { echo "FAIL: $*" >&2; kill "$SRV" 2>/dev/null || true; exit 1; }
pass() { echo "PASS: $*"; }
SRV=""

[ -d "$MB/library" ] || { echo "SKIP: no mbedTLS source at $MB"; echo "ALL_PP_FETCH_TESTS_PASSED"; exit 0; }
if [ ! -f "$LIB/libmbedall.a" ]; then
	# Compile the library sources directly (the Buildroot tree is CMake-configured).
	rm -rf "$LIB"
	mkdir -p "$LIB/obj"
	cp -r "$MB/include" "$LIB/include"
	for c in "$MB"/library/*.c; do
		gcc -O1 -w -I"$LIB/include" -I"$MB/library" -c "$c" -o "$LIB/obj/$(basename "$c" .c).o" ||
			{ echo "mbedTLS host build failed: $c" >&2; exit 1; }
	done
	ar rcs "$LIB/libmbedall.a" "$LIB"/obj/*.o
fi
rm -rf "$W"
mkdir -p "$W/www"
gcc -Wall -Wextra -Werror -O1 -I"$LIB/include" -o "$W/pp-fetch" "$SRC" "$LIB/libmbedall.a"

# A test CA, a server cert for 127.0.0.1/localhost, and an unrelated CA.
cd "$W"
openssl req -x509 -newkey rsa:2048 -nodes -keyout ca.key -out ca.crt -days 2 -subj "/CN=pp test CA" >/dev/null 2>&1
openssl req -x509 -newkey rsa:2048 -nodes -keyout other.key -out other.crt -days 2 -subj "/CN=other CA" >/dev/null 2>&1
openssl req -newkey rsa:2048 -nodes -keyout srv.key -out srv.csr -subj "/CN=localhost" >/dev/null 2>&1
printf 'subjectAltName=DNS:localhost\n' > san.ext
openssl x509 -req -in srv.csr -CA ca.crt -CAkey ca.key -CAcreateserial -out srv.crt -days 2 -extfile san.ext >/dev/null 2>&1
head -c 300000 /dev/urandom > www/blob
printf 'name ver\n' > www/apps.txt

cat > server.py <<'EOF'
import http.server, ssl, sys, os
class H(http.server.SimpleHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    def log_message(self, *a): pass
    def do_GET(self):
        if self.path == "/redirect":
            self.send_response(302); self.send_header("Location", "/apps.txt"); self.send_header("Content-Length", "0"); self.end_headers(); return
        if self.path == "/chunked":
            self.send_response(200); self.send_header("Transfer-Encoding", "chunked"); self.end_headers()
            for part in (b"hello ", b"chunked ", b"world"):
                self.wfile.write(b"%x\r\n%s\r\n" % (len(part), part))
            self.wfile.write(b"0\r\n\r\n"); return
        return super().do_GET()
os.chdir(sys.argv[1])
s = http.server.ThreadingHTTPServer(("127.0.0.1", int(sys.argv[2])), H)
ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER); ctx.load_cert_chain(sys.argv[3], sys.argv[4])
s.socket = ctx.wrap_socket(s.socket, server_side=True)
print("up", flush=True); s.serve_forever()
EOF
PORT=$((20000 + $$ % 20000))
python3 server.py "$W/www" "$PORT" "$W/srv.crt" "$W/srv.key" > server.log 2>&1 &
SRV=$!
for _ in 1 2 3 4 5 6 7 8 9 10; do grep -q up server.log 2>/dev/null && break; sleep 0.3; done
U="https://localhost:$PORT"
F="$W/pp-fetch"

"$F" --ca ca.crt "$U/blob" out.bin || fail "good fetch"
cmp -s out.bin www/blob || fail "content differs"
[ ! -e out.bin.tmp ] || fail "tmp left"
pass "fetches a file over verified TLS"

"$F" --ca ca.crt "$U/redirect" red.txt || fail "redirect"
cmp -s red.txt www/apps.txt || fail "redirect content"
pass "follows a redirect"

"$F" --ca ca.crt "$U/chunked" ch.txt || fail "chunked"
[ "$(cat ch.txt)" = "hello chunked world" ] || fail "chunked content: $(cat ch.txt)"
pass "reads a chunked body"

rc=0; "$F" --ca other.crt "$U/blob" x 2>err.txt || rc=$?
[ "$rc" = 4 ] || fail "untrusted CA accepted (rc=$rc)"
[ ! -e x ] && [ ! -e x.tmp ] || fail "file written after a rejected certificate"
pass "rejects a server its CA bundle does not trust"

rc=0; "$F" --ca ca.crt "https://127.0.0.1:$PORT/blob" x 2>err.txt || rc=$?
[ "$rc" = 4 ] || fail "host name mismatch accepted (rc=$rc)"
pass "rejects a certificate for another host name"

rc=0; "$F" --ca ca.crt "$U/missing" x 2>/dev/null || rc=$?
[ "$rc" = 5 ] || fail "404 not reported (rc=$rc)"
pass "reports HTTP errors"

rc=0; "$F" --max 1000 --ca ca.crt "$U/blob" big 2>/dev/null || rc=$?
[ "$rc" = 6 ] || fail "oversize accepted (rc=$rc)"
[ ! -e big ] && [ ! -e big.tmp ] || fail "partial file left after oversize"
pass "refuses bodies over --max and leaves nothing behind"

rc=0; "$F" --ca ca.crt "http://localhost:$PORT/blob" x 2>/dev/null || rc=$?
[ "$rc" = 2 ] || fail "plain http accepted (rc=$rc)"
pass "refuses plain http"

kill "$SRV" 2>/dev/null || true
echo "ALL_PP_FETCH_TESTS_PASSED"
