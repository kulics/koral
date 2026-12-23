#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "$0")" && pwd)"
REPO="$(cd "$ROOT/../.." && pwd)"
BUILD="$ROOT/build"
KORALC="${KORALC:-$REPO/bin/compiler/koralc}"
RUNS="${RUNS:-3}"
case "$RUNS" in ''|*[!0-9]*) echo "RUNS must be a positive integer" >&2; exit 2 ;; esac
[ "$RUNS" -gt 0 ] || { echo "RUNS must be a positive integer" >&2; exit 2; }

mkdir -p "$BUILD"
"$KORALC" build "$ROOT/main.koral" --release -o "$BUILD/compress-bench"
python3 "$ROOT/compare.py" "$BUILD/compress-bench/main" --runs "$RUNS"
