#!/bin/sh
# Builds and runs the standalone Polyglot book tests.
# Usage: sh tools/book_test.sh [compiler]
set -eu

ROOT=$(CDPATH= cd -- "$(dirname "$0")/.." && pwd)
CC=${1:-${CC:-cc}}
OUT=${TMPDIR:-/tmp}/mmi-book-test-$$

trap 'rm -f "$OUT"' EXIT HUP INT TERM

"$CC" ${BOOK_TEST_CFLAGS:--O2} -std=c17 -Wall -Wextra -Wshadow -Wpedantic -Werror -I"$ROOT/src" \
    "$ROOT/tools/book_test.c" "$ROOT/src/book/book.c" "$ROOT/src/board/attacks.c" \
    "$ROOT/src/board/movegen.c" "$ROOT/src/board/position.c" "$ROOT/src/board/zobrist.c" \
    "$ROOT/src/util/misc.c" -o "$OUT"
cd "$ROOT"
"$OUT"
