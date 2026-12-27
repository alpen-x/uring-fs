#!/usr/bin/env node
'use strict';

const fs = require('node:fs');
const path = require('node:path');
const { spawnSync } = require('node:child_process');
const uringFs = require('../index.js');

const rootDir = path.resolve(__dirname, '..');

async function main() {
  let errors = 0;

  function fail(msg) {
    console.error(`[lint] ERROR: ${msg}`);
    errors++;
  }

  // 1. Collect all JS/MJS files in root, lib/, scripts/, and test/
  const jsFiles = [
    path.join(rootDir, 'index.js'),
    path.join(rootDir, 'index.mjs'),
  ];

  for (const subDir of ['lib', 'scripts', 'test', 'bench']) {
    const fullDir = path.join(rootDir, subDir);
    if (await uringFs.exists(fullDir)) {
      for (const entry of fs.readdirSync(fullDir)) {
        if (entry.endsWith('.js') || entry.endsWith('.mjs')) {
          jsFiles.push(path.join(fullDir, entry));
        }
      }
    }
  }

  // Dogfood uring-fs parallel batched readFile across all JS/MJS sources
  const sources = await Promise.all(jsFiles.map((file) => uringFs.readFile(file, 'utf8')));

  for (let i = 0; i < jsFiles.length; i++) {
    const file = jsFiles[i];
    const rel = path.relative(rootDir, file);
    const src = sources[i];

    // A. Node syntax check (node --check)
    const checkRes = spawnSync(process.execPath, ['--check', file], { encoding: 'utf8' });
    if (checkRes.status !== 0) {
      fail(`Syntax error in ${rel}:\n${checkRes.stderr}`);
    }

    // B. 'use strict' directive check on CommonJS .js files
    if (file.endsWith('.js')) {
      const lines = src.split('\n').map((l) => l.trim()).filter((l) => l.length > 0 && !l.startsWith('#!') && !l.startsWith('//'));
      if (lines[0] !== "'use strict';" && lines[0] !== '"use strict";') {
        fail(`${rel} is missing top-level 'use strict'; directive`);
      }
    }

    // C. Disallowed constructs in production modules (index.js, index.mjs & lib/*.js)
    const normRel = rel.replace(/\\/g, '/');
    if (normRel === 'index.js' || normRel === 'index.mjs' || normRel.startsWith('lib/')) {
      if (/\beval\s*\(/.test(src) || /\beval\s*:\s*true\b/.test(src)) {
        fail(`${normRel} contains forbidden eval usage`);
      }
      if (/\bdebugger\b/.test(src)) {
        fail(`${normRel} contains forbidden debugger statement`);
      }
      if (/\bconsole\.(log|debug|dir)\s*\(/.test(src)) {
        fail(`${normRel} contains forbidden console.log/debug in production module`);
      }
    }

    // D. Check for Node 22/24 DEP0190 spawnSync(cmd, args, { shell: true }) pattern
    if (normRel.startsWith('scripts/') && /spawnSync\([^)]+,\s*\[[^\]]+\],\s*\{[^}]*\bshell\s*:\s*true\b/.test(src)) {
      fail(`${normRel} uses unconditional shell: true with spawnSync args array (DEP0190)`);
    }
  }

  // 2. Verify CJS (index.js), ESM (index.mjs), and TypeScript (index.d.ts) export parity
  const cjsExports = Object.keys(uringFs);
  const mjsPath = path.join(rootDir, 'index.mjs');
  const dtsPath = path.join(rootDir, 'index.d.ts');
  const [mjsSrc, dtsSrc] = await Promise.all([
    uringFs.readFile(mjsPath, 'utf8'),
    uringFs.readFile(dtsPath, 'utf8'),
  ]);

  const { pathToFileURL } = require('node:url');
  const esmMod = await import(pathToFileURL(mjsPath).href);
  const cjsSet = new Set(cjsExports);
  const esmExports = Object.keys(esmMod).filter((k) => k !== 'default');
  const esmSet = new Set(esmExports);
  for (const sym of cjsExports) {
    if (!esmSet.has(sym)) {
      fail(`Symbol "${sym}" exported in index.js is missing from index.mjs`);
    }
    if (!new RegExp(`\\b${sym}\\b`).test(dtsSrc)) {
      fail(`Symbol "${sym}" exported in index.js is missing from index.d.ts`);
    }
  }
  for (const sym of esmExports) {
    if (!cjsSet.has(sym)) {
      fail(`Extra symbol "${sym}" exported in index.mjs is missing from index.js`);
    }
  }

  // 3. Verify Release Version Consistency & GitHub Actions OIDC Publish Invariants
  const [pkgRaw, changelogSrc, publishYmlSrc] = await Promise.all([
    uringFs.readFile(path.join(rootDir, 'package.json'), 'utf8'),
    uringFs.readFile(path.join(rootDir, 'CHANGELOG.md'), 'utf8'),
    uringFs.readFile(path.join(rootDir, '.github', 'workflows', 'publish.yml'), 'utf8'),
  ]);
  const pkg = JSON.parse(pkgRaw);
  if (!changelogSrc.includes(`## [${pkg.version}]`)) {
    fail(`CHANGELOG.md is missing entry for current package.json version "## [${pkg.version}]"`);
  }
  const branchRes = spawnSync('git', ['rev-parse', '--abbrev-ref', 'HEAD'], { cwd: rootDir, encoding: 'utf8' });
  if (branchRes.status === 0) {
    const branchName = branchRes.stdout.trim();
    const releaseMatch = /^release\/v(\d+\.\d+\.\d+)$/.exec(branchName);
    if (releaseMatch && releaseMatch[1] !== pkg.version) {
      fail(`Branch "${branchName}" version (${releaseMatch[1]}) does not match package.json version (${pkg.version})`);
    }
  }
  if (!publishYmlSrc.includes('id-token: write')) {
    fail('.github/workflows/publish.yml is missing "id-token: write" OIDC permission');
  }
  if (!publishYmlSrc.includes('npm install -g npm@')) {
    fail('.github/workflows/publish.yml is missing global npm upgrade required for OIDC Trusted Publishing');
  }
  if (!publishYmlSrc.includes('npm publish --provenance --access public || npm stage publish --provenance --access public')) {
    fail('.github/workflows/publish.yml is missing "|| npm stage publish --provenance --access public" OIDC fallback');
  }
  const [hasDtsMts, hasSecurityMd] = await Promise.all([
    uringFs.exists(path.join(rootDir, 'index.d.mts')),
    uringFs.exists(path.join(rootDir, 'SECURITY.md')),
  ]);
  if (!hasDtsMts) fail('Missing index.d.mts for TypeScript nodenext ESM resolution');
  if (!hasSecurityMd) fail('Missing SECURITY.md');
  if (pkg.sideEffects !== false) fail('package.json must set "sideEffects": false');
  if (pkg.exports?.['.']?.import?.types !== './index.d.mts') {
    fail('package.json exports["."].import.types must be "./index.d.mts"');
  }
  if (pkg.exports?.['.']?.require?.types !== './index.d.ts') {
    fail('package.json exports["."].require.types must be "./index.d.ts"');
  }
  if (pkg.exports?.['./package.json'] !== './package.json') {
    fail('package.json exports["./package.json"] must be "./package.json"');
  }
  if (pkg.publishConfig?.provenance !== true) {
    fail('package.json publishConfig.provenance must be true');
  }
  if (!pkg.funding?.url) {
    fail('package.json is missing funding.url');
  }

  // 4. C++ Warning & Static Check (g++ -Werror)
  if (process.platform === 'linux') {
    const gppCheck = spawnSync('which', ['g++'], { encoding: 'utf8' });
    const [hasStdLiburing, hasLocalLiburing] = await Promise.all([
      uringFs.exists('/usr/include/liburing.h'),
      uringFs.exists('/usr/local/include/liburing.h'),
    ]);
    const hasLiburingHeader = hasStdLiburing || hasLocalLiburing;

    if (gppCheck.status === 0) {
      let napiInclude = '';
      try {
        napiInclude = require('node-addon-api').include.replace(/^"|"$/g, '');
      } catch {}

      const nodeHeaderCandidates = [
        path.resolve(process.execPath, '..', '..', 'include', 'node'),
        path.join(process.env.HOME || '', '.cache', 'node-gyp', process.versions.node, 'include', 'node'),
        '/usr/local/include/node',
        '/usr/include/node',
      ];
      let nodeInclude = undefined;
      for (const candidate of nodeHeaderCandidates) {
        if (await uringFs.exists(path.join(candidate, 'node_api.h'))) {
          nodeInclude = candidate;
          break;
        }
      }
      if (!nodeInclude && process.env.CI) {
        spawnSync('npx', ['--no-install', 'node-gyp', 'install'], { cwd: rootDir, encoding: 'utf8' });
        const cacheCandidate = path.join(process.env.HOME || '', '.cache', 'node-gyp', process.versions.node, 'include', 'node');
        if (await uringFs.exists(path.join(cacheCandidate, 'node_api.h'))) {
          nodeInclude = cacheCandidate;
        }
      }

      if (napiInclude && nodeInclude) {
        const cxxFlags = [
          '-std=c++17',
          '-O2',
          '-DNAPI_DISABLE_CPP_EXCEPTIONS',
          '-DNODE_API_SWALLOW_UNTHROWABLE_EXCEPTIONS',
          '-DNAPI_VERSION=8',
          '-Wall',
          '-Wextra',
          '-Wconversion',
          '-Wsign-conversion',
          '-Wshadow',
          '-Wformat=2',
          '-Wundef',
          '-Werror',
          `-I${napiInclude}`,
          `-I${nodeInclude}`,
          '-fsyntax-only',
        ];
        const cppTargets = hasLiburingHeader ? ['src/addon.cc', 'src/addon_stub.cc'] : ['src/addon_stub.cc'];
        for (const cppFile of cppTargets) {
          const res = spawnSync('g++', [...cxxFlags, path.join(rootDir, cppFile)], { encoding: 'utf8' });
          if (res.status !== 0) {
            fail(`C++ static check failed on ${cppFile}:\n${res.stderr}`);
          }
          if (cppFile === 'src/addon.cc') {
            const fiRes = spawnSync('g++', [...cxxFlags, '-DURING_FS_ENABLE_FAULT_INJECTION=1', path.join(rootDir, cppFile)], { encoding: 'utf8' });
            if (fiRes.status !== 0) {
              fail(`C++ fault-injection static check failed on ${cppFile}:\n${fiRes.stderr}`);
            }
          }
        }
      } else if (process.env.CI) {
        fail('C++ static check skipped in CI: missing node-addon-api or node headers.');
      }
    } else if (process.env.CI) {
      fail('C++ static check skipped in CI: g++ not found.');
    }
  }

  // 5. Production File Modularity Gate (<= 600 lines for all JS/C++ production files)
  const MAX_SOURCE_LINES = 600;
  const prodFiles = [
    path.join(rootDir, 'index.js'),
    path.join(rootDir, 'index.mjs'),
  ];
  for (const dirRel of ['lib', 'src', path.join('src', 'internal')]) {
    const fullDir = path.join(rootDir, dirRel);
    if (fs.existsSync(fullDir)) {
      for (const entry of fs.readdirSync(fullDir)) {
        if (entry.endsWith('.js') || entry.endsWith('.cc') || entry.endsWith('.hpp')) {
          prodFiles.push(path.join(fullDir, entry));
        }
      }
    }
  }
  let maxProdLines = 0;
  let maxProdRel = '';
  const prodSources = await Promise.all(prodFiles.map((f) => uringFs.readFile(f, 'utf8')));
  for (let i = 0; i < prodFiles.length; i++) {
    const lineCount = prodSources[i].split('\n').length - (prodSources[i].endsWith('\n') ? 1 : 0);
    const rel = path.relative(rootDir, prodFiles[i]);
    if (lineCount > maxProdLines) {
      maxProdLines = lineCount;
      maxProdRel = rel;
    }
    if (lineCount > MAX_SOURCE_LINES) {
      fail(`Modularity limit exceeded in ${rel}: ${lineCount} lines (max ${MAX_SOURCE_LINES}).`);
    }
  }

  if (errors > 0) {
    console.error(`[lint] Failed with ${errors} error(s).`);
    process.exit(1);
  }

  const ringStats = uringFs.getRingStats();
  console.log(
    `[lint] Passed (${jsFiles.length} JS/MJS files, ${cjsExports.length} CJS/ESM/TS exports, C++ -Werror static check, maxFile=${maxProdRel}:${maxProdLines}L<=${MAX_SOURCE_LINES}L, uring-fs dogfooding: backend=${uringFs.getActiveBackend()}, sqes=${ringStats.totalSqesPrepared}).`
  );
}

main().catch((err) => {
  console.error('[lint] Fatal error:', err);
  process.exit(1);
});
