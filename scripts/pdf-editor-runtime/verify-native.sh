#!/usr/bin/env bash
set -euo pipefail

TARGET="${1:-}"
NPM_LIB_DIR="${2:-}"

if [[ -z "$TARGET" || -z "$NPM_LIB_DIR" ]]; then
  echo "Usage: $0 <target> <npm_lib_dir>" >&2
  exit 1
fi

LIB_ABS="$(cd "$NPM_LIB_DIR" && pwd)"
NODE_ADDON="$LIB_ABS/pdf-runtime.node"

if [[ ! -s "$NODE_ADDON" ]]; then
  echo "Missing pdf-runtime.node at $NODE_ADDON" >&2
  exit 1
fi

case "$TARGET" in
  darwin-arm64|darwin-x64)
    DYLIB="$LIB_ABS/libembedpdf.dylib"
    if [[ ! -s "$DYLIB" ]]; then
      echo "Missing libembedpdf.dylib at $DYLIB" >&2
      exit 1
    fi
    WANT_ARCH="arm64"
    if [[ "$TARGET" == "darwin-x64" ]]; then
      WANT_ARCH="x86_64"
    fi

    echo "Checking otool -L for $TARGET..."
    otool -L "$NODE_ADDON"
    otool -L "$NODE_ADDON" | grep -q '@rpath/libembedpdf\.dylib' || {
      echo "Expected @rpath/libembedpdf.dylib in otool -L output" >&2
      exit 1
    }

    echo "Checking LC_RPATH for $TARGET..."
    otool -l "$NODE_ADDON" | grep -A3 'LC_RPATH' | grep -q '@loader_path' || {
      echo "Expected @loader_path in LC_RPATH" >&2
      exit 1
    }

    echo "Checking Mach-O archs..."
    [[ "$(lipo -archs "$NODE_ADDON")" == *"$WANT_ARCH"* ]] || {
      echo "Unexpected arch in pdf-runtime.node: $(lipo -archs "$NODE_ADDON")" >&2
      exit 1
    }
    [[ "$(lipo -archs "$DYLIB")" == *"$WANT_ARCH"* ]] || {
      echo "Unexpected arch in libembedpdf.dylib: $(lipo -archs "$DYLIB")" >&2
      exit 1
    }

    codesign -v --strict "$DYLIB"
    codesign -v --strict "$NODE_ADDON"

    HOST_ARCH="$(uname -m)"
    if [[ ( "$TARGET" == "darwin-arm64" && "$HOST_ARCH" == "arm64" ) || ( "$TARGET" == "darwin-x64" && "$HOST_ARCH" == "x86_64" ) ]]; then
      node -e "
        const mod = require(process.argv[1]);
        const keys = Object.keys(mod || {});
        if (keys.length < 50 || typeof mod.FPDF_InitLibraryWithConfig !== 'function') {
          throw new Error('Unexpected pdf-runtime.node exports: ' + keys.length);
        }
        console.log('${TARGET} addon load verified:', keys.length, 'exports');
      " "$NODE_ADDON"
    else
      echo "Skipping host dlopen check for ${TARGET} on ${HOST_ARCH} runner"
    fi
    ;;

  win32-x64)
    DLL="$LIB_ABS/embedpdf.dll"
    if [[ ! -s "$DLL" ]]; then
      echo "Missing embedpdf.dll at $DLL" >&2
      exit 1
    fi

    VSWHERE='/c/Program Files (x86)/Microsoft Visual Studio/Installer/vswhere.exe'
    if [[ ! -x "$VSWHERE" ]]; then
      echo "vswhere.exe not found at $VSWHERE" >&2
      exit 1
    fi
    DUMPBIN="$("$VSWHERE" -latest -products '*' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -find 'VC\Tools\MSVC\**\bin\Hostx64\x64\dumpbin.exe' | head -n1 | tr -d '\r')"
    if [[ -z "$DUMPBIN" ]]; then
      echo "dumpbin.exe not found via vswhere" >&2
      exit 1
    fi
    if command -v cygpath >/dev/null 2>&1; then
      DUMPBIN_UNIX="$(cygpath -u "$DUMPBIN")"
      WIN_NODE_ADDON="$(cygpath -m "$NODE_ADDON")"
    else
      DUMPBIN_UNIX="$DUMPBIN"
      WIN_NODE_ADDON="$NODE_ADDON"
    fi

    TMP_PROBE="$(mktemp -d)"
    trap 'rm -rf "$TMP_PROBE"' EXIT
    IMPORTS_FILE="$TMP_PROBE/dumpbin-imports.txt"
    "$DUMPBIN_UNIX" //imports "$WIN_NODE_ADDON" > "$IMPORTS_FILE"
    node -e "
      const fs = require('node:fs');
      const text = fs.readFileSync(process.argv[1], 'utf8');
      const delayIdx = text.search(/section contains the following delay load imports:/i);
      if (delayIdx < 0) {
        throw new Error('Missing delay load imports section in dumpbin /imports');
      }
      const hardSection = text.slice(0, delayIdx);
      const delaySection = text.slice(delayIdx);
      console.log(delaySection.split(/\r?\n/).slice(0, 30).join('\n'));
      if (/\bNODE\.EXE\b/i.test(hardSection)) {
        throw new Error('NODE.EXE found in hard import section instead of delay load');
      }
      if (!/\bNODE\.EXE\b/i.test(delaySection)) {
        throw new Error('NODE.EXE missing from delay load imports section');
      }
      console.log('win32-x64 dumpbin delay-load check OK');
    " "$IMPORTS_FILE"

    NODE_EXE="$(command -v node)"
    cp "$NODE_EXE" "$TMP_PROBE/electron-probe.exe"
    PATH="$LIB_ABS:$PATH" "$TMP_PROBE/electron-probe.exe" -e "
      const mod = require(process.argv[1]);
      const keys = Object.keys(mod || {});
      if (keys.length < 50 || typeof mod.FPDF_InitLibraryWithConfig !== 'function') {
        throw new Error('Unexpected pdf-runtime.node exports: ' + keys.length);
      }
      console.log('win32-x64 electron-probe.exe addon load verified:', keys.length, 'exports');
    " "$WIN_NODE_ADDON"
    ;;

  *)
    echo "Unsupported target for verify-native.sh: $TARGET" >&2
    exit 1
    ;;
esac
