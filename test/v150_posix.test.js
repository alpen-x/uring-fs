'use strict';

const { test, describe, before, after } = require('node:test');
const assert = require('node:assert/strict');
const fsPromises = require('node:fs/promises');
const path = require('node:path');
const os = require('node:os');
const crypto = require('node:crypto');

const uringFs = require('../index.js');
const {
  truncate,
  readlink,
  realpath,
  chmod,
  chown,
  lchown,
  utimes,
  lutimes,
  mkdtemp,
  rm,
  open,
} = uringFs;

let tmpDir;

describe('uring-fs v1.5.0-C - Full POSIX Surface (Off-libuv & Batched rm)', () => {
  before(async () => {
    tmpDir = await fsPromises.mkdtemp(path.join(os.tmpdir(), 'uring-posix-'));
  });

  after(async () => {
    uringFs.configure({ forceFallback: false, fallback: 'fs' });
    await fsPromises.rm(tmpDir, { recursive: true, force: true });
  });

  test('1. truncate & fh.truncate (shrink, zero-fill extend, options-as-2nd-arg)', async () => {
    const f = path.join(tmpDir, 'trunc.bin');
    await uringFs.writeFile(f, 'abcdefghij');
    await truncate(f, 4);
    assert.equal((await uringFs.readFile(f)).toString(), 'abcd');

    await truncate(f, 8);
    assert.deepEqual(await uringFs.readFile(f), Buffer.from([97, 98, 99, 100, 0, 0, 0, 0]));

    await truncate(f, { fallback: 'fs' });
    assert.equal((await uringFs.stat(f)).size, 0);

    const fh = await open(f, 'w+');
    try {
      await fh.write('123456789');
      await fh.truncate(3);
      await fh.truncate();
      const st = await fh.stat();
      assert.equal(st.size, 0);
    } finally {
      await fh.close();
    }
  });

  test('2. readlink & realpath (utf8, buffer, hex, symlink chain, EINVAL/ENOENT)', async () => {
    const dir = path.join(tmpDir, 'links');
    await fsPromises.mkdir(dir, { recursive: true });
    const target = path.join(dir, 'target.txt');
    const link1 = path.join(dir, 'link1');
    const link2 = path.join(dir, 'link2');
    await uringFs.writeFile(target, 'ok');
    await uringFs.symlink('target.txt', link1);
    await uringFs.symlink('./link1', link2);

    assert.equal(await readlink(link1), 'target.txt');
    assert.deepEqual(await readlink(link1, 'buffer'), Buffer.from('target.txt'));
    assert.equal(await readlink(link1, { encoding: 'hex' }), Buffer.from('target.txt').toString('hex'));

    const rp = await realpath(link2);
    assert.equal(rp, await fsPromises.realpath(target));
    assert.deepEqual(await realpath(link2, { encoding: 'buffer' }), Buffer.from(rp));
    assert.equal(await realpath(link2, 'hex'), Buffer.from(rp).toString('hex'));

    await assert.rejects(() => readlink(target), { code: 'EINVAL' });
    await assert.rejects(() => readlink(path.join(dir, 'missing')), { code: 'ENOENT' });
    await assert.rejects(() => realpath(path.join(dir, 'missing')), { code: 'ENOENT' });
    await assert.rejects(() => readlink(link1, { encoding: 'bad-enc' }), { code: 'ERR_INVALID_ARG_VALUE' });
  });

  test('3. chmod, fh.chmod, chown, lchown, fh.chown', async () => {
    const f = path.join(tmpDir, 'perm.txt');
    const sym = path.join(tmpDir, 'perm-link');
    await uringFs.writeFile(f, 'perm');
    await uringFs.symlink(f, sym);

    await chmod(f, 0o600);
    assert.equal((await uringFs.stat(f)).mode & 0o777, 0o600);

    await chmod(f, '640');
    assert.equal((await uringFs.stat(f)).mode & 0o777, 0o640);

    const uid = process.getuid();
    const gid = process.getgid();
    await chown(f, uid, gid);
    await lchown(sym, uid, gid);

    const fh = await open(f, 'r+');
    try {
      await fh.chmod(0o644);
      assert.equal((await fh.stat()).mode & 0o777, 0o644);
      await fh.chown(uid, gid);
    } finally {
      await fh.close();
    }

    await assert.rejects(() => chown(f, 'bad', gid), { code: 'ERR_INVALID_ARG_TYPE' });
    await assert.rejects(() => chown(f, -1, gid), { code: 'ERR_OUT_OF_RANGE' });
  });

  test('4. utimes, lutimes, fh.utimes (Date, number, numeric string)', async () => {
    const f = path.join(tmpDir, 'time.txt');
    const sym = path.join(tmpDir, 'time-link');
    await uringFs.writeFile(f, 'time');
    await uringFs.symlink(f, sym);

    const t1 = new Date('2024-01-15T12:00:00.000Z');
    await utimes(f, t1, 1700000000);
    const st1 = await uringFs.stat(f);
    assert.equal(Math.trunc(st1.atimeMs / 1000), Math.trunc(t1.getTime() / 1000));
    assert.equal(Math.trunc(st1.mtimeMs / 1000), 1700000000);

    // lutimes updates symlink timestamps without altering target file mtime
    await lutimes(sym, '1600000000', 1600000100);
    const lsym = await uringFs.lstat(sym);
    const stTargetAfter = await uringFs.stat(f);
    assert.equal(Math.trunc(lsym.mtimeMs / 1000), 1600000100);
    assert.equal(Math.trunc(stTargetAfter.mtimeMs / 1000), 1700000000);

    const fh = await open(f, 'r+');
    try {
      await fh.utimes(1710000000, 1710000500);
      const fhSt = await fh.stat();
      assert.equal(Math.trunc(fhSt.mtimeMs / 1000), 1710000500);
    } finally {
      await fh.close();
    }

    await assert.rejects(() => utimes(f, new Date('invalid'), 1), { code: 'ERR_INVALID_ARG_TYPE' });
    await assert.rejects(() => utimes(f, Number.POSITIVE_INFINITY, 1), { code: 'ERR_INVALID_ARG_TYPE' });
    await assert.rejects(() => utimes(f, {}, 1), { code: 'ERR_INVALID_ARG_TYPE' });
  });

  test('5. mkdtemp (utf8, buffer, hex)', async () => {
    const d1 = await mkdtemp(path.join(tmpDir, 'mkd-'));
    assert.equal((await uringFs.stat(d1)).isDirectory(), true);

    const d2 = await mkdtemp(path.join(tmpDir, 'mkb-'), { encoding: 'buffer' });
    assert.ok(Buffer.isBuffer(d2));
    assert.equal((await uringFs.stat(d2)).isDirectory(), true);

    const d3Hex = await mkdtemp(path.join(tmpDir, 'mkh-'), 'hex');
    const d3 = Buffer.from(d3Hex, 'hex').toString('utf8');
    assert.equal((await uringFs.stat(d3)).isDirectory(), true);
  });

  test('6. rm (single file, EISDIR, force, deep tree with 150+ files & symlink safety)', async () => {
    const single = path.join(tmpDir, 'single-rm.txt');
    await uringFs.writeFile(single, 'bye');
    await rm(single);
    assert.equal(await uringFs.exists(single), false);

    // Missing without force -> ENOENT; with force -> resolves
    await assert.rejects(() => rm(single), { code: 'ENOENT' });
    await rm(single, { force: true });

    // Directory without recursive -> ERR_FS_EISDIR
    const dirOnly = path.join(tmpDir, 'dir-only');
    await uringFs.mkdir(dirOnly);
    await assert.rejects(() => rm(dirOnly), { code: 'ERR_FS_EISDIR' });
    await rm(dirOnly, { recursive: true });
    assert.equal(await uringFs.exists(dirOnly), false);

    // Deep tree + symlink to external dir (external dir must NOT be deleted!)
    const tree = path.join(tmpDir, 'rm-tree');
    const external = path.join(tmpDir, 'external-keep');
    await fsPromises.mkdir(path.join(tree, 'a', 'b', 'c'), { recursive: true });
    await fsPromises.mkdir(external, { recursive: true });
    await uringFs.writeFile(path.join(external, 'precious.txt'), 'keep-me');
    await uringFs.symlink(external, path.join(tree, 'a', 'ext-link'));

    const batch = [];
    for (let i = 0; i < 160; i++) {
      const sub = i % 2 === 0 ? path.join(tree, 'a', `f-${i}.txt`) : path.join(tree, 'a', 'b', 'c', `g-${i}.txt`);
      batch.push({ path: sub, data: 'x' });
    }
    await uringFs.writeFiles(batch);

    await rm(tree, { recursive: true, maxRetries: 2, retryDelay: 5 });
    assert.equal(await uringFs.exists(tree), false);
    assert.equal(await uringFs.readFile(path.join(external, 'precious.txt'), 'utf8'), 'keep-me');
  });

  test('7. Cross-backend parity (fs, worker, CustomProvider), AbortSignal & libuv starvation immunity', async () => {
    const preAc = new AbortController();
    preAc.abort();
    await assert.rejects(() => truncate(path.join(tmpDir, 'x'), 0, { signal: preAc.signal }), { name: 'AbortError' });
    await assert.rejects(() => chmod(path.join(tmpDir, 'x'), 0o600, { signal: preAc.signal }), { name: 'AbortError' });

    const target = path.join(tmpDir, 'cross.txt');
    const linkPath = path.join(tmpDir, 'cross-link');
    await uringFs.writeFile(target, '123456');
    await uringFs.symlink(target, linkPath);

    for (const fb of ['fs', 'worker']) {
      await chmod(target, 0o640, { fallback: fb });
      await utimes(target, 1700000000, 1700000000, { fallback: fb });
      await lutimes(linkPath, 1700000001, 1700000001, { fallback: fb });
      await chown(target, process.getuid(), process.getgid(), { fallback: fb });
      await lchown(linkPath, process.getuid(), process.getgid(), { fallback: fb });
      assert.equal(await readlink(linkPath, { fallback: fb }), target);
      assert.equal(await realpath(linkPath, { fallback: fb }), await fsPromises.realpath(target));
      const d = await mkdtemp(path.join(tmpDir, `fb-${fb}-`), { fallback: fb });
      await rm(d, { recursive: true, fallback: fb });
    }

    const custom = {
      readFile: fsPromises.readFile,
      writeFile: fsPromises.writeFile,
      stat: fsPromises.stat,
      unlink: fsPromises.unlink,
      mkdir: fsPromises.mkdir,
      truncate: fsPromises.truncate,
      readlink: fsPromises.readlink,
      realpath: fsPromises.realpath,
      chmod: fsPromises.chmod,
      chown: fsPromises.chown,
      lchown: fsPromises.lchown,
      utimes: fsPromises.utimes,
      lutimes: fsPromises.lutimes,
      mkdtemp: fsPromises.mkdtemp,
      rm: fsPromises.rm,
    };
    await truncate(target, 3, { fallback: custom });
    assert.equal((await uringFs.readFile(target, 'utf8')), '123');
    assert.equal(await readlink(linkPath, { fallback: custom }), target);

    // Retryable rm test with CustomProvider
    let rmTries = 0;
    const retryCustom = {
      ...custom,
      rm: async () => {
        rmTries++;
        if (rmTries < 2) {
          const e = new Error('busy');
          e.code = 'EBUSY';
          throw e;
        }
      },
    };
    await rm(target, { fallback: retryCustom, maxRetries: 2, retryDelay: 5 });
    assert.equal(rmTries, 2);

    // libuv starvation immunity
    const pbkdf2Jobs = Array.from({ length: 16 }, () => new Promise((resolve, reject) => {
      crypto.pbkdf2('pass', 'salt', 50000, 32, 'sha256', (err, key) => (err ? reject(err) : resolve(key)));
    }));
    const dTemp = await mkdtemp(path.join(tmpDir, 'starv-'));
    await chmod(dTemp, 0o700);
    await rm(dTemp, { recursive: true });
    await Promise.all(pbkdf2Jobs);
  });

  test('8. mkdir({ recursive: true }) C++ fast-path & writeFiles({ atomic: true })', async () => {
    const nested = path.join(tmpDir, 'mk-a', 'mk-b', 'mk-c');
    const createdRoot = await uringFs.mkdir(nested, { recursive: true });
    assert.equal(createdRoot, path.join(tmpDir, 'mk-a'));
    assert.equal(await uringFs.mkdir(nested, { recursive: true }), undefined);

    const regularFile = path.join(tmpDir, 'mk-file');
    await uringFs.writeFile(regularFile, 'x');
    await assert.rejects(() => uringFs.mkdir(regularFile, { recursive: true }), { code: 'EEXIST' });

    // Atomic intra-directory writeFiles across 4 shards (native & fs fallback)
    const atomicEntries = Array.from({ length: 40 }, (_, i) => ({
      path: path.join(nested, `at-${i}.txt`),
      data: `atomic-${i}`,
    }));
    await uringFs.writeFiles(atomicEntries, { atomic: true, flush: true });
    for (let i = 0; i < 40; i++) {
      assert.equal(await uringFs.readFile(atomicEntries[i].path, 'utf8'), `atomic-${i}`);
    }

    // Overwrite existing files atomically via fs fallback
    await uringFs.writeFiles(
      atomicEntries.slice(0, 5).map((e, i) => ({ path: e.path, data: `updated-${i}` })),
      { atomic: true, fallback: 'fs' }
    );
    assert.equal(await uringFs.readFile(atomicEntries[0].path, 'utf8'), 'updated-0');
  });

  test('9. Microtask auto-batching for concurrent readlink & realpath', async () => {
    const target = path.join(tmpDir, 'batch-target.txt');
    await uringFs.writeFile(target, 'ok');
    const links = [];
    for (let i = 0; i < 16; i++) {
      const lp = path.join(tmpDir, `batch-link-${i}`);
      await uringFs.symlink(target, lp);
      links.push(lp);
    }

    const rlResults = await Promise.all(links.map((lp) => readlink(lp)));
    assert.equal(rlResults.length, 16);
    for (const r of rlResults) assert.equal(r, target);

    const rpResults = await Promise.all([
      realpath(links[0], { encoding: 'buffer' }),
      realpath(links[1], { encoding: 'hex' }),
      realpath(links[2]),
    ]);
    assert.ok(Buffer.isBuffer(rpResults[0]));
    assert.equal(rpResults[0].toString('utf8'), await fsPromises.realpath(target));
    assert.equal(rpResults[1], Buffer.from(rpResults[2], 'utf8').toString('hex'));

    const mixedSettled = await Promise.allSettled([
      readlink(links[0]),
      readlink(target), // EINVAL
      readlink(path.join(tmpDir, 'does-not-exist-rl')), // ENOENT
      realpath(links[0]),
      realpath(path.join(tmpDir, 'does-not-exist-rp')), // ENOENT
    ]);
    assert.equal(mixedSettled[0].status, 'fulfilled');
    assert.equal(mixedSettled[1].status, 'rejected');
    assert.equal(mixedSettled[1].reason.code, 'EINVAL');
    assert.equal(mixedSettled[2].status, 'rejected');
    assert.equal(mixedSettled[2].reason.code, 'ENOENT');
    assert.equal(mixedSettled[3].status, 'fulfilled');
    assert.equal(mixedSettled[4].status, 'rejected');
    assert.equal(mixedSettled[4].reason.code, 'ENOENT');
  });

  test('10. Audit regressions: UringStats null sentinel, buffer readlink concurrency, and getter-detach writeFiles safety', async () => {
    const f1 = path.join(tmpDir, 'audit-reg-1.txt');
    const f2 = path.join(tmpDir, 'audit-reg-2.txt');
    const ab1 = new ArrayBuffer(8);
    new Uint8Array(ab1).set([65, 66, 67, 68, 69, 70, 71, 72]); // 'ABCDEFGH'
    const entries = [
      { path: f1, data: new Uint8Array(ab1) },
      Object.defineProperty({ path: f2 }, 'data', {
        enumerable: true,
        get() {
          if (typeof ab1.transfer === 'function') ab1.transfer();
          return Buffer.from('second');
        },
      }),
    ];
    if (typeof ab1.transfer === 'function') {
      await assert.rejects(() => uringFs.writeFiles(entries), { code: 'EINVAL' });
    }
    await uringFs.writeFiles([{ path: f1, data: 'ABCDEFGH' }]);

    const st = await uringFs.stat(f1);
    st.atime = null;
    assert.equal(st.atime, null);

    const linkA = path.join(tmpDir, 'audit-link-a');
    await uringFs.symlink(f1, linkA);
    const bufs = await Promise.all([
      readlink(linkA, { encoding: 'buffer' }),
      readlink(linkA, { encoding: 'buffer' }),
    ]);
    assert.ok(Buffer.isBuffer(bufs[0]) && Buffer.isBuffer(bufs[1]));
    assert.equal(bufs[0].toString('utf8'), f1);

    // Closed handle EBADF on empty readv/writev and double close safety
    const fhClosed = await uringFs.open(f1, 'r+');
    await fhClosed.close();
    await fhClosed.close();
    await assert.rejects(() => fhClosed.readv([]), { code: 'EBADF' });
    await assert.rejects(() => fhClosed.writev([]), { code: 'EBADF' });
  });

  test('11. Round-6 regressions (shard re-entrancy configure, read-only ancestor mkdirRecursive, native arg validation)', async () => {
    const f1 = path.join(tmpDir, 'audit-reg-1.txt');

    // P1-1: configure({ restrictions }) inside .then() of a shard-pool op must not see active_batches_ > 0
    const statusBefore = uringFs.getRingStatus();
    if (statusBefore.supported && statusBefore.restrictionsSupported) {
      const reinitResult = await uringFs.statFiles([f1]).then(() => {
        const disabled = uringFs.configure({ restrictions: false });
        const restored = uringFs.configure({ restrictions: true });
        return { disabled, restored };
      });
      assert.equal(reinitResult.disabled.restrictionsSupported, false);
      assert.equal(reinitResult.restored.restrictionsSupported, true);
    }

    // P1-2: mkdirRecursive with read-only (0o555) ancestor must succeed when target parent is writable
    const roAnc = path.join(tmpDir, 'ro-ancestor');
    const writableChild = path.join(roAnc, 'writable');
    await fsPromises.mkdir(writableChild, { recursive: true });
    await fsPromises.chmod(roAnc, 0o555);
    try {
      const leaf = path.join(writableChild, 'deep', 'leaf');
      const firstCreated = await uringFs.mkdir(leaf, { recursive: true });
      assert.equal(firstCreated, path.join(writableChild, 'deep'));
      assert.equal((await uringFs.stat(leaf)).isDirectory(), true);
      assert.equal(await uringFs.mkdir(roAnc, { recursive: true }), undefined);
    } finally {
      await fsPromises.chmod(roAnc, 0o755);
    }

    // P1-3 & P2-3 & P2-1: direct native validation & empty batch short-circuit
    const nativePath = path.join(__dirname, '..', 'build', 'Release', 'uring_fs.node');
    if (require('node:fs').existsSync(nativePath)) {
      const native = require(nativePath);
      if (typeof native.isSupported === 'function' && native.isSupported()) {
        for (const fn of ['truncate', 'readlink', 'realpath', 'mkdtemp', 'rm', 'mkdirRecursive']) {
          assert.throws(() => native[fn](), TypeError, `${fn}() with 0 args must throw TypeError`);
        }
        assert.throws(() => native.readFileBeneath(NaN, 'a.txt'), RangeError);
        if (typeof native.isShardPoolAvailable === 'function' && native.isShardPoolAvailable()) {
          assert.throws(() => native.readFilesBatch([], 0, NaN, 0), RangeError);
          const emptyRead = await native.readFilesBatch([]);
          assert.equal(emptyRead.meta.length, 0);
          assert.equal(emptyRead.slabs.length, 4);
        }
      }
    }
  });

  test('12. Round-7 JS hardening: worker_thread FileHandle ops, octal string mode, UringStats *Ns precision, and rm retry/abort', async () => {
    const { Worker } = require('node:worker_threads');

    // A. fh.truncate / fh.chmod / fh.utimes inside a worker_thread (isShardPoolAvailable() === false)
    const workerFile = path.join(tmpDir, 'worker-fh-ops.txt');
    await uringFs.writeFile(workerFile, 'hello-worker-fh');
    const workerScript = `
      const { parentPort, workerData } = require('node:worker_threads');
      const uringFs = require(workerData.entry);
      (async () => {
        const fh = await uringFs.open(workerData.file, 'r+');
        try {
          await fh.truncate(5);
          await fh.chmod('0640');
          await fh.utimes(1700000000, 1700000100);
          const st = await fh.stat();
          parentPort.postMessage({ ok: true, size: st.size, mode: st.mode & 0o777, mtimeMs: st.mtimeMs });
        } finally {
          await fh.close();
        }
      })().catch((err) => parentPort.postMessage({ ok: false, message: err.message, code: err.code }));
    `;
    const workerRes = await new Promise((resolve, reject) => {
      const w = new Worker(workerScript, {
        eval: true,
        workerData: { entry: path.join(__dirname, '..', 'index.js'), file: workerFile },
      });
      w.on('message', resolve);
      w.on('error', reject);
    });
    assert.equal(workerRes.ok, true, workerRes.message);
    assert.equal(workerRes.size, 5);
    assert.equal(workerRes.mode, 0o640);
    assert.equal(Math.trunc(workerRes.mtimeMs), 1700000100000);

    // B. Octal string mode '0600' on writeFile & mkdir
    const modeFile = path.join(tmpDir, 'octal-mode-file.txt');
    const modeDir = path.join(tmpDir, 'octal-mode-dir');
    await uringFs.writeFile(modeFile, 'secret', { mode: '0600' });
    await uringFs.mkdir(modeDir, { mode: '0700' });
    assert.equal((await uringFs.stat(modeFile)).mode & 0o777, 0o600 & ~process.umask());
    assert.equal((await uringFs.stat(modeDir)).mode & 0o777, 0o700 & ~process.umask());

    // C. UringStats bigint: true *Ns exact precision without float overflow
    const stats = new uringFs.UringStats({
      dev: 1, rdev: 0, size: 10, mode: 0o100644, uid: 1000, gid: 1000,
      ino: 1, nlink: 1, blksize: 4096, blocks: 8,
      atimeMs: 1770000000123.25, mtimeMs: 1770000000987.75,
      ctimeMs: 1770000000000.0, birthtimeMs: 1770000000000.0,
    }, true);
    assert.equal(stats.atimeNs, 1770000000123250000n);
    assert.equal(stats.mtimeNs, 1770000000987750000n);

    // D. rm non-quadratic retry count & abortable retryDelay with CustomProvider
    let rmCalls = 0;
    const retryProvider = {
      readFile: (p) => fsPromises.readFile(p),
      writeFile: (p, d, o) => fsPromises.writeFile(p, d, o),
      rm: async () => {
        rmCalls++;
        const err = new Error('EBUSY: busy');
        err.code = 'EBUSY';
        throw err;
      },
    };
    await assert.rejects(
      () => uringFs.rm(path.join(tmpDir, 'never-rm'), { fallback: retryProvider, maxRetries: 2, retryDelay: 5 }),
      { code: 'EBUSY' }
    );
    assert.equal(rmCalls, 3);

    const ac = new AbortController();
    setTimeout(() => ac.abort(), 20);
    const t0 = Date.now();
    await assert.rejects(
      () => uringFs.rm(path.join(tmpDir, 'never-rm-abort'), { fallback: retryProvider, maxRetries: 3, retryDelay: 5000, signal: ac.signal }),
      { code: 'ABORT_ERR' }
    );
    assert.ok(Date.now() - t0 < 1000, 'rm retryDelay should abort promptly without waiting 5000ms');
  });
});
