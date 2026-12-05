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
NCPU="$(nproc 2>/dev/null || sysctl -n hw.ncpu 2>/dev/null || echo 4)"

for case_dir in "$ROOT"/cases/*/; do
  name="$(basename "$case_dir")"
  echo "== build $name"
  # Both languages at their always-on -O2 tier: koralc --release is clang -O2,
  # go build always optimizes.
  "$KORALC" build "$case_dir/main.koral" --release -o "$BUILD/koral-$name" \
    >/dev/null 2>&1 || echo "  koral FAILED"
  (cd "$case_dir" && go build -o "$BUILD/go-$name" main.go) 2>/dev/null \
    || echo "  go FAILED"
done

# best-of-$RUNS nanoseconds for one binary + args; prints "<checksum> <ns>"
run_bin() {
  local best=-1 checksum="" i out cs ns
  i=0
  while [ "$i" -lt "$RUNS" ]; do
    i=$((i+1))
    out="$("$@" 2>/dev/null)" || { echo "ERR 0"; return; }
    cs="$(echo "$out" | awk '/^RESULT/ {print $2}')"
    ns="$(echo "$out" | awk '/^RESULT/ {print $3}')"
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

echo "$run_rows" | while IFS='|' read -r label stem args; do
  [ -n "$label" ] || continue
  koral_bin="$BUILD/koral-$stem/main"
  [ -x "$koral_bin" ] || koral_bin="$BUILD/koral-$stem/main.exe"
  go_bin="$BUILD/go-$stem"
  koral_cs="-"; koral_ns="-"; go_cs="-"; go_ns="-"
  if [ -x "$koral_bin" ]; then
    res="$(run_bin "$koral_bin" $args)"
    koral_cs="${res%% *}"; koral_ns="${res##* }"
  fi
  if [ -x "$go_bin" ]; then
    res="$(run_bin "$go_bin" $args)"
    go_cs="${res%% *}"; go_ns="${res##* }"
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
  fi
  echo "| $label | $(fmt_ms "$koral_ns") | $(fmt_ms "$go_ns") | $ratio | $check |"
done
