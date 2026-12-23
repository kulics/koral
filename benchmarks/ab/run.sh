#!/usr/bin/env bash
# Build and run the A/B instruments (NOT comparison cases -- see README.md).
# Prints each instrument's RESULT lines best-of-$RUNS. Same-session A/B only:
#   KORALC=/path/to/koralc-before benchmarks/ab/run.sh > /tmp/before.txt
#   KORALC=/path/to/koralc-after  benchmarks/ab/run.sh > /tmp/after.txt
# Compare the two Koral rows; the Go/Swift/Rust rows are same-shape floor
# references for the session, not a scoreboard. Portable: bash 3.2+.
set -u
ROOT="$(cd "$(dirname "$0")" && pwd)"
REPO="$(cd "$ROOT/../.." && pwd)"
BUILD="$ROOT/build"
mkdir -p "$BUILD"

KORALC="${KORALC:-$REPO/bin/compiler/koralc}"
RUNS="${RUNS:-5}"
case "$RUNS" in ''|*[!0-9]*) echo "RUNS must be a positive integer" >&2; exit 2 ;; esac
[ "$RUNS" -gt 0 ] || { echo "RUNS must be a positive integer" >&2; exit 2; }

failures=0
for case_dir in "$ROOT"/*/; do
  name="$(basename "$case_dir")"
  [ -f "$case_dir/main.koral" ] || continue
  echo "== $name"
  rm -f "$BUILD/koral-$name/main" "$BUILD/koral-$name/main.exe"
  "$KORALC" build "$case_dir/main.koral" --release -o "$BUILD/koral-$name" >/dev/null 2>&1 \
    || { echo "  koral FAILED" >&2; failures=1; }
  rm -f "$BUILD/go-$name" "$BUILD/go-$name.exe"
  (cd "$case_dir" && go build -o "$BUILD/go-$name" main.go) 2>/dev/null \
    || { echo "  go FAILED" >&2; failures=1; }
  rm -f "$BUILD/swift-$name" "$BUILD/swift-$name.exe"
  swiftc -O "$case_dir/main.swift" -o "$BUILD/swift-$name" 2>/dev/null \
    || { echo "  swift FAILED" >&2; failures=1; }
  rm -f "$BUILD/rust-$name" "$BUILD/rust-$name.exe"
  rustc -C opt-level=2 "$case_dir/main.rs" -o "$BUILD/rust-$name" 2>/dev/null \
    || { echo "  rust FAILED" >&2; failures=1; }

  expected_checksum=""
  for lang in koral go swift rust; do
    bin="$BUILD/$lang-$name"
    # koralc emits <outdir>/<source stem>; the others are plain binaries
    if [ "$lang" = koral ]; then
      bin="$BUILD/koral-$name/main"
      [ -x "$bin" ] || bin="$BUILD/koral-$name/main.exe"
    fi
    if [ ! -x "$bin" ]; then failures=1; continue; fi
    best=-1
    checksum=""
    i=0
    while [ "$i" -lt "$RUNS" ]; do
      i=$((i+1))
      out="$("$bin" 2>/dev/null)" || { best=-1; break; }
      count="$(printf '%s\n' "$out" | awk '$1 == "RESULT" { n++ } END { print n + 0 }')"
      if [ "$count" -lt 1 ]; then best=-1; break; fi
      cs="$(echo "$out" | awk '/^RESULT/ {print $2}')"
      ns="$(echo "$out" | awk '/^RESULT/ {print $3}')"
      case "$ns" in ''|*[!0-9]*) best=-1; break ;; esac
      if [ -n "$checksum" ] && [ "$cs" != "$checksum" ]; then best=-1; break; fi
      checksum="$cs"
      if [ "$best" -lt 0 ] || [ "$ns" -lt "$best" ]; then best="$ns"; fi
    done
    if [ "$best" -lt 0 ]; then
      echo "  $lang: ERR"
      failures=1
    else
      if [ -n "$expected_checksum" ] && [ "$checksum" != "$expected_checksum" ]; then
        echo "  checksum mismatch: $lang $checksum != $expected_checksum" >&2
        failures=1
      elif [ -z "$expected_checksum" ]; then
        expected_checksum="$checksum"
      fi
      echo "  $lang: $checksum $(awk -v ns="$best" 'BEGIN{printf "%.2f ms", ns/1000000}')"
    fi
  done
  [ "$failures" -eq 0 ] || exit 1
done
