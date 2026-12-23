#!/usr/bin/env bash
# Build every benchmark case in Koral/Go/Swift/Rust, run each 3x, report the
# best wall time per language as a markdown table. Portable: bash 3.2+.
set -u
ROOT="$(cd "$(dirname "$0")" && pwd)"
REPO="$(cd "$ROOT/.." && pwd)"
BUILD="$ROOT/build"
mkdir -p "$BUILD"

KORALC="${KORALC:-$REPO/bin/compiler/koralc}"
RUNS="${RUNS:-3}"
LANGUAGES="${LANGUAGES:-koral go swift rust}"
case "$RUNS" in ''|*[!0-9]*) echo "RUNS must be a positive integer" >&2; exit 2 ;; esac
[ "$RUNS" -gt 0 ] || { echo "RUNS must be a positive integer" >&2; exit 2; }

build_failures=0
for case_dir in "$ROOT"/cases/*/; do
  name="$(basename "$case_dir")"
  echo "== build $name"
  for lang in $LANGUAGES; do
    case "$lang" in
      koral)
        rm -f "$BUILD/koral-$name/main" "$BUILD/koral-$name/main.exe"
        "$KORALC" build "$case_dir/main.koral" --release -o "$BUILD/koral-$name" >/dev/null 2>&1
        ;;
      go)
        rm -f "$BUILD/go-$name" "$BUILD/go-$name.exe"
        (cd "$case_dir" && go build -o "$BUILD/go-$name" main.go) 2>/dev/null
        ;;
      swift)
        rm -f "$BUILD/swift-$name" "$BUILD/swift-$name.exe"
        swiftc -O "$case_dir/main.swift" -o "$BUILD/swift-$name" 2>/dev/null
        ;;
      rust)
        rm -f "$BUILD/rust-$name" "$BUILD/rust-$name.exe"
        if [ "$name" = "regex_scan" ]; then
          continue
        fi
        rustc -C opt-level=2 "$case_dir/main.rs" -o "$BUILD/rust-$name" 2>/dev/null
        ;;
      *)
        echo "  unsupported benchmark language: $lang" >&2
        exit 2
        ;;
    esac
    if [ $? -ne 0 ]; then
      echo "  $lang FAILED" >&2
      build_failures=1
    fi
  done
done
[ "$build_failures" -eq 0 ] || exit 1

# best-of-$RUNS nanoseconds for one binary; prints "<checksum> <ns>"
run_case() {
  local bin="$1"
  local best=-1 checksum=""
  local i out cs ns count
  i=0
  while [ "$i" -lt "$RUNS" ]; do
    i=$((i+1))
    out="$("$bin" 2>/dev/null)" || return 1
    count="$(printf '%s\n' "$out" | awk '$1 == "RESULT" { n++ } END { print n + 0 }')"
    [ "$count" -eq 1 ] || return 1
    cs="$(echo "$out" | awk '/^RESULT/ {print $2}')"
    ns="$(echo "$out" | awk '/^RESULT/ {print $3}')"
    case "$ns" in
      ''|*[!0-9]*) return 1 ;;
    esac
    if [ -n "$checksum" ] && [ "$cs" != "$checksum" ]; then
      return 1
    fi
    checksum="$cs"
    if [ "$best" -lt 0 ] || [ "$ns" -lt "$best" ]; then best="$ns"; fi
  done
  echo "$checksum $best"
}

fmt_ms() {
  if [ "$1" = "-" ] || [ -z "$1" ]; then echo "-"; else awk -v ns="$1" 'BEGIN{printf "%.2f ms", ns/1000000}'; fi
}
ratio_vs() {
  if [ "$1" = "-" ] || [ -z "$1" ] || [ "$2" = "-" ] || [ "$2" -le 0 ] 2>/dev/null; then echo "-"; else awk -v a="$1" -v b="$2" 'BEGIN{printf "%.2fx", a/b}'; fi
}

echo
echo "| case | koral | go | swift | rust | koral vs best |"
echo "|---|---|---|---|---|---|"
run_failures=0
for case_dir in "$ROOT"/cases/*/; do
  name="$(basename "$case_dir")"
  koral_cs="-"; go_cs="-"; swift_cs="-"; rust_cs="-"
  koral_ns="-"; go_ns="-"; swift_ns="-"; rust_ns="-"
  for lang in koral go swift rust; do
    case " $LANGUAGES " in
      *" $lang "*) ;;
      *) continue ;;
    esac
    if [ "$lang" = "rust" ] && [ "$name" = "regex_scan" ]; then
      continue
    fi
    bin="$BUILD/$lang-$name"
    # koralc emits <outdir>/<source stem>; the others are plain binaries
    if [ "$lang" = koral ]; then
      bin="$BUILD/koral-$name/main"
      [ -x "$bin" ] || bin="$BUILD/koral-$name/main.exe"
    fi
    if [ ! -x "$bin" ]; then
      echo "selected benchmark binary missing: $name/$lang" >&2
      run_failures=1
      continue
    fi
    if ! res="$(run_case "$bin")"; then
      echo "benchmark run failed: $name/$lang" >&2
      run_failures=1
      continue
    fi
    cs="${res%% *}"; ns="${res##* }"
    if [ "$lang" = koral ]; then koral_cs="$cs"; koral_ns="$ns"; fi
    if [ "$lang" = go ]; then go_cs="$cs"; go_ns="$ns"; fi
    if [ "$lang" = swift ]; then swift_cs="$cs"; swift_ns="$ns"; fi
    if [ "$lang" = rust ]; then rust_cs="$cs"; rust_ns="$ns"; fi
  done
  uniq="$(echo "$koral_cs $go_cs $swift_cs $rust_cs" | tr ' ' '\n' | grep -v '^-$' | grep -v '^$' | sort -u | wc -l | tr -d ' ')"
  warn=""
  if [ "$uniq" -gt 1 ]; then
    warn=" checksum-mismatch"
    run_failures=1
  fi
  # The bar is the mainstream pair (Go, Swift) -- rust is a reference
  # ceiling and koral cannot be its own baseline. Matches the README's
  # ratio column.
  best=-1
  for ns in $go_ns $swift_ns; do
    [ "$ns" = "-" ] && continue
    if [ "$best" -lt 0 ] || [ "$ns" -lt "$best" ]; then best="$ns"; fi
  done
  echo "| $name$warn | $(fmt_ms "$koral_ns") | $(fmt_ms "$go_ns") | $(fmt_ms "$swift_ns") | $(fmt_ms "$rust_ns") | $(ratio_vs "$koral_ns" "$best") |"
done
echo
echo "(best of $RUNS runs; lower is better; 'koral vs best' = koral-time / fastest(Go, Swift) time)"
[ "$run_failures" -eq 0 ] || exit 1
