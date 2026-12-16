'use strict';

const fsConstants = require('node:fs').constants;
const fsPromises = require('node:fs/promises');
const pathModule = require('node:path');
const { threadId } = require('node:worker_threads');
const { RESOLVE_BENEATH, RESOLVE_NO_MAGICLINKS } = require('./constants');
const {
  normalizePath,
  validateEncoding,
  validateAbortSignal,
  toByteView,
  parseEncodingAndSignal,
  parseWriteFlags,
  parseFileMode,
  validateResolveFlags,
  createAbortError,
  createErrnoError,
  createBatchErrnoError,
  attachCallerStack,
} = require('./validators');
const { isShardPoolAvailable, getNative, selectExecutionBackend } = require('./backend');
const { UringFileHandle } = require('./file_handle');
const { rename, unlink } = require('./ops_meta');
const { open, parseOptimisticReadSize, decodeReadSlab, MAX_NATIVE_BATCH_ITEMS } = require('./ops_read');
const { writeFile, isDetachedView, MAX_NATIVE_BATCH_WRITE_BYTES, getPayloadByteLength, nextWriteBatchEnd } = require('./ops_write');
const { readFileBeneath, writeFileBeneath, resolveFallbackBeneathPath, isWithinRoot } = require('./ops_beneath');

let fallbackAtomicSeq = 0;

function makeFallbackTempPath(targetPath) {
  const dir = pathModule.dirname(targetPath);
  return pathModule.join(dir, `.uring-tmp-${process.pid}-${threadId}-${++fallbackAtomicSeq}`);
}

async function withBeneathDirFd(beneathRoot, fn) {
  if (beneathRoot instanceof UringFileHandle) {
    return await beneathRoot._withBorrowedDescriptor(undefined, (dirFd) => {
      if (typeof dirFd !== 'number' || !Number.isInteger(dirFd) || dirFd < 0) {
        throw createErrnoError('EBADF', 'openat2');
      }
      return fn(dirFd);
    });
  }
  const dirFh = await open(beneathRoot, fsConstants.O_RDONLY | fsConstants.O_DIRECTORY);
  try {
    return await dirFh._withBorrowedDescriptor(undefined, (dirFd) => fn(dirFd));
  } finally {
    await dirFh.close();
  }
}

async function readFiles(paths, options) {
  if (!Array.isArray(paths)) {
    const err = new TypeError('The "paths" argument must be an Array.');
    err.code = 'ERR_INVALID_ARG_TYPE';
    throw err;
  }
  const beneathRoot = (options && typeof options === 'object') ? options.beneath : undefined;
  const { encoding, signal } = parseEncodingAndSignal(options);
  const optimisticReadSize = parseOptimisticReadSize(options);
  const isolateBuffer = !(options && typeof options === 'object' && options.sharedSlab === true);
  const backend = selectExecutionBackend(options);
  if (beneathRoot !== undefined) {
    const resolveFlags = validateResolveFlags(options.resolve, RESOLVE_BENEATH | RESOLVE_NO_MAGICLINKS);
    if (paths.length === 0) {
      return [];
    }
    const relPaths = paths.map(normalizePath);
    const native = getNative();
    const canUseNativeBeneath = !(beneathRoot instanceof UringFileHandle && beneathRoot._backend !== 'io_uring');
    if (!signal && backend.type === 'io_uring' && isShardPoolAvailable() && canUseNativeBeneath) {
      const runBatchWithDirFd = async (dirFd) => {
        const results = new Array(relPaths.length);
        for (let start = 0; start < relPaths.length; start += MAX_NATIVE_BATCH_ITEMS) {
          const chunk = relPaths.length <= MAX_NATIVE_BATCH_ITEMS
            ? relPaths
            : relPaths.slice(start, start + MAX_NATIVE_BATCH_ITEMS);
          const { slabs, meta } = await native.readFilesBatch(
            chunk,
            optimisticReadSize !== undefined ? optimisticReadSize : -1,
            dirFd,
            resolveFlags
          );
          for (let i = 0; i < chunk.length; i++) {
            results[start + i] = decodeReadSlab(slabs, meta, i, encoding, chunk[i], isolateBuffer);
          }
        }
        return results;
      };
      try {
        return await withBeneathDirFd(beneathRoot, runBatchWithDirFd);
      } catch (err) {
        throw attachCallerStack(err, readFiles);
      }
    }
    return await Promise.all(relPaths.map((rp) => readFileBeneath(beneathRoot, rp, options)));
  }
  if (paths.length === 0) {
    return [];
  }
  const normalized = paths.map(normalizePath);
  const native = getNative();
  if (!signal && backend.type === 'io_uring' && isShardPoolAvailable()) {
    try {
      const results = new Array(normalized.length);
      for (let start = 0; start < normalized.length; start += MAX_NATIVE_BATCH_ITEMS) {
        const chunk = normalized.length <= MAX_NATIVE_BATCH_ITEMS
          ? normalized
          : normalized.slice(start, start + MAX_NATIVE_BATCH_ITEMS);
        const { slabs, meta } = optimisticReadSize !== undefined
          ? await native.readFilesBatch(chunk, optimisticReadSize)
          : await native.readFilesBatch(chunk);
        for (let i = 0; i < chunk.length; i++) {
          results[start + i] = decodeReadSlab(slabs, meta, i, encoding, chunk[i], isolateBuffer);
        }
      }
      return results;
    } catch (err) {
      throw attachCallerStack(err, readFiles);
    }
  }
  return await Promise.all(normalized.map((p) => require('./ops_read').readFile(p, options)));
}

async function writeAtomicEntryFallback(p, payload, {
  beneathRoot,
  resolveFlags,
  backend,
  options,
  encoding,
  rootStr,
  canonicalRoot,
}) {
  const tmpWriteOpts = (options && typeof options === 'object')
    ? { ...options, flag: 'wx' }
    : { encoding, flag: 'wx' };
  const cleanupOpts = (options && typeof options === 'object')
    ? { ...options, signal: undefined }
    : undefined;

  let tmpAbs = null;
  let written = false;
  try {
    let targetPath = p;
    if (beneathRoot !== undefined) {
      const provider = backend.type === 'provider' ? backend.provider : fsPromises;
      const effRootStr = rootStr !== undefined
        ? rootStr
        : (beneathRoot instanceof UringFileHandle ? beneathRoot.path : normalizePath(beneathRoot));
      let effCanonicalRoot = canonicalRoot;
      if (effCanonicalRoot === undefined) {
        const rootAbs = pathModule.resolve(effRootStr);
        effCanonicalRoot = typeof provider.realpath === 'function'
          ? await provider.realpath(rootAbs)
          : rootAbs;
      }
      if (p === '') {
        throw createErrnoError('ENOENT', 'openat2', p);
      }
      if (p.endsWith('/') || (process.platform === 'win32' && p.endsWith('\\'))) {
        throw createErrnoError('EISDIR', 'openat2', p);
      }
      const resolvedTarget = await resolveFallbackBeneathPath(provider, effRootStr, p, resolveFlags, {
        followFinalSymlink: false,
      });
      if (resolvedTarget === effCanonicalRoot) {
        throw createErrnoError('EISDIR', 'openat2', p);
      }
      const candidateTmp = makeFallbackTempPath(resolvedTarget);
      if (!isWithinRoot(pathModule.dirname(candidateTmp), effCanonicalRoot)) {
        throw createErrnoError('EXDEV', 'openat2', p);
      }
      tmpAbs = candidateTmp;
      targetPath = resolvedTarget;
    } else {
      tmpAbs = makeFallbackTempPath(p);
    }
    await writeFile(tmpAbs, payload, tmpWriteOpts);
    written = true;
    await rename(tmpAbs, targetPath, options);
  } catch (err) {
    if (tmpAbs !== null && (written || err?.code !== 'EEXIST')) {
      await unlink(tmpAbs, cleanupOpts).catch(() => {});
    }
    throw err;
  }
}

async function runFallbackWritesOrdered(paths, isBeneath, writeAt) {
  const chains = new Map();
  const tasks = new Array(paths.length);
  for (let i = 0; i < paths.length; i++) {
    const p = paths[i];
    const key = isBeneath ? pathModule.posix.normalize(p) : pathModule.resolve(p);
    const prev = chains.get(key);
    const next = prev ? prev.then(() => writeAt(p, i)) : Promise.resolve().then(() => writeAt(p, i));
    chains.set(key, next);
    tasks[i] = next;
  }
  await Promise.all(tasks);
}

async function writeFiles(entries, options) {
  if (!Array.isArray(entries)) {
    const err = new TypeError('The "entries" argument must be an Array.');
    err.code = 'ERR_INVALID_ARG_TYPE';
    throw err;
  }

  let encoding = 'utf8';
  let mode = 0o666;
  let flag = 'w';
  let flush = false;
  let signal = undefined;

  if (typeof options === 'string') {
    encoding = options;
  } else if (options && typeof options === 'object') {
    if (options.encoding !== undefined && options.encoding !== null) encoding = options.encoding;
    if (options.mode !== undefined) mode = options.mode;
    if (options.flag !== undefined) flag = options.flag;
    if (options.flush !== undefined) flush = Boolean(options.flush);
    signal = options.signal;
  }

  validateEncoding(encoding);
  const numericFlags = parseWriteFlags(flag);
  const numericMode = parseFileMode(mode);
  validateAbortSignal(signal);
  if (signal && signal.aborted) {
    throw createAbortError(signal);
  }
  const atomic = Boolean(options && typeof options === 'object' && options.atomic);
  const backend = selectExecutionBackend(options);
  const beneathRoot = (options && typeof options === 'object') ? options.beneath : undefined;
  const resolveFlags = beneathRoot !== undefined
    ? validateResolveFlags(options.resolve, RESOLVE_BENEATH | RESOLVE_NO_MAGICLINKS)
    : 0;
  if (entries.length === 0) {
    return;
  }

  const paths = new Array(entries.length);
  const payloads = new Array(entries.length);
  for (let i = 0; i < entries.length; i++) {
    const entry = entries[i];
    let rawPath;
    let rawData;
    if (Array.isArray(entry)) {
      [rawPath, rawData] = entry;
    } else if (entry && typeof entry === 'object') {
      rawPath = entry.path;
      rawData = entry.data;
    } else {
      const err = new TypeError(`Invalid writeFiles entry at index ${i}. Expected { path, data } or [path, data].`);
      err.code = 'ERR_INVALID_ARG_TYPE';
      throw err;
    }
    paths[i] = normalizePath(rawPath);
    if (typeof rawData === 'string' && encoding !== 'utf8' && encoding !== 'utf-8') {
      payloads[i] = Buffer.from(rawData, encoding);
    } else if (ArrayBuffer.isView(rawData)) {
      if (isDetachedView(rawData)) {
        throw createErrnoError('EINVAL', 'write', paths[i]);
      }
      payloads[i] = toByteView(rawData);
    } else {
      payloads[i] = rawData;
    }
  }

  const native = getNative();
  const canUseNativeBeneath = !(beneathRoot instanceof UringFileHandle && beneathRoot._backend !== 'io_uring');
  if (!signal && backend.type === 'io_uring' && isShardPoolAvailable() && canUseNativeBeneath) {
    const runWriteBatch = async (dirFd) => {
      let start = 0;
      while (start < paths.length) {
        const end = nextWriteBatchEnd(payloads, start, (p) => p);
        if (end === start + 1 && getPayloadByteLength(payloads[start]) > MAX_NATIVE_BATCH_WRITE_BYTES) {
          if (atomic) {
            await writeAtomicEntryFallback(paths[start], payloads[start], {
              beneathRoot,
              resolveFlags,
              backend,
              options,
              encoding,
            });
          } else if (dirFd !== undefined) {
            await native.writeFileBeneath(dirFd, paths[start], payloads[start], numericFlags, numericMode, flush, resolveFlags);
          } else {
            await native.writeFile(paths[start], payloads[start], numericFlags, numericMode, flush);
          }
          start = end;
          continue;
        }
        const pathsChunk = (start === 0 && end === paths.length) ? paths : paths.slice(start, end);
        const payloadsChunk = (start === 0 && end === payloads.length) ? payloads : payloads.slice(start, end);
        const errs = dirFd !== undefined
          ? await native.writeFilesBatch(pathsChunk, payloadsChunk, numericFlags, numericMode, flush, dirFd, resolveFlags, atomic)
          : await native.writeFilesBatch(pathsChunk, payloadsChunk, numericFlags, numericMode, flush, -1, 0, atomic);
        if (errs) {
          let idx = 0;
          while (idx < pathsChunk.length && errs[idx * 2] === 0) idx++;
          if (idx < pathsChunk.length) {
            throw createBatchErrnoError(errs[idx * 2], errs[idx * 2 + 1], pathsChunk[idx]);
          }
        }
        start = end;
      }
    };
    try {
      if (beneathRoot !== undefined) {
        await withBeneathDirFd(beneathRoot, runWriteBatch);
        return;
      }
      await runWriteBatch(undefined);
      return;
    } catch (err) {
      throw attachCallerStack(err, writeFiles);
    }
  }

  if (atomic) {
    if (beneathRoot !== undefined) {
      const provider = backend.type === 'provider' ? backend.provider : fsPromises;
      const runAtomicBeneath = async (rootStr) => {
        const rootAbs = pathModule.resolve(rootStr);
        const canonicalRoot = typeof provider.realpath === 'function'
          ? await provider.realpath(rootAbs)
          : rootAbs;
        await runFallbackWritesOrdered(paths, true, (p, i) => writeAtomicEntryFallback(p, payloads[i], {
          beneathRoot,
          resolveFlags,
          backend,
          options,
          encoding,
          rootStr,
          canonicalRoot,
        }));
      };
      if (beneathRoot instanceof UringFileHandle) {
        await beneathRoot._withBorrowedDescriptor(signal, (_dirFd, rootPath) => runAtomicBeneath(rootPath));
        return;
      }
      await runAtomicBeneath(normalizePath(beneathRoot));
      return;
    }

    await runFallbackWritesOrdered(paths, false, (p, i) => writeAtomicEntryFallback(p, payloads[i], {
      beneathRoot: undefined,
      resolveFlags: 0,
      backend,
      options,
      encoding,
    }));
    return;
  }

  if (beneathRoot !== undefined) {
    await runFallbackWritesOrdered(paths, true, (p, i) => writeFileBeneath(beneathRoot, p, payloads[i], options));
    return;
  }
  await runFallbackWritesOrdered(paths, false, (p, i) => writeFile(p, payloads[i], options));
}

module.exports = {
  readFiles,
  writeFiles,
  makeFallbackTempPath,
  withBeneathDirFd,
};
