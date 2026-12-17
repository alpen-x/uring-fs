'use strict';

const { test, describe, before, after } = require('node:test');
const assert = require('node:assert/strict');
const fs = require('node:fs');
const fsPromises = require('node:fs/promises');
const path = require('node:path');
const os = require('node:os');
const { spawnSync } = require('node:child_process');

const uringFs = require('../index.js');

let tmpDir;
let bigFile;
let bigPayload;

describe('uring-fs v1.5.0-D - True Kernel Cancellation (IORING_OP_ASYNC_CANCEL)', () => {
  before(async () => {
    tmpDir = await fsPromises.mkdtemp(path.join(os.tmpdir(), 'uring-cancel-'));
    bigFile = path.join(tmpDir, 'big-2mb.bin');
    bigPayload = Buffer.alloc(2 * 1024 * 1024, 0x5a);
    await uringFs.writeFile(bigFile, bigPayload);
  });

  after(async () => {
    uringFs.configure({ forceFallback: false, fallback: 'fs' });
    await uringFs.closeFallbackWorkers();
    await fsPromises.rm(tmpDir, { recursive: true, force: true });
  });

  test('1. getRingStats exposes cancelRequests & post-completion abort is a safe no-op', async () => {
    const beforeStats = uringFs.getRingStats();
    assert.equal(typeof beforeStats.cancelRequests, 'number');

    const ac = new AbortController();
    const data = await uringFs.readFile(bigFile, { signal: ac.signal });
    assert.equal(data.length, bigPayload.length);
    // Aborting after completion must be a safe no-op
    ac.abort();

    const preAc = new AbortController();
    preAc.abort();
    await assert.rejects(() => uringFs.readFile(bigFile, { signal: preAc.signal }), { name: 'AbortError' });
  });

  test('2. Mid-flight readFile & copyFile cancellation stress (DMA safety, zero FD/slot leaks)', async () => {
    const statsBefore = uringFs.getRingStats();
    const controllers = [];
    const promises = [];

    for (let i = 0; i < 60; i++) {
      const ac = new AbortController();
      controllers.push(ac);
      if (i % 2 === 0) {
        promises.push(uringFs.readFile(bigFile, { signal: ac.signal, optimisticReadSize: 0 }));
      } else {
        promises.push(uringFs.copyFile(bigFile, path.join(tmpDir, `copy-${i}.bin`), { signal: ac.signal }));
      }
    }

    // Abort every in-flight operation immediately
    for (const ac of controllers) {
      ac.abort();
    }

    const settled = await Promise.allSettled(promises);
    for (const r of settled) {
      assert.equal(r.status, 'rejected');
      assert.equal(r.reason.name, 'AbortError');
    }

    // Allow any kernel CQEs for canceled SQEs to drain
    await new Promise((r) => setTimeout(r, 40));

    const statsAfter = uringFs.getRingStats();
    if (uringFs.getActiveBackend() === 'io_uring') {
      assert.ok(statsAfter.cancelRequests > statsBefore.cancelRequests);
    }
    assert.equal(statsAfter.activeRequests, 0);
    assert.equal(statsAfter.directFdsInUse, 0);

    // Subsequent I/O remains 100% uncorrupted
    const verifyBuf = await uringFs.readFile(bigFile);
    assert.ok(verifyBuf.equals(bigPayload));
  });

  test('3. Real blocking FIFO kernel cancellation via IORING_OP_ASYNC_CANCEL', {
    skip: !uringFs.isUringSupported() && 'io_uring not active in this environment',
  }, async () => {
    const fifoPath = path.join(tmpDir, 'blocking.fifo');
    const mk = spawnSync('mkfifo', [fifoPath]);
    if (mk.status !== 0) {
      return;
    }

    const statsBefore = uringFs.getRingStats();
    // O_RDWR avoids blocking on open() while read() blocks until data arrives
    const fh = await uringFs.open(fifoPath, fs.constants.O_RDWR);
    try {
      const ac = new AbortController();
      const readPromise = fh.readAt(0, 64, { signal: ac.signal });
      setTimeout(() => ac.abort(), 20);
      await assert.rejects(() => readPromise, { name: 'AbortError' });

      // Wait briefly for kernel CQE drain
      await new Promise((r) => setTimeout(r, 30));
      const statsAfter = uringFs.getRingStats();
      assert.ok(statsAfter.cancelRequests >= statsBefore.cancelRequests + 1);
      assert.equal(statsAfter.activeRequests, 0);
      assert.equal(statsAfter.inFlightSqes, 0);
    } finally {
      await fh.close();
    }
  });

  test('4. Fallback cancellation parity (fs, worker, CustomProvider)', async () => {
    for (const fb of ['fs', 'worker']) {
      const ac = new AbortController();
      const p = uringFs.readFile(bigFile, { fallback: fb, signal: ac.signal });
      ac.abort();
      await assert.rejects(() => p, { name: 'AbortError' });
    }

    const customAc = new AbortController();
    const slowProvider = {
      readFile: () => new Promise((resolve) => setTimeout(() => resolve(Buffer.from('late')), 200)),
      writeFile: fsPromises.writeFile,
      stat: fsPromises.stat,
      unlink: fsPromises.unlink,
      mkdir: fsPromises.mkdir,
    };
    const pCustom = uringFs.readFile(bigFile, { fallback: slowProvider, signal: customAc.signal });
    setTimeout(() => customAc.abort(), 10);
    await assert.rejects(() => pCustom, { name: 'AbortError' });
  });

  test('5. worker.terminate() with in-flight io_uring I/O drains the ring before freeing buffers (Round-5 P1-1)', async () => {
    const smallFile = path.join(tmpDir, 'small-4kb.bin');
    await uringFs.writeFile(smallFile, Buffer.alloc(4096, 0x33));
    const { Worker } = require('node:worker_threads');
    const indexPath = path.join(__dirname, '..', 'index.js');
    const src = `
      const { parentPort, workerData } = require('node:worker_threads');
      const uringFs = require(workerData.indexPath);
      for (let i = 0; i < 64; i++) {
        // Optimistic 4 KB reads trigger EnqueueAsyncCloseDirect (odd-bit tagged_slot CQEs).
        uringFs.readFile(workerData.smallFile).catch(() => {});
        uringFs.readFile(workerData.bigFile).catch(() => {});
        uringFs.writeFile(workerData.outBase + i, Buffer.alloc(256 * 1024, i)).catch(() => {});
      }
      parentPort.postMessage('started');
    `;
    for (let round = 0; round < 4; round++) {
      const w = new Worker(src, { eval: true, workerData: { indexPath, smallFile, bigFile, outBase: path.join(tmpDir, `term-${round}-`) } });
      await new Promise((resolve, reject) => {
        w.once('message', resolve);
        w.once('error', reject);
      });
      const code = await w.terminate();
      assert.equal(typeof code, 'number');
    }
    // Main-thread ring and heap stay healthy after repeated mid-flight worker teardown.
    const data = await uringFs.readFile(bigFile);
    assert.equal(Buffer.compare(data, bigPayload), 0);
  });
});
