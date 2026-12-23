'use strict';

const { describe, it, before, after } = require('node:test');
const assert = require('node:assert/strict');
const fs = require('node:fs/promises');
const path = require('node:path');
const os = require('node:os');
const { Worker } = require('node:worker_threads');
const uringFs = require('../index.js');
const { getNative } = require('../lib/backend');

describe('v1.6.0 Features & Stage 1/2 Regressions', () => {
  let tmpDir;
  let sampleFile;
  const sampleData = Buffer.alloc(70000);
  for (let i = 0; i < sampleData.length; i++) {
    sampleData[i] = (i * 31 + 7) & 0xff;
  }

  function resetConfigAndFaults() {
    uringFs.configure({
      forceFallback: false,
      fallback: 'fs',
      fixedBuffers: 'lazy',
      fixedBufferSlots: 64,
      fixedReadMaxBytes: 4096,
    });
    const native = getNative();
    if (native && typeof native.setFaultInjection === 'function') {
      native.setFaultInjection({});
    }
  }

  before(async () => {
    tmpDir = await fs.mkdtemp(path.join(os.tmpdir(), 'uring-fs-v160-'));
    sampleFile = path.join(tmpDir, 'sample.bin');
    await fs.writeFile(sampleFile, sampleData);
  });

  after(async () => {
    resetConfigAndFaults();
    await uringFs.closeFallbackWorkers();
    await fs.rm(tmpDir, { recursive: true, force: true });
  });

  describe('Telemetry & Stage 2 Configuration', () => {
    it('exposes Stage 2 telemetry in getRingStatus() and getRingStats()', () => {
      resetConfigAndFaults();
      const status = uringFs.getRingStatus();
      const stats = uringFs.getRingStats();
      assert.equal(typeof status.shardPoolAttachedWq, 'boolean');
      assert.equal(typeof status.ftruncateSupported, 'boolean');
      assert.equal(status.fixedBuffersMode, 'lazy');
      assert.equal(typeof status.fixedBuffersRegistered, 'boolean');
      assert.equal(typeof status.fixedBufferSlots, 'number');
      assert.equal(typeof status.fixedBuffersInUse, 'number');
      assert.equal(status.fixedReadMaxBytes, 4096);

      assert.equal(stats.shardPoolAttachedWq, status.shardPoolAttachedWq);
      assert.equal(stats.ftruncateSupported, status.ftruncateSupported);
      if (uringFs.isUringSupported() && getNative().isShardPoolAvailable()) {
        assert.equal(status.shardPoolAttachedWq, true);
      }
    });

    it('supports configure({ fixedBuffers, fixedBufferSlots, fixedReadMaxBytes }) transitions and strict validation', () => {
      try {
        let cfg = uringFs.configure({ fixedBuffers: true, fixedBufferSlots: 16, fixedReadMaxBytes: 0 });
        assert.equal(cfg.fixedBuffers, 'lazy');
        assert.equal(cfg.fixedReadMaxBytes, 0);
        if (uringFs.isUringSupported()) {
          uringFs.configure({ fixedBuffers: 'eager', fixedBufferSlots: 16 });
          const st = uringFs.getRingStatus();
          if (st.fixedBuffersRegistered) {
            assert.equal(st.fixedBufferSlots, 16);
          }
        }

        cfg = uringFs.configure({ fixedBuffers: false, fixedReadMaxBytes: 4096 });
        assert.equal(cfg.fixedBuffers, 'disabled');
        assert.equal(cfg.fixedReadMaxBytes, 4096);

        cfg = uringFs.configure({ fixedBuffers: 'lazy', fixedBufferSlots: 64 });
        assert.equal(cfg.fixedBuffers, 'lazy');

        // Invalid fixedBuffers
        assert.throws(() => uringFs.configure({ fixedBuffers: 16 }), {
          name: 'TypeError',
          code: 'ERR_INVALID_ARG_TYPE',
        });
        assert.throws(() => uringFs.configure({ fixedBuffers: 'invalid' }), {
          name: 'TypeError',
          code: 'ERR_INVALID_ARG_TYPE',
        });

        // Invalid fixedBufferSlots
        assert.throws(() => uringFs.configure({ fixedBufferSlots: '16' }), {
          name: 'TypeError',
          code: 'ERR_INVALID_ARG_TYPE',
        });
        for (const badSlots of [3, 65, 1.5]) {
          assert.throws(() => uringFs.configure({ fixedBufferSlots: badSlots }), {
            name: 'RangeError',
            code: 'ERR_OUT_OF_RANGE',
          });
        }

        // Invalid fixedReadMaxBytes
        assert.throws(() => uringFs.configure({ fixedReadMaxBytes: '4096' }), {
          name: 'TypeError',
          code: 'ERR_INVALID_ARG_TYPE',
        });
        for (const badMax of [-1, 65537, 1.5]) {
          assert.throws(() => uringFs.configure({ fixedReadMaxBytes: badMax }), {
            name: 'RangeError',
            code: 'ERR_OUT_OF_RANGE',
          });
        }
      } finally {
        resetConfigAndFaults();
      }
    });
  });

  describe('UringBufferLease, readView, and fh.readViewAt', () => {
    it('readView() performs zero-copy fixed-buffer read on io_uring and isolates memory after release()', async () => {
      resetConfigAndFaults();
      const lease = await uringFs.readView(sampleFile, { offset: 123, length: 4096 });
      try {
        assert.ok(lease instanceof uringFs.UringBufferLease);
        assert.equal(lease.bytesRead, 4096);
        assert.equal(lease.byteLength, 4096);
        assert.equal(lease.released, false);
        assert.ok(lease.view instanceof Uint8Array);
        assert.ok(Buffer.isBuffer(lease.buffer));
        assert.deepEqual(lease.buffer, sampleData.subarray(123, 123 + 4096));
        assert.deepEqual(Buffer.from(lease.view), sampleData.subarray(123, 123 + 4096));

        if (uringFs.isUringSupported()) {
          const stats = uringFs.getRingStats();
          if (stats.fixedBuffersRegistered) {
            assert.equal(lease.zeroCopy, true);
            assert.equal(stats.fixedBuffersInUse, 1);
          }
        }
      } finally {
        lease.release();
      }

      assert.equal(lease.released, true);
      assert.equal(lease.view.byteLength, 0);
      assert.equal(lease.buffer.byteLength, 0);
      lease.release(); // idempotent

      if (uringFs.isUringSupported()) {
        assert.equal(uringFs.getRingStats().fixedBuffersInUse, 0);
      }
    });

    it('UringFileHandle.readViewAt() works and supports Symbol.dispose', async () => {
      resetConfigAndFaults();
      const fh = await uringFs.open(sampleFile, 'r');
      try {
        const lease = await fh.readViewAt(1000, 2048);
        assert.equal(lease.bytesRead, 2048);
        assert.deepEqual(lease.buffer, sampleData.subarray(1000, 3048));
        if (uringFs.isUringSupported() && uringFs.getRingStats().fixedBuffersRegistered) {
          assert.equal(lease.zeroCopy, true);
        }
        lease[Symbol.dispose]();
        assert.equal(lease.released, true);
        assert.equal(lease.view.byteLength, 0);
        assert.equal(lease.buffer.byteLength, 0);
        if (uringFs.isUringSupported()) {
          assert.equal(uringFs.getRingStats().fixedBuffersInUse, 0);
        }
      } finally {
        await fh.close();
      }
    });

    it('handles EOF short reads, length=0, validation errors, and AbortSignal', async () => {
      const smallFile = path.join(tmpDir, 'small.txt');
      await uringFs.writeFile(smallFile, 'hello');

      const eofLease = await uringFs.readView(smallFile, { offset: 2, length: 100 });
      assert.equal(eofLease.bytesRead, 3);
      assert.equal(eofLease.buffer.toString('utf8'), 'llo');
      eofLease.release();

      const zeroLease = await uringFs.readView(smallFile, { offset: 0, length: 0 });
      assert.equal(zeroLease.bytesRead, 0);
      assert.equal(zeroLease.zeroCopy, false);
      zeroLease.release();

      await assert.rejects(() => uringFs.readView(`${smallFile}\0bad`), { code: 'ERR_INVALID_ARG_VALUE' });
      await assert.rejects(() => uringFs.readView(smallFile, 'bad-opts'), {
        name: 'TypeError',
        code: 'ERR_INVALID_ARG_TYPE',
      });
      await assert.rejects(() => uringFs.readView(smallFile, { length: '10' }), {
        name: 'TypeError',
        code: 'ERR_INVALID_ARG_TYPE',
      });
      await assert.rejects(() => uringFs.readView(smallFile, { length: 65537 }), { code: 'ERR_OUT_OF_RANGE' });
      await assert.rejects(() => uringFs.readView(smallFile, { length: -1 }), { code: 'ERR_OUT_OF_RANGE' });
      await assert.rejects(() => uringFs.readView(smallFile, { offset: -1 }), { code: 'ERR_OUT_OF_RANGE' });

      const ac = new AbortController();
      ac.abort();
      await assert.rejects(() => uringFs.readView(smallFile, { signal: ac.signal }), { name: 'AbortError' });
      await assert.rejects(() => uringFs.readView(smallFile, { length: 0, signal: ac.signal }), { name: 'AbortError' });

      const fh = await uringFs.open(smallFile, 'r');
      try {
        const fhZero = await fh.readViewAt(0, 0);
        assert.equal(fhZero.bytesRead, 0);
        fhZero.release();

        await assert.rejects(() => fh.readViewAt(0, 10, 'bad-opts'), {
          name: 'TypeError',
          code: 'ERR_INVALID_ARG_TYPE',
        });
        await assert.rejects(() => fh.readViewAt(0, 0, { signal: ac.signal }), { name: 'AbortError' });
        await assert.rejects(() => fh.readViewAt(0, 10, { signal: ac.signal }), { name: 'AbortError' });
      } finally {
        await fh.close();
      }
    });

    it('in-flight AbortSignal cancellation on readView() and fh.readViewAt() leaks zero fixed buffer slots', async () => {
      resetConfigAndFaults();
      const ac1 = new AbortController();
      const p1 = uringFs.readView(sampleFile, { offset: 0, length: 4096, signal: ac1.signal });
      ac1.abort();
      await assert.rejects(() => p1, { name: 'AbortError' });

      const fh = await uringFs.open(sampleFile, 'r');
      try {
        const ac2 = new AbortController();
        const p2 = fh.readViewAt(0, 4096, { signal: ac2.signal });
        ac2.abort();
        await assert.rejects(() => p2, { name: 'AbortError' });
      } finally {
        await fh.close();
      }

      // Allow any microtask/CQE drain to settle
      await new Promise((r) => setTimeout(r, 20));
      if (uringFs.isUringSupported()) {
        assert.equal(uringFs.getRingStats().fixedBuffersInUse, 0);
      }
    });

    it('pool saturation: holds 80 (> 64) concurrent leases without deadlock and recovers zero-copy', async () => {
      if (!uringFs.isUringSupported()) return;
      resetConfigAndFaults();
      uringFs.configure({ fixedBuffers: 'eager', fixedBufferSlots: 64, fixedReadMaxBytes: 4096 });
      const stats = uringFs.getRingStats();
      if (!stats.fixedBuffersRegistered) return; // e.g. RLIMIT_MEMLOCK=0

      const leases = await Promise.all(
        Array.from({ length: 80 }, (_, i) =>
          uringFs.readView(sampleFile, { offset: (i * 512) % 60000, length: 256 })
        )
      );

      let zeroCopyCount = 0;
      let fallbackCount = 0;
      for (let i = 0; i < leases.length; i++) {
        const l = leases[i];
        const expectedOffset = (i * 512) % 60000;
        assert.equal(l.bytesRead, 256);
        assert.deepEqual(l.buffer, sampleData.subarray(expectedOffset, expectedOffset + 256));
        if (l.zeroCopy) zeroCopyCount++;
        else fallbackCount++;
      }

      assert.equal(zeroCopyCount, 64);
      assert.equal(fallbackCount, 16);
      assert.equal(uringFs.getRingStats().fixedBuffersInUse, 64);

      for (const l of leases) l.release();
      assert.equal(uringFs.getRingStats().fixedBuffersInUse, 0);

      const nextLease = await uringFs.readView(sampleFile, { offset: 0, length: 256 });
      assert.equal(nextLease.zeroCopy, true);
      nextLease.release();
      assert.equal(uringFs.getRingStats().fixedBuffersInUse, 0);
    });

    it('pending_unregister: disabling fixedBuffers while a lease is held unregisters cleanly on last release()', async () => {
      if (!uringFs.isUringSupported()) return;
      resetConfigAndFaults();
      uringFs.configure({ fixedBuffers: 'eager', fixedBufferSlots: 8, fixedReadMaxBytes: 4096 });
      if (!uringFs.getRingStats().fixedBuffersRegistered) return;

      try {
        const lease = await uringFs.readView(sampleFile, { offset: 0, length: 1024 });
        assert.equal(lease.zeroCopy, true);
        assert.equal(uringFs.getRingStats().fixedBuffersInUse, 1);

        // Disable while lease is still held -> deferred pending_unregister
        uringFs.configure({ fixedBuffers: false });
        assert.equal(uringFs.getRingStats().fixedBuffersMode, 'disabled');
        assert.equal(uringFs.getRingStats().fixedBuffersInUse, 1);

        // Subsequent readView while disabled falls back cleanly
        const fbLease = await uringFs.readView(sampleFile, { offset: 0, length: 512 });
        assert.equal(fbLease.zeroCopy, false);
        assert.deepEqual(fbLease.buffer, sampleData.subarray(0, 512));
        fbLease.release();

        // Releasing the last held lease triggers clean unregister
        lease.release();
        assert.equal(uringFs.getRingStats().fixedBuffersInUse, 0);
        assert.equal(uringFs.getRingStats().fixedBuffersRegistered, false);

        // Opportunistic READ_FIXED for small readAt / fh.readAt when re-enabled
        uringFs.configure({ fixedBuffers: 'eager', fixedBufferSlots: 8, fixedReadMaxBytes: 4096 });
        const smallBuf = await uringFs.readAt(sampleFile, 64, 512);
        assert.deepEqual(smallBuf, sampleData.subarray(64, 576));
        assert.equal(uringFs.getRingStats().fixedBuffersInUse, 0);
      } finally {
        resetConfigAndFaults();
      }
    });

    it('readView() and fh.readViewAt() work across fs, worker, and CustomProvider fallbacks', async () => {
      for (const fb of ['fs', 'worker']) {
        const lease = await uringFs.readView(sampleFile, { offset: 10, length: 256, fallback: fb });
        assert.equal(lease.zeroCopy, false);
        assert.equal(lease.bytesRead, 256);
        assert.deepEqual(lease.buffer, sampleData.subarray(10, 266));
        lease.release();

        const fh = await uringFs.open(sampleFile, 'r', { fallback: fb });
        try {
          const fhLease = await fh.readViewAt(20, 128);
          assert.equal(fhLease.zeroCopy, false);
          assert.equal(fhLease.bytesRead, 128);
          assert.deepEqual(fhLease.buffer, sampleData.subarray(20, 148));
          fhLease.release();
        } finally {
          await fh.close();
        }
      }

      const customProvider = {
        promises: require('node:fs/promises'),
      };
      const cpLease = await uringFs.readView(sampleFile, { offset: 30, length: 64, fallback: customProvider });
      assert.equal(cpLease.zeroCopy, false);
      assert.equal(cpLease.bytesRead, 64);
      assert.deepEqual(cpLease.buffer, sampleData.subarray(30, 94));
      cpLease.release();
    });
  });

  describe('fh.truncate() & IORING_OP_FTRUNCATE', () => {
    it('fh.truncate() works across io_uring (with fault injection), fs, worker, and CustomProvider', async () => {
      const f = path.join(tmpDir, 'trunc.bin');
      await uringFs.writeFile(f, '0123456789abcdef');
      const fh = await uringFs.open(f, 'r+');
      try {
        await fh.truncate(5);
        assert.equal((await fh.stat()).size, 5);

        const native = getNative();
        if (uringFs.isUringSupported() && native && typeof native.setFaultInjection === 'function') {
          const fi = native.setFaultInjection({ forceFtruncateOpcode: true });
          assert.equal(fi.forceFtruncateOpcode, true);
          await fh.truncate(2);
          native.setFaultInjection({});
          assert.equal((await fh.stat()).size, 2);
        }
      } finally {
        await fh.close();
      }

      for (const fb of ['fs', 'worker', { promises: require('node:fs/promises') }]) {
        await uringFs.writeFile(f, 'abcdefghij');
        const h = await uringFs.open(f, 'r+', { fallback: fb });
        try {
          await h.truncate(4);
          assert.equal((await h.stat()).size, 4);
        } finally {
          await h.close();
        }
      }
    });
  });

  describe('worker_threads Isolation & Mid-Flight Teardown', () => {
    it('survives concurrent worker_threads readView and worker.terminate() mid-flight without crashing', async () => {
      const workerCode = `
        const { parentPort, workerData } = require('node:worker_threads');
        const uringFs = require(workerData.indexPath);
        (async () => {
          uringFs.configure({ fixedBuffers: 'eager', fixedBufferSlots: 8 });
          for (let i = 0; i < workerData.iters; i++) {
            const lease = await uringFs.readView(workerData.file, { offset: (i * 64) % 4096, length: 256 });
            lease.release();
          }
          parentPort.postMessage('done');
        })().catch((err) => {
          parentPort.postMessage({ error: err.message });
        });
      `;

      const indexPath = path.resolve(__dirname, '../index.js');

      // 1. Clean concurrent workers
      const cleanWorkers = Array.from({ length: 3 }, () =>
        new Promise((resolve, reject) => {
          const w = new Worker(workerCode, {
            eval: true,
            workerData: { indexPath, file: sampleFile, iters: 40 },
          });
          w.on('message', (msg) => (msg === 'done' ? resolve() : reject(new Error(msg.error || String(msg)))));
          w.on('error', reject);
        })
      );
      await Promise.all(cleanWorkers);

      // 2. Mid-flight worker.terminate() stress
      const stormWorker = new Worker(workerCode, {
        eval: true,
        workerData: { indexPath, file: sampleFile, iters: 50000 },
      });
      await new Promise((r) => setTimeout(r, 15));
      const exitCode = await stormWorker.terminate();
      assert.equal(typeof exitCode, 'number');
    });
  });

  describe('Stage 1 Regressions', () => {
    it('writeFileBeneath() returns Promise<void> (undefined) and enforces RESOLVE_NO_SYMLINKS / O_NOFOLLOW across fallbacks', async () => {
      const dir = path.join(tmpDir, 'beneath-reg');
      await fs.mkdir(dir, { recursive: true });
      await fs.writeFile(path.join(dir, 'real.txt'), 'init');
      await fs.symlink('real.txt', path.join(dir, 'link.txt'));

      const dirFh = await uringFs.open(dir, 'r');
      try {
        const ret = await uringFs.writeFileBeneath(dirFh, 'out.txt', 'hello-void');
        assert.equal(ret, undefined);
        assert.equal(await uringFs.readFile(path.join(dir, 'out.txt'), 'utf8'), 'hello-void');

        for (const fb of [undefined, 'fs', 'worker']) {
          const opts = fb ? { fallback: fb, resolve: uringFs.RESOLVE_NO_SYMLINKS | uringFs.RESOLVE_BENEATH }
            : { resolve: uringFs.RESOLVE_NO_SYMLINKS | uringFs.RESOLVE_BENEATH };
          await assert.rejects(
            () => uringFs.writeFileBeneath(dirFh, 'link.txt', 'nope', opts),
            { code: 'ELOOP' }
          );
          await assert.rejects(
            () => uringFs.readFileBeneath(dirFh, 'link.txt', opts),
            { code: 'ELOOP' }
          );
        }
      } finally {
        await dirFh.close();
      }
    });

    it('worker fallback preserves TypeError/RangeError prototypes and handles non-UTF-8 Buffer paths', async () => {
      await assert.rejects(
        () => uringFs.readFile(12345, { fallback: 'worker' }),
        (err) => err instanceof TypeError
      );

      // Non-UTF-8 raw Buffer path (valid Linux filename bytes containing 0xFF)
      const rawName = Buffer.concat([
        Buffer.from(tmpDir + path.sep),
        Buffer.from([0x6e, 0x6f, 0x6e, 0x75, 0x74, 0x66, 0xff, 0x2e, 0x62, 0x69, 0x6e]),
      ]);
      await uringFs.writeFile(rawName, 'raw-bytes', { fallback: 'worker' });
      const data = await uringFs.readFile(rawName, { fallback: 'worker' });
      assert.equal(data.toString('utf8'), 'raw-bytes');
    });

    it('high-churn AbortSignal FlatCancelMap stress (500+ tokens) completes with zero leaks', async () => {
      const f = path.join(tmpDir, 'churn.bin');
      await uringFs.writeFile(f, Buffer.alloc(1024, 0x41));

      const tasks = [];
      for (let i = 0; i < 600; i++) {
        const ac = new AbortController();
        const p = uringFs.readAt(f, 0, 128, { signal: ac.signal }).catch((err) => {
          if (err.name !== 'AbortError') throw err;
        });
        if (i % 3 === 0) ac.abort();
        tasks.push(p);
      }
      await Promise.all(tasks);
      if (uringFs.isUringSupported()) {
        assert.equal(uringFs.getRingStats().fixedBuffersInUse, 0);
      }
    });

    it('covers zero-byte readView, invalid options TypeError, zero-length AbortSignal, and P1/P2 fixed-buffer re-enable after readAt', async () => {
      const emptyFile = path.join(tmpDir, 'empty-view.bin');
      await fs.writeFile(emptyFile, Buffer.alloc(0));

      const emptyLease = await uringFs.readView(emptyFile, { offset: 0, length: 1024 });
      assert.equal(emptyLease.bytesRead, 0);
      assert.equal(emptyLease.zeroCopy, false);
      emptyLease.release();

      await assert.rejects(() => uringFs.readView(sampleFile, 'bad-opts'), { code: 'ERR_INVALID_ARG_TYPE' });
      await assert.rejects(() => uringFs.readView(sampleFile, { length: 0, signal: AbortSignal.abort() }), { name: 'AbortError' });

      const fh = await uringFs.open(emptyFile, 'r');
      try {
        await assert.rejects(() => fh.readViewAt(0, 10, 'bad-opts'), { code: 'ERR_INVALID_ARG_TYPE' });
        await assert.rejects(() => fh.readViewAt(0, 0, { signal: AbortSignal.abort() }), { name: 'AbortError' });
      } finally {
        await fh.close();
      }

      if (uringFs.isUringSupported()) {
        // P1/P2 regression: disable while small readAt uses fixed buffer, then re-enable
        uringFs.configure({ fixedBuffers: 'eager', fixedBufferSlots: 8, fixedReadMaxBytes: 4096 });
        const pRead = uringFs.readAt(sampleFile, 0, 128);
        uringFs.configure({ fixedBuffers: 'disabled' });
        uringFs.configure({ fixedBuffers: 'lazy' });
        const buf = await pRead;
        assert.equal(buf.length, 128);
        const l = await uringFs.readView(sampleFile, { offset: 0, length: 64 });
        assert.equal(l.zeroCopy, true);
        l.release();
      }
    });
  });

  describe('Round 10 C++ Regressions', () => {
    it('rejects CWE-158 null-byte paths directly at the C++ N-API boundary (R10-P1-2)', () => {
      const native = getNative();
      if (!native || !uringFs.isUringSupported()) return;

      assert.throws(() => native.readFile('foo\0bar'), TypeError);
      assert.throws(() => native.readAt('foo\0bar', 0, 4), TypeError);
      assert.throws(() => native.readView('foo\0bar', 0, 4), TypeError);
      assert.throws(() => native.writeFile('foo\0bar', 'x'), TypeError);
      assert.throws(() => native.copyFile('a\0b', 'c'), TypeError);
      assert.throws(() => native.openHandle('foo\0bar'), TypeError);
    });

    it('handles zero-length fh.readViewAt(0, 0) on open and closed handles, plus eager opportunistic readAt (R10-P1-1)', async () => {
      const fh = await uringFs.open(sampleFile, 'r');
      const zeroLease = await fh.readViewAt(0, 0);
      assert.equal(zeroLease.bytesRead, 0);
      assert.equal(zeroLease.zeroCopy, false);
      zeroLease.release();
      await fh.close();

      await assert.rejects(() => fh.readViewAt(0, 0), { code: 'EBADF' });

      if (uringFs.isUringSupported()) {
        uringFs.configure({ fixedBuffers: 'eager', fixedBufferSlots: 8, fixedReadMaxBytes: 4096 });
        const buf = await uringFs.readAt(sampleFile, 0, 256);
        assert.equal(buf.length, 256);
        assert.deepEqual(buf, sampleData.subarray(0, 256));
        assert.equal(uringFs.getRingStats().fixedBuffersInUse, 0);
      }
    });
  });

  describe('Round 11 Architecture & Granularity', () => {
    it('rm({ recursive: true }) cleanly removes deep multi-sibling directory trees (10x12)', async () => {
      const root = path.join(tmpDir, 'rm-multi-sibling');
      await fs.mkdir(root, { recursive: true });
      for (let p = 0; p < 10; p++) {
        const parent = path.join(root, `parent-${p}`);
        await fs.mkdir(parent);
        for (let s = 0; s < 12; s++) {
          const sub = path.join(parent, `sub-${s}`);
          await fs.mkdir(sub);
          await fs.writeFile(path.join(sub, 'leaf.txt'), `p${p}-s${s}`);
        }
      }
      await uringFs.rm(root, { recursive: true });
      await assert.rejects(() => fs.stat(root), { code: 'ENOENT' });
    });

    it('enforces <= 360 lines across every C++ file in src/ and src/internal/', async () => {
      const srcDir = path.resolve(__dirname, '../src');
      const internalDir = path.join(srcDir, 'internal');
      const files = [
        ...(await fs.readdir(srcDir)).filter((f) => f.endsWith('.cc')).map((f) => path.join(srcDir, f)),
        ...(await fs.readdir(internalDir)).filter((f) => f.endsWith('.hpp')).map((f) => path.join(internalDir, f)),
      ];
      assert.ok(files.length > 0);
      for (const file of files) {
        const content = await fs.readFile(file, 'utf8');
        const lineCount = content.split('\n').length - (content.endsWith('\n') ? 1 : 0);
        assert.ok(lineCount <= 360, `${path.relative(srcDir, file)} has ${lineCount} lines (expected <= 360)`);
      }
    });

    it('Stage 1 R4-JS-A modules: atomic configure, options, errors, batcher, provider isolation & detached view checks', async () => {
      const errors = require('../lib/errors');
      const options = require('../lib/options');
      const backend = require('../lib/backend');
      const { createMicrotaskBatcher } = require('../lib/microtask_batcher');

      // 1. Atomic configure() + fixedBufferSlots return field
      const prev = uringFs.configure({ workerPoolSize: 2, fixedBufferSlots: 16 });
      assert.equal(prev.fixedBufferSlots, 16);
      assert.throws(
        () => uringFs.configure({ workerPoolSize: 5, optimisticReadSize: 1234, fixedBufferSlots: 999 }),
        { name: 'RangeError', code: 'ERR_OUT_OF_RANGE' }
      );
      const afterFail = uringFs.configure({});
      assert.equal(afterFail.workerPoolSize, 2);
      assert.equal(afterFail.optimisticReadSize, prev.optimisticReadSize);
      assert.equal(afterFail.fixedBufferSlots, 16);
      resetConfigAndFaults();

      // 2. errors.js helpers
      const mErr = errors.createMethodNotImplementedError('customMethod');
      assert.ok(mErr instanceof TypeError);
      assert.equal(mErr.code, 'ERR_METHOD_NOT_IMPLEMENTED');

      const strBatchErr = errors.createBatchErrnoError('ENOENT', 'readlink', '/missing', -2);
      assert.equal(strBatchErr.code, 'ENOENT');
      assert.equal(strBatchErr.errno, -2);
      assert.equal(strBatchErr.syscall, 'readlink');
      assert.equal(strBatchErr.path, '/missing');

      const posBatchErr = errors.createBatchErrnoError(-2, 'realpath', null);
      assert.equal(posBatchErr.code, 'ENOENT');
      assert.equal(posBatchErr.syscall, 'realpath');

      async function testRejectCaller() {}
      const rejHandler = errors.createCallerRejectHandler(testRejectCaller);
      assert.throws(() => rejHandler(new Error('boom')), /boom/);
      assert.equal(typeof errors.createCallerRejectHandler(), 'function');

      // 3. options.js helpers
      assert.deepEqual(
        options.parseWriteOptions({ encoding: 'latin1', mode: 0o640, flags: 'a', flush: true }),
        {
          encoding: 'latin1',
          mode: 0o640,
          flag: 'a',
          flags: options.parseWriteFlags('a'),
          flush: true,
          signal: undefined,
          resolve: undefined,
          opts: { encoding: 'latin1', mode: 0o640, flags: 'a', flush: true },
        }
      );
      assert.equal(options.parseWriteOptions('utf8').encoding, 'utf8');

      const openParsed = options.parseOpenArgs({ flags: 'w+', mode: 0o600, resolve: 0x08 });
      assert.equal(openParsed.flags, 'w+');
      assert.equal(openParsed.mode, 0o600);
      assert.equal(openParsed.resolve, 0x08);
      assert.equal(options.parseOpenArgs('r', { mode: 0o444 }).mode, 0o444);

      assert.equal(options.parseOptimisticReadSize(undefined), undefined);
      assert.equal(options.parseOptimisticReadSize(null), undefined);
      assert.equal(options.parseOptimisticReadSize(0x7ffff000 + 100), 0x7ffff000);
      assert.throws(() => options.parseOptimisticReadSize(-1), { code: 'ERR_INVALID_ARG_VALUE' });

      // 4. backend.js invokeProviderMethod & isNativeFastPath & per-call fallback validation
      const customP = { readFile: async () => Buffer.alloc(0), stat: async () => ({ size: 1 }) };
      assert.deepEqual(await backend.invokeProviderMethod(customP, 'stat', null, 'x'), { size: 1 });
      assert.throws(() => backend.invokeProviderMethod(customP, 'unlink', fs.unlink, 'x'), {
        name: 'TypeError',
        code: 'ERR_METHOD_NOT_IMPLEMENTED',
      });
      assert.equal(await backend.invokeProviderMethod(fs, 'nonExistentMethod', async () => 'fallback-ok'), 'fallback-ok');
      assert.equal(backend.isNativeFastPath({ fallback: 'fs' }), false);
      assert.throws(() => backend.selectExecutionBackend({ fallback: 'bad-backend' }), { code: 'ERR_INVALID_ARG_TYPE' });

      // 5. createMicrotaskBatcher (native chunking, byte-budget, oversized item, and fallback)
      const nativeChunks = [];
      const fallbackItems = [];
      let allowNative = true;
      const batcher = createMicrotaskBatcher({
        maxItems: 2,
        maxBytes: 10,
        getByteLength: (it) => it.bytes,
        canUseNativeBatch: () => allowNative,
        dispatchNativeBatch: (chunk) => {
          nativeChunks.push(chunk.map((c) => c.id));
          for (const c of chunk) c.resolve(c.id);
        },
        dispatchSingleFallback: (it) => {
          fallbackItems.push(it.id);
          it.resolve(`fb:${it.id}`);
        },
      });
      batcher.flush(); // empty flush is a safe no-op
      const r1 = await Promise.all([
        batcher.enqueue((resolve, reject) => ({ id: 1, bytes: 6, resolve, reject })),
        batcher.enqueue((resolve, reject) => ({ id: 2, bytes: 6, resolve, reject })),
        batcher.enqueue((resolve, reject) => ({ id: 3, bytes: 15, resolve, reject })),
        batcher.enqueue({ id: 4, bytes: 3 }),
      ]);
      assert.deepEqual(r1, [1, 2, 3, 4]);
      assert.deepEqual(nativeChunks, [[1], [2], [3], [4]]);

      allowNative = false;
      const r2 = await batcher.enqueue({ id: 5, bytes: 2 });
      assert.equal(r2, 'fb:5');
      assert.deepEqual(fallbackItems, [5]);

      // 6. UringFileHandle detached ArrayBufferView checks across read/write/readv/writev
      if (typeof ArrayBuffer.prototype.transfer === 'function') {
        const fh = await uringFs.open(sampleFile, 'r');
        try {
          const ab = new ArrayBuffer(8);
          const dv = new DataView(ab);
          ab.transfer();
          await assert.rejects(() => fh.read(dv, 0, 8, 0), { code: 'EINVAL' });
          await assert.rejects(() => fh.write(dv, 0, 8, 0), { code: 'EINVAL' });
          await assert.rejects(() => fh.readv([dv], 0), { code: 'EINVAL' });
          await assert.rejects(() => fh.writev([dv], 0), { code: 'EINVAL' });
        } finally {
          await fh.close();
        }
      }
    });

    it('Stage 2 R4-JS-B: <=350L lib/*.js modularity gate and P2/parity regressions', async () => {
      // 1. Structural invariant: every lib/*.js file must be <= 350 lines
      const libDir = path.resolve(__dirname, '../lib');
      const libFiles = (await fs.readdir(libDir)).filter((f) => f.endsWith('.js')).map((f) => path.join(libDir, f));
      assert.ok(libFiles.length >= 24);
      for (const file of libFiles) {
        const content = await fs.readFile(file, 'utf8');
        const lineCount = content.split('\n').length - (content.endsWith('\n') ? 1 : 0);
        assert.ok(lineCount <= 350, `${path.relative(libDir, file)} has ${lineCount} lines (expected <= 350)`);
      }

      // 2. openBeneath { flags } + { fallback: 'worker' } preserves _backend === 'worker'
      const r4Dir = path.join(tmpDir, 'r4-js-b');
      await fs.mkdir(r4Dir, { recursive: true });
      const wfh = await uringFs.openBeneath(r4Dir, 'beneath-flags.txt', { flags: 'w+', mode: 0o640, fallback: 'worker' });
      try {
        assert.equal(wfh._backend, 'worker');
        await wfh.write('worker-beneath');
        assert.equal(await uringFs.readFile(path.join(r4Dir, 'beneath-flags.txt'), 'utf8'), 'worker-beneath');
      } finally {
        await wfh.close();
      }
      const wDirFh = await uringFs.open(r4Dir, 'r', { fallback: 'worker' });
      try {
        assert.equal(wDirFh._backend, 'worker');
        const childFh = await uringFs.openBeneath(wDirFh, 'beneath-flags.txt', { flags: 'r' });
        try {
          assert.equal(childFh._backend, 'worker');
        } finally {
          await childFh.close();
        }
      } finally {
        await wDirFh.close();
      }

      // 3. writeFile invalid flag error in fallback parity ('fs', 'worker', CustomProvider)
      const minProvider = {
        readFile: (p) => fs.readFile(p),
        writeFile: (p, d, o) => fs.writeFile(p, d, o),
        stat: (p) => fs.stat(p),
      };
      for (const fb of ['fs', 'worker', minProvider]) {
        await assert.rejects(
          () => uringFs.writeFile(path.join(r4Dir, 'bad-flag.txt'), 'x', { flag: 'INVALID_FLAG', fallback: fb }),
          { code: 'ERR_INVALID_OPT_VALUE' }
        );
      }

      // 4. writeFileBeneath & writev detached-view EINVAL rejection
      if (typeof ArrayBuffer.prototype.transfer === 'function') {
        const ab1 = new ArrayBuffer(8);
        const dv1 = new DataView(ab1);
        ab1.transfer();
        await assert.rejects(
          () => uringFs.writeFileBeneath(r4Dir, 'detached.bin', dv1),
          { code: 'EINVAL' }
        );
        const ab2 = new ArrayBuffer(8);
        const dv2 = new DataView(ab2);
        ab2.transfer();
        await assert.rejects(
          () => uringFs.writev(path.join(r4Dir, 'detached-wv.bin'), [dv2], 0),
          { code: 'EINVAL' }
        );
      }

      // 5. worker { bigint: true } stat/lstat precision + encoding: 'buffer' readlink/realpath/mkdtemp + readv
      const targetFile = path.join(r4Dir, 'stat-target.txt');
      const linkFile = path.join(r4Dir, 'stat-link');
      await fs.writeFile(targetFile, 'worker-bigint-check');
      await fs.utimes(targetFile, 1700000000.123456, 1700000001.654321);
      await fs.symlink(targetFile, linkFile);

      const nodeBigSt = await fs.stat(targetFile, { bigint: true });
      const workerBigSt = await uringFs.stat(targetFile, { bigint: true, fallback: 'worker' });
      assert.equal(typeof workerBigSt.ino, 'bigint');
      assert.equal(workerBigSt.ino, nodeBigSt.ino);
      assert.equal(workerBigSt.mtimeNs, nodeBigSt.mtimeNs);

      const nodeBigLst = await fs.lstat(linkFile, { bigint: true });
      const workerBigLst = await uringFs.lstat(linkFile, { bigint: true, fallback: 'worker' });
      assert.equal(workerBigLst.mtimeNs, nodeBigLst.mtimeNs);
      assert.equal(workerBigLst.isSymbolicLink(), true);

      const rlBuf = await uringFs.readlink(linkFile, { encoding: 'buffer', fallback: 'worker' });
      assert.ok(Buffer.isBuffer(rlBuf));
      assert.equal(rlBuf.toString('utf8'), targetFile);

      const rpBuf = await uringFs.realpath(linkFile, { encoding: 'buffer', fallback: 'worker' });
      assert.ok(Buffer.isBuffer(rpBuf));
      assert.equal(rpBuf.toString('utf8'), await fs.realpath(targetFile));

      const mkdBuf = await uringFs.mkdtemp(path.join(r4Dir, 'wbuf-'), { encoding: 'buffer', fallback: 'worker' });
      assert.ok(Buffer.isBuffer(mkdBuf));
      await fs.rm(mkdBuf.toString('utf8'), { recursive: true, force: true });

      const rvBuf1 = Buffer.alloc(6);
      const rvBuf2 = Buffer.alloc(32);
      const rvRes = await uringFs.readv(targetFile, [rvBuf1, rvBuf2], 0, { fallback: 'worker' });
      assert.equal(rvRes.bytesRead, 19);
      assert.equal(rvBuf1.toString('utf8'), 'worker');
      assert.equal(rvBuf2.subarray(0, 13).toString('utf8'), '-bigint-check');

      // 6. Strict selectExecutionBackend invalid fallback TypeError via public API
      await assert.rejects(
        () => uringFs.readFile(targetFile, { fallback: 'not-a-backend' }),
        { name: 'TypeError', code: 'ERR_INVALID_ARG_TYPE' }
      );

      // 7. CustomProvider ERR_METHOD_NOT_IMPLEMENTED across ops_meta, ops_posix, ops_dir, ops_beneath
      await assert.rejects(() => uringFs.rmdir(r4Dir, { fallback: minProvider }), { code: 'ERR_METHOD_NOT_IMPLEMENTED' });
      await assert.rejects(() => uringFs.unlink(targetFile, { fallback: minProvider }), { code: 'ERR_METHOD_NOT_IMPLEMENTED' });
      await assert.rejects(() => uringFs.rename(targetFile, `${targetFile}.x`, { fallback: minProvider }), { code: 'ERR_METHOD_NOT_IMPLEMENTED' });
      await assert.rejects(() => uringFs.truncate(targetFile, 0, { fallback: minProvider }), { code: 'ERR_METHOD_NOT_IMPLEMENTED' });
      await assert.rejects(() => uringFs.readlink(linkFile, { fallback: minProvider }), { code: 'ERR_METHOD_NOT_IMPLEMENTED' });
      await assert.rejects(() => uringFs.chmod(targetFile, 0o600, { fallback: minProvider }), { code: 'ERR_METHOD_NOT_IMPLEMENTED' });
      await assert.rejects(() => uringFs.rm(targetFile, { fallback: minProvider }), { code: 'ERR_METHOD_NOT_IMPLEMENTED' });
      await assert.rejects(() => uringFs.readdir(r4Dir, { fallback: minProvider }), { code: 'ERR_METHOD_NOT_IMPLEMENTED' });
      await assert.rejects(
        () => uringFs.readdir(r4Dir, { stat: true, fallback: { ...minProvider, readdir: (d, o) => fs.readdir(d, o) } }),
        { code: 'ERR_METHOD_NOT_IMPLEMENTED' }
      );
      await assert.rejects(() => uringFs.openBeneath(r4Dir, 'stat-target.txt', 'r', 0o666, { fallback: minProvider }), {
        code: 'ERR_METHOD_NOT_IMPLEMENTED',
      });
    });

    it('Round-14/J7 P0/P1 regressions: SAB backing, mid-flight transfer(), O_NOFOLLOW beneath, RESOLVE_IN_ROOT fh.path, worker exact buffers', async () => {
      const { isDetachedView } = require('../lib/validators');
      const r14Dir = await fs.mkdtemp(path.join(tmpDir, 'r14-'));

      // 1. SharedArrayBuffer lease backing + byteLength===0 after release + length:0 validation
      if (uringFs.isUringSupported()) {
        const lease = await uringFs.readView(sampleFile, { offset: 0, length: 64 });
        if (lease.zeroCopy) {
          assert.ok(lease.view.buffer instanceof SharedArrayBuffer);
          assert.equal('transfer' in lease.view.buffer, false);
        }
        lease.release();
        assert.equal(lease.byteLength, 0);
      }
      await assert.rejects(() => uringFs.readView(path.join(r14Dir, 'missing.bin'), { length: 0 }), { code: 'ENOENT' });
      await assert.rejects(() => uringFs.readView(r14Dir, { length: 0 }), { code: 'EISDIR' });
      uringFs.configure({ forceFallback: true });
      try {
        await assert.rejects(
          () => uringFs.readView(sampleFile, { length: 0, strict: true }),
          { code: 'ERR_URING_UNSUPPORTED' }
        );
      } finally {
        uringFs.configure({ forceFallback: false });
      }

      // 2. isDetachedView on SharedArrayBuffer slice at non-zero offset with length 0
      const sabSlice = new Uint8Array(new SharedArrayBuffer(16), 4, 0);
      assert.equal(isDetachedView(sabSlice), false);

      // 3. Mid-flight ArrayBuffer.prototype.transfer() safety on single-op I/O (native io_uring) + fh.writeAt validation
      const wfTarget = path.join(r14Dir, 'transfer-wf.bin');
      if (uringFs.isUringSupported()) {
        const abWf = new ArrayBuffer(16);
        new Uint8Array(abWf).fill(0x41);
        const wfPromise = uringFs.writeFile(wfTarget, new Uint8Array(abWf));
        abWf.transfer(0);
        await wfPromise;
        assert.deepEqual(await fs.readFile(wfTarget), Buffer.alloc(16, 0x41));

        const wvTarget = path.join(r14Dir, 'transfer-wv.bin');
        const abWv = new ArrayBuffer(12);
        new Uint8Array(abWv).fill(0x42);
        const wvPromise = uringFs.writev(wvTarget, [new Uint8Array(abWv)], 0);
        abWv.transfer(0);
        await wvPromise;
        assert.deepEqual(await fs.readFile(wvTarget), Buffer.alloc(12, 0x42));

        const abRv = new ArrayBuffer(12);
        const rvPromise = uringFs.readv(wvTarget, [new Uint8Array(abRv)], 0);
        abRv.transfer(0);
        await assert.rejects(() => rvPromise, { code: 'EINVAL' });
      } else {
        await fs.writeFile(wfTarget, Buffer.alloc(16, 0x41));
      }

      const fhRw = await uringFs.open(wfTarget, 'r+');
      try {
        if (uringFs.isUringSupported()) {
          const abFhW = new ArrayBuffer(8);
          new Uint8Array(abFhW).fill(0x43);
          const fhWPromise = fhRw.write(new Uint8Array(abFhW), 0, 8, 0);
          abFhW.transfer(0);
          await fhWPromise;
          assert.deepEqual((await fs.readFile(wfTarget)).subarray(0, 8), Buffer.alloc(8, 0x43));

          const abFhR = new ArrayBuffer(8);
          const fhRPromise = fhRw.read(new Uint8Array(abFhR), 0, 8, 0);
          abFhR.transfer(0);
          await assert.rejects(() => fhRPromise, { code: 'EINVAL' });
        }

        await assert.rejects(() => fhRw.writeAt(Buffer.from('x'), -1), {
          name: 'RangeError',
          code: 'ERR_OUT_OF_RANGE',
        });
      } finally {
        await fhRw.close();
      }

      // 4. writeFileBeneath O_NOFOLLOW across fs/worker & openBeneath RESOLVE_IN_ROOT fh.path clamping
      const subDir = path.join(r14Dir, 'sub');
      await fs.mkdir(subDir);
      const realTarget = path.join(r14Dir, 'real.txt');
      const symTarget = path.join(r14Dir, 'sym.txt');
      await fs.writeFile(realTarget, 'orig');
      await fs.symlink('real.txt', symTarget);
      const { O_WRONLY, O_NOFOLLOW } = require('node:fs').constants;
      for (const fb of ['fs', 'worker']) {
        await assert.rejects(
          () => uringFs.writeFileBeneath(r14Dir, 'sym.txt', 'overwrite', { flags: O_WRONLY | O_NOFOLLOW, fallback: fb }),
          { code: 'ELOOP' }
        );
      }
      assert.equal(await fs.readFile(realTarget, 'utf8'), 'orig');

      const clampedFh = await uringFs.openBeneath(r14Dir, '../sub', 'r', 0o666, { resolve: uringFs.RESOLVE_IN_ROOT });
      try {
        assert.equal(await fs.realpath(clampedFh.path), await fs.realpath(subDir));
      } finally {
        await clampedFh.close();
      }

      // 5. CustomProvider without lstat fails closed; statFiles propagates ERR_METHOD_NOT_IMPLEMENTED and validates empty []
      const noLstatProvider = {
        readFile: (p) => fs.readFile(p),
        writeFile: (p, d) => fs.writeFile(p, d),
        stat: (p) => fs.stat(p),
        unlink: (p) => fs.unlink(p),
        mkdir: (p, o) => fs.mkdir(p, o),
      };
      await assert.rejects(
        () => uringFs.readFileBeneath(r14Dir, 'sym.txt', { fallback: noLstatProvider }),
        { code: 'ERR_METHOD_NOT_IMPLEMENTED' }
      );
      const noStatProvider = {
        readFile: (p) => fs.readFile(p),
        writeFile: (p, d) => fs.writeFile(p, d),
        unlink: (p) => fs.unlink(p),
        mkdir: (p, o) => fs.mkdir(p, o),
      };
      await assert.rejects(
        () => uringFs.statFiles([realTarget], { throwOnError: false, fallback: noStatProvider }),
        { code: 'ERR_METHOD_NOT_IMPLEMENTED' }
      );
      await assert.rejects(
        () => uringFs.statFiles([], { beneath: r14Dir, resolve: 0x9999 }),
        { code: 'EINVAL' }
      );

      // 6. writeFiles atomic + flags: 'w' + replacing existing symlink on fallback
      await uringFs.writeFiles(
        [{ path: 'sym.txt', data: 'replaced-atomic' }],
        { beneath: r14Dir, atomic: true, flags: 'w', fallback: 'fs' }
      );
      assert.equal(await fs.readFile(path.join(r14Dir, 'sym.txt'), 'utf8'), 'replaced-atomic');
      assert.equal((await fs.lstat(symTarget)).isSymbolicLink(), false);

      // 7. Worker fallback exact-sized backing ArrayBuffer on readAt and Buffer elements on readv
      const wRead = await uringFs.readAt(wfTarget, 0, 5, { fallback: 'worker' });
      assert.equal(wRead.buffer.byteLength, 5);
      const wRv = await uringFs.readv(wfTarget, [Buffer.alloc(4), Buffer.alloc(64)], 0, { fallback: 'worker' });
      assert.equal(wRv.bytesRead, 16);
      assert.ok(Buffer.isBuffer(wRv.buffers[0]));
      assert.ok(Buffer.isBuffer(wRv.buffers[1]));
      assert.equal(wRv.buffers[1].buffer.byteLength, wRv.buffers[1].byteLength);
    });

    it('Round-2 DRY/KISS/Guards: private UringStats predicates, closed-handle EBADF order, CustomProvider readAt/appendFile, RESOLVE_IN_ROOT writeFiles order, rmdir retry validation', async () => {
      const r2Dir = await fs.mkdtemp(path.join(tmpDir, 'r2dry-'));
      const fPath = path.join(r2Dir, 'a.txt');
      await fs.writeFile(fPath, 'hello');

      // 1. UringStats private predicates (no enumerable _is* fields)
      const st = await uringFs.stat(fPath);
      const keys = Object.keys(st);
      assert.equal(keys.includes('_isFile'), false);
      assert.equal(keys.includes('_isDirectory'), false);
      assert.equal(keys.includes('_isSymbolicLink'), false);
      assert.equal(st.isFile(), true);
      assert.equal(st.isDirectory(), false);
      assert.equal(st.isSymbolicLink(), false);
      assert.equal(st.isFIFO(), false);
      assert.equal(st.isSocket(), false);

      // 2. Closed handle rejects with EBADF ahead of argument validation on truncate/chmod/chown/utimes
      const fh = await uringFs.open(fPath, 'r+');
      await fh.close();
      await assert.rejects(() => fh.truncate(-1), { code: 'EBADF' });
      await assert.rejects(() => fh.chmod(-1), { code: 'EBADF' });
      await assert.rejects(() => fh.chown(-1, 0), { code: 'EBADF' });
      await assert.rejects(() => fh.utimes('not-a-date', 0), { code: 'EBADF' });

      // 3. CustomProvider readAt & appendFile hooks are invoked when implemented
      const calls = [];
      const customHooksProvider = {
        readFile: (p) => fs.readFile(p),
        writeFile: (p, d) => fs.writeFile(p, d),
        stat: (p) => fs.stat(p),
        unlink: (p) => fs.unlink(p),
        mkdir: (p, o) => fs.mkdir(p, o),
        readAt: async (p, off, len) => {
          calls.push(['readAt', off, len]);
          return Buffer.from('HOOK');
        },
        appendFile: async (p, d) => {
          calls.push(['appendFile', String(d)]);
        },
      };
      assert.equal((await uringFs.readAt(fPath, 1, 4, { fallback: customHooksProvider })).toString(), 'HOOK');
      await uringFs.appendFile(fPath, 'more', { fallback: customHooksProvider });
      assert.deepEqual(calls, [['readAt', 1, 4], ['appendFile', 'more']]);

      // 4. writeFiles fallback serializes aliased RESOLVE_IN_ROOT paths ('../a.txt', '/a.txt', 'a.txt')
      await uringFs.writeFiles(
        [
          { path: '../a.txt', data: 'first' },
          { path: '/a.txt', data: 'second' },
          { path: 'a.txt', data: 'final' },
        ],
        { beneath: r2Dir, resolve: uringFs.RESOLVE_IN_ROOT, fallback: 'fs' }
      );
      assert.equal(await fs.readFile(fPath, 'utf8'), 'final');

      // 5. rmdir validates maxRetries / retryDelay
      await assert.rejects(() => uringFs.rmdir(r2Dir, { maxRetries: -1 }), {
        name: 'RangeError',
        code: 'ERR_OUT_OF_RANGE',
      });
    });
  });
});
