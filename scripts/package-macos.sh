#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT"

usage() {
  cat <<'EOF'
Usage: scripts/package-macos.sh --compiler <path> [options]

Options:
  --compiler <path>   Release-stage koralc binary to package (required)
  --output <dir>      Output directory (default: dist)
  --allow-dirty       Permit a dirty checkout; records it in provenance
  --allow-untagged    Permit a commit that is not exactly v<VERSION>
  -h, --help          Show this help
EOF
}

COMPILER=""
OUTPUT="dist"
ALLOW_DIRTY=0
ALLOW_UNTAGGED=0

while [ "$#" -gt 0 ]; do
  case "$1" in
    --compiler)
      if [ "$#" -lt 2 ]; then
        echo "error: --compiler requires a path" >&2
        exit 2
      fi
      COMPILER="$2"
      shift 2
      ;;
    --output)
      if [ "$#" -lt 2 ]; then
        echo "error: --output requires a directory" >&2
        exit 2
      fi
      OUTPUT="$2"
      shift 2
      ;;
    --allow-dirty)
      ALLOW_DIRTY=1
      shift
      ;;
    --allow-untagged)
      ALLOW_UNTAGGED=1
      shift
      ;;
    -h|--help)
      usage
      exit 0
      ;;
    *)
      echo "error: unknown argument: $1" >&2
      usage >&2
      exit 2
      ;;
  esac
done

if [ -z "$COMPILER" ]; then
  echo "error: --compiler is required" >&2
  usage >&2
  exit 2
fi

if [ "$(uname -s)" != "Darwin" ]; then
  echo "error: package-macos.sh must run on macOS" >&2
  exit 1
fi

if [ ! -f "$COMPILER" ] || [ ! -x "$COMPILER" ]; then
  echo "error: compiler is not an executable file: $COMPILER" >&2
  exit 1
fi

VERSION="$(tr -d '[:space:]' < VERSION)"
MANIFEST_VERSION="$(
  sed -n 's/^[[:space:]]*"version":[[:space:]]*"\([^"]*\)".*/\1/p' compiler/koral.json | head -1
)"
SOURCE_VERSION="$(
  sed -n 's/^#let koralc_version: String = "\([^"]*\)";$/\1/p' \
    compiler/koralc/driver/run.koral
)"
if [ "$VERSION" != "$MANIFEST_VERSION" ] || [ "$VERSION" != "$SOURCE_VERSION" ]; then
  echo "error: version mismatch: VERSION=$VERSION manifest=$MANIFEST_VERSION source=$SOURCE_VERSION" >&2
  exit 1
fi

case "$(uname -m)" in
  arm64)
    ARCH="aarch64"
    MACHO_ARCH="arm64"
    ;;
  x86_64)
    ARCH="x86_64"
    MACHO_ARCH="x86_64"
    ;;
  *)
    echo "error: unsupported macOS architecture: $(uname -m)" >&2
    exit 1
    ;;
esac
TARGET="macos-$ARCH"
EXPECTED_VERSION="koralc $VERSION ($TARGET)"
ACTUAL_VERSION="$("$COMPILER" --version)"
if [ "$ACTUAL_VERSION" != "$EXPECTED_VERSION" ]; then
  echo "error: compiler version mismatch" >&2
  echo "  expected: $EXPECTED_VERSION" >&2
  echo "  actual:   $ACTUAL_VERSION" >&2
  exit 1
fi

DIRTY="0"
if [ -n "$(git status --porcelain)" ]; then
  DIRTY="1"
fi
if [ "$DIRTY" = "1" ] && [ "$ALLOW_DIRTY" != "1" ]; then
  echo "error: worktree is dirty; release from a clean commit or pass --allow-dirty" >&2
  exit 1
fi

COMMIT="$(git rev-parse HEAD)"
TAG="$(git describe --tags --exact-match 2>/dev/null || true)"
if [ "$TAG" != "v$VERSION" ] && [ "$ALLOW_UNTAGGED" != "1" ]; then
  echo "error: HEAD is not tagged v$VERSION (found: ${TAG:-none})" >&2
  exit 1
fi

for tool in file otool codesign strip ditto zip shasum; do
  if ! command -v "$tool" >/dev/null 2>&1; then
    echo "error: required macOS tool not found: $tool" >&2
    exit 1
  fi
done

CLANG="$(command -v clang 2>/dev/null || true)"
if [ -z "$CLANG" ] || [ ! -x "$CLANG" ]; then
  echo "error: clang is required for the extracted-package smoke test" >&2
  exit 1
fi

case "$OUTPUT" in
  /*) OUTPUT_DIR="$OUTPUT" ;;
  *) OUTPUT_DIR="$ROOT/$OUTPUT" ;;
esac
mkdir -p "$OUTPUT_DIR"

PACKAGE_NAME="koral-$VERSION-$TARGET"
ARCHIVE_NAME="$PACKAGE_NAME.zip"
ARCHIVE_PATH="$OUTPUT_DIR/$ARCHIVE_NAME"
CHECKSUM_PATH="$ARCHIVE_PATH.sha256"
PROVENANCE_PATH="$OUTPUT_DIR/$PACKAGE_NAME.provenance.txt"
if [ -e "$ARCHIVE_PATH" ] || [ -e "$CHECKSUM_PATH" ] || [ -e "$PROVENANCE_PATH" ]; then
  echo "error: output artifact already exists for $PACKAGE_NAME" >&2
  exit 1
fi

WORK="$(mktemp -d "${TMPDIR:-/tmp}/koral-package.XXXXXX")"
trap 'rm -rf -- "$WORK"' EXIT
PACKAGE="$WORK/$PACKAGE_NAME"
mkdir -p "$PACKAGE/bin"

cp "$COMPILER" "$PACKAGE/bin/koralc"
strip -x "$PACKAGE/bin/koralc"
codesign --force --sign - --identifier org.koral.koralc "$PACKAGE/bin/koralc"
codesign --verify --deep --strict "$PACKAGE/bin/koralc"

while IFS= read -r path; do
  mkdir -p "$PACKAGE/$(dirname "$path")"
  cp "$path" "$PACKAGE/$path"
done < <(git ls-files std)
cp LICENSE "$PACKAGE/LICENSE"
cp VERSION "$PACKAGE/VERSION"

cat > "$PACKAGE/INSTALL.md" <<EOF
# Koral $VERSION ($TARGET)

Add this directory to \`KORAL_HOME\`, then invoke \`bin/koralc\`:

\`\`\`bash
export KORAL_HOME="/path/to/$PACKAGE_NAME"
"\$KORAL_HOME/bin/koralc" --version
KORAL_CLANG="/path/to/clang" "\$KORAL_HOME/bin/koralc" build main.koral
\`\`\`

The compiler requires a system C compiler. Verify the Release archive with the
published checksum before installing it.
EOF

SOURCE_EPOCH="$(git log -1 --format=%ct HEAD)"
ARCHIVE_MTIME="$(TZ=UTC date -u -r "$SOURCE_EPOCH" '+%Y%m%d%H%M.%S')"
find "$PACKAGE" -exec env TZ=UTC touch -mt "$ARCHIVE_MTIME" {} \;

if ! file "$PACKAGE/bin/koralc" | grep -q "$MACHO_ARCH"; then
  echo "error: packaged binary does not have expected Mach-O architecture: $MACHO_ARCH" >&2
  exit 1
fi

UNEXPECTED_DEPS="$(
  otool -L "$PACKAGE/bin/koralc" \
    | tail -n +2 \
    | awk '{print $1}' \
    | grep -Ev '^(/usr/lib/|/System/Library/)' || true
)"
if [ -n "$UNEXPECTED_DEPS" ]; then
  echo "error: compiler has unexpected dynamic dependencies:" >&2
  printf '%s\n' "$UNEXPECTED_DEPS" >&2
  exit 1
fi

(
  cd "$WORK"
  TZ=UTC LC_ALL=C zip -X -q -r -9 "$ARCHIVE_PATH" "$PACKAGE_NAME"
)

EXTRACTED="$WORK/extracted"
mkdir -p "$EXTRACTED"
ditto -x -k "$ARCHIVE_PATH" "$EXTRACTED"
INSTALLED="$EXTRACTED/$PACKAGE_NAME"
if [ "$("$INSTALLED/bin/koralc" --version)" != "$EXPECTED_VERSION" ]; then
  echo "error: extracted compiler reports the wrong version" >&2
  exit 1
fi

cat > "$WORK/hello.koral" <<'EOF'
let main(): Int = {
    println("Hello, World!");
    return 0;
};
EOF
mkdir -p "$WORK/project"
cat > "$WORK/project/koral.json" <<EOF
{
  "package": "release_smoke",
  "version": "$VERSION",
  "modules": {
    ".": {
      "entry": "main.koral",
      "links": []
    },
    "test": {
      "entry": "release_smoke_test.koral",
      "links": []
    }
  }
}
EOF
cat > "$WORK/project/main.koral" <<'EOF'
public let answer(): Int = 42;
let main(): Void = println(answer().to_string());
EOF
cat > "$WORK/project/release_smoke_test.koral" <<'EOF'
using "std/testing" { ... };
using "release_smoke" { answer };

#test()
let release_package_test(t: Test): Result[Void] = {
    let _ = t;
    #expect(answer() == 42) or return;
    return pass();
};
EOF
(
  cd "$WORK"
  KORAL_HOME="$INSTALLED" KORAL_CLANG="$CLANG" \
    "$INSTALLED/bin/koralc" run hello.koral -o smoke-output > smoke.out
)
grep -q '^Hello, World!$' "$WORK/smoke.out"
(
  cd "$WORK/project"
  KORAL_HOME="$INSTALLED" KORAL_CLANG="$CLANG" \
    "$INSTALLED/bin/koralc" check \
      --package-config koral.json --target-module release_smoke
  KORAL_HOME="$INSTALLED" KORAL_CLANG="$CLANG" \
    "$INSTALLED/bin/koralc" build \
      --package-config koral.json --target-module release_smoke \
      -o package-output
  KORAL_HOME="$INSTALLED" KORAL_CLANG="$CLANG" \
    "$INSTALLED/bin/koralc" test \
      --package-config koral.json --target-module release_smoke/test \
      -o test-output > test.out
)
grep -q '^1/1 tests passed$' "$WORK/project/test.out"

(
  cd "$OUTPUT_DIR"
  shasum -a 256 "$ARCHIVE_NAME" > "$(basename "$CHECKSUM_PATH")"
)

CLANG_VERSION="$("$CLANG" --version | head -1)"

{
  echo "version=$VERSION"
  echo "source_commit=$COMMIT"
  echo "tag=${TAG:-untagged}"
  echo "dirty=$DIRTY"
  echo "target=$TARGET"
  echo "archive=$ARCHIVE_NAME"
  echo "sha256=$(awk '{print $1}' "$CHECKSUM_PATH")"
  echo "clang=$CLANG_VERSION"
  echo "macos=$(sw_vers -productVersion)"
  echo "host=$(uname -m)"
  echo "koralc_version=$ACTUAL_VERSION"
  echo "source_epoch=$SOURCE_EPOCH"
} > "$PROVENANCE_PATH"

echo "Created $ARCHIVE_PATH"
echo "Checksum $CHECKSUM_PATH"
echo "Provenance $PROVENANCE_PATH"
