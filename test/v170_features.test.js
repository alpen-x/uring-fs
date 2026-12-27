'use strict';

const { describe, it, before, after } = require('node:test');
const assert = require('node:assert/strict');
const fs = require('node:fs');
const os = require('node:os');
const path = require('node:path');
const uringFs = require('../index.js');

describe('v1.7.0 WRITE_FIXED, O_DIRECT & FICLONE features', () => {
  let tmpDir;
  let prevCfg;

  before(() => {
    tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), 'uring-fs-v170-'));
    prevCfg = uringFs.configure();
  });

  after(async () => {
    uringFs.configure({
      fallback: prevCfg.fallback === 'custom' ? 'fs' : prevCfg.fallback,
      forceFallback: prevCfg.forceFallback,
      fixedBuffers: prevCfg.fixedBuffers,
      fixedBufferSlots: prevCfg.fixedBufferSlots,
      fixedReadMaxBytes: prevCfg.fixedReadMaxBytes,
      fixedWriteMaxBytes: prevCfg.fixedWriteMaxBytes,
    });
    await uringFs.closeFallbackWorkers();
    fs.rmSync(tmpDir, { recursive: true, force: true });
  });

  it('1. CJS/ESM export parity and fixedWriteMaxBytes configuration validation', async () => {
    const esm = await import('../index.mjs');
    for (const sym of [
      'UringWriteLease',
      'acquireWriteView',
      'writeView',
      'allocAlignedBuffer',
      'O_DIRECT',
      'COPYFILE_FICLONE',
      'COPYFILE_FICLONE_FORCE',
    ]) {
      assert.ok(sym in uringFs, `Missing CJS export: ${sym}`);
      assert.ok(sym in esm, `Missing ESM export: ${sym}`);
    }
    assert.equal(uringFs.constants.O_DIRECT, uringFs.O_DIRECT);
    assert.equal(uringFs.constants.COPYFILE_FICLONE, uringFs.COPYFILE_FICLONE);
    assert.equal(uringFs.constants.COPYFILE_FICLONE_FORCE, uringFs.COPYFILE_FICLONE_FORCE);

    assert.throws(() => uringFs.configure({ fixedWriteMaxBytes: 'bad' }), TypeError);
    assert.throws(() => uringFs.configure({ fixedWriteMaxBytes: -1 }), RangeError);
    assert.throws(() => uringFs.configure({ fixedWriteMaxBytes: 65537 }), RangeError);

    const cfg = uringFs.configure({ fixedBuffers: 'eager', fixedWriteMaxBytes: 8192 });
    assert.equal(cfg.fixedWriteMaxBytes, 8192);
    assert.equal(uringFs.getRingStatus().fixedWriteMaxBytes, 8192);
    assert.equal(uringFs.getRingStats().fixedWriteMaxBytes, 8192);
  });

  it('2. acquireWriteView & writeView round-trip, [Symbol.dispose], autoRelease & opportunistic WRITE_FIXED', async () => {
    uringFs.configure({ fixedBuffers: 'eager', fixedWriteMaxBytes: 4096 });
    const p1 = path.join(tmpDir, 'writeview1.bin');
    const lease = await uringFs.acquireWriteView(4096);
    try {
      assert.ok(lease instanceof uringFs.UringWriteLease);
      assert.equal(lease.byteLength, 4096);
      assert.equal(lease.released, false);
      assert.equal(lease.inFlight, false);
      assert.equal(lease.view.length, 4096);
      assert.equal(lease.buffer.length, 4096);
      lease.buffer.fill(0x4b);
      await uringFs.writeView(p1, lease, { flush: true });
      assert.equal(lease.inFlight, false);
      assert.equal(lease.released, false);
      assert.deepEqual(await uringFs.readFile(p1), Buffer.alloc(4096, 0x4b));
    } finally {
      lease[Symbol.dispose]();
    }
    assert.equal(lease.released, true);
    assert.equal(lease.byteLength, 0);
    assert.equal(lease.capacity, 0);

    // Zero-length & autoRelease
    const zeroLease = await uringFs.acquireWriteView(0);
    assert.equal(zeroLease.zeroCopy, false);
    const pZero = path.join(tmpDir, 'writeview-zero.bin');
    await uringFs.writeView(pZero, zeroLease, { autoRelease: true });
    assert.equal(zeroLease.released, true);
    assert.equal((await uringFs.readFile(pZero)).length, 0);

    // Opportunistic fixed write via writeFile & fh.writeAt (<= fixedWriteMaxBytes)
    const pOpp = path.join(tmpDir, 'opp-write.bin');
    await uringFs.writeFile(pOpp, Buffer.alloc(2048, 0x55));
    assert.deepEqual(await uringFs.readFile(pOpp), Buffer.alloc(2048, 0x55));
    assert.equal(uringFs.getRingStatus().fixedBuffersInUse, 0);
  });

  it('3. fh.writeViewAt, mid-flight release() DMA deferral & double-flight guards', async () => {
    uringFs.configure({ fixedBuffers: 'eager' });
    const p = path.join(tmpDir, 'fh-writeview.bin');
    const fh = await uringFs.open(p, 'w+');
    const lease = await uringFs.acquireWriteView(8192);
    try {
      lease.buffer.fill(0x7a);
      const pWrite = fh.writeViewAt(lease, 1024, { length: 4096 });
      assert.equal(lease.inFlight, true);
      await assert.rejects(() => fh.writeViewAt(lease, 0), { code: 'ERR_INVALID_STATE' });
      // Calling release() mid-flight must defer until DMA completes!
      lease.release();
      assert.equal(lease.released, false);
      const written = await pWrite;
      assert.equal(written, 4096);
      assert.equal(lease.released, true);
      const got = await fh.readAt(1024, 4096);
      assert.deepEqual(got, Buffer.alloc(4096, 0x7a));
    } finally {
      lease.release();
      await fh.close();
    }

    await assert.rejects(() => uringFs.writeView(p, lease), { code: 'ERR_INVALID_STATE' });
    await assert.rejects(() => uringFs.writeView(p, {}), TypeError);
    await assert.rejects(() => uringFs.acquireWriteView('bad'), TypeError);
    await assert.rejects(() => uringFs.acquireWriteView(65537), RangeError);

    const l2 = await uringFs.acquireWriteView(64);
    try {
      await assert.rejects(() => uringFs.writeView(p, l2, 'bad-opts'), TypeError);
      await assert.rejects(() => uringFs.writeView(p, l2, { length: 128 }), RangeError);
      await assert.rejects(() => uringFs.writeView(p, l2, { length: 'bad' }), TypeError);
    } finally {
      l2.release();
    }
    assert.equal(uringFs.getRingStatus().fixedBuffersInUse, 0);

    // Mid-flight AbortSignal cancellation defers slot release until raw kernel op settles
    assert.equal(uringFs.getRingStatus().fixedBuffersInUse, 0);
    const ac1 = new AbortController();
    const lAbort1 = await uringFs.acquireWriteView(4096);
    lAbort1.buffer.fill(0x5a);
    const pAbort1 = uringFs.writeView(path.join(tmpDir, 'abort-wv.bin'), lAbort1, { signal: ac1.signal, autoRelease: true });
    ac1.abort();
    lAbort1.release();
    await assert.rejects(() => pAbort1, { name: 'AbortError' });
    await new Promise((r) => setTimeout(r, 25));
    assert.equal(lAbort1.released, true);
    assert.equal(uringFs.getRingStatus().fixedBuffersInUse, 0);

    const ac2 = new AbortController();
    const fhAbort = await uringFs.open(path.join(tmpDir, 'abort-fh-wv.bin'), 'w+');
    const lAbort2 = await uringFs.acquireWriteView(4096);
    try {
      lAbort2.buffer.fill(0x5b);
      const pAbort2 = fhAbort.writeViewAt(lAbort2, 0, { signal: ac2.signal, autoRelease: true });
      ac2.abort();
      lAbort2.release();
      await assert.rejects(() => pAbort2, { name: 'AbortError' });
      await new Promise((r) => setTimeout(r, 25));
      assert.equal(lAbort2.released, true);
    } finally {
      lAbort2.release();
      await fhAbort.close();
    }
    assert.equal(uringFs.getRingStatus().fixedBuffersInUse, 0);
  });

  it('4. Fallback parity (worker, fs, CustomProvider) for acquireWriteView, writeView & fh.writeViewAt', async () => {
    const pFs = path.join(tmpDir, 'fb-fs.bin');
    const lFs = await uringFs.acquireWriteView(1024);
    lFs.buffer.fill(0x31);
    await uringFs.writeView(pFs, lFs, { fallback: 'fs', flush: true, autoRelease: true });
    assert.equal(lFs.released, true);
    assert.deepEqual(await uringFs.readFile(pFs), Buffer.alloc(1024, 0x31));

    const pWorker = path.join(tmpDir, 'fb-worker.bin');
    const lWorker = await uringFs.acquireWriteView(1024);
    lWorker.buffer.fill(0x32);
    await uringFs.writeView(pWorker, lWorker, { fallback: 'worker', autoRelease: true });
    assert.deepEqual(await uringFs.readFile(pWorker), Buffer.alloc(1024, 0x32));

    let customWrote = null;
    const customProvider = {
      async readFile() { return Buffer.alloc(0); },
      async writeFile(_p, data) { customWrote = Buffer.from(data); },
    };
    const lCustom = await uringFs.acquireWriteView(512);
    lCustom.buffer.fill(0x33);
    await uringFs.writeView(path.join(tmpDir, 'custom.bin'), lCustom, { fallback: customProvider, autoRelease: true });
    assert.deepEqual(customWrote, Buffer.alloc(512, 0x33));

    // Custom provider with handle + flush
    let synced = false;
    const handleProvider = {
      async readFile() { return Buffer.alloc(0); },
      async open() {
        return {
          async write(_b, _o, len) { return { bytesWritten: len }; },
          async datasync() { synced = true; },
          async close() {},
        };
      },
    };
    const lFlush = await uringFs.acquireWriteView(256);
    await uringFs.writeView(path.join(tmpDir, 'custom-fh.bin'), lFlush, { fallback: handleProvider, flush: true, autoRelease: true });
    assert.equal(synced, true);

    // Fallback handle writeViewAt
    const fhFb = await uringFs.open(pFs, 'r+', 0o666, { fallback: 'fs' });
    const lFh = await uringFs.acquireWriteView(512);
    try {
      lFh.buffer.fill(0x44);
      const n = await fhFb.writeViewAt(lFh, 0, { autoRelease: true });
      assert.equal(n, 512);
      assert.deepEqual(await fhFb.readAt(0, 512), Buffer.alloc(512, 0x44));
    } finally {
      await fhFb.close();
    }
    assert.equal(uringFs.getRingStatus().fixedBuffersInUse, 0);
  });

  it('5. allocAlignedBuffer, open({ direct }) & COPYFILE_FICLONE / COPYFILE_FICLONE_FORCE', async () => {
    assert.throws(() => uringFs.allocAlignedBuffer(-1), RangeError);
    assert.throws(() => uringFs.allocAlignedBuffer(4096, 'bad'), TypeError);
    assert.throws(() => uringFs.allocAlignedBuffer(4096, 3000), RangeError);
    assert.throws(() => uringFs.allocAlignedBuffer(4096, 256), RangeError);

    const zeroBuf = uringFs.allocAlignedBuffer(0, 4096);
    assert.equal(zeroBuf.length, 0);
    const aligned = uringFs.allocAlignedBuffer(4096, 4096);
    assert.equal(aligned.length, 4096);
    aligned.fill(0x6c);

    // Hardware-independent pointer alignment check (catches malloc alignment bugs even on 4-byte-DMA NVMe)
    const rawAddonPath = path.join(__dirname, '..', 'build', 'Release', 'uring_fs.node');
    const rawAddon = fs.existsSync(rawAddonPath) ? require(rawAddonPath) : null;
    if (rawAddon && typeof rawAddon.isBufferAligned === 'function') {
      assert.equal(rawAddon.isBufferAligned(aligned, 4096), true);
      const b8a = uringFs.allocAlignedBuffer(8192, 4096);
      const b8b = uringFs.allocAlignedBuffer(8192, 4096);
      const b64 = uringFs.allocAlignedBuffer(65536, 65536);
      const bBig = uringFs.allocAlignedBuffer(524288, 4096);
      assert.equal(rawAddon.isBufferAligned(b8a, 4096), true);
      assert.equal(rawAddon.isBufferAligned(b8b, 4096), true);
      assert.equal(rawAddon.isBufferAligned(b64, 65536), true);
      assert.equal(rawAddon.isBufferAligned(bBig, 4096), true);
      // Verify pure-JS WebAssembly.Memory fallback alignment under URING_FS_DISABLE_NATIVE=1
      const { execFileSync } = require('node:child_process');
      const fbOut = execFileSync(process.execPath, ['-e', `
        const assert = require('node:assert/strict');
        const ufs = require(${JSON.stringify(path.join(__dirname, '..'))});
        const addon = require(${JSON.stringify(rawAddonPath)});
        for (const [sz, al] of [[4096, 4096], [8192, 4096], [8192, 4096], [65536, 65536], [524288, 4096]]) {
          const b = ufs.allocAlignedBuffer(sz, al);
          assert.equal(b.length, sz);
          assert.equal(addon.isBufferAligned(b, al), true, 'Misaligned fallback buffer ' + sz + '/' + al);
        }
        console.log('OK');
      `], { env: { ...process.env, URING_FS_DISABLE_NATIVE: '1' }, encoding: 'utf8' });
      assert.equal(fbOut.trim(), 'OK');
    }

    // open({ direct }) validation + real 8192-byte aligned I/O (exercises non-fixed-buffer O_DIRECT staging!)
    await assert.rejects(() => uringFs.open(path.join(tmpDir, 'bad-direct'), 'r', 0o666, { direct: 'yes' }), TypeError);
    const directPath = path.join(tmpDir, 'direct.bin');
    let fhDirect = null;
    try {
      fhDirect = await uringFs.open(directPath, 'w+', 0o666, { direct: true });
    } catch (err) {
      assert.ok(['EINVAL', 'EOPNOTSUPP', 'ENOTSUP', 'ENOSYS'].includes(err.code), `Unexpected O_DIRECT open error: ${err.code}`);
    }
    if (fhDirect) {
      const aligned8k = uringFs.allocAlignedBuffer(8192, 4096);
      aligned8k.fill(0x6c);
      try {
        await fhDirect.write(aligned8k, 0, 8192, 0);
        const readAligned8k = uringFs.allocAlignedBuffer(8192, 4096);
        const res = await fhDirect.read(readAligned8k, 0, 8192, 0);
        assert.equal(res.bytesRead, 8192);
        assert.deepEqual(readAligned8k, aligned8k);
      } finally {
        await fhDirect.close();
      }
    }

    // COPYFILE_FICLONE falls back seamlessly to splice/copy on ext4/tmpfs
    const src = path.join(tmpDir, 'clone-src.bin');
    const dst = path.join(tmpDir, 'clone-dst.bin');
    await uringFs.writeFile(src, Buffer.alloc(16384, 0x2a));
    await uringFs.copyFile(src, dst, uringFs.COPYFILE_FICLONE);
    assert.deepEqual(await uringFs.readFile(dst), Buffer.alloc(16384, 0x2a));

    // COPYFILE_FICLONE_FORCE either succeeds (Btrfs/XFS) or rejects cleanly without leaving partial dest
    const dstForce = path.join(tmpDir, 'clone-force.bin');
    try {
      await uringFs.copyFile(src, dstForce, uringFs.COPYFILE_FICLONE_FORCE);
      assert.deepEqual(await uringFs.readFile(dstForce), Buffer.alloc(16384, 0x2a));
    } catch (err) {
      assert.ok(['EOPNOTSUPP', 'ENOTSUP', 'ENOSYS', 'EXDEV', 'EINVAL'].includes(err.code), `Unexpected FICLONE_FORCE error: ${err.code}`);
      assert.equal(fs.existsSync(dstForce), false);
    }

    // Custom provider without copyFile rejects COPYFILE_FICLONE_FORCE with ENOTSUP
    await assert.rejects(
      () => uringFs.copyFile(src, dstForce, {
        mode: uringFs.COPYFILE_FICLONE_FORCE,
        fallback: { async readFile() { return Buffer.alloc(1); }, async writeFile() {} },
      }),
      { code: 'ENOTSUP' }
    );
  });

  it('6. Enforces <= 360L C++ and <= 350L lib/*.js modularity caps', () => {
    const root = path.join(__dirname, '..');
    for (const dir of ['src', path.join('src', 'internal')]) {
      for (const name of fs.readdirSync(path.join(root, dir))) {
        if (!name.endsWith('.cc') && !name.endsWith('.hpp')) continue;
        const lines = fs.readFileSync(path.join(root, dir, name), 'utf8').split('\n').length;
        assert.ok(lines <= 360, `${dir}/${name} has ${lines} lines (> 360)`);
      }
    }
    for (const name of fs.readdirSync(path.join(root, 'lib'))) {
      if (!name.endsWith('.js')) continue;
      const lines = fs.readFileSync(path.join(root, 'lib', name), 'utf8').split('\n').length;
      assert.ok(lines <= 350, `lib/${name} has ${lines} lines (> 350)`);
    }
  });
});
