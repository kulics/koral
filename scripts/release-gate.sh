#!/usr/bin/env bash
# Build stage1/stage2 from the bridge seed and run the release-sized correctness
# gates. Heavy differential, sanitizer and 10k-network matrices intentionally
# remain in scripts/verify.sh.
set -euo pipefail

SCRIPT_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
ROOT="${KORAL_RELEASE_ROOT:-$SCRIPT_ROOT}"
cd "$ROOT"

case "$(uname -s 2>/dev/null)" in
  MINGW*|MSYS*|CYGWIN*|Windows_NT)
    WINDOWS=1
    EXE=".exe"
    LINK_LIBS="-lws2_32 -lbcrypt -lpsapi"
    WIN_STACK="-Wl,/STACK:8388608"
    OS_NAME="windows"
    ;;
  Darwin)
    WINDOWS=0
    EXE=""
    LINK_LIBS="-lm -lpthread"
    WIN_STACK=""
    OS_NAME="macos"
    ;;
  *)
    WINDOWS=0
    EXE=""
    LINK_LIBS="-lm -lpthread"
    WIN_STACK=""
    OS_NAME="linux"
    ;;
esac

case "$(uname -m)" in
  arm64|ARM64|aarch64) ARCH_NAME="aarch64" ;;
  x86_64|AMD64) ARCH_NAME="x86_64" ;;
  *)
    echo "error: unsupported release architecture: $(uname -m)" >&2
    exit 1
    ;;
esac
TARGET="$OS_NAME-$ARCH_NAME"
DEFAULT_TEST_JOBS=8
if [ "$OS_NAME" = "macos" ]; then
  DEFAULT_TEST_JOBS=4
fi
TEST_JOBS="${KORAL_TEST_JOBS:-$DEFAULT_TEST_JOBS}"

resolve_executable() {
  local value="$1"
  local found
  if [ "$WINDOWS" = "1" ] && command -v cygpath >/dev/null 2>&1; then
    case "$value" in
      [A-Za-z]:[\\/]*)
        value="$(cygpath -u "$value")"
        ;;
    esac
  fi
  found="$(command -v "$value" 2>/dev/null || true)"
  if [ -n "$found" ] && [ -f "$found" ]; then
    printf '%s\n' "$found"
    return 0
  fi
  if [ -f "$value" ] && [ -x "$value" ]; then
    printf '%s\n' "$value"
    return 0
  fi
  return 1
}

resolve_clang() {
  local candidate swift_path swift_real
  if [ -n "${KORAL_CLANG:-}" ]; then
    candidate="$(resolve_executable "$KORAL_CLANG" || true)"
    if [ -z "$candidate" ]; then
      echo "error: KORAL_CLANG does not name an executable: $KORAL_CLANG" >&2
      return 1
    fi
    printf '%s\n' "$candidate"
    return 0
  fi

  candidate="$(resolve_executable clang || true)"
  if [ -n "$candidate" ]; then
    printf '%s\n' "$candidate"
    return 0
  fi

  for swift_tool in swift swiftc; do
    swift_path="$(command -v "$swift_tool" 2>/dev/null || true)"
    if [ -n "$swift_path" ]; then
      swift_real="$(readlink -f "$swift_path" 2>/dev/null || printf '%s\n' "$swift_path")"
      candidate="$(dirname "$swift_real")/clang$EXE"
      if [ -f "$candidate" ] && [ -x "$candidate" ]; then
        printf '%s\n' "$candidate"
        return 0
      fi
    fi
  done

  echo "error: Could not find clang. Set KORAL_CLANG or install clang." >&2
  return 1
}

CLANG="$(resolve_clang)"
if [ "$WINDOWS" = "1" ] && command -v cygpath >/dev/null 2>&1; then
  export KORAL_CLANG="$(cygpath -w "$CLANG")"
  ROOT_KORAL_HOME="$(cygpath -w "$ROOT")"
else
  export KORAL_CLANG="$CLANG"
  ROOT_KORAL_HOME="$ROOT"
fi

SEED=""
SEED_HOME=""
SEED_KORAL_HOME=""
if [ -n "${KORAL_STAGE0:-}" ]; then
  SEED="$(resolve_executable "$KORAL_STAGE0" || true)"
  if [ -z "$SEED" ]; then
    echo "error: KORAL_STAGE0 does not name an executable: $KORAL_STAGE0" >&2
    exit 1
  fi
  SEED_HOME="$(cd "$(dirname "$SEED")/.." && pwd -P)"
  for required in \
    "bin/koralc$EXE" \
    VERSION \
    std/koral.toml \
    std/koral_runtime.c \
    std/runtime/koral_runtime_os.c \
    std/runtime/koral_runtime_process.c \
    std/runtime/koral_runtime_thread.c \
    std/runtime/koral_runtime_net.c \
    std/runtime/koral_runtime_unicode.c
  do
    if [ ! -f "$SEED_HOME/$required" ]; then
      echo "error: KORAL_STAGE0 must reference a complete extracted release; missing $required" >&2
      exit 1
    fi
  done
  if [ "$WINDOWS" = "1" ] && command -v cygpath >/dev/null 2>&1; then
    SEED_KORAL_HOME="$(cygpath -w "$SEED_HOME")"
  else
    SEED_KORAL_HOME="$SEED_HOME"
  fi
else
  swift build -c release --package-path compiler-reference
  for candidate in \
    "compiler-reference/.build/release/koralc$EXE" \
    compiler-reference/.build/*/release/koralc"$EXE"
  do
    if [ -f "$candidate" ] && [ -x "$candidate" ]; then
      SEED="$candidate"
      break
    fi
  done
  if [ -z "$SEED" ]; then
    echo "error: Swift seed binary not found" >&2
    exit 1
  fi
  SEED_HOME="$ROOT"
  SEED_KORAL_HOME="$ROOT_KORAL_HOME"
fi

VERSION="$(tr -d '[:space:]' < VERSION)"
EXPECTED_VERSION="koralc $VERSION ($TARGET)"
if [ -n "${KORAL_STAGE0:-}" ]; then
  STAGE0_VERSION="$(tr -d '[:space:]' < "$SEED_HOME/VERSION")"
  STAGE0_IDENTITY="$(KORAL_HOME="$SEED_KORAL_HOME" "$SEED" --version)"
  if [ "$STAGE0_IDENTITY" != "koralc $STAGE0_VERSION ($TARGET)" ]; then
    echo "error: stage0 identity mismatch: $STAGE0_IDENTITY" >&2
    exit 1
  fi
fi

RUNTIME_C_SOURCES=(
  std/koral_runtime.c
  std/runtime/koral_runtime_os.c
  std/runtime/koral_runtime_process.c
  std/runtime/koral_runtime_thread.c
  std/runtime/koral_runtime_net.c
  std/runtime/koral_runtime_unicode.c
)

compile_generated_output() {
  local output_dir="$1"
  local executable="$2"
  local module stem source object pending
  local -a generated_objects=()
  local -a pending_pids=()
  while IFS= read -r module; do
    if [ "$module" = "metadata" ]; then
      stem="koralc_metadata"
    else
      stem="koralc_${module}"
    fi
    source="$output_dir/${stem}.c"
    object="$output_dir/${stem}.o"
    "$CLANG" -c "$source" -I std -I "$output_dir" -o "$object" \
      -Wno-everything -O3 &
    pending_pids+=("$!")
    generated_objects+=("$object")
    if [ "${#pending_pids[@]}" -ge 8 ]; then
      for pending in "${pending_pids[@]}"; do wait "$pending"; done
      pending_pids=()
    fi
  done < "$output_dir/koralc_modules.txt"
  for pending in "${pending_pids[@]}"; do wait "$pending"; done
  "$CLANG" "${generated_objects[@]}" "${RUNTIME_C_SOURCES[@]}" -I std \
    -o "$executable" -Wno-everything -O3 $LINK_LIBS $WIN_STACK
}

compare_generated_outputs() {
  local left="$1"
  local right="$2"
  local module stem
  cmp "$left/koralc_modules.txt" "$right/koralc_modules.txt" || return 1
  cmp "$left/koralc_common.h" "$right/koralc_common.h" || return 1
  cmp "$left/koral_exports.h" "$right/koral_exports.h" || return 1
  while IFS= read -r module; do
    if [ "$module" = "metadata" ]; then
      stem="koralc_metadata"
    else
      stem="koralc_${module}"
    fi
    cmp "$left/${stem}.c" "$right/${stem}.c" || return 1
    cmp "$left/${stem}.h" "$right/${stem}.h" || return 1
  done < "$left/koralc_modules.txt"
}

WORK="$ROOT/.verify-work"
rm -rf "$WORK"
mkdir -p "$WORK/s2" "$WORK/s3" "$WORK/rc"

KORAL_HOME="$SEED_KORAL_HOME" "$SEED" build \
  --package-config tests/compiler-runner/koral.toml \
  --target-module compiler_runner \
  -o bin/compiler-test-runner
KORAL_HOME="$SEED_KORAL_HOME" "$SEED" build \
  --package-config compiler/koral.toml \
  --target-module koralc \
  --release \
  -o bin/compiler

export KORAL_HOME="$ROOT_KORAL_HOME"

"$ROOT/bin/compiler-test-runner/compiler_runner$EXE" \
  --compiler bootstrap \
  --bootstrap-koralc "$ROOT/bin/compiler/koralc$EXE" \
  --timeout 120 -j "$TEST_JOBS" \
  --report-file "$WORK/release-main.log"
echo "[release-gate] runner suite OK"

"$ROOT/bin/compiler/koralc$EXE" emit-c \
  --package-config compiler/koral.toml \
  --target-module koralc \
  -o "$WORK/s2"
echo "[release-gate] stage2 emit OK"
test ! -e "$WORK/s2/koralc.c"
compile_generated_output "$WORK/s2" "$WORK/s2/koralc$EXE"
echo "[release-gate] stage2 compile OK"
"$WORK/s2/koralc$EXE" emit-c \
  --package-config compiler/koral.toml \
  --target-module koralc \
  -o "$WORK/s3"
echo "[release-gate] stage3 emit OK"
test ! -e "$WORK/s3/koralc.c"

compare_generated_outputs "$WORK/s2" "$WORK/s3"
echo "[release-gate] fixed point OK"
dangling="$(grep -hE '^[a-zA-Z_][a-zA-Z0-9_]*\(\);' "$WORK/s3"/koralc_*.c | wc -l | tr -d ' ' || true)"
test "$dangling" = "0"
echo "[release-gate] dangling scan OK"

echo "[release-gate] stage2 version: $("$WORK/s2/koralc$EXE" --version)"
"$WORK/s2/koralc$EXE" --version | grep -Fx "$EXPECTED_VERSION"
echo "[release-gate] version identity OK"

"$WORK/s2/koralc$EXE" emit-c \
  tests/runtime-cases/rc_counter_pin.koral \
  -o "$WORK/rc"
"$CLANG" -I std -DKORAL_RC_STATS \
  "$WORK/rc/rc_counter_pin.c" "${RUNTIME_C_SOURCES[@]}" \
  -o "$WORK/rc/rc_counter_pin$EXE" \
  -Wno-everything -O1 $LINK_LIBS $WIN_STACK
echo "[release-gate] RC pin compile OK"
"$WORK/rc/rc_counter_pin$EXE" > "$WORK/rc/rc_counter_pin.out"

grep -q '^w1_alias_retains=0$' "$WORK/rc/rc_counter_pin.out"
grep -q '^w2_move_chain_retains=0$' "$WORK/rc/rc_counter_pin.out"
grep -q '^w3_multiread_retains=1$' "$WORK/rc/rc_counter_pin.out"
grep -q '^w5_probe_move_releases=1$' "$WORK/rc/rc_counter_pin.out"
grep -q '^w6_probe_alias_releases=0$' "$WORK/rc/rc_counter_pin.out"
grep -q '^w7_into_frozen_retains=0$' "$WORK/rc/rc_counter_pin.out"
grep -q '^w8_init_memory_retains=1$' "$WORK/rc/rc_counter_pin.out"
grep -q '^w9_compare_retains=0 w9_compare_releases=0$' "$WORK/rc/rc_counter_pin.out"
grep -q '^w11_subscript_retains=0 w11_subscript_releases=0$' "$WORK/rc/rc_counter_pin.out"
grep -q '^w12_atomic_retains=0 w12_atomic_releases=0$' "$WORK/rc/rc_counter_pin.out"
grep -q '^w10_vtable_net=0 false$' "$WORK/rc/rc_counter_pin.out"

echo "release gate OK: target=$TARGET stage2=$WORK/s2/koralc$EXE"
