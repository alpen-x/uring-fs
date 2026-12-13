'use strict';

const { test, describe, before, after } = require('node:test');
const assert = require('node:assert/strict');
const fs = require('node:fs');
const fsPromises = require('node:fs/promises');
const path = require('node:path');
const os = require('node:os');
const crypto = require('node:crypto');
const { spawnSync } = require('node:child_process');

const uringFs = require('../index.js');
const {
  UringStats,
  UringDirent,
  statFiles,
  lstatFiles,
  readdir,
  openBeneath,
  writeFileBeneath,
  statBeneath,
  RESOLVE_BENEATH,
  RESOLVE_NO_XDEV,
} = uringFs;

let tmpDir;
let batchDir;
let treeDir;
let sandboxDir;
let outsideDir;

describe('uring-fs v1.5.0-B - 4-Shard Batched Metadata & Directory Engine', () => {
  before(async () => {
    tmpDir = await fsPromises.mkdtemp(path.join(os.tmpdir(), 'uring-dirstat-'));
    batchDir = path.join(tmpDir, 'batch');
    treeDir = path.join(tmpDir, 'tree');
    sandboxDir = path.join(tmpDir, 'sandbox');
    outsideDir = path.join(tmpDir, 'outside');

    await Promise.all([
      fsPromises.mkdir(batchDir, { recursive: true }),
      fsPromises.mkdir(path.join(treeDir, 'sub', 'deep'), { recursive: true }),
      fsPromises.mkdir(path.join(sandboxDir, 'nested'), { recursive: true }),
      fsPromises.mkdir(outsideDir, { recursive: true }),
    ]);

    // 320 files for 4-shard statFiles / lstatFiles
    const writes = [];
    for (let i = 0; i < 320; i++) {
      writes.push({
        path: path.join(batchDir, `f-${String(i).padStart(3, '0')}.bin`),
        data: `payload-${i}`,
      });
    }
    await uringFs.writeFiles(writes);
    await fsPromises.symlink(path.join(batchDir, 'f-000.bin'), path.join(batchDir, 'sym-to-000'));

    // Directory tree with symlink loop + FIFO (if mkfifo available)
    await fsPromises.writeFile(path.join(treeDir, 'root.txt'), 'hello-root');
    await fsPromises.writeFile(path.join(treeDir, 'sub', 'child.txt'), 'hello-child-123');
    await fsPromises.writeFile(path.join(treeDir, 'sub', 'deep', 'leaf.txt'), 'leaf');
    await fsPromises.symlink(treeDir, path.join(treeDir, 'loop-self'));
    await fsPromises.symlink(path.join(treeDir, 'root.txt'), path.join(treeDir, 'link-root.txt'));
    spawnSync('mkfifo', [path.join(treeDir, 'pipe-node')]);

    // Sandbox for statFiles/lstatFiles { beneath }
    await fsPromises.writeFile(path.join(sandboxDir, 'ok.txt'), 'inside-ok');
    await fsPromises.writeFile(path.join(sandboxDir, 'nested', 'in.txt'), 'inside-nested');
    await fsPromises.writeFile(path.join(outsideDir, 'secret.txt'), 'TOP_SECRET');
    await fsPromises.symlink('ok.txt', path.join(sandboxDir, 'sym-in.txt'));
    await fsPromises.symlink(path.join(outsideDir, 'secret.txt'), path.join(sandboxDir, 'sym-out.txt'));
  });

  after(async () => {
    uringFs.configure({ forceFallback: false, fallback: 'fs' });
    await fsPromises.rm(tmpDir, { recursive: true, force: true });
  });

  test('1. statFiles & lstatFiles across 320+ files + symlink distinction + empty/validation', async () => {
    assert.deepEqual(await statFiles([]), []);
    await assert.rejects(() => statFiles('not-an-array'), { code: 'ERR_INVALID_ARG_TYPE' });

    const preAc = new AbortController();
    preAc.abort();
    await assert.rejects(() => statFiles([path.join(batchDir, 'f-000.bin')], { signal: preAc.signal }), { name: 'AbortError' });

    const paths = [];
    for (let i = 0; i < 320; i++) {
      paths.push(path.join(batchDir, `f-${String(i).padStart(3, '0')}.bin`));
    }
    const symPath = path.join(batchDir, 'sym-to-000');
    paths.push(symPath);

    const stats = await statFiles(paths);
    assert.equal(stats.length, 321);
    for (let i = 0; i < 320; i++) {
      assert.ok(stats[i] instanceof UringStats);
      assert.equal(stats[i].isFile(), true);
      assert.equal(stats[i].size, Buffer.byteLength(`payload-${i}`));
    }
    // statFiles follows symlink
    assert.equal(stats[320].isFile(), true);
    assert.equal(stats[320].isSymbolicLink(), false);
    assert.equal(stats[320].size, Buffer.byteLength('payload-0'));

    const lstats = await lstatFiles(paths);
    assert.equal(lstats.length, 321);
    assert.equal(lstats[320].isSymbolicLink(), true);
    assert.equal(lstats[320].isFile(), false);
  });

  test('2. statFiles { throwOnError: false } vs { throwOnError: true }', async () => {
    const missing = path.join(batchDir, 'does-not-exist.bin');
    const mixed = [
      path.join(batchDir, 'f-001.bin'),
      missing,
      path.join(batchDir, 'f-002.bin'),
    ];

    const safe = await statFiles(mixed, { throwOnError: false });
    assert.ok(safe[0] instanceof UringStats);
    assert.equal(safe[1], null);
    assert.ok(safe[2] instanceof UringStats);

    await assert.rejects(async () => {
      await statFiles(mixed, { throwOnError: true });
    }, (err) => err && err.code === 'ENOENT' && !err.stack.includes('unpackStatBatch'));
  });

  test('3. BigInt stats parity on statFiles, lstatFiles, stat, lstat, and fh.stat', async () => {
    const target = path.join(batchDir, 'f-010.bin');
    const [batchBig, singleBig, lsingleBig] = await Promise.all([
      statFiles([target], { bigint: true }),
      uringFs.stat(target, { bigint: true }),
      uringFs.lstat(path.join(batchDir, 'sym-to-000'), { bigint: true }),
    ]);

    for (const st of [batchBig[0], singleBig]) {
      assert.equal(typeof st.size, 'bigint');
      assert.equal(typeof st.ino, 'bigint');
      assert.equal(typeof st.mtimeMs, 'bigint');
      assert.equal(typeof st.mtimeNs, 'bigint');
      assert.ok(st.mtime instanceof Date);
      assert.equal(st.isFile(), true);
      assert.equal(st.isBlockDevice(), false);
      assert.equal(st.isCharacterDevice(), false);
      assert.equal(st.isFIFO(), false);
      assert.equal(st.isSocket(), false);
    }
    assert.equal(lsingleBig.isSymbolicLink(), true);

    const fh = await uringFs.open(target, 'r');
    try {
      const fhBig = await fh.stat({ bigint: true });
      assert.equal(typeof fhBig.size, 'bigint');
      assert.equal(fhBig.size, singleBig.size);
    } finally {
      await fh.close();
    }
  });

  test('4. statFiles & lstatFiles with { beneath } confinement (path & UringFileHandle)', async () => {
    const ok = await statFiles(['ok.txt', 'nested/in.txt', 'sym-in.txt'], { beneath: sandboxDir });
    assert.equal(ok.length, 3);
    assert.equal(ok[0].isFile(), true);
    assert.equal(ok[2].isFile(), true);

    const lOk = await lstatFiles(['ok.txt', 'sym-in.txt'], { beneath: sandboxDir });
    assert.equal(lOk[1].isSymbolicLink(), true);

    const dirFh = await uringFs.open(sandboxDir, fs.constants.O_RDONLY | fs.constants.O_DIRECTORY);
    try {
      const viaFh = await statFiles(['ok.txt', 'nested/in.txt'], { beneath: dirFh });
      assert.equal(viaFh[0].size, Buffer.byteLength('inside-ok'));
      assert.equal(viaFh[1].size, Buffer.byteLength('inside-nested'));

      await assert.rejects(
        () => statFiles(['../outside/secret.txt'], { beneath: dirFh }),
        (err) => err && (err.code === 'EXDEV' || err.code === 'EPERM')
      );
      await assert.rejects(
        () => statFiles(['sym-out.txt'], { beneath: sandboxDir }),
        (err) => err && (err.code === 'EXDEV' || err.code === 'EPERM')
      );
    } finally {
      await dirFh.close();
    }
  });

  test('5. readdir strings, buffer encoding, hex encoding, UringDirent, recursive & symlink loop safety', async () => {
    const names = await readdir(treeDir);
    assert.ok(names.includes('root.txt'));
    assert.ok(names.includes('sub'));
    assert.ok(names.includes('loop-self'));

    const bufs = await readdir(treeDir, { encoding: 'buffer' });
    assert.ok(bufs.every((b) => Buffer.isBuffer(b)));
    assert.ok(bufs.some((b) => b.toString('utf8') === 'root.txt'));

    const hexNames = await readdir(treeDir, 'hex');
    assert.ok(hexNames.includes(Buffer.from('root.txt').toString('hex')));

    const recStrings = await readdir(treeDir, { recursive: true });
    assert.ok(recStrings.includes('root.txt'));
    assert.ok(recStrings.includes('sub'));
    assert.ok(recStrings.includes(path.join('sub', 'child.txt')));
    assert.ok(recStrings.includes(path.join('sub', 'deep', 'leaf.txt')));
    // loop-self symlink must NOT cause infinite recursion
    assert.equal(recStrings.filter((p) => p.includes('loop-self')).length, 1);

    const recBufs = await readdir(treeDir, { encoding: 'buffer', recursive: true });
    assert.ok(recBufs.every((b) => Buffer.isBuffer(b)));
    assert.ok(recBufs.some((b) => b.toString('utf8') === path.join('sub', 'child.txt')));

    const dirents = await readdir(treeDir, { withFileTypes: true, recursive: true });
    const byKey = new Map(dirents.map((d) => [path.join(d.parentPath, d.name), d]));
    const rootEnt = byKey.get(path.join(treeDir, 'root.txt'));
    assert.ok(rootEnt instanceof UringDirent);
    assert.equal(rootEnt.parentPath, rootEnt.path);
    assert.equal(rootEnt.isFile(), true);
    assert.equal(rootEnt.isDirectory(), false);
    assert.equal(rootEnt.isSymbolicLink(), false);

    const subEnt = byKey.get(path.join(treeDir, 'sub'));
    assert.equal(subEnt.isDirectory(), true);

    const loopEnt = byKey.get(path.join(treeDir, 'loop-self'));
    assert.equal(loopEnt.isSymbolicLink(), true);
    assert.equal(loopEnt.isDirectory(), false);

    const leafEnt = byKey.get(path.join(treeDir, 'sub', 'deep', 'leaf.txt'));
    assert.ok(leafEnt);
    assert.equal(leafEnt.isFile(), true);

    const pipeEnt = byKey.get(path.join(treeDir, 'pipe-node'));
    if (pipeEnt) {
      assert.equal(pipeEnt.isFIFO(), true);
      assert.equal(pipeEnt.isBlockDevice(), false);
      assert.equal(pipeEnt.isCharacterDevice(), false);
      assert.equal(pipeEnt.isSocket(), false);
    }
  });

  test('6. readdir({ stat: true }) & UringDirent unknown-type fallback + errors', async () => {
    const ents = await readdir(treeDir, { stat: true, recursive: true, bigint: true });
    const childEnt = ents.find((d) => d.name === 'child.txt');
    assert.ok(childEnt instanceof UringDirent);
    assert.ok(childEnt.stats instanceof UringStats);
    assert.equal(childEnt.stats.size, BigInt(Buffer.byteLength('hello-child-123')));
    assert.equal(childEnt.isFile(), true);

    const linkEnt = ents.find((d) => d.name === 'link-root.txt');
    assert.ok(linkEnt.stats instanceof UringStats);
    assert.equal(linkEnt.isSymbolicLink(), true);

    // UringDirent with DT_UNKNOWN falls back to attached stats predicates
    const unknownEnt = new UringDirent('x', treeDir, 0, linkEnt.stats);
    assert.equal(unknownEnt.isSymbolicLink(), true);
    assert.equal(unknownEnt.isFile(), false);
    assert.equal(unknownEnt.isDirectory(), false);
    assert.equal(unknownEnt.isFIFO(), false);
    assert.equal(unknownEnt.isCharacterDevice(), false);
    assert.equal(unknownEnt.isBlockDevice(), false);
    assert.equal(unknownEnt.isSocket(), false);

    await assert.rejects(() => readdir(path.join(treeDir, 'missing-dir')), { code: 'ENOENT' });
    await assert.rejects(() => readdir(path.join(treeDir, 'root.txt')), { code: 'ENOTDIR' });
    await assert.rejects(() => readdir(treeDir, { encoding: 'invalid-enc' }), { code: 'ERR_INVALID_ARG_VALUE' });

    const preAc = new AbortController();
    preAc.abort();
    await assert.rejects(() => readdir(treeDir, { signal: preAc.signal }), { name: 'AbortError' });
  });

  test('7. Cross-backend parity (fs, worker, CustomProvider) + libuv starvation immunity', async () => {
    // 7a. fs fallback
    const fsEnts = await readdir(treeDir, { fallback: 'fs', withFileTypes: true, stat: true, recursive: true });
    assert.ok(fsEnts.some((d) => d.name === 'leaf.txt' && d.stats instanceof UringStats && d.stats.size === 4));

    const fsStats = await statFiles(
      [path.join(batchDir, 'f-000.bin'), path.join(batchDir, 'nope.bin')],
      { fallback: 'fs', throwOnError: false }
    );
    assert.ok(fsStats[0] instanceof UringStats);
    assert.equal(fsStats[1], null);

    // 7b. worker fallback
    const workerEnts = await readdir(treeDir, { fallback: 'worker', withFileTypes: true, stat: true, recursive: true });
    assert.ok(workerEnts.some((d) => d.name === 'leaf.txt' && d.isFile() && d.stats instanceof UringStats));

    // 7c. CustomProvider fallback
    const customProvider = {
      readFile: fsPromises.readFile,
      writeFile: fsPromises.writeFile,
      stat: fsPromises.stat,
      lstat: fsPromises.lstat,
      unlink: fsPromises.unlink,
      mkdir: fsPromises.mkdir,
      readdir: fsPromises.readdir,
    };
    const customEnts = await readdir(treeDir, { fallback: customProvider, stat: true, recursive: true });
    assert.ok(customEnts.some((d) => d.name === 'child.txt' && d.stats.size === 15));

    // 7d. libuv starvation immunity: saturate libuv with pbkdf2 while running native readdir + statFiles
    const pbkdf2Jobs = Array.from({ length: 16 }, () => new Promise((resolve, reject) => {
      crypto.pbkdf2('pass', 'salt', 50000, 32, 'sha256', (err, key) => (err ? reject(err) : resolve(key)));
    }));
    const [dirRes, statRes] = await Promise.all([
      readdir(batchDir, { stat: true }),
      statFiles(Array.from({ length: 100 }, (_, i) => path.join(batchDir, `f-${String(i).padStart(3, '0')}.bin`))),
    ]);
    assert.ok(dirRes.length >= 321);
    assert.equal(statRes.length, 100);
    await Promise.all(pbkdf2Jobs);
  });

  test('8. Additional ops_beneath option combinations coverage', async () => {
    // 4-arg mode object on openBeneath
    const fh = await openBeneath(sandboxDir, 'mode-obj.txt', 'w', { mode: 0o600, resolve: RESOLVE_BENEATH | RESOLVE_NO_XDEV });
    try {
      await fh.write('abc');
    } finally {
      await fh.close();
    }

    // writeFileBeneath with string encoding + flush: true on fs fallback
    await writeFileBeneath(sandboxDir, 'hex-fs.txt', '6869', {
      encoding: 'hex',
      flush: true,
      fallback: 'fs',
    });
    assert.equal(await fsPromises.readFile(path.join(sandboxDir, 'hex-fs.txt'), 'utf8'), 'hi');

    // statBeneath with UringFileHandle on fs fallback
    const dirFh = await uringFs.open(sandboxDir, fs.constants.O_RDONLY | fs.constants.O_DIRECTORY);
    try {
      const st = await statBeneath(dirFh, 'hex-fs.txt', { fallback: 'fs' });
      assert.equal(st.size, 2);
    } finally {
      await dirFh.close();
    }
  });
});
