'use strict';

const { test, describe, before, after } = require('node:test');
const assert = require('node:assert/strict');
const fs = require('node:fs');
const fsPromises = require('node:fs/promises');
const path = require('node:path');
const os = require('node:os');
const { pathToFileURL } = require('node:url');

const uringFs = require('../index.js');

const {
  RESOLVE_BENEATH,
  RESOLVE_IN_ROOT,
  RESOLVE_NO_SYMLINKS,
  RESOLVE_NO_MAGICLINKS,
  RESOLVE_NO_XDEV,
  RESOLVE_CACHED,
} = uringFs;

let tmpDir;
let sandboxDir;
let outsideDir;

describe('uring-fs v1.5.0 - IORING_OP_OPENAT2 & RESOLVE_BENEATH Kernel Confinement', () => {
  before(async () => {
    tmpDir = await fsPromises.mkdtemp(path.join(os.tmpdir(), 'uring-openat2-'));
    sandboxDir = path.join(tmpDir, 'sandbox');
    outsideDir = path.join(tmpDir, 'outside');
    await fsPromises.mkdir(path.join(sandboxDir, 'sub'), { recursive: true });
    await fsPromises.mkdir(outsideDir, { recursive: true });

    await fsPromises.writeFile(path.join(sandboxDir, 'a.txt'), 'inside-a');
    await fsPromises.writeFile(path.join(sandboxDir, 'sub', 'b.txt'), 'inside-b');
    await fsPromises.writeFile(path.join(outsideDir, 'secret.txt'), 'TOP_SECRET');

    // Symlinks for confinement tests
    await fsPromises.symlink('../a.txt', path.join(sandboxDir, 'sub', 'rel_in.txt'));
    await fsPromises.symlink(path.join(sandboxDir, 'a.txt'), path.join(sandboxDir, 'abs_in.txt'));
    await fsPromises.symlink('/a.txt', path.join(sandboxDir, 'chroot_abs.txt'));
    await fsPromises.symlink('../../outside/secret.txt', path.join(sandboxDir, 'sub', 'escape_rel.txt'));
    await fsPromises.symlink(path.join(outsideDir, 'secret.txt'), path.join(sandboxDir, 'escape_abs.txt'));
    await fsPromises.symlink('../../outside/dangling_pwn.txt', path.join(sandboxDir, 'sub', 'dangling_escape.txt'));
    await fsPromises.symlink('../outside', path.join(sandboxDir, 'escape_dir'));
  });

  after(async () => {
    await uringFs.closeFallbackWorkers();
    if (tmpDir) {
      await fsPromises.rm(tmpDir, { recursive: true, force: true });
    }
    const stats = uringFs.getRingStats();
    assert.equal(stats.activeRequests, 0, 'Expected 0 activeRequests after openat2 suite');
    assert.equal(stats.inFlightSqes, 0, 'Expected 0 inFlightSqes after openat2 suite');
    assert.equal(stats.directFdsInUse, 0, 'Expected 0 directFdsInUse after openat2 suite');
  });

  test('1. RESOLVE_* constants & ESM parity', async () => {
    assert.equal(RESOLVE_NO_XDEV, 0x01);
    assert.equal(RESOLVE_NO_MAGICLINKS, 0x02);
    assert.equal(RESOLVE_NO_SYMLINKS, 0x04);
    assert.equal(RESOLVE_BENEATH, 0x08);
    assert.equal(RESOLVE_IN_ROOT, 0x10);
    assert.equal(RESOLVE_CACHED, 0x20);
    assert.equal(uringFs.constants.RESOLVE_BENEATH, 0x08);

    const esm = await import('../index.mjs');
    assert.equal(esm.openBeneath, uringFs.openBeneath);
    assert.equal(esm.readFileBeneath, uringFs.readFileBeneath);
    assert.equal(esm.writeFileBeneath, uringFs.writeFileBeneath);
    assert.equal(esm.statBeneath, uringFs.statBeneath);
    assert.equal(esm.lstatBeneath, uringFs.lstatBeneath);
    assert.equal(esm.RESOLVE_BENEATH, RESOLVE_BENEATH);
  });

  test('2. Valid confined I/O with PathLike roots and borrowed directory UringFileHandle', async () => {
    const dirFh = await uringFs.open(sandboxDir, fs.constants.O_RDONLY | fs.constants.O_DIRECTORY);
    try {
      assert.equal(dirFh.path, path.resolve(sandboxDir));

      // String, Buffer, URL, and UringFileHandle roots
      assert.equal(await uringFs.readFileBeneath(sandboxDir, 'a.txt', 'utf8'), 'inside-a');
      assert.equal(await uringFs.readFileBeneath(Buffer.from(sandboxDir), 'sub/b.txt', 'utf8'), 'inside-b');
      assert.equal(await uringFs.readFileBeneath(pathToFileURL(sandboxDir), 'sub/rel_in.txt', 'utf8'), 'inside-a');
      assert.equal(await uringFs.readFileBeneath(dirFh, 'sub/b.txt', 'utf8'), 'inside-b');

      // Large (> 128 KB) write + read overflowing optimistic 64 KB buffer (tests AT_EMPTY_PATH RetryLinkedViaUnlinkedOpen)
      const largeBuf = Buffer.alloc(160 * 1024, 0x4b);
      await uringFs.writeFileBeneath(dirFh, 'sub/large.bin', largeBuf, { flush: true });
      const readLarge = await uringFs.readFileBeneath(dirFh, 'sub/large.bin');
      assert.equal(Buffer.compare(readLarge, largeBuf), 0);

      // optimisticReadSize: 0 path
      const readNoOpt = await uringFs.readFileBeneath(dirFh, 'sub/large.bin', { optimisticReadSize: 0 });
      assert.equal(Buffer.compare(readNoOpt, largeBuf), 0);

      // openBeneath 3-arg options overload & handle ops
      const fh = await uringFs.openBeneath(dirFh, 'sub/handle_created.txt', {
        flag: 'w+',
        mode: 0o640,
        resolve: RESOLVE_BENEATH | RESOLVE_NO_MAGICLINKS,
      });
      try {
        await fh.write('via-openBeneath');
        const st = await fh.stat();
        assert.equal(st.size, 15);
      } finally {
        await fh.close();
      }
      assert.equal(await uringFs.readFileBeneath(sandboxDir, 'sub/handle_created.txt', 'utf8'), 'via-openBeneath');

      // statBeneath & lstatBeneath
      const stLink = await uringFs.statBeneath(dirFh, 'sub/rel_in.txt');
      assert.equal(stLink.isFile(), true);
      assert.equal(stLink.isSymbolicLink(), false);
      const lstLink = await uringFs.lstatBeneath(dirFh, 'sub/rel_in.txt');
      assert.equal(lstLink.isSymbolicLink(), true);
    } finally {
      await dirFh.close();
    }
  });

  test('3. Adversarial escape matrix blocked with EXDEV across native, fs, worker, and custom provider', async () => {
    const customProvider = {
      open: fsPromises.open.bind(fsPromises),
      readFile: fsPromises.readFile.bind(fsPromises),
      writeFile: fsPromises.writeFile.bind(fsPromises),
      stat: fsPromises.stat.bind(fsPromises),
      lstat: fsPromises.lstat.bind(fsPromises),
      readlink: fsPromises.readlink.bind(fsPromises),
      realpath: fsPromises.realpath.bind(fsPromises),
    };

    const backends = [
      { label: 'default', opts: {} },
      { label: 'fs', opts: { fallback: 'fs' } },
      { label: 'worker', opts: { fallback: 'worker' } },
      { label: 'custom', opts: { fallback: customProvider } },
    ];

    const escapingPaths = [
      '../outside/secret.txt',
      'sub/../../outside/secret.txt',
      '/etc/passwd',
      path.join(sandboxDir, 'a.txt'),
      'sub/escape_rel.txt',
      'escape_abs.txt',
      'abs_in.txt',
      'escape_dir/secret.txt',
    ];

    for (const { label, opts } of backends) {
      for (const badPath of escapingPaths) {
        await assert.rejects(
          () => uringFs.readFileBeneath(sandboxDir, badPath, opts),
          (err) => err.code === 'EXDEV',
          `${label}: expected EXDEV on readFileBeneath(${badPath}), got`
        );
        await assert.rejects(
          () => uringFs.statBeneath(sandboxDir, badPath, opts),
          (err) => err.code === 'EXDEV',
          `${label}: expected EXDEV on statBeneath(${badPath})`
        );
        await assert.rejects(
          () => uringFs.openBeneath(sandboxDir, badPath, 'r', 0o666, opts),
          (err) => err.code === 'EXDEV',
          `${label}: expected EXDEV on openBeneath(${badPath})`
        );
      }

      // Dangling symlink escape on write must reject with EXDEV and never create outside file
      await assert.rejects(
        () => uringFs.writeFileBeneath(sandboxDir, 'sub/dangling_escape.txt', 'pwn', opts),
        (err) => err.code === 'EXDEV',
        `${label}: expected EXDEV on dangling symlink write`
      );
      assert.equal(fs.existsSync(path.join(outsideDir, 'dangling_pwn.txt')), false);

      // lstatBeneath must allow inspecting trailing escape symlink itself, but reject escaping dir symlink
      const escLstat = await uringFs.lstatBeneath(sandboxDir, 'escape_abs.txt', opts);
      assert.equal(escLstat.isSymbolicLink(), true);
      await assert.rejects(
        () => uringFs.lstatBeneath(sandboxDir, 'escape_dir/secret.txt', opts),
        (err) => err.code === 'EXDEV'
      );
    }
  });

  test('4. RESOLVE_IN_ROOT & RESOLVE_NO_SYMLINKS semantics', async () => {
    for (const opts of [{}, { fallback: 'fs' }, { fallback: 'worker' }]) {
      // RESOLVE_IN_ROOT clamps .. and leading / to sandboxDir
      assert.equal(
        await uringFs.readFileBeneath(sandboxDir, '../../a.txt', { ...opts, resolve: RESOLVE_IN_ROOT, encoding: 'utf8' }),
        'inside-a'
      );
      assert.equal(
        await uringFs.readFileBeneath(sandboxDir, '/sub/b.txt', { ...opts, resolve: RESOLVE_IN_ROOT, encoding: 'utf8' }),
        'inside-b'
      );
      assert.equal(
        await uringFs.readFileBeneath(sandboxDir, 'chroot_abs.txt', { ...opts, resolve: RESOLVE_IN_ROOT, encoding: 'utf8' }),
        'inside-a'
      );

      // RESOLVE_NO_SYMLINKS blocks even intra-sandbox symlinks with ELOOP
      await assert.rejects(
        () => uringFs.readFileBeneath(sandboxDir, 'sub/rel_in.txt', { ...opts, resolve: RESOLVE_BENEATH | RESOLVE_NO_SYMLINKS }),
        (err) => err.code === 'ELOOP'
      );
      await assert.rejects(
        () => uringFs.statBeneath(sandboxDir, 'sub/rel_in.txt', { ...opts, resolve: RESOLVE_BENEATH | RESOLVE_NO_SYMLINKS }),
        (err) => err.code === 'ELOOP'
      );
      const stTrailing = await uringFs.lstatBeneath(sandboxDir, 'sub/rel_in.txt', { ...opts, resolve: RESOLVE_BENEATH | RESOLVE_NO_SYMLINKS });
      assert.equal(stTrailing.isSymbolicLink(), true);
    }
  });

  test('5. 4-shard batched readFiles & writeFiles with { beneath, resolve }', async () => {
    const batchDir = path.join(sandboxDir, 'batch');
    await fsPromises.mkdir(batchDir, { recursive: true });
    const count = 40;
    const rels = Array.from({ length: count }, (_, i) => `item_${i}.txt`);
    const entries = rels.map((rp, i) => [rp, i === 0 ? 'B'.repeat(96 * 1024) : `val-${i}`]);

    const rootFh = await uringFs.open(batchDir, fs.constants.O_RDONLY | fs.constants.O_DIRECTORY);
    try {
      await uringFs.writeFiles(entries, { beneath: rootFh, flush: true });
      const got = await uringFs.readFiles(rels, { beneath: batchDir, encoding: 'utf8' });
      assert.equal(got.length, count);
      assert.equal(got[0].length, 96 * 1024);
      assert.equal(got[39], 'val-39');

      // Fallback batch path
      const gotFallback = await uringFs.readFiles(rels.slice(0, 4), { beneath: rootFh, fallback: 'fs', encoding: 'utf8' });
      assert.equal(gotFallback[1], 'val-1');

      // Escaping entry inside batch rejects with EXDEV
      await assert.rejects(
        () => uringFs.readFiles(['item_1.txt', '../../outside/secret.txt'], { beneath: rootFh }),
        (err) => err.code === 'EXDEV'
      );
      await assert.rejects(
        () => uringFs.writeFiles([['../pwn.txt', 'bad']], { beneath: batchDir }),
        (err) => err.code === 'EXDEV'
      );
    } finally {
      await rootFh.close();
    }
  });

  test('5b. resolve flags without BENEATH/IN_ROOT never run unconfined (Round-5 P1-2)', async () => {
    const backends = [{}, { fallback: 'fs' }, { fallback: 'worker' }];
    for (const opts of backends) {
      for (const resolve of [0, RESOLVE_NO_MAGICLINKS, RESOLVE_NO_XDEV]) {
        for (const badPath of ['../outside/secret.txt', path.join(outsideDir, 'secret.txt'), 'escape_abs.txt']) {
          await assert.rejects(
            () => uringFs.readFileBeneath(sandboxDir, badPath, { ...opts, resolve }),
            (err) => err.code === 'EXDEV',
            `resolve=${resolve} ${JSON.stringify(opts)}: expected EXDEV on ${badPath}`
          );
        }
      }
      assert.equal(await uringFs.readFileBeneath(sandboxDir, 'a.txt', { ...opts, resolve: 0, encoding: 'utf8' }), 'inside-a');
    }
    await assert.rejects(
      () => uringFs.readFiles(['../outside/secret.txt'], { beneath: sandboxDir, resolve: 0 }),
      (err) => err.code === 'EXDEV'
    );

    // Direct native call bypassing lib/validators.js: C++ must enforce confinement itself.
    const nativePath = path.join(__dirname, '..', 'build', 'Release', 'uring_fs.node');
    if (fs.existsSync(nativePath)) {
      const native = require(nativePath);
      if (typeof native.isSupported === 'function' && native.isSupported()) {
        await assert.rejects(
          () => native.readFileBeneath(sandboxDir, path.join(outsideDir, 'secret.txt'), 0),
          (err) => err.code === 'EXDEV'
        );
      }
    }
  });

  test('5c. writeFiles({ beneath, atomic: true }) enforces confinement across native & fallback (Round-6 P0-1)', async () => {
    const subLink = path.join(sandboxDir, 'sub_link');
    await fsPromises.symlink('sub', subLink);
    try {
      const backends = [{}, { fallback: 'fs' }, { fallback: 'worker' }];
      for (const opts of backends) {
        await uringFs.writeFiles([['sub/atomic_ok.txt', 'safe-atomic']], { ...opts, beneath: sandboxDir, atomic: true });
        assert.equal(await uringFs.readFileBeneath(sandboxDir, 'sub/atomic_ok.txt', 'utf8'), 'safe-atomic');

        for (const badPath of ['../pwn_atomic.txt', '/pwn_atomic.txt', 'escape_dir/pwn_atomic.txt']) {
          await assert.rejects(
            () => uringFs.writeFiles([[badPath, 'pwn']], { ...opts, beneath: sandboxDir, atomic: true }),
            (err) => err.code === 'EXDEV',
            `${JSON.stringify(opts)}: expected EXDEV on atomic write ${badPath}`
          );
        }
        assert.equal(fs.existsSync(path.join(tmpDir, 'pwn_atomic.txt')), false);
        assert.equal(fs.existsSync(path.join(outsideDir, 'pwn_atomic.txt')), false);

        await uringFs.writeFiles(
          [['../clamped_atomic.txt', 'in-root-1'], ['/clamped_root.txt', 'in-root-2']],
          { ...opts, beneath: sandboxDir, resolve: RESOLVE_IN_ROOT, atomic: true }
        );
        assert.equal(await uringFs.readFileBeneath(sandboxDir, 'clamped_atomic.txt', 'utf8'), 'in-root-1');
        assert.equal(await uringFs.readFileBeneath(sandboxDir, 'clamped_root.txt', 'utf8'), 'in-root-2');
        assert.equal(fs.existsSync(path.join(tmpDir, 'clamped_atomic.txt')), false);

        await assert.rejects(
          () => uringFs.writeFiles(
            [['sub_link/blocked.txt', 'x']],
            { ...opts, beneath: sandboxDir, resolve: RESOLVE_BENEATH | RESOLVE_NO_SYMLINKS, atomic: true }
          ),
          (err) => err.code === 'ELOOP'
        );
      }
    } finally {
      await fsPromises.rm(subLink, { force: true });
    }
  });

  test('5d. writeFiles({ beneath, atomic: true }) handles 300+ files without EMFILE and orders duplicate target paths (Round-7 P1-2/P1-3)', async () => {
    const entries300 = Array.from({ length: 300 }, (_, i) => [`sub/f_${i}.txt`, `val-${i}`]);
    await uringFs.writeFiles(entries300, { beneath: sandboxDir, atomic: true });
    assert.equal(await uringFs.readFileBeneath(sandboxDir, 'sub/f_0.txt', 'utf8'), 'val-0');
    assert.equal(await uringFs.readFileBeneath(sandboxDir, 'sub/f_150.txt', 'utf8'), 'val-150');
    assert.equal(await uringFs.readFileBeneath(sandboxDir, 'sub/f_299.txt', 'utf8'), 'val-299');

    await uringFs.writeFiles(
      [['sub/dup.txt', 'first'], ['sub/dup.txt', 'second']],
      { beneath: sandboxDir, atomic: true }
    );
    assert.equal(await uringFs.readFileBeneath(sandboxDir, 'sub/dup.txt', 'utf8'), 'second');
  });

  test('6. Lifecycle, validation, AbortSignal, and fault injection', async () => {
    const dirFh = await uringFs.open(sandboxDir, fs.constants.O_RDONLY | fs.constants.O_DIRECTORY);
    await dirFh.close();
    await assert.rejects(() => uringFs.readFileBeneath(dirFh, 'a.txt'), { code: 'EBADF' });
    await assert.rejects(() => uringFs.readFiles(['a.txt'], { beneath: dirFh }), { code: 'EBADF' });

    // Validation errors
    await assert.rejects(() => uringFs.readFileBeneath(sandboxDir, 'a.txt', { resolve: -1 }), { code: 'ERR_OUT_OF_RANGE' });
    await assert.rejects(() => uringFs.readFileBeneath(sandboxDir, 'a.txt', { resolve: 'bad' }), { code: 'ERR_INVALID_ARG_TYPE' });
    await assert.rejects(() => uringFs.readFileBeneath(sandboxDir, 'a.txt', { resolve: 0x4000 }), { code: 'EINVAL' });
    await assert.rejects(() => uringFs.readFileBeneath(sandboxDir, 'bad\0rel'), { code: 'ERR_INVALID_ARG_VALUE' });

    // Pre-aborted AbortSignal
    const ac = new AbortController();
    ac.abort();
    await assert.rejects(() => uringFs.readFileBeneath(sandboxDir, 'a.txt', { signal: ac.signal }), { code: 'ABORT_ERR' });

    // Fault injection (when compiled with URING_FS_ENABLE_FAULT_INJECTION=1)
    if (process.env.URING_FS_ENABLE_FAULT_INJECTION === '1') {
      const nativePath = path.join(__dirname, '..', 'build', 'Release', 'uring_fs.node');
      if (fs.existsSync(nativePath)) {
        const native = require(nativePath);
        if (typeof native.setFaultInjection === 'function') {
          try {
            native.setFaultInjection({ nextWriteShortBytes: 3 });
            await uringFs.writeFileBeneath(sandboxDir, 'sub/fi_write.txt', 'hello-openat2-fi');
            assert.equal(await uringFs.readFileBeneath(sandboxDir, 'sub/fi_write.txt', 'utf8'), 'hello-openat2-fi');

            native.setFaultInjection({ nextCqe1Errno: 125 }); // ECANCELED
            assert.equal(await uringFs.readFileBeneath(sandboxDir, 'a.txt', 'utf8'), 'inside-a');
          } finally {
            native.setFaultInjection({});
          }
        }
      }
    }
  });

  test('7. Round-7 JS hardening: atomic beneath empty/dot/trailing-slash, CustomProvider, fallback confinement, and dirFh AbortSignal', async () => {
    // A. writeFiles({ beneath, atomic: true }) rejects '', '.', 'sub/..' with ENOENT/EISDIR and creates zero .uring-tmp-* in parent tmpDir
    for (const opts of [{}, { fallback: 'fs' }]) {
      await assert.rejects(
        () => uringFs.writeFiles([['', 'x']], { ...opts, beneath: sandboxDir, atomic: true }),
        (err) => err.code === 'ENOENT' || err.code === 'EISDIR'
      );
      for (const dotPath of ['.', 'sub/..', 'sub/']) {
        await assert.rejects(
          () => uringFs.writeFiles([[dotPath, 'x']], { ...opts, beneath: sandboxDir, atomic: true }),
          (err) => err.code === 'EISDIR' || err.code === 'ENOENT' || err.code === 'EXDEV'
        );
      }
    }
    const parentEntries = fs.readdirSync(tmpDir);
    assert.equal(parentEntries.some((n) => n.startsWith('.uring-tmp-')), false);

    // B. CustomProvider with writeFiles({ beneath, atomic: true })
    let providerWrites = 0;
    let providerRenames = 0;
    const customProvider = {
      readFile: (p) => fsPromises.readFile(p),
      stat: (p) => fsPromises.stat(p),
      lstat: (p) => fsPromises.lstat(p),
      realpath: (p) => fsPromises.realpath(p),
      readlink: (p) => fsPromises.readlink(p),
      writeFile: async (p, data, o) => {
        providerWrites++;
        return fsPromises.writeFile(p, data, o);
      },
      rename: async (o, d) => {
        providerRenames++;
        return fsPromises.rename(o, d);
      },
      unlink: (p) => fsPromises.unlink(p),
    };
    await uringFs.writeFiles([['sub/provider_atomic.txt', 'via-provider']], {
      beneath: sandboxDir,
      atomic: true,
      fallback: customProvider,
    });
    assert.equal(providerWrites, 1);
    assert.equal(providerRenames, 1);
    assert.equal(await uringFs.readFileBeneath(sandboxDir, 'sub/provider_atomic.txt', 'utf8'), 'via-provider');

    // C. Fallback confinement edge cases
    await assert.rejects(
      () => uringFs.lstatBeneath(sandboxDir, 'escape_dir/', { fallback: 'fs' }),
      (err) => err.code === 'EXDEV'
    );
    await assert.rejects(
      () => uringFs.readFileBeneath(sandboxDir, 'a.txt/', { fallback: 'fs' }),
      (err) => err.code === 'ENOTDIR'
    );
    await assert.rejects(
      () => uringFs.readFileBeneath(sandboxDir, 'a.txt/../b.txt', { fallback: 'fs' }),
      (err) => err.code === 'ENOTDIR'
    );
    await assert.rejects(
      () => uringFs.readFileBeneath(sandboxDir, '', { fallback: 'fs' }),
      (err) => err.code === 'ENOENT'
    );
    await assert.rejects(
      () => uringFs.readFileBeneath(sandboxDir, 'a.txt', { resolve: uringFs.RESOLVE_BENEATH | uringFs.RESOLVE_IN_ROOT }),
      (err) => err.code === 'EINVAL'
    );

    // D. openBeneath / readFileBeneath with dirFh + AbortSignal
    const dirFh = await uringFs.open(sandboxDir, fs.constants.O_RDONLY | fs.constants.O_DIRECTORY);
    try {
      const preAc = new AbortController();
      preAc.abort();
      await assert.rejects(
        () => uringFs.openBeneath(dirFh, 'a.txt', 'r', 0o666, { signal: preAc.signal }),
        { code: 'ABORT_ERR' }
      );
      await assert.rejects(
        () => uringFs.readFileBeneath(dirFh, 'a.txt', { signal: preAc.signal }),
        { code: 'ABORT_ERR' }
      );

      const okFh = await uringFs.openBeneath(dirFh, 'a.txt', 'r', 0o666, { signal: new AbortController().signal });
      try {
        const buf = Buffer.alloc(8);
        const { bytesRead } = await okFh.read(buf, 0, 8, 0);
        assert.equal(buf.subarray(0, bytesRead).toString('utf8'), 'inside-a');
      } finally {
        await okFh.close();
      }
    } finally {
      await dirFh.close();
    }
  });

  test('12. R8+J2 polish regressions: resolve > 0x3f, trailing /. & symlink /, non-io_uring beneath handle, mid-flight abort + close', async () => {
    // 1. resolve > 0x3f (e.g. 0x100000010 wraps 32-bit bitwise ops if not checked with > 0x3f)
    await assert.rejects(
      () => uringFs.readFileBeneath(sandboxDir, 'a.txt', { resolve: 0x100000010 }),
      (err) => err.code === 'EINVAL'
    );

    // 2. Trailing /. on file -> ENOTDIR, on missing -> ENOENT (fallback)
    await assert.rejects(
      () => uringFs.readFileBeneath(sandboxDir, 'a.txt/.', { fallback: 'fs' }),
      (err) => err.code === 'ENOTDIR'
    );
    await assert.rejects(
      () => uringFs.readFileBeneath(sandboxDir, 'missing/.', { fallback: 'fs' }),
      (err) => err.code === 'ENOENT'
    );

    // 3. Final symlink target ending in '/' -> ENOTDIR (fallback)
    const linkToFileSlash = path.join(sandboxDir, 'link_to_file_slash');
    await fsPromises.symlink('a.txt/', linkToFileSlash);
    await assert.rejects(
      () => uringFs.readFileBeneath(sandboxDir, 'link_to_file_slash', { fallback: 'fs' }),
      (err) => err.code === 'ENOTDIR'
    );

    // 4. readFiles / writeFiles / statFiles with a fallback CustomProvider UringFileHandle
    const customProvider = {
      open: (p, f, m) => fsPromises.open(p, f, m),
      readFile: (p) => fsPromises.readFile(p),
      writeFile: (p, d, o) => fsPromises.writeFile(p, d, o),
      stat: (p) => fsPromises.stat(p),
      lstat: (p) => fsPromises.lstat(p),
      realpath: (p) => fsPromises.realpath(p),
      readlink: (p) => fsPromises.readlink(p),
      rename: (o, d) => fsPromises.rename(o, d),
      unlink: (p) => fsPromises.unlink(p),
    };
    const providerDirFh = await uringFs.open(
      sandboxDir,
      fs.constants.O_RDONLY | fs.constants.O_DIRECTORY,
      { fallback: customProvider }
    );
    try {
      await uringFs.writeFiles([['sub/provider_fh_batch.txt', 'hello-provider-fh']], {
        beneath: providerDirFh,
      });
      const [readBack] = await uringFs.readFiles(['sub/provider_fh_batch.txt'], {
        beneath: providerDirFh,
        encoding: 'utf8',
      });
      assert.equal(readBack, 'hello-provider-fh');
      const [st] = await uringFs.statFiles(['sub/provider_fh_batch.txt'], {
        beneath: providerDirFh,
      });
      assert.equal(st.isFile(), true);
      assert.equal(st.size, 17);
    } finally {
      await providerDirFh.close();
    }

    // 5. readFileBeneath(dirFh, ..., { signal }) aborted mid-flight + immediate dirFh.close()
    const dirFh = await uringFs.open(sandboxDir, fs.constants.O_RDONLY | fs.constants.O_DIRECTORY);
    const ac = new AbortController();
    const readP = uringFs.readFileBeneath(dirFh, 'sub/large.bin', { signal: ac.signal });
    ac.abort();
    const closeP = dirFh.close();
    await assert.rejects(() => readP, (err) => err.name === 'AbortError' || err.code === 'ABORT_ERR');
    await closeP;
  });
});
