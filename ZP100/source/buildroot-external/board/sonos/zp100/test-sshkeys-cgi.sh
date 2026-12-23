#!/bin/sh
# Host test for /www/cgi-bin/sshkeys (root's SSH authorized keys from the web UI).
set -eu

ROOT="$(CDPATH= cd -- "$(dirname "$0")" && pwd)"
CGI="$ROOT/rootfs-overlay/www/cgi-bin/sshkeys"
WORKDIR="${TMPDIR:-/tmp}/zp100-sshkeys-cgi-test"
rm -rf "$WORKDIR"
mkdir -p "$WORKDIR"

export SSH_KEYS_FILE="$WORKDIR/ssh/authorized_keys"
export ADMIN_PASS_FILE="$WORKDIR/admin.pass"
export HTTP_HOST="zp100.local"

# Host stand-ins for dropbear's key tools (ssh-keygen writes OpenSSH format,
# so "convert" is a copy).
mkdir -p "$WORKDIR/bin"
cat > "$WORKDIR/bin/dropbearkey" <<'EOF2'
#!/bin/sh
f=""; c=""; y=0
while [ $# -gt 0 ]; do case "$1" in -f) f="$2"; shift 2 ;; -C) c="$2"; shift 2 ;; -t) shift 2 ;; -y) y=1; shift ;; *) shift ;; esac; done
if [ $y = 1 ]; then echo "Public key portion is:"; echo "$(ssh-keygen -y -f "$f" | cut -d' ' -f1-2) $(cat "$f.comment")"; exit 0; fi
ssh-keygen -q -t ed25519 -N "" -C "$c" -f "$f" && printf '%s' "$c" > "$f.comment"
EOF2
printf '#!/bin/sh\ncp "$3" "$4"\n' > "$WORKDIR/bin/dropbearconvert"
chmod +x "$WORKDIR/bin/dropbearkey" "$WORKDIR/bin/dropbearconvert"
export DROPBEARKEY="$WORKDIR/bin/dropbearkey" DROPBEARCONVERT="$WORKDIR/bin/dropbearconvert"

ED="ssh-ed25519 AAAAC3NzaC1lZDI1NTE5AAAAIGyd1Bz0RvGq8sXbV2c0FJ4mZ8q9kq8WcU7vQqZ1x2y3 gavan@pc"
RSA="ssh-rsa AAAAB3NzaC1yc2EAAAADAQABAAABAQC7xyzEXAMPLEkeyblobAAAAAAAAAAAAAAAAAA== laptop"

get() { REQUEST_METHOD=GET sh "$CGI" | sed '1,/^\r*$/d'; }
post() {
	body="$1"; origin="${2:-http://zp100.local/app.html}"
	printf '%s' "$body" | REQUEST_METHOD=POST CONTENT_LENGTH=${#body} HTTP_ORIGIN="$origin" sh "$CGI"
}
body_of() { printf '%s\n' "$1" | sed '1,/^\r*$/d'; }
enc() { python3 -c 'import sys, urllib.parse; print(urllib.parse.quote(sys.argv[1], safe=""), end="")' "$1"; }
check() { python3 -c "import json,sys; d=json.loads(sys.argv[1]); assert $1, d" "$2"; }

echo "[1/9] GET with no key file: empty list"
check 'd["ok"] and d["count"]==0 and d["keys"]==[] and d["text"]==""' "$(get)"

echo "[2/9] Wrong admin password is refused, nothing written"
R=$(post "action=set&password=nope&keys=$(enc "$ED")")
printf '%s' "$R" | grep -q '^Status: 401' && check 'd["error"]=="invalid_password"' "$(body_of "$R")"
[ ! -e "$SSH_KEYS_FILE" ]

echo "[3/9] Cross-origin POST is refused"
R=$(post "action=set&password=phoenix&keys=$(enc "$ED")" "http://evil.example")
printf '%s' "$R" | grep -q '^Status: 403'

echo "[4/9] Default password saves two keys (CRLF, blanks and comments dropped)"
R=$(post "action=set&password=phoenix&keys=$(enc "# mine
$ED

$RSA")")
D=$(body_of "$R")
check 'd["ok"] and d["count"]==2 and d["keys"][0]["type"]=="ssh-ed25519" and d["keys"][0]["comment"]=="gavan@pc" and d["keys"][1]["comment"]=="laptop"' "$D"
[ "$(wc -l < "$SSH_KEYS_FILE")" -eq 2 ]
[ "$(stat -c %a "$SSH_KEYS_FILE")" = 600 ] && [ "$(stat -c %a "$(dirname "$SSH_KEYS_FILE")")" = 700 ]
check 'd["count"]==2 and d["text"].splitlines()[0].startswith("ssh-ed25519 ")' "$(get)"

echo "[5/9] Invalid lines (options, junk, quotes) are refused and the file is kept"
for bad in "command=\"rm -rf /\" $ED" "not a key" "ssh-ed25519 AAAAC3NzaC1lZDI1NTE5AAAAIGyd1Bz0RvGq8sXbV2c0 \"quoted\""; do
	R=$(post "action=set&password=phoenix&keys=$(enc "$bad")")
	printf '%s' "$R" | grep -q '^Status: 400' && check 'd["error"]=="invalid_key"' "$(body_of "$R")"
done
[ "$(wc -l < "$SSH_KEYS_FILE")" -eq 2 ]

echo "[6/9] A changed admin password is honoured"
printf '%s' "s3cret" | sha256sum | awk '{print $1}' > "$ADMIN_PASS_FILE"
R=$(post "action=set&password=phoenix&keys=$(enc "$ED")")
printf '%s' "$R" | grep -q '^Status: 401'
check 'd["ok"] and d["count"]==1' "$(body_of "$(post "action=set&password=s3cret&keys=$(enc "$ED")")")"

echo "[7/9] Empty submission clears all keys"
check 'd["ok"] and d["count"]==0' "$(body_of "$(post "action=set&password=s3cret&keys=")")"
[ ! -s "$SSH_KEYS_FILE" ]

echo "[8/9] Generate: wrong password refused, nothing added"
R=$(post "action=generate&password=nope")
printf '%s' "$R" | grep -q '^Status: 401'
[ ! -s "$SSH_KEYS_FILE" ]

echo "[9/9] Generate: private key returned once, public key authorized and matching, no temp files left"
before=$(ls -d /tmp/sshgen.* 2>/dev/null | wc -l)
D=$(body_of "$(post "action=generate&password=s3cret&comment=laptop-1")")
check 'd["ok"] and d["count"]==1 and d["private_key"].startswith("-----BEGIN OPENSSH PRIVATE KEY-----\n") and d["public_key"].startswith("ssh-ed25519 ") and d["public_key"].endswith(" laptop-1") and d["keys"][0]["comment"]=="laptop-1"' "$D"
python3 -c 'import json,sys; d=json.loads(sys.argv[1]); open(sys.argv[2],"w").write(d["private_key"])' "$D" "$WORKDIR/priv"
chmod 600 "$WORKDIR/priv"
[ "$(ssh-keygen -y -f "$WORKDIR/priv" | cut -d' ' -f1-2)" = "$(cut -d' ' -f1-2 "$SSH_KEYS_FILE")" ]
[ "$(ls -d /tmp/sshgen.* 2>/dev/null | wc -l)" = "$before" ]
check 'd["count"]==1 and "private_key" not in d' "$(get)"
R=$(post "action=generate&password=s3cret&comment=bad%20name")
printf '%s' "$R" | grep -q '^Status: 400'

echo ALL_SSHKEYS_CGI_TESTS_PASSED
