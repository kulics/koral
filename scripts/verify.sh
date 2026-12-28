#!/usr/bin/env bash
# Run the full verification chain. Works on macOS, Linux and Windows (Git Bash).
#
# Order: cheap repo-hygiene gates FIRST (they fail in minutes), then the
# evidence ladder in dependency order. Stale generated docs are the most
# common late failure and cost a full re-run to discover -- the doc gate must
# stay near the front.
#
# Invariants that must NOT move (each is a kind of evidence; see also
# docs/implementation/bootstrap-productization.md):
#   * Trust boundary: the harness is built by pinned Koral stage0, never by the
#     implementation under test, and before any suite verdict runs.
#   * stage0 is a bootstrap input, not the language-semantics oracle. It must
#     build the current compiler and runner; its own semantics may intentionally
#     predate new language rules.
#   * The fixed-point binary owns every compiler-case EXPECT verdict and every
#     post-bootstrap semantic pin.
#   * stage1 only bootstraps stage2; fixed point, not stage0 agreement, proves
#     that the current implementation reproduces itself.
#   * Nothing that needs $BOOTSTRAP may run before step 1 builds it.
#
# Windows notes:
#   * Run from Git Bash (or any bash with `cmp`, `grep`, `test`).
#   * Native Windows binaries append `.exe`; this script asks for the
#     extension rather than hardcoding a spelling. The test runner already
#     accepts both.
#   * Work files go under the repository, not `/tmp`, so a native Windows
#     tool sees a real directory.

set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT"

# ── platform shims ────────────────────────────────────────────────────────────
case "$(uname -s 2>/dev/null)" in
  MINGW*|MSYS*|CYGWIN*|Windows_NT) WINDOWS=1 ;;
  *) WINDOWS=0 ;;
esac

if [ "$WINDOWS" = "1" ]; then
  EXE=".exe"
  # koral_runtime.c pulls in Winsock/BCrypt/PSAPI; the drivers add these
  # themselves, but the hand-rolled clang lines below must too.
  WIN_LIBS="-lws2_32 -lbcrypt -lpsapi"
  # Windows defaults the main thread's stack to 1MB (PE header) while
  # macOS/Linux give 8MB: deep-but-legal nesting overflows the compilers this
  # script links by hand (deep_else_if_chain was exactly this). The drivers
  # pass the same flag on every link they perform.
  WIN_STACK="-Wl,/STACK:8388608"
else
  EXE=""
  WIN_LIBS=""
  WIN_STACK=""
fi

case "$(uname -m 2>/dev/null)" in
  arm64|ARM64|aarch64) ARCH_NAME="aarch64" ;;
  x86_64|AMD64) ARCH_NAME="x86_64" ;;
  *) echo "error: unsupported verification architecture: $(uname -m)" >&2; exit 1 ;;
esac
if [ "$WINDOWS" = "1" ]; then
  OS_NAME="windows"
elif uname -s 2>/dev/null | grep -q '^Darwin$'; then
  OS_NAME="macos"
else
  OS_NAME="linux"
fi
TARGET="$OS_NAME-$ARCH_NAME"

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
  local candidate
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

  if [ "$WINDOWS" = "1" ]; then
    CLANG_FALLBACKS=(
      "/c/Program Files/LLVM/bin/clang.exe"
      "/c/Program Files/Microsoft Visual Studio/2022/Community/VC/Tools/Llvm/x64/bin/clang.exe"
    )
  else
    CLANG_FALLBACKS=(
      "/usr/bin/clang"
      "/usr/local/bin/clang"
      "/opt/homebrew/opt/llvm/bin/clang"
      "/usr/local/opt/llvm/bin/clang"
    )
  fi
  for candidate in "${CLANG_FALLBACKS[@]}"; do
    if [ -f "$candidate" ] && [ -x "$candidate" ]; then
      printf '%s\n' "$candidate"
      return 0
    fi
  done

  echo "error: Could not find clang. Set KORAL_CLANG or put clang on PATH." >&2
  return 1
}

CLANG="$(resolve_clang)"
export CLANG
if [ "$WINDOWS" = "1" ] && command -v cygpath >/dev/null 2>&1; then
  export KORAL_CLANG="$(cygpath -w "$CLANG")"
else
  export KORAL_CLANG="$CLANG"
fi

RUNTIME_C_SOURCES=(
  std/koral_runtime.c
  std/runtime/koral_runtime_os.c
  std/runtime/koral_runtime_process.c
  std/runtime/koral_runtime_thread.c
  std/runtime/koral_runtime_net.c
  std/runtime/koral_runtime_unicode.c
)

compile_runtime_objects() {
  local output_prefix="$1"
  shift
  local index=0
  local source
  RUNTIME_OBJECTS=()
  for source in "${RUNTIME_C_SOURCES[@]}"; do
    local object_file="${output_prefix}_${index}.o"
    "$CLANG" -c -I std "$@" "$source" -o "$object_file" \
      -Wno-everything -O1
    RUNTIME_OBJECTS+=("$object_file")
    index=$((index + 1))
  done
}

compile_generated_output() {
  local output_dir="$1"
  local executable="$2"
  local module manifest stem source object
  local -a generated_objects=()
  local -a pending_pids=()
  local parallel_limit=8
  manifest="$output_dir/koralc_modules.txt"
  test -s "$manifest"

  while IFS= read -r module; do
    if [ "$module" = "metadata" ]; then
      stem="koralc_metadata"
    else
      stem="koralc_${module}"
    fi
    source="$output_dir/${stem}.c"
    object="$output_dir/${stem}.o"
    test -s "$source"
    "$CLANG" -c "$source" -I std -I "$output_dir" -o "$object" \
      -Wno-everything -O3 &
    pending_pids+=("$!")
    generated_objects+=("$object")
    if [ "${#pending_pids[@]}" -ge "$parallel_limit" ]; then
      for pending in "${pending_pids[@]}"; do
        wait "$pending"
      done
      pending_pids=()
    fi
  done < "$manifest"
  for pending in "${pending_pids[@]}"; do
    wait "$pending"
  done

  compile_runtime_objects "$output_dir/verify_runtime" -O3
  "$CLANG" "${generated_objects[@]}" "${RUNTIME_OBJECTS[@]}" -I std \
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

# Libraries for the hand-rolled clang LINK lines. Windows folds them into the
# CRT; POSIX needs them spelled out (Linux in particular: the f32 math shims
# in koral_runtime.c resolve against libm, and glibc keeps pthread separate on
# older releases). The driver links the same set via std/koral.toml's platform
# overlay; only the lines below bypass that manifest.
if [ "$WINDOWS" = "1" ]; then
  LINK_LIBS="$WIN_LIBS"
else
  LINK_LIBS="-lm -lpthread"
fi

STAGE0=""
BOOTSTRAP="bin/compiler/koralc$EXE"
RUNNER="bin/compiler-test-runner/compiler_runner$EXE"
KORAL_TOOL="$ROOT/bin/koral-tool/koral$EXE"

pin_koral_compiler() {
  local path="$1"
  if [ "$WINDOWS" = "1" ] && command -v cygpath >/dev/null 2>&1; then
    export KORAL_KORALC="$(cygpath -w "$path")"
  else
    export KORAL_KORALC="$path"
  fi
}

# Per-command hang-detector budget (compile and program runs each get this
# much wall). Calibrated 2026-12-04 from measured case times at -j 8: p50 6.5s,
# p99 21s, max 36.5s single-compiler -- and the differential runs BOTH
# compilers per case, so a machine starvation window pushed even one-line
# cases past the old 60s. 120s still catches a true hang: nothing healthy
# compiles for two minutes.
CASE_TIMEOUT=120

# Work files live in the repo so every tool resolves them the same way.
WORK="$ROOT/.verify-work"
rm -rf "$WORK"
mkdir -p "$WORK"

say() { printf '\n=== %s ===\n' "$*"; }

# ── 0) resolve the pinned native stage0 ─────────────────────────────────────
say "0. resolve pinned stage0"
if [ -n "${KORAL_STAGE0:-}" ]; then
  STAGE0="$(resolve_executable "$KORAL_STAGE0" || true)"
  if [ -z "$STAGE0" ]; then
    echo "error: KORAL_STAGE0 does not name an executable: $KORAL_STAGE0" >&2
    exit 1
  fi
  STAGE0_HOME="$(cd "$(dirname "$STAGE0")/.." && pwd -P)"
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
    if [ ! -f "$STAGE0_HOME/$required" ]; then
      echo "error: KORAL_STAGE0 must reference a complete extracted release; missing $required" >&2
      exit 1
    fi
  done
  if [ "$WINDOWS" = "1" ] && command -v cygpath >/dev/null 2>&1; then
    STAGE0_KORAL_HOME="$(cygpath -w "$STAGE0_HOME")"
  else
    STAGE0_KORAL_HOME="$STAGE0_HOME"
  fi
else
  STAGE0_PACKAGE="$(python3 scripts/resolve-stage0.py \
    --manifest bootstrap/stage0.toml \
    --cache-dir "$WORK/stage0" \
    --target "$TARGET" \
    --print package)"
  STAGE0_HOME="$STAGE0_PACKAGE"
  STAGE0="$STAGE0_HOME/bin/koralc$EXE"
  if [ "$WINDOWS" = "1" ] && command -v cygpath >/dev/null 2>&1; then
    STAGE0_KORAL_HOME="$(cygpath -w "$STAGE0_HOME")"
  else
    STAGE0_KORAL_HOME="$STAGE0_HOME"
  fi
fi
test -f "$STAGE0" && test -x "$STAGE0"
export KORAL_HOME="$STAGE0_KORAL_HOME"

# ── 0b) repo hygiene gates (cheap; run first) ─
# Doc freshness, the formatter self-test and project layout are
# repo-consistency questions about the tree, not verdicts on the
# implementation -- they need no suite and no bootstrap. Built with the
# stage0 (fast) and run before every heavy stage so a stale docs/api page
# or a stray .koral file fails the chain in the first minutes instead of
# the last.
# Build the project tool itself with pinned stage0, then use that tool for
# every non-bootstrap toolchain package. Pin the child compiler so a stale
# bin/compiler cannot influence these cheap gates.
say "0b. build project tool (with stage0)"
"$STAGE0" build \
  --package-config toolchain/koral/koral.toml \
  --target-module koral -o bin/koral-tool
pin_koral_compiler "$STAGE0"

say "0b. generated project smoke"
(
  cd "$WORK"
  "$KORAL_TOOL" init init-smoke >/dev/null
  cd init-smoke
  "$KORAL_TOOL" check
)

say "0b. benchmark source check"
for source in \
  benchmarks/cases/*/main.koral \
  benchmarks/concurrency/cases/*/main.koral \
  benchmarks/ab/*/main.koral \
  benchmarks/regression/*/main.koral \
  benchmarks/compress/main.koral
do
  "$STAGE0" check "$source" --std-config std/koral.toml
done

say "0b. repo hygiene: toolchain"
for pkg in \
  toolchain/koral \
  toolchain/koralfmt \
  toolchain/doc \
  toolchain/koral-migrate
do
  (
    cd "$pkg"
    "$KORAL_TOOL" lint .
    "$KORAL_TOOL" check
    "$KORAL_TOOL" build
    "$KORAL_TOOL" test --verbose
  )
done

# The API generator's operational check is separate from its #test suite.
(
  cd toolchain/doc
  "$KORAL_TOOL" run -- --check
)

# ── project layout (koral lint) ──────────────────────────────────────────────
# Ownership of a `.koral` file is checked here, not in `koralc`: a file outside
# the target's closure is not being compiled, so the compiler has no opinion on
# it. Whether it was MEANT to be in the program is a question about the
# repository (design `module-design.md` §7).
say "0b. repo hygiene: project layout"
for pkg in compiler std tests/compiler-runner; do
  "$KORAL_TOOL" lint "$pkg"
done
echo "project layout OK"

# ── dependency lock pin ───────────────────────────────────────────────────────
# A remote source may move its default branch independently of the root
# manifest. `get` resolves semver once into koral.lock; every later get/build
# uses the pinned Git revision until the lock or constraint is explicitly
# refreshed.
say "0c. dependency lock reproducibility pin"
DEP_WORK="$WORK/dependency-lock"
DEP_REPO="$DEP_WORK/repo"
DEP_APP="$DEP_WORK/app"
mkdir -p "$DEP_REPO" "$DEP_APP"
(
  cd "$DEP_REPO"
  git init -q
  git config user.email "koral-verify@example.invalid"
  git config user.name "Koral Verify"
  cat > koral.toml <<'EOF'
[package]
name = "locked_dep"
version = "1.0.0"

[main]
entry = "locked_dep.koral"
EOF
  cat > locked_dep.koral <<'EOF'
public let dependency_value(): Int = 1;
EOF
  git add .
  git commit -qm "locked dependency 1.0.0"
  git tag 1.0.0
  cat > koral.toml <<'EOF'
[package]
name = "locked_dep"
version = "2.0.0"

[main]
entry = "locked_dep.koral"
EOF
  cat > locked_dep.koral <<'EOF'
public let dependency_value(): Int = 2;
EOF
  git add .
  git commit -qm "locked dependency 2.0.0"
  git tag 2.0.0
)
V1="$(git -C "$DEP_REPO" rev-list -n 1 1.0.0)"
V2="$(git -C "$DEP_REPO" rev-list -n 1 2.0.0)"
cat > "$DEP_APP/koral.toml" <<EOF
[package]
name = "locked_app"
version = "0.1.0"

[main]
entry = "main.koral"

[dependencies.locked_dep]
source = "$DEP_REPO"
version = "^1.0.0"
EOF
cat > "$DEP_APP/main.koral" <<'EOF'
using "locked_dep" { dependency_value };
let main(): Void = println(dependency_value());
EOF
(
  cd "$DEP_APP"
  "$KORAL_TOOL" get
  test "$(git -C .requires/locked_dep rev-parse HEAD)" = "$V1"
  grep -q '"version": "1.0.0"' koral.lock
  grep -q "$V1" koral.lock
  "$KORAL_TOOL" get
  test "$(git -C .requires/locked_dep rev-parse HEAD)" = "$V1"
  "$KORAL_TOOL" build
  test "$(".build/locked_app$EXE")" = "1"
  git -C .requires/locked_dep checkout -q --detach "$V2"
  if "$KORAL_TOOL" build \
    > "$DEP_WORK/tampered.out" 2> "$DEP_WORK/tampered.err"; then
    echo "dependency lock pin failed: a manually moved checkout built" >&2
    exit 1
  fi
  grep -q "koral.lock pins" "$DEP_WORK/tampered.err"
  "$KORAL_TOOL" get
  test "$(git -C .requires/locked_dep rev-parse HEAD)" = "$V1"
  "$KORAL_TOOL" build
  test "$(".build/locked_app$EXE")" = "1"
)
echo "dependency lock reproducibility OK"

# Trust boundary: the harness is built by pinned stage0, never by the
# implementation under test.
say "0d. build test harness (with stage0)"
"$STAGE0" build \
  --package-config tests/compiler-runner/koral.toml \
  --target-module compiler_runner \
  -o bin/compiler-test-runner

if [ "$WINDOWS" = "1" ] && command -v cygpath >/dev/null 2>&1; then
  export KORAL_HOME="$(cygpath -w "$ROOT")"
else
  export KORAL_HOME="$ROOT"
fi

# ── 1) build stage1 from stage0 ─────────────────────────────────────────────
say "1. stage0 -> stage1"
KORAL_HOME="$STAGE0_KORAL_HOME" "$STAGE0" build \
  --package-config compiler/koral.toml \
  --target-module koralc \
  --release \
  -o bin/compiler

# ── 2) self-host two rounds + fixed point + dangling scan ─────────────────────
say "2. self-host + fixed point"
"$BOOTSTRAP" emit-c \
  --package-config compiler/koral.toml --target-module koralc -o "$WORK/s2"
test ! -e "$WORK/s2/koralc.c"
compile_generated_output "$WORK/s2" "$WORK/s2/koralc$EXE"

"$WORK/s2/koralc$EXE" emit-c \
  --package-config compiler/koral.toml --target-module koralc -o "$WORK/s3"
test ! -e "$WORK/s3/koralc.c"

# The self-hosted binary the pins below exercise. When s2 == s3 the s3 build
# would be byte-identical to s2's (same C text, same clang, deterministic), so
# s2's binary IS the self-hosted compiler at its fixed point.
PIN_KORALC="$WORK/s2/koralc$EXE"

# Fixed point. When the self-built stage reproduces the stage0-built stage's C
# byte-for-byte (s2 == s3) the chain has already converged: s4 = emit(binary(s3.c))
# = emit(binary(s2.c)) = s3.c holds trivially (deterministic clang + emit), so
# the third emit-c -- and the s3 binary itself -- are redundant. Only when
# s2 != s3 fall back to the explicit s3 -> s4 self-reproduction probe, building
# s3's binary for it.
if compare_generated_outputs "$WORK/s2" "$WORK/s3"; then
  echo "FIXED POINT (s2 == s3)"
else
  compile_generated_output "$WORK/s3" "$WORK/s3/koralc$EXE"
  PIN_KORALC="$WORK/s3/koralc$EXE"
  "$WORK/s3/koralc$EXE" emit-c \
    --package-config compiler/koral.toml --target-module koralc -o "$WORK/s4"
  compare_generated_outputs "$WORK/s3" "$WORK/s4"
  echo "FIXED POINT (s3 -> s4)"
fi

# A line that is a bare `name();` is a declaration with no definition -- the
# compiler emitted a call it never resolved.
dangling=$(grep -hE '^[a-zA-Z_][a-zA-Z0-9_]*\(\);' "$WORK/s3"/koralc_*.c | wc -l | tr -d ' ' || true)
echo "dangling=${dangling}"
test "${dangling}" = "0"

# ── 2a. return-cleanup shape pin ───────────────────────────────────────────
# A large early-returning compiler function used to clone its full guarded-drop
# ledger into every return arm, turning a source method into a hundreds-of-
# thousands-of-lines C function. Keep the repair structural: one return
# epilogue and a bounded body, rather than relying on clang to recover.
say "2a. shared return-cleanup pin"
awk '
  /TypeChecker_check_call_expr_ref\(/ && /\{$/ { found = 1; active = 1 }
  active { print; if (/^\}$/) exit }
  END { if (!found) exit 1 }
' "$WORK/s3"/koralc_*.c > "$WORK/3a-return-cleanup.c"
test -s "$WORK/3a-return-cleanup.c"
return_epilogues=$(grep -c '__mir_return_cleanup:;' "$WORK/3a-return-cleanup.c" || true)
actual_returns=$(grep -cE '^[[:space:]]*return[ ;]' "$WORK/3a-return-cleanup.c" || true)
cleanup_calls=$(grep -c '__koral_guarded_drop(' "$WORK/3a-return-cleanup.c" || true)
body_lines=$(wc -l < "$WORK/3a-return-cleanup.c" | tr -d ' ')
echo "return_epilogues=${return_epilogues} actual_returns=${actual_returns} cleanup_calls=${cleanup_calls} body_lines=${body_lines}"
test "${return_epilogues}" = "1"
test "${actual_returns}" = "1"
test "${cleanup_calls}" -lt 6000
test "${body_lines}" -lt 50000

# ── 2b. self-check memory pin ─────────────────────────────────────────────────
# Type-checking the compiler package must stay in the hundreds of MB. Pins the
# 2026-11-13 bootstrap leak: one instantiated body carrying two DefIds (the
# deferred re-instantiation used to re-mint), which split the borrowed-receiver
# convention -- each trapped call site copied its receiver into a callee that
# never released the copy, and this run peaked at 3.07GB with 35.4M leaked
# blocks. The limit is ~7x the healthy peak (212MB) and half the failure.
say "2b. self-check memory pin"
if [ "$WINDOWS" = "0" ] && [ -x /usr/bin/time ]; then
  if [ "$(uname -s)" = "Darwin" ]; then
    /usr/bin/time -l "$PIN_KORALC" check \
      --package-config compiler/koral.toml --target-module koralc \
      > "$WORK/3b-check.log" 2> "$WORK/3b-time.txt"
    rss_bytes=$(awk '/maximum resident set size/ {print $1}' "$WORK/3b-time.txt")
    rss_kb=$((rss_bytes / 1024))
  else
    /usr/bin/time -v "$PIN_KORALC" check \
      --package-config compiler/koral.toml --target-module koralc \
      > "$WORK/3b-check.log" 2> "$WORK/3b-time.txt"
    rss_kb=$(awk -F': ' '/Maximum resident set size/ {print $2}' "$WORK/3b-time.txt")
  fi
  echo "self-check peak RSS: ${rss_kb} KB"
  test -n "${rss_kb}" && test "${rss_kb}" -lt 1500000 || {
    echo "self-check memory pin failed: ${rss_kb} KB (limit 1500000 KB)" >&2
    exit 1; }
else
  echo "memory pin skipped (Windows or no /usr/bin/time)"
fi

# ── 2c. cold panic pin ────────────────────────────────────────────────────────
# Bounds panics carry the failing values, but the message machinery must live
# in a cold helper, never in the hot accessor's body (2026-11-13 batch). An
# interpolated message inline in __index_slot drags the string machinery into
# every subscript; with the helper out of line the accessor body is small
# enough to inline again. This pins the shape of the generated C: the slot
# accessor has no interp temporaries and calls the helper from its failure
# branch only.
say "2c. cold panic pin"
"$PIN_KORALC" emit-c \
  tests/runtime-cases/cold_panic_index_probe.koral -o "$WORK/cold-panic"
SLOT_C="$WORK/cold-panic/cold_panic_index_probe.c"
test -s "$SLOT_C"
awk '/__index_slot.*self.*\{/{f=1} f{print} f&&/^}/{exit}' "$SLOT_C" \
  > "$WORK/cold-panic/slot-body.txt"
test -s "$WORK/cold-panic/slot-body.txt"
if grep -q "interp" "$WORK/cold-panic/slot-body.txt"; then
  echo "cold panic pin failed: message machinery leaked into __index_slot" >&2
  exit 1
fi
grep -q "panic_list_index" "$WORK/cold-panic/slot-body.txt" || {
  echo "cold panic pin failed: __index_slot does not call its cold helper" >&2
  exit 1; }
echo "cold panic pin OK"

# ── 3) fixed-point compiler semantic suite ────────────────────────────────────
# stage0 must compile the implementation, but it is not an oracle for the
# language's current contract. All EXPECT cases therefore run against the
# self-hosted fixed-point compiler.
say "3. fixed-point compiler cases"
"$RUNNER" \
  --compiler current \
  --current-koralc "$PIN_KORALC" \
  --timeout $CASE_TIMEOUT -j 8 \
  --report-file "$WORK/3-current.log"

# ── runtime stress ────────────────────────────────────────────────────────────
say "runtime error classification pin"
RT_LIBS="$LINK_LIBS"
"$CLANG" -I std tests/runtime-cases/system_error_classify_pin.c "${RUNTIME_C_SOURCES[@]}" \
  -o "$WORK/system_error_classify_pin$EXE" -DKORAL_SYSTEM_ERROR_TEST \
  -Wno-everything -O1 $RT_LIBS $WIN_STACK
"$WORK/system_error_classify_pin$EXE" > "$WORK/system_error_classify_pin.out"
grep -q 'system_error_classify_ok' "$WORK/system_error_classify_pin.out" || {
  echo "system error classification pin failed" >&2
  exit 1
}
echo "system error classification OK"

# The compiler suite cannot see low-level runtime bugs directly. This stage
# pins the strong/weak lifetime protocol
# directly -- exactly-one-free under concurrent strong/weak release, the
# destructor window, immortal blocks -- via a tracked free that aborts on any
# double free, and pins the codegen/runtime init contract (a fresh block
# starts at strong = 1, weak = 1: the implicit weak) by grepping emitted C.
say "runtime stress"
compile_runtime_objects "$WORK/rt_track" \
  -Dfree=koral_test_free -Dmalloc=koral_test_malloc \
  -Dcalloc=koral_test_calloc -Drealloc=koral_test_realloc
RT_TRACK_OBJECTS=("${RUNTIME_OBJECTS[@]}")
"$CLANG" -I std tests/runtime-cases/refcount_release_race.c "${RT_TRACK_OBJECTS[@]}" \
  -o "$WORK/refcount_release_race$EXE" -Wno-everything -O1 $RT_LIBS $WIN_STACK
"$WORK/refcount_release_race$EXE"
echo "refcount protocol OK"

# The unified storage block (slice design): 32B header ABI, the block alloc
# init contract (strong = 1, weak = 1, len/transient_depth = 0), and the
# immortal empty block (strong = weak = -1) whose RC/weak ops must all be
# no-ops -- empty owners and
# empty windows hold it instead of NULL, so it must never reach free().
"$CLANG" -I std tests/runtime-cases/block_sentinel_pin.c "${RT_TRACK_OBJECTS[@]}" \
  -o "$WORK/block_sentinel_pin$EXE" -Wno-everything -O1 $RT_LIBS $WIN_STACK
"$WORK/block_sentinel_pin$EXE"
echo "block sentinel pin OK"

"$CLANG" -I std tests/runtime-cases/trait_identity_pin.c \
  -o "$WORK/trait_identity_pin$EXE" -Wno-everything -O1 $WIN_STACK
"$WORK/trait_identity_pin$EXE"
echo "trait identity pin OK"

# The non-atomic RC family of determinately non-sendable objects
# (concurrency-design.md §RC 分流): same strong/weak protocol single-threaded
# -- exactly-one-free, weak upgrade/downgrade, the destructor window (retain
# inside drop must not resurrect), immortal sentinels -- pinned through the
# same tracked free.
"$CLANG" -I std tests/runtime-cases/nonatomic_refcount_stress.c "${RT_TRACK_OBJECTS[@]}" \
  -o "$WORK/nonatomic_refcount_stress$EXE" -Wno-everything -O1 $RT_LIBS $WIN_STACK
"$WORK/nonatomic_refcount_stress$EXE"
echo "nonatomic refcount protocol OK"

# The non-reentrant short object lock of safe `type sendable mutable` objects
# (concurrency-design.md §对象锁语义, 2026-11-09 redesign): mutual exclusion
# across threads and a clean hand-off; the short-lock discipline never holds
# two locks, so there is no owner reentry to exercise.
compile_runtime_objects "$WORK/rt_plain"
RT_PLAIN_OBJECTS=("${RUNTIME_OBJECTS[@]}")
"$CLANG" -I std tests/runtime-cases/object_lock_stress.c "${RT_PLAIN_OBJECTS[@]}" \
  -o "$WORK/object_lock_stress$EXE" -Wno-everything -O1 $RT_LIBS $WIN_STACK
"$WORK/object_lock_stress$EXE"
echo "object lock protocol OK"

# Windows CreateProcess must inherit only the requested standard handles, and
# runtime-created sockets must already be non-inheritable at creation time.
"$CLANG" -I std tests/runtime-cases/windows_handle_inheritance_pin.c \
  "${RT_PLAIN_OBJECTS[@]}" \
  -o "$WORK/windows_handle_inheritance_pin$EXE" \
  -Wno-everything -O1 $RT_LIBS $WIN_STACK
"$WORK/windows_handle_inheritance_pin$EXE" > \
  "$WORK/windows_handle_inheritance_pin.out"
grep -q 'windows_handle_inheritance_ok' \
  "$WORK/windows_handle_inheritance_pin.out" || {
  echo "Windows handle inheritance pin failed" >&2
  exit 1
}
echo "Windows handle inheritance pin OK"

# Detached concurrent bodies have no Thread handle to own their context and
# stack. Track every VtCtx allocation and require the group loop to reclaim
# all detached contexts after their final switch-out.
compile_runtime_objects "$WORK/rt_detached_track" \
  -Dmalloc=koral_test_malloc -Dcalloc=koral_test_calloc \
  -Drealloc=koral_test_realloc -Dfree=koral_test_free
"$CLANG" -I std tests/runtime-cases/detached_spawn_pin.c "${RUNTIME_OBJECTS[@]}" \
  -o "$WORK/detached_spawn_pin$EXE" -Wno-everything -O1 $RT_LIBS $WIN_STACK
"$WORK/detached_spawn_pin$EXE" > "$WORK/detached_spawn_pin.out"
grep -q 'detached_reclaim_ok' "$WORK/detached_spawn_pin.out" || {
  echo "detached spawn pin failed: runtime context did not reclaim" >&2
  exit 1
}
echo "detached spawn protocol OK"

# The string slab region's atomic publication (thin-pointer-design.md
# §并发下的内存序): the region pointer / end are read on every block free from
# every thread, so the lazy init must publish them atomically -- a torn read
# misclassifies a region slot as a malloc block and free() aborts on the
# interior pointer. Races 8 threads through the region init and the free-path
# membership test. Built WITH TSan where clang has it (macOS/Linux): the
# pre-fix plain-pointer publication is caught deterministically as a data
# race by TSan but only probabilistically by behavior, so the sanitizer run
# is the pin. Windows clang has no TSan -- run the plain build there.
if [ "$WINDOWS" = "1" ]; then
  "$CLANG" -I std tests/runtime-cases/str_region_race.c "${RT_PLAIN_OBJECTS[@]}" \
    -o "$WORK/str_region_race$EXE" -Wno-everything -O1 $RT_LIBS $WIN_STACK
else
  compile_runtime_objects "$WORK/rt_tsan" -fsanitize=thread
  RT_TSAN_OBJECTS=("${RUNTIME_OBJECTS[@]}")
  # A bare TSan link suffices on macOS and on toolchains whose TSan runtime
  # does not reference libdispatch. The LLVM clang's clang on Linux does
  # (its compiler-rt is built with the libdispatch interceptors), and those
  # pull in dispatch_* / _Block_* symbols a plain C link does not provide.
  # The toolchain ships both libraries -- retry with them when the bare link
  # fails. Never fall back to the plain build: the sanitizer run is the pin.
  TSAN_LINK_OK=0
  if "$CLANG" -I std -fsanitize=thread tests/runtime-cases/str_region_race.c \
      "${RT_TSAN_OBJECTS[@]}" -o "$WORK/str_region_race$EXE" \
      -Wno-everything -O1 $RT_LIBS $WIN_STACK 2> "$WORK/tsan_link.err"; then
    TSAN_LINK_OK=1
  fi
  if [ "$TSAN_LINK_OK" != "1" ]; then
    echo "error: TSan link failed for str_region_race (the sanitizer run is the pin)" >&2
    cat "$WORK/tsan_link.err" >&2 || true
    exit 1
  fi
fi
"$WORK/str_region_race$EXE"
echo "str region publication OK"

"$PIN_KORALC" emit-c tests/runtime-cases/weak_init_probe.koral -o "$WORK/weak_init_probe"
probe_c="$WORK/weak_init_probe/weak_init_probe.c"
grep -q 'weak_count = 1' "$probe_c"
if grep -q 'weak_count = 0' "$probe_c"; then
  echo "error: emitted control blocks are missing the implicit weak" >&2
  exit 1
fi
echo "weak init contract OK"

# WP-3 RC count pins (concurrency-design.md P6): the ARC optimizations are
# koralc-side -- the frozen stage0 is the semantic referee and carries none --
# so the exact retain/release counts are pinned here against a bootstrap
# build, not in the shared suite (which needs identical output either way).
# The instrumentation is compiled out of every normal build (KORAL_RC_STATS),
# so this stage builds its own runtime with the define: emit the C and link it
# here, exactly like the runtime-stress cases above. Release-surface negative
# pin first: a normal runtime build must carry NO stats symbols at all.
compile_runtime_objects "$WORK/rt_release_check"
if grep -a -q '__koral_rc_stats' "${RUNTIME_OBJECTS[@]}"; then
  echo "release surface leak: rc stats must not exist outside KORAL_RC_STATS" >&2
  exit 1
fi
echo "release surface OK"
"$PIN_KORALC" emit-c tests/runtime-cases/rc_counter_pin.koral -o "$WORK/rc_counter_pin"
"$CLANG" -I std -DKORAL_RC_STATS "$WORK/rc_counter_pin/rc_counter_pin.c" "${RUNTIME_C_SOURCES[@]}"   -o "$WORK/rc_counter_pin/rc_counter_pin$EXE" -Wno-everything -O1 $RT_LIBS $WIN_STACK
"$WORK/rc_counter_pin/rc_counter_pin$EXE" > "$WORK/rc_counter_pin.out"
grep -q 'w1_alias_retains=0' "$WORK/rc_counter_pin.out" || {
  echo "rc counter pin failed: alias pair elimination" >&2; exit 1; }
grep -q 'w2_move_chain_retains=0' "$WORK/rc_counter_pin.out" || {
  echo "rc counter pin failed: move chain" >&2; exit 1; }
grep -q 'w3_multiread_retains=1' "$WORK/rc_counter_pin.out" || {
  echo "rc counter pin failed: multi-read last move" >&2; exit 1; }
grep -q 'w5_probe_move_releases=1' "$WORK/rc_counter_pin.out" || {
  echo "rc counter pin failed: move release side" >&2; exit 1; }
grep -q 'w6_probe_alias_releases=0' "$WORK/rc_counter_pin.out" || {
  echo "rc counter pin failed: alias release side" >&2; exit 1; }
grep -q 'w7_into_frozen_retains=0' "$WORK/rc_counter_pin.out" || {
  echo "rc counter pin failed: into_frozen is a hand-off, not a copy" >&2; exit 1; }
grep -q 'w8_init_memory_retains=1' "$WORK/rc_counter_pin.out" || {
  echo "rc counter pin failed: init_memory argument is a consuming use" >&2; exit 1; }
grep -q 'w9_compare_retains=0' "$WORK/rc_counter_pin.out" || {
  echo "rc counter pin failed: borrowed compare arguments (retains)" >&2; exit 1; }
grep -q 'w9_compare_releases=0' "$WORK/rc_counter_pin.out" || {
  echo "rc counter pin failed: borrowed compare arguments (releases)" >&2; exit 1; }
grep -q 'w10_vtable_net=0' "$WORK/rc_counter_pin.out" || {
  echo "rc counter pin failed: vtable per-slot release net" >&2; exit 1; }
grep -q 'w11_subscript_retains=0' "$WORK/rc_counter_pin.out" || {
  echo "rc counter pin failed: subscript borrow reads (retains)" >&2; exit 1; }
grep -q 'w11_subscript_releases=0' "$WORK/rc_counter_pin.out" || {
  echo "rc counter pin failed: subscript borrow reads (releases)" >&2; exit 1; }
grep -q 'w12_atomic_retains=0' "$WORK/rc_counter_pin.out" || {
  echo "rc counter pin failed: atomic-argument borrow receiver (retains)" >&2; exit 1; }
grep -q 'w12_atomic_releases=0' "$WORK/rc_counter_pin.out" || {
  echo "rc counter pin failed: atomic-argument borrow receiver (releases)" >&2; exit 1; }
echo "rc counter pins OK"

# ── atomic shape pin ─────────────────────────────────────────────────────────
# Codegen side of the borrowed-receiver rule 5a carve-out (2026-11-16): a
# fetch_add receiver is passed +0. Grep the generated C -- the fetch_add body
# must be exactly one atomic call with zero refcount traffic, and no AtomicInt
# call site may pay a copy. This is the machine-independent gate for the
# benchmark A/B in benchmarks/ab/ (whose wall times are session-bound).
say "atomic shape pin"
"$PIN_KORALC" emit-c tests/runtime-cases/atomic_shape_pin.koral -o "$WORK/atomic_shape_pin"
SHAPE_C="$WORK/atomic_shape_pin/atomic_shape_pin.c"
test -s "$SHAPE_C"
awk '/_AtomicInt_fetch_add\(struct.*self, intptr_t delta\) \{/{f=1} f{print} f&&/^\}/{exit}' \
  "$SHAPE_C" > "$WORK/atomic_shape_pin/fetch_add_body.txt"
test -s "$WORK/atomic_shape_pin/fetch_add_body.txt" || {
  echo "atomic shape pin failed: fetch_add definition not found in generated C" >&2; exit 1; }
atomic_calls=$(grep -c '__koral_atomic_fetch_add_iptr' "$WORK/atomic_shape_pin/fetch_add_body.txt")
test "${atomic_calls}" = "1" || {
  echo "atomic shape pin failed: fetch_add body must contain exactly one atomic call (got ${atomic_calls})" >&2; exit 1; }
if grep -q '_drop(\|_copy(\|__koral_retain_value\|__koral_release_value' \
    "$WORK/atomic_shape_pin/fetch_add_body.txt"; then
  echo "atomic shape pin failed: refcount traffic leaked into the fetch_add body" >&2; exit 1
fi
awk '/^intptr_t __koral_user_main\(void\) \{/{f=1} f{print} f&&/^\}/{exit}' \
  "$SHAPE_C" > "$WORK/atomic_shape_pin/user_main_body.txt"
test -s "$WORK/atomic_shape_pin/user_main_body.txt" || {
  echo "atomic shape pin failed: user_main body not found in generated C" >&2; exit 1; }
grep -q '_fetch_add(' "$WORK/atomic_shape_pin/user_main_body.txt" || {
  echo "atomic shape pin failed: probe call site missing" >&2; exit 1; }
if grep -q '_copy(' "$WORK/atomic_shape_pin/user_main_body.txt"; then
  echo "atomic shape pin failed: an AtomicInt call site pays a copy (owned convention)" >&2; exit 1
fi
echo "atomic shape pin OK"

# ── stack contract pins ───────────────────────────────────────────────────────
# Unified thread stack policy (2026-11-13): one 8MB default on every
# platform, one 64KB floor (tiny requests clamp up, never fall back to the
# platform default), explicit sizes honored past the default, and one
# overflow report -- `Panic: stack overflow (thread: NAME)` -- instead of a
# bare SIGSEGV/SIGBUS/0xC00000FD. The byte-level bounds live in the C probes
# so the pins do not depend on Koral frame sizes. The 2026-11-16 round adds:
# page rounding (macOS rejects non-page-multiple setstacksize outright) and
# Windows STACK_SIZE_PARAM_IS_A_RESERVATION (8MiB must be a reservation, not
# committed up front).
say "stack contract pins"
"$CLANG" -I std tests/runtime-cases/stack_contract_pin.c "${RUNTIME_C_SOURCES[@]}" \
  -o "$WORK/stack_contract_pin$EXE" -Wno-everything -O1 $LINK_LIBS
"$WORK/stack_contract_pin$EXE" > "$WORK/stack_contract_pin.out"
grep -q 'default_ok' "$WORK/stack_contract_pin.out" || {
  echo "stack pin failed: default stack must be >= 4MB (unified 8MB)" >&2; exit 1; }
grep -q 'big_ok' "$WORK/stack_contract_pin.out" || {
  echo "stack pin failed: set_stack_size must be honored past the default" >&2; exit 1; }
grep -q 'clamp_ok' "$WORK/stack_contract_pin.out" || {
  echo "stack pin failed: below-floor request must clamp up to the floor" >&2; exit 1; }

"$CLANG" -I std tests/runtime-cases/stack_overflow_pin.c "${RUNTIME_C_SOURCES[@]}" \
  -o "$WORK/stack_overflow_pin$EXE" -Wno-everything -O1 $LINK_LIBS
if "$WORK/stack_overflow_pin$EXE" > "$WORK/stack_overflow_pin.out" 2> "$WORK/stack_overflow_pin.err"; then
  echo "stack pin failed: the 1-byte-stack recursion must overflow" >&2; exit 1
fi
grep -q 'Panic: stack overflow (thread: pin-overflow)' "$WORK/stack_overflow_pin.err" || {
  echo "stack pin failed: overflow must report 'Panic: stack overflow (thread: <name>)'" >&2; exit 1; }
if "$WORK/stack_overflow_pin$EXE" slab > "$WORK/stack_overflow_slab.out" \
    2> "$WORK/stack_overflow_slab.err"; then
  echo "stack pin failed: the slab-stack recursion must overflow" >&2; exit 1
fi
grep -q 'Panic: stack overflow (thread: pin-slab-overflow)' \
    "$WORK/stack_overflow_slab.err" || {
  echo "stack pin failed: slab overflow must preserve the named report" >&2; exit 1; }

"$CLANG" -I std tests/runtime-cases/stack_page_round_pin.c "${RUNTIME_C_SOURCES[@]}" \
  -o "$WORK/stack_page_round_pin$EXE" -Wno-everything -O1 $LINK_LIBS
"$WORK/stack_page_round_pin$EXE" > "$WORK/stack_page_round_pin.out"
grep -q 'all_ok' "$WORK/stack_page_round_pin.out" || {
  echo "stack pin failed: non-page-multiple request must round up and spawn" >&2; exit 1; }
if grep -q 'bounds_fail\|spawn_failed' "$WORK/stack_page_round_pin.out"; then
  echo "stack pin failed: resolved size must land on the created stack" >&2; exit 1
fi

"$CLANG" -I std tests/runtime-cases/stack_reserve_pin.c "${RUNTIME_C_SOURCES[@]}" \
  -o "$WORK/stack_reserve_pin$EXE" -Wno-everything -O1 $LINK_LIBS
"$WORK/stack_reserve_pin$EXE" > "$WORK/stack_reserve_pin.out"
grep -q 'reserve_ok' "$WORK/stack_reserve_pin.out" || {
  echo "stack pin failed: 8 held 8MB stacks must spawn (reservation, not commit)" >&2; exit 1; }
grep -q 'all_ok' "$WORK/stack_reserve_pin.out" || {
  echo "stack pin failed: stack request must be a reservation on Windows" >&2; exit 1; }

"$CLANG" -I std tests/runtime-cases/stack_slab_reserve_pin.c "${RUNTIME_C_SOURCES[@]}" \
  -o "$WORK/stack_slab_reserve_pin$EXE" -Wno-everything -O1 $LINK_LIBS $WIN_STACK
"$WORK/stack_slab_reserve_pin$EXE" > "$WORK/stack_slab_reserve_pin.out"
grep -q 'slab_reserve_ok' "$WORK/stack_slab_reserve_pin.out" || {
  echo "stack pin failed: 64 held default bodies committed their full slabs" >&2; exit 1; }
grep -q 'all_ok' "$WORK/stack_slab_reserve_pin.out" || {
  echo "stack pin failed: concurrent slab holders did not drain" >&2; exit 1; }
echo "stack contract pins OK"

# ── vthread context pins (P0, virtual-thread-design.md) ──────────────────────
# One virtual thread = one full policy-sized stack + a saved register context.
# Windows: Fiber API; POSIX: per-arch asm (x86_64/arm64, shared by Linux and
# macOS). The overflow half pins that the classifier consults the CONTEXT's
# stack bounds -- the pthread query answers for the carrier thread's stack once
# the stack has switched -- so a runaway recursion on a virtual-thread stack
# dies with the same one-line report a thread makes.
say "vthread context pins"
"$CLANG" -I std tests/runtime-cases/vthread_ctx_pin.c "${RUNTIME_C_SOURCES[@]}" \
  -o "$WORK/vthread_ctx_pin$EXE" -Wno-everything -O1 $LINK_LIBS
"$WORK/vthread_ctx_pin$EXE" > "$WORK/vthread_ctx_pin.out"
grep -q 'all_ok' "$WORK/vthread_ctx_pin.out" || {
  echo "vthread pin failed: mechanics or cost ceiling (see $WORK/vthread_ctx_pin.out)" >&2; exit 1; }
if "$WORK/vthread_ctx_pin$EXE" overflow > "$WORK/vthread_ctx_pin_ov.out" 2> "$WORK/vthread_ctx_pin_ov.err"; then
  echo "vthread pin failed: the small-stack recursion must overflow" >&2; exit 1
fi
grep -q 'Panic: stack overflow (thread: vt-overflow)' "$WORK/vthread_ctx_pin_ov.err" || {
  echo "vthread pin failed: overflow on a virtual-thread stack must report 'Panic: stack overflow (thread: <name>)'" >&2; exit 1; }

# Park-based sync layer (P1a): many more runnable/blocked virtual threads than
# workers must finish promptly -- if any wait still blocked its worker OS
# thread these shapes would hang instead.
"$CLANG" -I std tests/runtime-cases/vthread_sched_pin.c "${RUNTIME_C_SOURCES[@]}" \
  -o "$WORK/vthread_sched_pin$EXE" -Wno-everything -O1 $LINK_LIBS
"$WORK/vthread_sched_pin$EXE" > "$WORK/vthread_sched_pin.out"
grep -q 'all_ok' "$WORK/vthread_sched_pin.out" || {
  echo "vthread sched pin failed: scheduler or park-based sync (see $WORK/vthread_sched_pin.out)" >&2; exit 1; }
# The Windows-lost-wake guard (bug class 6): the println shape -- a mutex
# whose critical section contains a write syscall -- hammered by pooled
# virtual threads. The Fiber backend froze here at ~25%; asm+TEB must not.
"$CLANG" -I std tests/runtime-cases/vthread_println_pin.c "${RUNTIME_C_SOURCES[@]}" \
  -o "$WORK/vthread_println_pin$EXE" -Wno-everything -O1 $LINK_LIBS
"$WORK/vthread_println_pin$EXE" > "$WORK/vthread_println_pin.out" 2>&1
grep -q 'all_ok' "$WORK/vthread_println_pin.out" || {
  echo "vthread println pin failed: long-hold mutex x write (see $WORK/vthread_println_pin.out)" >&2; exit 1; }
echo "vthread context pins OK"

# ── sanitizer fiber pins (issue 14; POSIX only) ──────────────────────────────
# TSan/ASan do not follow the asm stack switch without help: the fiber
# annotations in __koral_vt_swap_to (auto-armed under -fsanitize=...) teach
# them. The pin is the vthread scheduler stress under each sanitizer -- it
# parks/yields/switches constantly, so an unannotated switch trips the
# sanitizer's stack tracking immediately.
if [ "$WINDOWS" = "0" ]; then
  say "sanitizer fiber pins"
  compile_runtime_objects "$WORK/rt_tsan_fibers" -fsanitize=thread
  RT_TSAN_FIBER_OBJECTS=("${RUNTIME_OBJECTS[@]}")
  "$CLANG" -I std -fsanitize=thread tests/runtime-cases/vthread_sched_pin.c \
    "${RT_TSAN_FIBER_OBJECTS[@]}" -o "$WORK/vthread_sched_tsan$EXE" \
    -Wno-everything -O1 $RT_LIBS $WIN_STACK
  "$WORK/vthread_sched_tsan$EXE" > "$WORK/vthread_sched_tsan.out" 2>&1 || {
    echo "sanitizer pin failed: vthread_sched under TSan (see $WORK/vthread_sched_tsan.out)" >&2
    exit 1; }
  grep -q 'all_ok' "$WORK/vthread_sched_tsan.out" || {
    echo "sanitizer pin failed: vthread_sched under TSan did not finish" >&2
    exit 1; }

  compile_runtime_objects "$WORK/rt_asan_fibers" -fsanitize=address
  "$CLANG" -I std -fsanitize=address tests/runtime-cases/vthread_sched_pin.c \
    "${RUNTIME_OBJECTS[@]}" -o "$WORK/vthread_sched_asan$EXE" \
    -Wno-everything -O1 $RT_LIBS $WIN_STACK
  "$WORK/vthread_sched_asan$EXE" > "$WORK/vthread_sched_asan.out" 2>&1 || {
    echo "sanitizer pin failed: vthread_sched under ASan (see $WORK/vthread_sched_asan.out)" >&2
    exit 1; }
  grep -q 'all_ok' "$WORK/vthread_sched_asan.out" || {
    echo "sanitizer pin failed: vthread_sched under ASan did not finish" >&2
    exit 1; }
  echo "sanitizer fiber pins OK"
else
  echo "sanitizer fiber pins skipped (Windows clang ships no TSan)"
fi

# ── net reactor pins (P2a, virtual-thread-design.md P2) ───────────────────────
# A would-block socket operation parks its virtual thread instead of pinning
# the carrier OS thread: N connections run on one carrier group. Drives
# accept/connect/recv/send parking, timed waits, timer interleave, the
# close-vs-wakeup race (deferred-close fd fence), and the 10k-connection
# scale acceptance.
say "net reactor pins"
"$CLANG" -I std tests/runtime-cases/net_reactor_pin.c "${RUNTIME_C_SOURCES[@]}" \
  -o "$WORK/net_reactor_pin$EXE" -Wno-everything -O1 $LINK_LIBS
"$WORK/net_reactor_pin$EXE" > "$WORK/net_reactor_pin.out"
grep -q 'all_ok' "$WORK/net_reactor_pin.out" || {
  echo "net reactor pin failed (see $WORK/net_reactor_pin.out)" >&2; exit 1; }
"$WORK/net_reactor_pin$EXE" close > "$WORK/net_reactor_pin_close.out" 2>&1 || {
  echo "net reactor pin failed: close-vs-wakeup race" >&2; exit 1; }
if [ "$WINDOWS" = "1" ]; then
  # Windows uses WSA events bridged into the group's IOCP. Its useful target
  # is ordinary client/server concurrency, not POSIX's 10k-server acceptance:
  # retain a 5k correctness/performance gate without designing a wepoll clone
  # solely for a secondary network platform.
  "$WORK/net_reactor_pin$EXE" 5000 > "$WORK/net_reactor_pin_full.out" 2>&1
  grep -q 'conn_ok=5000 conn_fail=0' "$WORK/net_reactor_pin_full.out" || {
    echo "net reactor pin failed: 5k Windows scale acceptance (see $WORK/net_reactor_pin_full.out)" >&2; exit 1; }
else
  ulimit -n 65536 2>/dev/null || true
  "$WORK/net_reactor_pin$EXE" full > "$WORK/net_reactor_pin_full.out" 2>&1
  grep -q 'conn_ok=10000 conn_fail=0' "$WORK/net_reactor_pin_full.out" || {
    echo "net reactor pin failed: 10k-connection scale acceptance (see $WORK/net_reactor_pin_full.out)" >&2; exit 1; }
fi
echo "net reactor pins OK"

# Group-local poller source integration: socket migration between groups,
# park-aware pipe/process waiting, and Linux eventfd/inotify/pidfd coverage.
say "group poller source pins"
"$CLANG" -I std tests/runtime-cases/group_poller_pin.c "${RUNTIME_C_SOURCES[@]}" \
  -o "$WORK/group_poller_pin$EXE" -Wno-everything -O1 $LINK_LIBS
if [ "$WINDOWS" = "1" ]; then
  # The Windows IOCP/WSAEVENT hand-off used to free a registration while its
  # queued completion key was still live (0xC0000374). A single pass is not
  # enough: 30 isolated runs exercise the preemption window deterministically.
  POLLER_ROUNDS=30
else
  POLLER_ROUNDS=1
fi
for poller_round in $(seq 1 "$POLLER_ROUNDS"); do
  "$WORK/group_poller_pin$EXE" \
    > "$WORK/group_poller_${poller_round}.out" 2>&1 || {
      echo "group poller pin failed in round $poller_round/$POLLER_ROUNDS" >&2
      exit 1
    }
  grep -q 'all_ok' "$WORK/group_poller_${poller_round}.out" || {
    echo "group poller pin failed in round $poller_round/$POLLER_ROUNDS" >&2
    exit 1
  }
done
echo "group poller source pins OK"

# ── group model pin (2026-12-03 model guards) ────────────────────────────────
# Bodies never migrate (thread stability), a parallel thread outlives its
# entry body and is reclaimed at group drain (group reclaim), concurrent
# siblings share one C TLS slot (stable AND shared), and the kinds differ in
# cost: parallel = a new OS thread, concurrent = the spawner's own thread.
# (pin_api_pin retired with pin_current_thread: migration is gone.)
say "group model pin"
"$CLANG" -I std tests/runtime-cases/group_model_pin.c "${RUNTIME_C_SOURCES[@]}" \
  -o "$WORK/group_model_pin$EXE" -Wno-everything -O1 $LINK_LIBS
"$WORK/group_model_pin$EXE" > "$WORK/group_model_pin.out"
grep -q 'all_ok' "$WORK/group_model_pin.out" || {
  echo "group model pin failed (see $WORK/group_model_pin.out)" >&2; exit 1; }
echo "group model pin OK"

# ── task churn pin (bug class 9 guard) ────────────────────────────────────────
# The worker loop's post-swap `vt->finished` read double-published a context
# another worker had already run to completion (the finalizer re-enqueues a
# parked context, and the stale read then observed the LATER segment's finish):
# double-free of the stack + context struct, surfacing as ntdll heap crashes,
# GS-cookie fast-fails, or smashed return addresses under load. The window is
# preemption-dependent, so the guard is a BATTERY of concurrent churn processes
# -- any abnormal exit is the regression. See task_churn_pin.c for the shape.
say "task churn pin"
"$CLANG" -I std tests/runtime-cases/task_churn_pin.c "${RUNTIME_C_SOURCES[@]}" \
  -o "$WORK/task_churn_pin$EXE" -Wno-everything -O1 $LINK_LIBS
TC_BAD=0
for tc_round in 1 2 3 4 5; do
  TC_PIDS=""
  for tc_i in 1 2 3 4 5 6 7 8; do
    "$WORK/task_churn_pin$EXE" > "$WORK/task_churn_${tc_round}_${tc_i}.out" 2>&1 &
    TC_PIDS="$TC_PIDS $!"
  done
  for tc_p in $TC_PIDS; do
    wait "$tc_p" || TC_BAD=$((TC_BAD + 1))
  done
done
[ "$TC_BAD" -eq 0 ] || {
  echo "task churn pin failed: $TC_BAD/40 churn runs crashed (bug class 9 regression?)" >&2
  exit 1; }
echo "task churn pin OK"

# ── samples ───────────────────────────────────────────────────────────────────
# ── watchdog + dump pins (issue 15, observability) ───────────────────────────
# A group with runnable bodies and no dispatch is starving siblings under
# cooperative scheduling -- the watchdog must say so (once per episode, naming
# the bodies), never cry wolf on a healthy group, and the manual dump must
# enumerate groups and bodies. Threshold is per-process env: 0 disables.
say "watchdog + dump pins"
"$CLANG" -I std tests/runtime-cases/watchdog_stall_pin.c "${RUNTIME_C_SOURCES[@]}" \
  -o "$WORK/watchdog_stall_pin$EXE" -Wno-everything -O1 $LINK_LIBS $WIN_STACK
KORAL_STALL_REPORT_MS=100 "$WORK/watchdog_stall_pin$EXE" \
  > "$WORK/watchdog_stall_pin.out" 2> "$WORK/watchdog_stall_pin.err"
grep -q 'Koral stall watchdog:' "$WORK/watchdog_stall_pin.err" || {
  echo "watchdog pin failed: the constructed stall was not reported" >&2
  exit 1; }
grep -q 'queued: id=' "$WORK/watchdog_stall_pin.err" || {
  echo "watchdog pin failed: the report must name the queued bodies" >&2
  exit 1; }
reports=$(grep -c 'but no dispatch for' "$WORK/watchdog_stall_pin.err")
test "${reports}" = "1" || {
  echo "watchdog pin failed: one episode must report once (got ${reports} reports)" >&2
  exit 1; }

"$CLANG" -I std tests/runtime-cases/watchdog_quiet_pin.c "${RUNTIME_C_SOURCES[@]}" \
  -o "$WORK/watchdog_quiet_pin$EXE" -Wno-everything -O1 $LINK_LIBS $WIN_STACK
KORAL_STALL_REPORT_MS=200 "$WORK/watchdog_quiet_pin$EXE" \
  > "$WORK/watchdog_quiet_pin.out" 2> "$WORK/watchdog_quiet_pin.err"
if grep -q 'Koral stall watchdog:' "$WORK/watchdog_quiet_pin.err"; then
  echo "watchdog pin failed: false positive on a frequently-dispatching group" >&2
  exit 1
fi
grep -q 'quiet_ok' "$WORK/watchdog_quiet_pin.out"

"$CLANG" -I std tests/runtime-cases/dump_state_pin.c "${RUNTIME_C_SOURCES[@]}" \
  -o "$WORK/dump_state_pin$EXE" -Wno-everything -O1 $LINK_LIBS $WIN_STACK
"$WORK/dump_state_pin$EXE" > "$WORK/dump_state_pin.out" 2> "$WORK/dump_state_pin.err"
grep -q '\[koral-dump\] group' "$WORK/dump_state_pin.err" || {
  echo "dump pin failed: no group lines" >&2; exit 1; }
grep -q 'body id=' "$WORK/dump_state_pin.err" || {
  echo "dump pin failed: no body lines" >&2; exit 1; }
grep -q 'dump_ok' "$WORK/dump_state_pin.out"
echo "watchdog + dump pins OK"

say "samples"
pin_koral_compiler "$PIN_KORALC"
for sample in \
  samples/cat \
  samples/grep \
  samples/grep-j \
  samples/sha256sum \
  samples/expr-eval
do
  (
    cd "$sample"
    "$KORAL_TOOL" lint .
    "$KORAL_TOOL" check
    "$KORAL_TOOL" clean
    "$KORAL_TOOL" build
    "$KORAL_TOOL" test --verbose
  )
done
echo "samples OK"

say "kmi graph cache pins"
KMI_WORK="$WORK/kmi"
KMI_CACHE="$KMI_WORK/cache"
mkdir -p "$KMI_WORK" "$KMI_CACHE"
cat > "$KMI_WORK/main.koral" <<'EOF'
using "std/io" { ... };
let identity[T: Any](value: T): T = value;
let main(): Void = println(identity("kmi-cache"));
EOF
KORAL_CACHE_DIR="$KMI_CACHE" KORAL_PROFILE_PHASES=1 \
  "$PIN_KORALC" build "$KMI_WORK/main.koral" -o "$KMI_WORK/cold" \
  > "$KMI_WORK/cold.out" 2> "$KMI_WORK/cold.err"
grep -q '\[kmi\].*published' "$KMI_WORK/cold.err"
KMI_ROOT_INDEX="$(find "$KMI_CACHE/kmi/v3/roots" -name '*.root' -type f -print -quit)"
test -s "$KMI_ROOT_INDEX"
KMI_KEY="$(sed -n 's/^key=//p' "$KMI_ROOT_INDEX")"
KMI_MANIFEST="$KMI_CACHE/kmi/v3/$KMI_KEY.kmi"
test -s "$KMI_MANIFEST"
KMI_FILE_COUNT="$(sed -n 's/^files=//p' "$KMI_MANIFEST")"
KMI_FILE_RECORDS="$(grep -c '^file=' "$KMI_MANIFEST")"
test "$KMI_FILE_COUNT" = "$KMI_FILE_RECORDS"
KMI_MODULE_ARTIFACT_COUNT="$(sed -n 's/^module-artifacts=//p' "$KMI_MANIFEST")"
KMI_MODULE_ARTIFACT_RECORDS="$(grep -c '^module-artifact=' "$KMI_MANIFEST")"
test "$KMI_MODULE_ARTIFACT_COUNT" = "$KMI_MODULE_ARTIFACT_RECORDS"
KORAL_CACHE_DIR="$KMI_CACHE" KORAL_PROFILE_PHASES=1 \
  "$PIN_KORALC" build "$KMI_WORK/main.koral" -o "$KMI_WORK/warm" \
  > "$KMI_WORK/warm.out" 2> "$KMI_WORK/warm.err"
grep -q '\[kmi\].*hit' "$KMI_WORK/warm.err"
test "$("$KMI_WORK/warm/main$EXE")" = "kmi-cache"

sed -i.bak 's/kmi-cache/kmi-cache-two/' "$KMI_WORK/main.koral"
KORAL_CACHE_DIR="$KMI_CACHE" KORAL_PROFILE_PHASES=1 \
  "$PIN_KORALC" build "$KMI_WORK/main.koral" -o "$KMI_WORK/incremental" \
  > "$KMI_WORK/incremental.out" 2> "$KMI_WORK/incremental.err"
grep -q '\[kmi\].*incremental hit' "$KMI_WORK/incremental.err"
test "$("$KMI_WORK/incremental/main$EXE")" = "kmi-cache-two"

KMI_KEY="$(sed -n 's/^key=//p' "$KMI_ROOT_INDEX")"
KMI_MANIFEST="$KMI_CACHE/kmi/v3/$KMI_KEY.kmi"
sed -i.bak 's/^schema=3$/schema=999/' "$KMI_MANIFEST"
KORAL_CACHE_DIR="$KMI_CACHE" KORAL_PROFILE_PHASES=1 \
  "$PIN_KORALC" build "$KMI_WORK/main.koral" -o "$KMI_WORK/corrupt-rebuild" \
  > "$KMI_WORK/corrupt.out" 2> "$KMI_WORK/corrupt.err"
grep -q 'KMI schema mismatch' "$KMI_WORK/corrupt.err"

sed '$d' "$KMI_MANIFEST" > "$KMI_MANIFEST.truncated"
mv "$KMI_MANIFEST.truncated" "$KMI_MANIFEST"
KORAL_CACHE_DIR="$KMI_CACHE" KORAL_PROFILE_PHASES=1 \
  "$PIN_KORALC" build "$KMI_WORK/main.koral" -o "$KMI_WORK/truncated-rebuild" \
  > "$KMI_WORK/truncated.out" 2> "$KMI_WORK/truncated.err"
grep -q 'incomplete KMI manifest' "$KMI_WORK/truncated.err"

cat > "$KMI_WORK/main.koral" <<'EOF'
using "std/io" { ... };
let identity[T: Any](value: T): T = value;
let main(): Void = println(identity(42));
EOF
KORAL_CACHE_DIR="$KMI_CACHE" KORAL_PROFILE_PHASES=1 \
  "$PIN_KORALC" build "$KMI_WORK/main.koral" -o "$KMI_WORK/generic-change" \
  > "$KMI_WORK/generic-change.out" 2> "$KMI_WORK/generic-change.err"
grep -q '\[kmi\].*incremental fallback.*new monomorphized specialization' \
  "$KMI_WORK/generic-change.err"
test "$("$KMI_WORK/generic-change/main$EXE")" = "42"
echo "KMI cache pins OK"

say "std/testing: dual-compiler matrix"
TEST_OUT="$WORK/testing"
mkdir -p "$TEST_OUT/stage0" "$TEST_OUT/fixed"

# The same language surface and runtime outcome must hold under both
# compilers. Warnings from clang live on stderr; compare stdout byte-for-byte.
for compiler_name in stage0 fixed; do
  if [ "$compiler_name" = "stage0" ]; then
    compiler="$STAGE0"
  else
    compiler="$PIN_KORALC"
  fi
  out_dir="$TEST_OUT/$compiler_name"

  "$compiler" test \
    --package-config std/koral.toml \
    --target-module std/testing \
    --std-config std/koral.toml \
    --verbose \
    -o "$out_dir/std-testing" \
    > "$out_dir/std-testing.out" 2> "$out_dir/std-testing.err"

  "$compiler" test tests/testing-cases/basic.koral \
    --std-config std/koral.toml \
    --verbose \
    -o "$out_dir/basic" \
    > "$out_dir/basic.out" 2> "$out_dir/basic.err"

  "$compiler" test tests/testing-cases/basic.koral \
    --std-config std/koral.toml \
    --list \
    -o "$out_dir/basic-list" \
    > "$out_dir/basic-list.out" 2> "$out_dir/basic-list.err"

  if "$compiler" test tests/testing-cases/failure.koral \
      --std-config std/koral.toml \
      -o "$out_dir/failure" \
      > "$out_dir/failure.out" 2> "$out_dir/failure.err"; then
    echo "testing pin failed: failure case unexpectedly passed ($compiler_name)" >&2
    exit 1
  fi
  grep -q 'failure.koral:6:5: intentional failure' "$out_dir/failure.err"
  grep -q '  left: 1' "$out_dir/failure.err"
  grep -q '  right: 2' "$out_dir/failure.err"

  if "$compiler" test tests/testing-cases/expect_values.koral \
      --std-config std/koral.toml \
      -o "$out_dir/expect-values" \
      > "$out_dir/expect-values.out" 2> "$out_dir/expect-values.err"; then
    echo "testing pin failed: value-reporting case unexpectedly passed ($compiler_name)" >&2
    exit 1
  fi
  grep -q '  left: 1' "$out_dir/expect-values.err"
  grep -q '  right: 2' "$out_dir/expect-values.err"

  "$compiler" test tests/testing-cases/relative_path.koral \
    --std-config std/koral.toml \
    -o "$out_dir/relative-path" \
    > "$out_dir/relative-path.out" 2> "$out_dir/relative-path.err"

  "$compiler" test tests/testing-cases/expected_outcomes.koral \
    --std-config std/koral.toml \
    --verbose \
    -o "$out_dir/expected-outcomes" \
    > "$out_dir/expected-outcomes.out" 2> "$out_dir/expected-outcomes.err"
  grep -q 'PASS expected_outcomes/after_terminating_tests' "$out_dir/expected-outcomes.out"
  grep -q '3/3 test processes passed' "$out_dir/expected-outcomes.out"

  if "$compiler" test tests/testing-cases/timeout.koral \
      --std-config std/koral.toml \
      -o "$out_dir/timeout" \
      > "$out_dir/timeout.out" 2> "$out_dir/timeout.err"; then
    echo "testing pin failed: timeout unexpectedly passed ($compiler_name)" >&2
    exit 1
  fi
  grep -q 'FAIL timeout/times_out: timed out' "$out_dir/timeout.err"

  if "$compiler" test tests/testing-cases/panic_mismatch.koral \
      --std-config std/koral.toml \
      -o "$out_dir/panic-mismatch" \
      > "$out_dir/panic-mismatch.out" 2> "$out_dir/panic-mismatch.err"; then
    echo "testing pin failed: panic message mismatch unexpectedly passed ($compiler_name)" >&2
    exit 1
  fi
  grep -q "panic message mismatch: expected 'the requested message'" "$out_dir/panic-mismatch.err"

  if "$compiler" test tests/testing-cases/bad_test_metadata.koral \
      --std-config std/koral.toml \
      -o "$out_dir/bad-test-metadata" \
      > "$out_dir/bad-test-metadata.out" 2> "$out_dir/bad-test-metadata.err"; then
    echo "testing pin failed: invalid test metadata unexpectedly compiled ($compiler_name)" >&2
    exit 1
  fi
  grep -q 'expect_panic message cannot be empty' "$out_dir/bad-test-metadata.err"

  if "$compiler" test tests/testing-cases/missing_test_parentheses.koral \
      --std-config std/koral.toml \
      -o "$out_dir/missing-test-parentheses" \
      > "$out_dir/missing-test-parentheses.out" 2> "$out_dir/missing-test-parentheses.err"; then
    echo "testing pin failed: bare #test unexpectedly compiled ($compiler_name)" >&2
    exit 1
  fi
  grep -q "expected '(' after" "$out_dir/missing-test-parentheses.err"

  if "$compiler" test tests/testing-cases/cleanup_failure.koral \
      --std-config std/koral.toml \
      -o "$out_dir/cleanup-failure" \
      > "$out_dir/cleanup-failure.out" 2> "$out_dir/cleanup-failure.err"; then
    echo "testing pin failed: cleanup failure unexpectedly passed ($compiler_name)" >&2
    exit 1
  fi
  grep -q 'cleanup failed: fixture close failed' "$out_dir/cleanup-failure.err"

  if "$compiler" test tests/testing-cases/panic_and_pass.koral \
      --std-config std/koral.toml \
      --verbose \
      -o "$out_dir/panic-and-pass" \
      > "$out_dir/panic-and-pass.out" 2> "$out_dir/panic-and-pass.err"; then
    echo "testing pin failed: panic case unexpectedly passed ($compiler_name)" >&2
    exit 1
  fi
  if grep -q 'PASS panic_and_pass/still_runs' "$out_dir/panic-and-pass.out"; then
    echo "testing pin failed: default mode continued after panic ($compiler_name)" >&2
    exit 1
  fi

  if "$compiler" test tests/testing-cases/panic_and_pass.koral \
      --std-config std/koral.toml \
      --verbose \
      --isolate \
      -o "$out_dir/panic-isolated" \
      > "$out_dir/panic-isolated.out" 2> "$out_dir/panic-isolated.err"; then
    echo "testing pin failed: isolated panic case unexpectedly passed ($compiler_name)" >&2
    exit 1
  fi
  grep -q 'PASS panic_and_pass/still_runs' "$out_dir/panic-isolated.out"

  if "$compiler" test tests/testing-cases/bad_signature.koral \
      --std-config std/koral.toml \
      -o "$out_dir/bad-signature" \
      > "$out_dir/bad-signature.out" 2> "$out_dir/bad-signature.err"; then
    echo "testing pin failed: invalid signature unexpectedly compiled ($compiler_name)" >&2
    exit 1
  fi
  grep -q '#test.*std/testing.Test' "$out_dir/bad-signature.err"

  if "$compiler" test tests/testing-cases/bad_signature.koral \
      --std-config std/koral.toml \
      --list \
      -o "$out_dir/bad-signature-list" \
      > "$out_dir/bad-signature-list.out" 2> "$out_dir/bad-signature-list.err"; then
    echo "testing pin failed: --list skipped semantic validation ($compiler_name)" >&2
    exit 1
  fi

  "$compiler" test \
    --package-config tests/testing-package/koral.toml \
    --module testing_package \
    --std-config std/koral.toml \
    -o "$out_dir/module-alias" \
    > "$out_dir/module-alias.out" 2> "$out_dir/module-alias.err"

  if "$compiler" test tests/testing-cases/production_main_error.koral \
      --std-config std/koral.toml \
      -o "$out_dir/production-main" \
      > "$out_dir/production-main.out" 2> "$out_dir/production-main.err"; then
    echo "testing pin failed: production main was not semantically checked ($compiler_name)" >&2
    exit 1
  fi

  if "$compiler" check tests/testing-cases/expect_outside_test.koral \
      --std-config std/koral.toml \
      > "$out_dir/outside.out" 2> "$out_dir/outside.err"; then
    echo "testing pin failed: production #expect unexpectedly compiled ($compiler_name)" >&2
    exit 1
  fi
  grep -q '#expect is only available in test compilation context' "$out_dir/outside.err"

  if "$compiler" test tests/testing-cases/discard_expect.koral \
      --std-config std/koral.toml \
      -o "$out_dir/discard-expect" \
      > "$out_dir/discard-expect.out" 2> "$out_dir/discard-expect.err"; then
    echo "testing pin failed: discarded #expect unexpectedly compiled ($compiler_name)" >&2
    exit 1
  fi
  grep -q 'must be used or explicitly discarded' "$out_dir/discard-expect.err"

  if "$compiler" test tests/testing-cases/cleanup_registration.koral \
      --std-config std/koral.toml \
      -o "$out_dir/cleanup-registration" \
      > "$out_dir/cleanup-registration.out" 2> "$out_dir/cleanup-registration.err"; then
    echo "testing pin failed: cleanup registration during cleanup unexpectedly passed ($compiler_name)" >&2
    exit 1
  fi
  grep -q 'cleanup registered another cleanup action' "$out_dir/cleanup-registration.err"
done

cmp "$TEST_OUT/stage0/basic.out" "$TEST_OUT/fixed/basic.out"
cmp "$TEST_OUT/stage0/basic-list.out" "$TEST_OUT/fixed/basic-list.out"
cmp "$TEST_OUT/stage0/std-testing.out" "$TEST_OUT/fixed/std-testing.out"
cmp "$TEST_OUT/stage0/expected-outcomes.out" "$TEST_OUT/fixed/expected-outcomes.out"
echo "std/testing dual-compiler matrix OK"

say "std capability tests: single pass"
"$STAGE0" test \
  tests/std-cases/main.koral \
  --std-config std/koral.toml \
  --list \
  -o "$TEST_OUT/std-capability-stage0-list" \
  > "$TEST_OUT/std-capability-stage0.list"
"$PIN_KORALC" test \
  tests/std-cases/main.koral \
  --std-config std/koral.toml \
  --list \
  -o "$TEST_OUT/std-capability-fixed-list" \
  > "$TEST_OUT/std-capability-fixed.list"
cmp "$TEST_OUT/std-capability-stage0.list" "$TEST_OUT/std-capability-fixed.list"
STD_TEST_COUNT="$(wc -l < "$TEST_OUT/std-capability-fixed.list" | tr -d '[:space:]')"
if [ "$STD_TEST_COUNT" -le 0 ]; then
  echo "testing pin failed: std capability suite discovered no tests" >&2
  exit 1
fi
"$PIN_KORALC" test \
  tests/std-cases/main.koral \
  --std-config std/koral.toml \
  --verbose \
  -o "$TEST_OUT/std-capability" \
  | tee "$TEST_OUT/std-capability.out"
grep -q "^${STD_TEST_COUNT}/${STD_TEST_COUNT} test processes passed$" \
  "$TEST_OUT/std-capability.out"
echo "std capability tests OK"

say "ALL GREEN"
