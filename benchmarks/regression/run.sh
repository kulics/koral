#!/usr/bin/env bash
# slice 战役 P4 回归量具：同一份用例分别用「基线」与「现行」两套 koralc+std
# 构建，各跑 RUNS 次取最优墙钟，报告比值。门槛（docs/implementation/
# slice-design-implementation.md P4）：纯 push ≤ 1.05×、for-in 零回归、
# map/求和 ≤ 1.03×、s[i] vs xs[i] ≤ 1.03×（同构建内）、小列表足迹 +16～32MB。
#
# 用法：
#   BEFORE_KORALC=/path/before/koralc BEFORE_HOME=/path/before \
#   AFTER_KORALC=/path/after/koralc   AFTER_HOME=/path/after \
#   bash benchmarks/regression/run.sh
# 缺省 AFTER=本仓库 bin/compiler/koralc + 仓库根。
set -u
ROOT="$(cd "$(dirname "$0")" && pwd)"
REPO="$(cd "$ROOT/../.." && pwd)"
BUILD="$ROOT/build"
mkdir -p "$BUILD"

BEFORE_KORALC="${BEFORE_KORALC:-}"
BEFORE_HOME="${BEFORE_HOME:-}"
AFTER_KORALC="${AFTER_KORALC:-$REPO/bin/compiler/koralc}"
AFTER_HOME="${AFTER_HOME:-$REPO}"
RUNS="${RUNS:-3}"
case "$RUNS" in ''|*[!0-9]*) echo "RUNS must be a positive integer" >&2; exit 2 ;; esac
[ "$RUNS" -gt 0 ] || { echo "RUNS must be a positive integer" >&2; exit 2; }

build_one() {
  local koralc="$1" home="$2" case="$3" out="$4"
  rm -f "$out/main" "$out/main.exe"
  KORAL_HOME="$home" "$koralc" build "$ROOT/$case/main.koral" --release -o "$out" \
    > /dev/null 2>&1 || {
      echo "  build FAILED: $case ($koralc)" >&2
      return 1
    }
}

run_best() {
  local bin="$1" best=-1 i out ns cs checksum="" count
  i=0
  while [ "$i" -lt "$RUNS" ]; do
    i=$((i+1))
    out="$("$bin" 2>/dev/null)" || return 1
    count="$(printf '%s\n' "$out" | awk '$1 == "RESULT" { n++ } END { print n + 0 }')"
    [ "$count" -ge 1 ] || return 1
    ns="$(echo "$out" | awk '/^RESULT/ {print $3}' | head -1)"
    cs="$(echo "$out" | awk '/^RESULT/ {print $2}' | head -1)"
    case "$ns" in ''|*[!0-9]*) return 1 ;; esac
    if [ -n "$checksum" ] && [ "$cs" != "$checksum" ]; then return 1; fi
    checksum="$cs"
    if [ "$best" -lt 0 ] || [ "$ns" -lt "$best" ]; then best="$ns"; fi
  done
  echo "$checksum $best"
}

run_slice_best() {
  # index_walk 的第二条 RESULT（切片下标）。
  local bin="$1" best=-1 i out ns cs checksum=""
  i=0
  while [ "$i" -lt "$RUNS" ]; do
    i=$((i+1))
    out="$("$bin" 2>/dev/null)" || return 1
    ns="$(echo "$out" | awk '/^RESULT/ {print $3}' | sed -n 2p)"
    cs="$(echo "$out" | awk '/^RESULT/ {print $2}' | sed -n 2p)"
    case "$ns" in ''|*[!0-9]*) return 1 ;; esac
    if [ -n "$checksum" ] && [ "$cs" != "$checksum" ]; then return 1; fi
    checksum="$cs"
    if [ "$best" -lt 0 ] || [ "$ns" -lt "$best" ]; then best="$ns"; fi
  done
  echo "$checksum $best"
}

rss_kb() {
  local bin="$1"
  local value
  if [ "$(uname -s)" = "Darwin" ]; then
    /usr/bin/time -l "$bin" > /dev/null 2> "$BUILD/rss.txt" || return 1
    value="$(awk '/maximum resident set size/ {print int($1/1024)}' "$BUILD/rss.txt")"
  else
    /usr/bin/time -v "$bin" > /dev/null 2> "$BUILD/rss.txt" || return 1
    value="$(awk -F': ' '/Maximum resident set size/ {print $2}' "$BUILD/rss.txt")"
  fi
  case "$value" in
    ''|*[!0-9]*) return 1 ;;
  esac
  if [ "$value" -le 0 ]; then
    return 1
  fi
  echo "$value"
}

ratio() {
  awk -v a="$1" -v b="$2" 'BEGIN{ if (b == "-" || b == "" || b+0 == 0) printf "-"; else printf "%.3fx", a/b }'
}

ratio_gate() {
  local actual="$1" baseline="$2" limit="$3" label="$4"
  if [ "$actual" = "-" ] || [ "$baseline" = "-" ]; then
    echo "missing timing for $label" >&2
    exit 1
  fi
  awk -v actual="$actual" -v baseline="$baseline" -v limit="$limit" -v label="$label" \
    'BEGIN { if (actual / baseline > limit) { printf "%s regressed: %.3fx > %.3fx\n", label, actual / baseline, limit > "/dev/stderr"; exit 1 } }'
}

binary_path() {
  local base="$1"
  if [ -x "$base/main" ]; then
    printf '%s\n' "$base/main"
  else
    printf '%s\n' "$base/main.exe"
  fi
}

CASES="list_push forin_sum map_sum footprint"
for case in $CASES; do
  echo "== build $case"
  if [ -n "$BEFORE_KORALC" ]; then
    build_one "$BEFORE_KORALC" "$BEFORE_HOME" "$case" "$BUILD/before-$case" || exit 1
  fi
  build_one "$AFTER_KORALC" "$AFTER_HOME" "$case" "$BUILD/after-$case" || exit 1
done
# index_walk 只有现行侧可建（基线无切片语法）；门槛是同构建内 s[i] vs xs[i]。
echo "== build index_walk (after only)"
build_one "$AFTER_KORALC" "$AFTER_HOME" "index_walk" "$BUILD/after-index_walk" || exit 1

echo
echo "| case | metric | before | after | ratio |"
echo "|---|---|---|---|---|"
for case in list_push forin_sum map_sum; do
  b="-"; a="-"; b_cs="-"; a_cs="-"
  if [ -n "$BEFORE_KORALC" ]; then
    b_result="$(run_best "$(binary_path "$BUILD/before-$case")")" || exit 1
    b_cs="${b_result%% *}"; b="${b_result##* }"
  fi
  a_result="$(run_best "$(binary_path "$BUILD/after-$case")")" || exit 1
  a_cs="${a_result%% *}"; a="${a_result##* }"
  if [ "$b_cs" != "-" ] && [ "$b_cs" != "$a_cs" ]; then
    echo "$case checksum changed: $b_cs -> $a_cs" >&2
    exit 1
  fi
  echo "| $case | ns | $b | $a | $(ratio "$a" "$b") |"
  if [ "$b" != "-" ]; then
    limit=1.03
    [ "$case" = "list_push" ] && limit=1.05
    [ "$case" = "forin_sum" ] && limit=1.00
    ratio_gate "$a" "$b" "$limit" "$case" || exit 1
  fi
done

al_result="$(run_best "$(binary_path "$BUILD/after-index_walk")")" || exit 1
al_cs="${al_result%% *}"; al="${al_result##* }"
as_result="$(run_slice_best "$(binary_path "$BUILD/after-index_walk")")" || exit 1
as_cs="${as_result%% *}"; as="${as_result##* }"
if [ "$al_cs" != "$as_cs" ]; then
  echo "index_walk checksums differ: $al_cs vs $as_cs" >&2
  exit 1
fi
echo "| index_walk (list, after) | ns | - | $al | - |"
echo "| index_walk (slice, after) | ns | - | $as | - |"
echo "| index_walk (slice/list in-build gate) | ratio | - | $(ratio "$as" "$al") | - |"
ratio_gate "$as" "$al" 1.03 "index_walk slice/list" || exit 1

if [ -n "$BEFORE_KORALC" ]; then
  br="$(rss_kb "$(binary_path "$BUILD/before-footprint")")" || exit 1
else
  br="-"
fi
ar="$(rss_kb "$(binary_path "$BUILD/after-footprint")")" || exit 1
if [ "$br" = "-" ] || [ -z "$br" ]; then
  echo "| footprint | RSS KB | - | $ar | - |"
else
  rss_delta=$((ar - br))
  if [ "$rss_delta" -ge 0 ]; then
    rss_delta_display="+$rss_delta"
  else
    rss_delta_display="$rss_delta"
  fi
  echo "| footprint | RSS KB | $br | $ar | $rss_delta_display KB |"
  if [ "$rss_delta" -gt 32768 ]; then
    echo "footprint RSS regressed by more than 32MB" >&2
    exit 1
  fi
fi
