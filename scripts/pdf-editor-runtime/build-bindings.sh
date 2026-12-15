#!/usr/bin/env bash
set -euo pipefail

VIEWER_DIR="${1:-}"
TARBALL="${2:-}"

if [[ -z "$VIEWER_DIR" || -z "$TARBALL" ]]; then
  echo "Usage: $0 <viewer_dir> <wasm32_libembedpdf_tarball>" >&2
  exit 1
fi

VIEWER_ABS="$(cd "$VIEWER_DIR" && pwd)"
TARBALL_ABS="$(cd "$(dirname "$TARBALL")" && pwd)/$(basename "$TARBALL")"
REPO_ABS="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
RUNTIME_PKG="$VIEWER_ABS/packages/engine/runtime"

if [[ ! -f "$TARBALL_ABS" ]]; then
  echo "Missing wasm32 tarball: $TARBALL_ABS" >&2
  exit 1
fi

EMXX_BIN="$(command -v em++ || true)"
if [[ -z "$EMXX_BIN" ]]; then
  echo "em++ not found in PATH" >&2
  exit 1
fi
if ! "$EMXX_BIN" --version | grep -q "3.1.72"; then
  echo "Expected em++ 3.1.72, got:" >&2
  "$EMXX_BIN" --version >&2
  exit 1
fi

EMSDK_ROOT="$(cd "$(dirname "$EMXX_BIN")/../.." && pwd)"
CLANG_BIN="$EMSDK_ROOT/upstream/bin/clang"
SYSROOT_DIR="$EMSDK_ROOT/upstream/emscripten/cache/sysroot"
if [[ ! -x "$CLANG_BIN" || ! -d "$SYSROOT_DIR" ]]; then
  echo "Expected Emscripten clang and sysroot under $EMSDK_ROOT" >&2
  exit 1
fi

sha256_file() {
  if command -v sha256sum >/dev/null 2>&1; then
    sha256sum "$1" | awk '{print $1}'
  else
    shasum -a 256 "$1" | awk '{print $1}'
  fi
}

TARBALL_SHA="$(sha256_file "$TARBALL_ABS")"
BUILD_JSON="$(mktemp /tmp/engine-runtime-build.wasm32.XXXXXX.json)"
CLANG_WRAP_DIR="$(mktemp -d /tmp/wasm-ast-clang.XXXXXX)"
trap 'rm -rf "$BUILD_JSON" "$CLANG_WRAP_DIR"' EXIT

node -e "
  const fs = require('node:fs');
  const [out, url, sha256] = process.argv.slice(1);
  fs.writeFileSync(out, JSON.stringify({
    fork: 'pdf-editor-runtime',
    sha: 'ci',
    artifacts: { wasm32: { url, sha256 } },
  }, null, 2) + '\n');
" "$BUILD_JSON" "file://$TARBALL_ABS" "$TARBALL_SHA"

PDF_RUNTIME_BUILD_FILE="$BUILD_JSON" \
  bash "$RUNTIME_PKG/scripts/fetch-libpdfium.sh" wasm32

cat > "$CLANG_WRAP_DIR/clang" <<EOF
#!/usr/bin/env bash
exec "$CLANG_BIN" \\
  --target=wasm32-unknown-emscripten \\
  --sysroot="$SYSROOT_DIR" \\
  "\$@"
EOF
chmod +x "$CLANG_WRAP_DIR/clang"

PATH="$CLANG_WRAP_DIR:$PATH" \
  bash -c '
    viewer_abs="$1"
    repo_abs="$2"
    patch_dir="$repo_abs/scripts/pdf-editor-runtime/patches"
    if [[ -d "$patch_dir" ]]; then
      shopt -s nullglob
      for patch_file in "$patch_dir"/*.patch; do
        if git -C "$viewer_abs" apply --reverse --check "$patch_file" >/dev/null 2>&1; then
          echo "Viewer patch already applied: $patch_file"
        else
          echo "Applying viewer patch: $patch_file"
          git -C "$viewer_abs" apply "$patch_file"
        fi
      done
      shopt -u nullglob
    fi
  ' _ "$VIEWER_ABS" "$REPO_ABS"

PATH="$CLANG_WRAP_DIR:$PATH" \
  node "$RUNTIME_PKG/build/generate-functions.mjs" wasm32
node "$RUNTIME_PKG/build/generate-runtime-methods.mjs" "$RUNTIME_PKG/build/generated"

PDF_RUNTIME_TARGET=wasm32 bash "$RUNTIME_PKG/build/compile.esm.sh"
bash "$RUNTIME_PKG/scripts/verify-packages.sh" wasm32
