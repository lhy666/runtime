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
REPO_ABS="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
TTF_FILE="$REPO_ABS/testing/resources/fonts/last_resort.ttf"

if [[ ! -s "$NODE_ADDON" ]]; then
  echo "Missing pdf-runtime.node at $NODE_ADDON" >&2
  exit 1
fi
if [[ ! -s "$TTF_FILE" ]]; then
  echo "Missing last_resort.ttf fixture at $TTF_FILE" >&2
  exit 1
fi

run_runtime_probe() {
  local runner_exe="$1"
  local addon_path="$2"
  local ttf_path="$3"
  local label="$4"
  "$runner_exe" -e '
    const assert = require("node:assert/strict");
    const fs = require("node:fs");
    const os = require("node:os");
    const path = require("node:path");
    const { Worker } = require("node:worker_threads");

    const [addonPath, ttfPath, label] = process.argv.slice(1);
    const mod = require(addonPath);
    const keys = Object.keys(mod || {});
    assert.ok(keys.length >= 50 && typeof mod.FPDF_InitLibraryWithConfig === "function",
      "Unexpected pdf-runtime.node exports: " + keys.length);

    mod.EPDF_InitThread();
    const ttfBytes = fs.readFileSync(ttfPath);
    const ttfPtr = mod.alloc(ttfBytes.byteLength);
    try {
      mod.writeBytes(ttfPtr, ttfBytes.buffer.slice(ttfBytes.byteOffset, ttfBytes.byteOffset + ttfBytes.byteLength));
      const fontId = mod.EPDFFont_RegisterMemFont64("", 0, -1, ttfPtr, ttfBytes.byteLength);
      assert.ok(fontId > 0, "EPDFFont_RegisterMemFont64 failed: " + fontId);
      assert.equal(mod.EPDFFont_SetLastResortFont(fontId), true, "EPDFFont_SetLastResortFont failed");
    } finally {
      mod.free(ttfPtr);
    }

    const tmpRoot = fs.mkdtempSync(path.join(os.tmpdir(), "epdf-probe-"));
    try {
      const cnDir = path.join(tmpRoot, "\u4e2d\u6587\u76ee\u5f55_\u6d4b\u8bd5");
      fs.mkdirSync(cnDir, { recursive: true });
      const cnFile = path.join(cnDir, "\u8bfb\u5199\u6d4b\u8bd5.pdf");
      const wh = mod.createPathFileWrite(cnFile);
      assert.ok(typeof wh === "bigint" && wh !== 0n, "createPathFileWrite invalid handle");
      mod.destroyFileWrite(wh);
      assert.equal(fs.existsSync(cnFile), true, "UTF-8 Chinese path file missing after createPathFileWrite");
      fs.writeFileSync(cnFile, "%PDF-1.4\n%%EOF\n");
      const rh = mod.createPathFileAccess(cnFile);
      assert.ok(typeof rh === "bigint" && rh !== 0n, "createPathFileAccess invalid handle");
      mod.destroyFileAccess(rh);
    } finally {
      fs.rmSync(tmpRoot, { recursive: true, force: true });
    }

    const workerScript = `
      const assert = require("node:assert/strict");
      const fs = require("node:fs");
      const { workerData, parentPort } = require("node:worker_threads");
      const wmod = require(workerData.addonPath);
      wmod.EPDF_InitThread();
      const bytes = fs.readFileSync(workerData.ttfPath);
      const ptr = wmod.alloc(bytes.byteLength);
      try {
        wmod.writeBytes(ptr, bytes.buffer.slice(bytes.byteOffset, bytes.byteOffset + bytes.byteLength));
        const id = wmod.EPDFFont_RegisterMemFont64("", 0, -1, ptr, bytes.byteLength);
        assert.ok(id > 0);
        assert.equal(wmod.EPDFFont_SetLastResortFont(id), true);
      } finally {
        wmod.free(ptr);
        wmod.EPDF_ShutdownThread();
      }
      parentPort.postMessage("ok");
    `;

    new Promise((resolve, reject) => {
      const worker = new Worker(workerScript, {
        eval: true,
        workerData: { addonPath, ttfPath },
      });
      worker.once("message", (msg) => {
        if (msg === "ok") resolve();
        else reject(new Error("Unexpected worker message: " + String(msg)));
      });
      worker.once("error", reject);
      worker.once("exit", (code) => {
        if (code !== 0) reject(new Error("Worker exited with code " + code));
      });
    }).then(() => {
      mod.EPDF_ShutdownThread();
      console.log(label + " addon runtime probe verified:", keys.length, "exports");
    }).catch((err) => {
      mod.EPDF_ShutdownThread();
      console.error(err);
      process.exit(1);
    });
  ' "$addon_path" "$ttf_path" "$label"
}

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

    echo "Checking Mach-O minimum macOS version and dyld compatibility for $TARGET..."
    check_darwin_binary_compat() {
      local bin="$1"
      local load_cmds
      load_cmds="$(otool -l "$bin")"
      local minos
      minos="$(printf '%s\n' "$load_cmds" | awk '/cmd LC_BUILD_VERSION/{f=1;next} f && /cmd /{f=0} f && $1=="minos"{print $2; exit}')"
      if [[ "$minos" != "11.0" ]]; then
        echo "Expected LC_BUILD_VERSION minos 11.0 in $bin, got: ${minos:-<missing>}" >&2
        exit 1
      fi
      if [[ "$TARGET" == "darwin-x64" ]]; then
        if printf '%s\n' "$load_cmds" | grep -q 'cmd LC_DYLD_CHAINED_FIXUPS'; then
          echo "Unexpected LC_DYLD_CHAINED_FIXUPS in darwin-x64 binary $bin (breaks macOS 11 x86_64 dyld)" >&2
          exit 1
        fi
      fi
      local bad_syms
      bad_syms="$(nm -u "$bin" | grep -E '(^|[[:space:]])(_os_sync_wait_on_address|__libcpp_verbose_abort)([[:space:]]|$)' || true)"
      if [[ -n "$bad_syms" ]]; then
        echo "Unexpected macOS 12+/13.3+/14.4+ symbol(s) in $bin:" >&2
        printf '%s\n' "$bad_syms" >&2
        exit 1
      fi
    }
    check_darwin_binary_compat "$DYLIB"
    check_darwin_binary_compat "$NODE_ADDON"

    codesign -v --strict "$DYLIB"
    codesign -v --strict "$NODE_ADDON"

    HOST_ARCH="$(uname -m)"
    if [[ ( "$TARGET" == "darwin-arm64" && "$HOST_ARCH" == "arm64" ) || ( "$TARGET" == "darwin-x64" && "$HOST_ARCH" == "x86_64" ) ]]; then
      run_runtime_probe node "$NODE_ADDON" "$TTF_FILE" "$TARGET"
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
      WIN_TTF_FILE="$(cygpath -m "$TTF_FILE")"
    else
      DUMPBIN_UNIX="$DUMPBIN"
      WIN_NODE_ADDON="$NODE_ADDON"
      WIN_TTF_FILE="$TTF_FILE"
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
    PATH="$LIB_ABS:$PATH" run_runtime_probe "$TMP_PROBE/electron-probe.exe" "$WIN_NODE_ADDON" "$WIN_TTF_FILE" "win32-x64 electron-probe.exe"
    ;;

  *)
    echo "Unsupported target for verify-native.sh: $TARGET" >&2
    exit 1
    ;;
esac
