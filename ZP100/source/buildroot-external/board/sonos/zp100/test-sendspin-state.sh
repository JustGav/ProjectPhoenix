#!/bin/sh
# Host test for the SendSpin identity/pairing store (package/sendspin-cpp/src/zp100_state_store.h).
set -eu
ROOT="$(CDPATH= cd -- "$(dirname "$0")" && pwd)"
SRC="$ROOT/../../../package/sendspin-cpp/src"
WORKDIR="${TMPDIR:-/tmp}/zp100-sendspin-state-test"
rm -rf "$WORKDIR"
mkdir -p "$WORKDIR"
c++ -std=c++20 -Wall -Wextra -Werror -O1 -o "$WORKDIR/test_state_store" "$SRC/test_state_store.cpp"
"$WORKDIR/test_state_store" "$WORKDIR"
echo "ALL_SENDSPIN_STATE_TESTS_PASSED"
