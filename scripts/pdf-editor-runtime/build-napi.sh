#!/usr/bin/env bash
set -euo pipefail

TARGET="${1:-}"
VIEWER_DIR="${2:-}"
TARBALL="${3:-}"
GENERATED_DIR="${4:-}"
REPO_ROOT="${5:-}"

if [[ -z "$TARGET" || -z "$VIEWER_DIR" || -z "$TARBALL" || -z "$GENERATED_DIR" || -z "$REPO_ROOT" ]]; then
  echo "Usage: $0 <target> <viewer_dir> <libembedpdf_tarball> <generated_dir> <repo_root>" >&2
  exit 1
fi

VIEWER_ABS="$(cd "$VIEWER_DIR" && pwd)"
TARBALL_ABS="$(cd "$(dirname "$TARBALL")" && pwd)/$(basename "$TARBALL")"
GENERATED_ABS="$(cd "$GENERATED_DIR" && pwd)"
REPO_ABS="$(cd "$REPO_ROOT" && pwd)"
RUNTIME_PKG="$VIEWER_ABS/packages/engine/runtime"

if [[ ! -f "$TARBALL_ABS" ]]; then
  echo "Missing libembedpdf tarball for $TARGET: $TARBALL_ABS" >&2
  exit 1
fi
if [[ ! -f "$GENERATED_ABS/functions.json" ]]; then
  echo "Missing functions.json in generated_dir: $GENERATED_ABS" >&2
  exit 1
fi

case "$TARGET" in
  darwin-arm64)
    ARCH="arm64"
    ;;
  darwin-x64|win32-x64)
    ARCH="x64"
    ;;
  *)
    echo "Unsupported native target: $TARGET" >&2
    exit 1
    ;;
esac

sha256_file() {
  if command -v sha256sum >/dev/null 2>&1; then
    sha256sum "$1" | awk '{print $1}'
  else
    shasum -a 256 "$1" | awk '{print $1}'
  fi
}

to_cmake_path() {
  local raw="$1"
  if command -v cygpath >/dev/null 2>&1; then
    cygpath -m "$raw"
  else
    printf '%s' "$raw"
  fi
}

mkdir -p "$RUNTIME_PKG/build/generated"
cp -R "$GENERATED_ABS/." "$RUNTIME_PKG/build/generated/"

TARBALL_SHA="$(sha256_file "$TARBALL_ABS")"
BUILD_JSON="$(mktemp /tmp/engine-runtime-build.native.XXXXXX.json)"
trap 'rm -f "$BUILD_JSON"' EXIT

node -e "
  const fs = require('node:fs');
  const [out, target, url, sha256] = process.argv.slice(1);
  fs.writeFileSync(out, JSON.stringify({
    fork: 'pdf-editor-runtime',
    sha: 'ci',
    artifacts: { [target]: { url, sha256 } },
  }, null, 2) + '\n');
" "$BUILD_JSON" "$TARGET" "file://$TARBALL_ABS" "$TARBALL_SHA"

PDF_RUNTIME_BUILD_FILE="$BUILD_JSON" \
  bash "$RUNTIME_PKG/scripts/fetch-libpdfium.sh" "$TARGET"

PATCH_DIR="$REPO_ABS/scripts/pdf-editor-runtime/patches"
if [[ -d "$PATCH_DIR" ]]; then
  shopt -s nullglob
  for patch_file in "$PATCH_DIR"/*.patch; do
    if git -C "$VIEWER_ABS" apply --reverse --check "$patch_file" >/dev/null 2>&1; then
      echo "Viewer patch already applied: $patch_file"
    else
      echo "Applying viewer patch: $patch_file"
      git -C "$VIEWER_ABS" apply "$patch_file"
    fi
  done
  shopt -u nullglob
fi

node "$RUNTIME_PKG/build/generate-napi-binding.mjs" "$TARGET"

LIB_DIR="$RUNTIME_PKG/build/libpdfium/$TARGET"
CMAKE_LIB_DIR="$(to_cmake_path "$LIB_DIR/lib")"
CMAKE_INC_DIR="$(to_cmake_path "$LIB_DIR/include")"
CMAKE_BUILD_DIR="$(to_cmake_path "$RUNTIME_PKG/build")"
CMAKE_ARGS=(
  compile
  --directory "$CMAKE_BUILD_DIR"
  --arch "$ARCH"
  --CDPDF_RUNTIME_TARGET="$TARGET"
  --CDPDFIUM_LIB_DIR="$CMAKE_LIB_DIR"
  --CDPDFIUM_INCLUDE_DIR="$CMAKE_INC_DIR"
)

if [[ "$TARGET" == darwin-* ]]; then
  export MACOSX_DEPLOYMENT_TARGET="11.0"
  CMAKE_ARGS+=(--CDCMAKE_OSX_DEPLOYMENT_TARGET="11.0")
fi

if [[ "$TARGET" == win32-* ]]; then
  HOOK_ABS="$REPO_ABS/scripts/pdf-editor-runtime/win_delay_load_hook.cc"
  if [[ ! -f "$HOOK_ABS" ]]; then
    echo "Missing Windows delay-load hook: $HOOK_ABS" >&2
    exit 1
  fi
  CMAKE_HOOK_PATH="$(to_cmake_path "$HOOK_ABS")"
  CMAKE_ARGS+=(--CDPDF_EDITOR_DELAY_LOAD_HOOK="$CMAKE_HOOK_PATH")
fi

pnpm --dir "$RUNTIME_PKG" exec cmake-js "${CMAKE_ARGS[@]}"

install_binary() {
  local src="$1" dst="$2"
  cp "$src" "$dst.tmp"
  chmod 0755 "$dst.tmp"
  mv -f "$dst.tmp" "$dst"
}

NPM_LIB_DIR="$RUNTIME_PKG/npm/$TARGET/lib"
mkdir -p "$NPM_LIB_DIR"
rm -f \
  "$NPM_LIB_DIR/libpdfium.dylib" \
  "$NPM_LIB_DIR/libpdfium.so" \
  "$NPM_LIB_DIR/pdfium.dll"

install_binary "$RUNTIME_PKG/build/build/Release/pdf-runtime.node" "$NPM_LIB_DIR/pdf-runtime.node"

case "$TARGET" in
  darwin-*)
    install_binary "$LIB_DIR/lib/libembedpdf.dylib" "$NPM_LIB_DIR/libembedpdf.dylib"
    codesign --force --sign - "$NPM_LIB_DIR/libembedpdf.dylib"
    codesign --force --sign - "$NPM_LIB_DIR/pdf-runtime.node"
    ;;
  win32-*)
    install_binary "$LIB_DIR/bin/embedpdf.dll" "$NPM_LIB_DIR/embedpdf.dll"
    ;;
esac

bash "$RUNTIME_PKG/scripts/verify-packages.sh" "$TARGET"
