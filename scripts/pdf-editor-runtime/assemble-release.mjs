#!/usr/bin/env node
// Note: computeBuildInputs / finalizeBuildInputs must stay strictly identical
// to scripts/runtime-build-inputs.mjs in the main pdf-editor repository.
import { execFileSync } from 'node:child_process';
import { createHash } from 'node:crypto';
import {
  copyFileSync,
  existsSync,
  mkdirSync,
  readdirSync,
  readFileSync,
  statSync,
  writeFileSync,
} from 'node:fs';
import path from 'node:path';
import { gzipSync } from 'node:zlib';

const TARGET_FILES = {
  wasm32: [
    'embedpdf.browser.js',
    'embedpdf.node.js',
    'embedpdf.node.cjs',
    'embedpdf.wasm',
  ],
  'darwin-arm64': ['libembedpdf.dylib', 'pdf-runtime.node'],
  'darwin-x64': ['libembedpdf.dylib', 'pdf-runtime.node'],
  'win32-x64': ['embedpdf.dll', 'pdf-runtime.node'],
};

const BUILD_INPUT_SCRIPTS = [
  'scripts/build-target.sh',
  'scripts/fetch-libpdfium.sh',
  'scripts/verify-packages.sh',
];

const EXCLUDED_BUILD_DIRS = new Set([
  'build',
  'cache',
  'generated',
  'libpdfium',
  'local-artifacts',
  'local-staging',
  'node_modules',
]);

const TAR_BLOCK_SIZE = 512;

function sha256Hex(bytes) {
  return createHash('sha256').update(bytes).digest('hex');
}

function compareLex(left, right) {
  return left < right ? -1 : left > right ? 1 : 0;
}

function walkBuildFiles(buildDir, prefix = 'build') {
  if (!existsSync(buildDir)) {
    return [];
  }
  const collected = [];
  for (const entry of readdirSync(buildDir, { withFileTypes: true })) {
    if (entry.name === '.DS_Store') {
      continue;
    }
    const rel = `${prefix}/${entry.name}`;
    if (entry.isDirectory()) {
      if (EXCLUDED_BUILD_DIRS.has(entry.name)) {
        continue;
      }
      collected.push(...walkBuildFiles(path.join(buildDir, entry.name), rel));
    } else if (entry.isFile()) {
      collected.push(rel);
    }
  }
  return collected;
}

function isExcludedBuildRel(rel) {
  const parts = rel.split('/');
  if (parts[0] !== 'build') {
    return true;
  }
  if (parts[parts.length - 1] === '.DS_Store') {
    return true;
  }
  return parts.slice(1, -1).some((segment) => EXCLUDED_BUILD_DIRS.has(segment));
}

function listTrackedBuildFilesFromGit(runtimeDir) {
  const probe = execFileSync('git', ['rev-parse', '--is-inside-work-tree'], {
    cwd: runtimeDir,
    encoding: 'utf8',
    stdio: ['ignore', 'pipe', 'ignore'],
  }).trim();
  if (probe !== 'true') {
    return null;
  }
  const raw = execFileSync(
    'git',
    ['ls-files', '--cached', '--others', '--exclude-standard', '-z', '--', 'build'],
    {
      cwd: runtimeDir,
      encoding: 'utf8',
      maxBuffer: 16 * 1024 * 1024,
    },
  );
  return raw
    .split('\0')
    .map((item) => item.replace(/\\/g, '/'))
    .filter((item) => item && !isExcludedBuildRel(item));
}

function finalizeBuildInputs(filesMap) {
  const sortedPaths = Object.keys(filesMap).sort(compareLex);
  const files = {};
  let acc = '';
  for (const rel of sortedPaths) {
    const sha = filesMap[rel];
    files[rel] = sha;
    acc += `${rel}:${sha}\n`;
  }
  return {
    files,
    hash: sha256Hex(Buffer.from(acc, 'utf8')),
  };
}

function computeBuildInputs(runtimeDir) {
  const resolvedDir = path.resolve(runtimeDir);
  let buildPaths = null;
  try {
    buildPaths = listTrackedBuildFilesFromGit(resolvedDir);
  } catch {
    buildPaths = null;
  }
  if (buildPaths === null) {
    buildPaths = walkBuildFiles(path.join(resolvedDir, 'build'));
  }
  const candidates = new Set([...buildPaths, ...BUILD_INPUT_SCRIPTS]);
  const files = {};
  for (const rel of [...candidates].sort(compareLex)) {
    const fullPath = path.join(resolvedDir, rel);
    if (!existsSync(fullPath) || !statSync(fullPath).isFile()) {
      continue;
    }
    files[rel] = sha256Hex(readFileSync(fullPath));
  }
  return finalizeBuildInputs(files);
}

function writeOctal(buffer, offset, length, value) {
  const octal = Math.trunc(value).toString(8).padStart(length - 1, '0');
  if (octal.length > length - 1) {
    throw new Error(`Value ${value} exceeds tar octal field length ${length}`);
  }
  buffer.write(octal, offset, length - 1, 'ascii');
  buffer[offset + length - 1] = 0;
}

function createTarHeader(name, size, mode = 0o755) {
  if (Buffer.byteLength(name, 'utf8') > 99) {
    throw new Error(`Tar entry name exceeds 99 bytes: ${name}`);
  }
  const header = Buffer.alloc(TAR_BLOCK_SIZE, 0);
  header.write(name, 0, 100, 'utf8');
  writeOctal(header, 100, 8, mode);
  writeOctal(header, 108, 8, 0);
  writeOctal(header, 116, 8, 0);
  writeOctal(header, 124, 12, size);
  writeOctal(header, 136, 12, 0);
  header.fill(0x20, 148, 156);
  header[156] = 0x30;
  header.write('ustar\0', 257, 6, 'ascii');
  header.write('00', 263, 2, 'ascii');
  let sum = 0;
  for (let i = 0; i < TAR_BLOCK_SIZE; i += 1) {
    sum += i >= 148 && i < 156 ? 0x20 : header[i];
  }
  header.write(sum.toString(8).padStart(6, '0'), 148, 6, 'ascii');
  header[154] = 0;
  header[155] = 0x20;
  return header;
}

function packDeterministicTarGz(entries) {
  const sorted = [...entries].sort((a, b) => compareLex(a.name, b.name));
  const chunks = [];
  for (const entry of sorted) {
    const bytes = Buffer.isBuffer(entry.bytes) ? entry.bytes : Buffer.from(entry.bytes);
    chunks.push(createTarHeader(entry.name, bytes.length, entry.mode ?? 0o755));
    chunks.push(bytes);
    const remainder = bytes.length % TAR_BLOCK_SIZE;
    if (remainder !== 0) {
      chunks.push(Buffer.alloc(TAR_BLOCK_SIZE - remainder, 0));
    }
  }
  chunks.push(Buffer.alloc(TAR_BLOCK_SIZE * 2, 0));
  const gzBuffer = gzipSync(Buffer.concat(chunks), { level: 9 });
  gzBuffer[4] = 0;
  gzBuffer[5] = 0;
  gzBuffer[6] = 0;
  gzBuffer[7] = 0;
  gzBuffer[9] = 3;
  return gzBuffer;
}

function parseOptions(argv) {
  const opts = new Map();
  for (const arg of argv) {
    if (!arg.startsWith('--')) {
      continue;
    }
    const eq = arg.indexOf('=');
    if (eq >= 0) {
      opts.set(arg.slice(2, eq), arg.slice(eq + 1));
    } else {
      opts.set(arg.slice(2), 'true');
    }
  }
  return opts;
}

function readPackageVersion(viewerDir, pkgName) {
  const candidates = [
    path.join(viewerDir, 'packages/engine/runtime/node_modules', pkgName, 'package.json'),
    path.join(viewerDir, 'node_modules', pkgName, 'package.json'),
  ];
  for (const candidate of candidates) {
    if (existsSync(candidate)) {
      try {
        return JSON.parse(readFileSync(candidate, 'utf8')).version ?? null;
      } catch {
        return null;
      }
    }
  }
  return null;
}

function runComputeViewerInputs(opts) {
  const viewerDir = path.resolve(opts.get('viewer-dir'));
  const runtimeDir = path.join(viewerDir, 'packages/engine/runtime');
  const repoRoot = path.resolve(opts.get('repo-root'));
  const outJson = path.resolve(opts.get('out-json'));
  const viewerRepo = opts.get('viewer-repo') || 'embedpdf/embed-pdf-viewer';
  const viewerCommit = execFileSync('git', ['rev-parse', 'HEAD'], {
    cwd: viewerDir,
    encoding: 'utf8',
  }).trim();

  const { files, hash } = computeBuildInputs(runtimeDir);
  const patchesDir = path.join(repoRoot, 'scripts/pdf-editor-runtime/patches');
  const patches = [];
  if (existsSync(patchesDir)) {
    for (const name of readdirSync(patchesDir).filter((n) => n.endsWith('.patch')).sort(compareLex)) {
      patches.push({
        name,
        sha256: sha256Hex(readFileSync(path.join(patchesDir, name))),
      });
    }
  }

  const payload = {
    repository: viewerRepo,
    commit: viewerCommit,
    buildInputs: files,
    buildInputsHash: hash,
    patches,
    toolVersions: {
      cmakeJs: readPackageVersion(viewerDir, 'cmake-js'),
      nodeApiHeaders: readPackageVersion(viewerDir, 'node-api-headers'),
    },
  };
  mkdirSync(path.dirname(outJson), { recursive: true });
  writeFileSync(outJson, `${JSON.stringify(payload, null, 2)}\n`);
  console.log(`Computed viewer buildInputsHash=${hash} (${Object.keys(files).length} files)`);
}

function findSingleFileRecursive(dir, filename) {
  if (!existsSync(dir)) {
    return null;
  }
  for (const entry of readdirSync(dir, { withFileTypes: true })) {
    const full = path.join(dir, entry.name);
    if (entry.isDirectory()) {
      const nested = findSingleFileRecursive(full, filename);
      if (nested) {
        return nested;
      }
    } else if (entry.isFile() && entry.name === filename) {
      return full;
    }
  }
  return null;
}

function runAssemble(opts) {
  const artifactsDir = path.resolve(opts.get('artifacts-dir'));
  const outDir = path.resolve(opts.get('out-dir'));
  const notesFile = path.resolve(opts.get('notes-file'));
  const repo = opts.get('repo');
  const commit = opts.get('commit');
  const branch = opts.get('branch') || 'pdf-editor/main';
  const emsdkVersion = opts.get('emsdk-version') || '3.1.72';
  const runId = opts.get('run-id') || '';
  const runUrl = opts.get('run-url') || '';
  const sourceTests = opts.get('source-tests') === 'true';

  mkdirSync(outDir, { recursive: true });

  const viewerInputsPath = path.join(artifactsDir, 'viewer-inputs/viewer-inputs.json');
  const viewerMeta = JSON.parse(readFileSync(viewerInputsPath, 'utf8'));

  const generatedSrc = findSingleFileRecursive(
    path.join(artifactsDir, 'generated-bindings'),
    'pdf-functions.generated.ts',
  );
  if (!generatedSrc) {
    throw new Error(`Missing pdf-functions.generated.ts under ${artifactsDir}/generated-bindings`);
  }
  const generatedBytes = readFileSync(generatedSrc);
  const generatedOut = path.join(outDir, 'pdf-functions.generated.ts');
  writeFileSync(generatedOut, generatedBytes);
  const generatedSha = sha256Hex(generatedBytes);

  const targets = {};
  for (const [target, fileNames] of Object.entries(TARGET_FILES)) {
    const sourceDir =
      target === 'wasm32'
        ? path.join(artifactsDir, 'wasm32-payload')
        : path.join(artifactsDir, `native-payload-${target}`);
    const entries = [];
    const fileShas = {};
    for (const fileName of fileNames) {
      const found = findSingleFileRecursive(sourceDir, fileName);
      if (!found) {
        throw new Error(`Missing ${fileName} for ${target} under ${sourceDir}`);
      }
      const bytes = readFileSync(found);
      if (!bytes.length) {
        throw new Error(`Empty file ${fileName} for ${target}`);
      }
      entries.push({ name: fileName, bytes, mode: 0o755 });
      fileShas[fileName] = sha256Hex(bytes);
    }
    const archiveName = `pdf-editor-runtime-${target}.tar.gz`;
    const archiveBytes = packDeterministicTarGz(entries);
    writeFileSync(path.join(outDir, archiveName), archiveBytes);
    targets[target] = {
      archive: archiveName,
      archiveSha256: sha256Hex(archiveBytes),
      files: fileShas,
    };

    const libDir = path.join(artifactsDir, `libembedpdf-runtime-${target}`);
    if (existsSync(libDir)) {
      for (const name of readdirSync(libDir).filter((n) => n.endsWith('.tar.gz'))) {
        copyFileSync(path.join(libDir, name), path.join(outDir, name));
      }
    }
  }

  const manifest = {
    schemaVersion: 1,
    repository: repo,
    commit,
    branch,
    emsdkVersion,
    runId,
    runUrl,
    sourceTests,
    runners: {
      wasm32: 'ubuntu-24.04',
      'darwin-arm64': 'macos-26-intel',
      'darwin-x64': 'macos-26-intel',
      'win32-x64': 'windows-2022',
    },
    viewer: viewerMeta,
    targets,
    generated: {
      'pdf-functions.generated.ts': generatedSha,
    },
  };
  writeFileSync(path.join(outDir, 'manifest.json'), `${JSON.stringify(manifest, null, 2)}\n`);

  const assetNames = readdirSync(outDir)
    .filter((name) => name !== 'SHA256SUMS')
    .sort(compareLex);
  const sumsLines = assetNames.map((name) => {
    const sha = sha256Hex(readFileSync(path.join(outDir, name)));
    return `${sha}  ${name}`;
  });
  writeFileSync(path.join(outDir, 'SHA256SUMS'), `${sumsLines.join('\n')}\n`);

  const notes = [
    `## PDF Editor Runtime \`${commit.slice(0, 9)}\``,
    '',
    `- **Commit**: \`${commit}\` (\`${branch}\`)`,
    `- **Viewer build scripts**: \`${viewerMeta.repository}@${viewerMeta.commit}\``,
    `- **Viewer buildInputsHash**: \`${viewerMeta.buildInputsHash}\``,
    `- **Emscripten**: \`${emsdkVersion}\``,
    `- **Source tests**: \`${sourceTests ? 'passed' : 'skipped'}\``,
    runUrl ? `- **Workflow run**: ${runUrl}` : '',
    '',
    '### SHA256SUMS',
    '```text',
    ...sumsLines,
    '```',
  ]
    .filter(Boolean)
    .join('\n');
  mkdirSync(path.dirname(notesFile), { recursive: true });
  writeFileSync(notesFile, `${notes}\n`);
  console.log(`Assembled ${assetNames.length} release assets in ${outDir}`);
}

function runSelfTest() {
  const vector = finalizeBuildInputs({
    'build/CMakeLists.txt': sha256Hex(Buffer.from('cmake\n')),
    'build/compile.esm.sh': sha256Hex(Buffer.from('esm\n')),
    'scripts/build-target.sh': sha256Hex(Buffer.from('build\n')),
    'scripts/fetch-libpdfium.sh': sha256Hex(Buffer.from('fetch\n')),
    'scripts/verify-packages.sh': sha256Hex(Buffer.from('verify\n')),
  });
  const expected = 'be5a890b378d4de9603446f02279d45dc50d229a9572a5c00350ec6a865229fd';
  if (vector.hash !== expected) {
    throw new Error(`Golden buildInputsHash mismatch: expected ${expected}, got ${vector.hash}`);
  }
  console.log('assemble-release self-test passed');
}

const opts = parseOptions(process.argv.slice(2));
if (opts.has('self-test')) {
  runSelfTest();
} else if (opts.has('compute-viewer-inputs')) {
  runComputeViewerInputs(opts);
} else if (opts.has('assemble')) {
  runAssemble(opts);
} else {
  console.error('Usage: assemble-release.mjs <--self-test|--compute-viewer-inputs|--assemble> ...');
  process.exit(1);
}
