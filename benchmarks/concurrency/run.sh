#!/usr/bin/env bash
# Build the concurrency cases in Koral and Go, run each RUNS times, report the
# best wall time per language as a markdown table. Portable: bash 3.2+.
#
# This is the regression line for the concurrency runtime work (see
# README.md): every row pairs the same workload in Koral and Go so a runtime
# change shows up as a koral/go ratio move, not as an absolute time.
set -u
ROOT="$(cd "$(dirname "$0")" && pwd)"
REPO="$(cd "$ROOT/../.." && pwd)"
BUILD="$ROOT/build"
mkdir -p "$BUILD"

KORALC="${KORALC:-$REPO/bin/compiler/koralc}"
RUNS="${RUNS:-3}"
case "$RUNS" in ''|*[!0-9]*) echo "RUNS must be a positive integer" >&2; exit 2 ;; esac
[ "$RUNS" -gt 0 ] || { echo "RUNS must be a positive integer" >&2; exit 2; }
NCPU="$(nproc 2>/dev/null || sysctl -n hw.ncpu 2>/dev/null || echo 4)"

build_failures=0
for case_dir in "$ROOT"/cases/*/; do
  name="$(basename "$case_dir")"
  echo "== build $name"
  # Both languages at their optimized release tier: koralc --release is clang -O3,
  # go build always optimizes.
  rm -f "$BUILD/koral-$name/main" "$BUILD/koral-$name/main.exe"
  "$KORALC" build "$case_dir/main.koral" --release -o "$BUILD/koral-$name" \
    >/dev/null 2>&1 || { echo "  koral FAILED" >&2; build_failures=1; }
  rm -f "$BUILD/go-$name" "$BUILD/go-$name.exe"
  (cd "$case_dir" && go build -o "$BUILD/go-$name" main.go) 2>/dev/null \
    || { echo "  go FAILED" >&2; build_failures=1; }
done
[ "$build_failures" -eq 0 ] || exit 1

# best-of-$RUNS nanoseconds for one binary + args; prints "<checksum> <ns>"
run_bin() {
  local best=-1 checksum="" i out cs ns count
  i=0
  while [ "$i" -lt "$RUNS" ]; do
    i=$((i+1))
    out="$("$@" 2>/dev/null)" || return 1
    count="$(printf '%s\n' "$out" | awk '$1 == "RESULT" { n++ } END { print n + 0 }')"
    [ "$count" -eq 1 ] || return 1
    cs="$(echo "$out" | awk '/^RESULT/ {print $2}')"
    ns="$(echo "$out" | awk '/^RESULT/ {print $3}')"
    case "$ns" in ''|*[!0-9]*) return 1 ;; esac
    if [ -n "$checksum" ] && [ "$cs" != "$checksum" ]; then return 1; fi
    checksum="$cs"
    if [ "$best" -lt 0 ] || [ "$ns" -lt "$best" ]; then best="$ns"; fi
  done
  echo "$checksum $best"
}

fmt_ms() {
  if [ "$1" = "-" ] || [ -z "$1" ]; then echo "-"; else awk -v ns="$1" 'BEGIN{printf "%.2f ms", ns/1000000}'; fi
}

echo
echo "| case | koral | go | koral speedup | check |"
echo "|---|---|---|---|---|"
# label|stem|args
run_rows="\
spawn_join 1core|spawn_join|
fanout 10k|fanout|
park_unpark|park_unpark|
mutex_contended|mutex_contended|
tcp_echo 1k x50|tcp_echo|1000 50
tcp_echo 10k x50|tcp_echo|10000 50
taskpool w=1|taskpool_scale|1
taskpool w=2|taskpool_scale|2
taskpool w=4|taskpool_scale|4
taskpool w=$NCPU|taskpool_scale|$NCPU"

failure_marker="$BUILD/concurrency.failed"
rm -f "$failure_marker"
echo "$run_rows" | while IFS='|' read -r label stem args; do
  [ -n "$label" ] || continue
  koral_bin="$BUILD/koral-$stem/main"
  [ -x "$koral_bin" ] || koral_bin="$BUILD/koral-$stem/main.exe"
  go_bin="$BUILD/go-$stem"
  koral_cs="-"; koral_ns="-"; go_cs="-"; go_ns="-"
  if [ -x "$koral_bin" ]; then
    if res="$(run_bin "$koral_bin" $args)"; then
      koral_cs="${res%% *}"; koral_ns="${res##* }"
    else
      touch "$failure_marker"
    fi
  else
    touch "$failure_marker"
  fi
  if [ -x "$go_bin" ]; then
    if res="$(run_bin "$go_bin" $args)"; then
      go_cs="${res%% *}"; go_ns="${res##* }"
    else
      touch "$failure_marker"
    fi
  else
    touch "$failure_marker"
  fi
  ratio="-"
  if [ "$koral_ns" != "-" ] && [ "$go_ns" != "-" ] && [ "$koral_ns" -gt 0 ] 2>/dev/null; then
    ratio="$(awk -v a="$go_ns" -v b="$koral_ns" 'BEGIN{printf "%.2fx", a/b}')"
  fi
  check="ok"
  if [ "$koral_cs" = "-" ] || [ "$go_cs" = "-" ]; then
    check="-"
  elif [ "$koral_cs" != "$go_cs" ]; then
    check="MISMATCH($koral_cs vs $go_cs)"
    touch "$failure_marker"
  fi
  echo "| $label | $(fmt_ms "$koral_ns") | $(fmt_ms "$go_ns") | $ratio | $check |"
done
[ ! -e "$failure_marker" ] || exit 1
