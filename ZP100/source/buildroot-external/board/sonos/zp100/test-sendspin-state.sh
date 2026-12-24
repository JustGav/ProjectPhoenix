#!/bin/sh
# Host test for the SendSpin identity/pairing store and playback clock
# (package/sendspin-cpp/src/zp100_state_store.h, zp100_play_clock.h).
set -eu
ROOT="$(CDPATH= cd -- "$(dirname "$0")" && pwd)"
SRC="$ROOT/../../../package/sendspin-cpp/src"
WORKDIR="${TMPDIR:-/tmp}/zp100-sendspin-state-test"
rm -rf "$WORKDIR"
mkdir -p "$WORKDIR"
c++ -std=c++20 -Wall -Wextra -Werror -O1 -o "$WORKDIR/test_state_store" "$SRC/test_state_store.cpp"
"$WORKDIR/test_state_store" "$WORKDIR"
c++ -std=c++20 -Wall -Wextra -Werror -O1 -o "$WORKDIR/test_play_clock" "$SRC/test_play_clock.cpp"
"$WORKDIR/test_play_clock"
echo "ALL_SENDSPIN_STATE_TESTS_PASSED"
