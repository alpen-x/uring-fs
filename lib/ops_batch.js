'use strict';

const fsPromises = require('node:fs/promises');
const pathModule = require('node:path');
const { threadId } = require('node:worker_threads');
const { RESOLVE_BENEATH, RESOLVE_IN_ROOT, RESOLVE_NO_MAGICLINKS } = require('./constants');
const {
  normalizePath,
  isDetachedView,
  parseEncodingAndSignal,
  parseWriteOptions,
  validateResolveFlags,
  createAbortError,
  createErrnoError,
  createBatchErrnoError,
  createTypedError,
  attachCallerStack,
  toByteView,
} = require('./validators');
const { isShardPoolAvailable, getNative, selectExecutionBackend } = require('./backend');
const { UringFileHandle } = require('./file_handle');
const { rename, unlink } = require('./ops_meta');
const { readFile, parseOptimisticReadSize, decodeReadSlab, MAX_NATIVE_BATCH_ITEMS } = require('./ops_read');
const { nextBatchChunkEnd } = require('./microtask_batcher');
const { writeFile, MAX_NATIVE_BATCH_WRITE_BYTES, getPayloadByteLength } = require('./ops_write');
const { readFileBeneath, writeFileBeneath } = require('./ops_beneath');
const {
  resolveFallbackBeneathPath,
  isWithinRoot,
  computeClampedBeneathDisplayPath,
  withBeneathDirFd,
} = require('./beneath_resolver');

let fallbackAtomicSeq = 0;

function makeFallbackTempPath(targetPath) {
  const dir = pathModule.dirname(targetPath);
  return pathModule.join(dir, `.uring-tmp-${process.pid}-${threadId}-${++fallbackAtomicSeq}`);
}

async function runNativeReadFilesChunks(native, targetPaths, optimisticReadSize, encoding, isolateBuffer, dirFd, resolveFlags) {
  const results = new Array(targetPaths.length);
  for (let start = 0; start < targetPaths.length; start += MAX_NATIVE_BATCH_ITEMS) {
    const chunk = targetPaths.length <= MAX_NATIVE_BATCH_ITEMS
      ? targetPaths
      : targetPaths.slice(start, start + MAX_NATIVE_BATCH_ITEMS);
    let batchRes;
    if (dirFd !== undefined) {
      batchRes = await native.readFilesBatch(chunk, optimisticReadSize !== undefined ? optimisticReadSize : -1, dirFd, resolveFlags);
    } else {
      batchRes = optimisticReadSize !== undefined
        ? await native.readFilesBatch(chunk, optimisticReadSize)
        : await native.readFilesBatch(chunk);
    }
    const { slabs, meta } = batchRes;
    for (let i = 0; i < chunk.length; i++) {
      results[start + i] = decodeReadSlab(slabs, meta, i, encoding, chunk[i], isolateBuffer);
    }
  }
  return results;
}

async function readFiles(paths, options) {
  if (!Array.isArray(paths)) {
    throw createTypedError(TypeError, 'The "paths" argument must be an Array.', 'ERR_INVALID_ARG_TYPE');
  }
  const beneathRoot = (options && typeof options === 'object') ? options.beneath : undefined;
  const { encoding, signal } = parseEncodingAndSignal(options);
  const optimisticReadSize = parseOptimisticReadSize(options);
  const isolateBuffer = !(options && typeof options === 'object' && options.sharedSlab === true);
  const backend = selectExecutionBackend(options);
  const resolveFlags = beneathRoot !== undefined
    ? validateResolveFlags(options.resolve, RESOLVE_BENEATH | RESOLVE_NO_MAGICLINKS)
    : 0;
  if (paths.length === 0) {
    return [];
  }

  const normalized = paths.map(normalizePath);
  const native = getNative();
  const canUseNativeBeneath = !(beneathRoot instanceof UringFileHandle && beneathRoot._backend !== 'io_uring');
  if (!signal && backend.type === 'io_uring' && isShardPoolAvailable() && canUseNativeBeneath) {
    try {
      if (beneathRoot !== undefined) {
        return await withBeneathDirFd(beneathRoot, (dirFd) =>
          runNativeReadFilesChunks(native, normalized, optimisticReadSize, encoding, isolateBuffer, dirFd, resolveFlags)
        );
      }
      return await runNativeReadFilesChunks(native, normalized, optimisticReadSize, encoding, isolateBuffer, undefined, 0);
    } catch (err) {
      throw attachCallerStack(err, readFiles);
    }
  }

  if (beneathRoot !== undefined) {
    return await Promise.all(normalized.map((rp) => readFileBeneath(beneathRoot, rp, options)));
  }
  return await Promise.all(normalized.map((p) => readFile(p, options)));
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
    ? { ...options, flag: 'wx', flags: undefined }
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
        isOPath: true,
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

async function runFallbackWritesOrdered(paths, isBeneath, isInRoot, writeAt) {
  const chains = new Map();
  const tasks = new Array(paths.length);
  for (let i = 0; i < paths.length; i++) {
    const p = paths[i];
    const key = isBeneath
      ? (isInRoot ? computeClampedBeneathDisplayPath('/', p) : pathModule.posix.normalize(p))
      : pathModule.resolve(p);
    const prev = chains.get(key);
    const next = prev ? prev.then(() => writeAt(p, i)) : Promise.resolve().then(() => writeAt(p, i));
    chains.set(key, next);
    tasks[i] = next;
  }
  await Promise.all(tasks);
}

function parseWriteFilesEntries(entries, encoding) {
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
      throw createTypedError(TypeError, `Invalid writeFiles entry at index ${i}. Expected { path, data } or [path, data].`, 'ERR_INVALID_ARG_TYPE');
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
  return { paths, payloads };
}

async function runNativeWriteBatch(native, paths, payloads, opts, dirFd) {
  const { numericFlags, numericMode, flush, atomic, beneathRoot, resolveFlags, backend, options, encoding } = opts;
  let start = 0;
  while (start < paths.length) {
    const end = nextBatchChunkEnd(payloads, start, MAX_NATIVE_BATCH_ITEMS, MAX_NATIVE_BATCH_WRITE_BYTES, getPayloadByteLength);
    if (end === start + 1 && getPayloadByteLength(payloads[start]) > MAX_NATIVE_BATCH_WRITE_BYTES) {
      if (atomic) {
        await writeAtomicEntryFallback(paths[start], payloads[start], { beneathRoot, resolveFlags, backend, options, encoding });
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
}

async function writeFiles(entries, options) {
  if (!Array.isArray(entries)) {
    throw createTypedError(TypeError, 'The "entries" argument must be an Array.', 'ERR_INVALID_ARG_TYPE');
  }
  const { encoding, mode: numericMode, flags: numericFlags, flush, signal } = parseWriteOptions(options);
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

  const { paths, payloads } = parseWriteFilesEntries(entries, encoding);
  const native = getNative();
  const canUseNativeBeneath = !(beneathRoot instanceof UringFileHandle && beneathRoot._backend !== 'io_uring');
  if (!signal && backend.type === 'io_uring' && isShardPoolAvailable() && canUseNativeBeneath) {
    const batchOpts = { numericFlags, numericMode, flush, atomic, beneathRoot, resolveFlags, backend, options, encoding };
    try {
      if (beneathRoot !== undefined) {
        await withBeneathDirFd(beneathRoot, (dirFd) => runNativeWriteBatch(native, paths, payloads, batchOpts, dirFd));
        return;
      }
      await runNativeWriteBatch(native, paths, payloads, batchOpts, undefined);
      return;
    } catch (err) {
      throw attachCallerStack(err, writeFiles);
    }
  }

  const isInRoot = (resolveFlags & RESOLVE_IN_ROOT) !== 0;
  if (atomic) {
    if (beneathRoot !== undefined) {
      const provider = backend.type === 'provider' ? backend.provider : fsPromises;
      const runAtomicBeneath = async (rootStr) => {
        const rootAbs = pathModule.resolve(rootStr);
        const canonicalRoot = typeof provider.realpath === 'function' ? await provider.realpath(rootAbs) : rootAbs;
        await runFallbackWritesOrdered(paths, true, isInRoot, (p, i) => writeAtomicEntryFallback(p, payloads[i], {
          beneathRoot, resolveFlags, backend, options, encoding, rootStr, canonicalRoot,
        }));
      };
      if (beneathRoot instanceof UringFileHandle) {
        await beneathRoot._withBorrowedDescriptor(signal, (_dirFd, rootPath) => runAtomicBeneath(rootPath));
        return;
      }
      await runAtomicBeneath(normalizePath(beneathRoot));
      return;
    }
    await runFallbackWritesOrdered(paths, false, false, (p, i) => writeAtomicEntryFallback(p, payloads[i], {
      beneathRoot: undefined, resolveFlags: 0, backend, options, encoding,
    }));
    return;
  }

  if (beneathRoot !== undefined) {
    await runFallbackWritesOrdered(paths, true, isInRoot, (p, i) => writeFileBeneath(beneathRoot, p, payloads[i], options));
    return;
  }
  await runFallbackWritesOrdered(paths, false, false, (p, i) => writeFile(p, payloads[i], options));
}

module.exports = {
  readFiles,
  writeFiles,
  makeFallbackTempPath,
};
