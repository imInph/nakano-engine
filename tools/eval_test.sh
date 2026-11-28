#!/bin/sh
# Builds and runs the standalone evaluation tests.
# Usage: sh tools/eval_test.sh [compiler]
set -eu

ROOT=$(CDPATH= cd -- "$(dirname "$0")/.." && pwd)
CC=${1:-${CC:-cc}}
OUT=${TMPDIR:-/tmp}/mmi-eval-test-$$

trap 'rm -f "$OUT"' EXIT HUP INT TERM

"$CC" ${EVAL_TEST_CFLAGS:--O2} -std=c17 -Wall -Wextra -Wshadow -Wpedantic -Werror -I"$ROOT/src" \
    "$ROOT/tools/eval_test.c" "$ROOT/src/eval/eval.c" "$ROOT/src/board/attacks.c" \
    "$ROOT/src/board/movegen.c" "$ROOT/src/board/position.c" "$ROOT/src/board/zobrist.c" \
    "$ROOT/src/util/misc.c" -o "$OUT"
"$OUT"
