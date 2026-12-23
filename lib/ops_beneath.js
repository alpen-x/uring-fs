'use strict';

const fs = require('node:fs');
const fsPromises = require('node:fs/promises');
const pathModule = require('node:path');
const { RESOLVE_NO_SYMLINKS, RESOLVE_BENEATH, RESOLVE_NO_MAGICLINKS } = require('./constants');
const {
  normalizePath,
  validateBufferOrView,
  isDetachedView,
  toByteView,
  parseEncodingAndSignal,
  parseWriteOptions,
  parseOpenArgs,
  parseOptimisticReadSize,
  validateResolveFlags,
  createErrnoError,
  attachCallerStack,
  attachAbortCleanup,
  wrapWithAbortSignal,
} = require('./validators');
const {
  getNative,
  selectExecutionBackend,
  executeBackendOp,
  invokeNativeWithCancel,
  withProviderHandle,
  invokeProviderMethod,
} = require('./backend');
const { resolveFallbackBeneathPath } = require('./beneath_resolver');
const { UringFileHandle } = require('./file_handle');
const { UringStats } = require('./stats');

const DEFAULT_RESOLVE_FLAGS = RESOLVE_BENEATH | RESOLVE_NO_MAGICLINKS;

function isUringHandle(val) {
  return val instanceof UringFileHandle;
}

function executeBeneathOp({
  rootDirOrFh,
  options,
  signal,
  callerFn,
  onNativeHandle,
  onFallbackHandle,
  onProvider,
  onWorker,
  onNative,
}) {
  if (isUringHandle(rootDirOrFh)) {
    const backend = selectExecutionBackend(options);
    return rootDirOrFh._withBorrowedDescriptor(signal, (fd, rootPath, handleBackend, trackRawOp) => {
      if (handleBackend === 'io_uring' && backend.type === 'io_uring') {
        const { promise, onCancel } = invokeNativeWithCancel(
          getNative(),
          signal,
          (native) => onNativeHandle(native, fd, rootPath)
        );
        return wrapWithAbortSignal(trackRawOp(promise), signal, callerFn, onCancel);
      }
      const provider = backend.type === 'provider' ? backend.provider : fsPromises;
      const isCustomProvider = backend.type === 'provider' && backend.provider !== fsPromises;
      const fbBackendType = isCustomProvider
        ? 'provider'
        : (backend.type === 'worker' || handleBackend === 'worker' ? 'worker' : 'fs');
      return wrapWithAbortSignal(trackRawOp(onFallbackHandle(provider, rootPath, fbBackendType)), signal, callerFn);
    }).catch((err) => {
      throw attachCallerStack(err, callerFn);
    });
  }
  return executeBackendOp({
    options,
    signal,
    callerFn,
    onProvider,
    onWorker,
    onNative,
  });
}

async function execWorkerBeneath(pool, rootPath, normalizedRel, resolveFlags, resolveOpts, opName, buildArgs) {
  const target = await resolveFallbackBeneathPath(fsPromises, rootPath, normalizedRel, resolveFlags, resolveOpts);
  return pool.exec(opName, buildArgs(target));
}

function computeClampedBeneathDisplayPath(rootPath, normalizedRel) {
  const parts = [];
  for (const seg of normalizedRel.split(/[/\\]+/)) {
    if (!seg || seg === '.') continue;
    if (seg === '..') {
      if (parts.length > 0) parts.pop();
    } else {
      parts.push(seg);
    }
  }
  return pathModule.resolve(rootPath, ...parts);
}

async function openBeneath(rootDirOrFh, relPath, flags = 'r', mode = 0o666, options = {}) {
  const {
    numericFlags,
    mode: numericMode,
    signal,
    resolve,
    opts,
  } = parseOpenArgs(flags, mode, options);
  const normalizedRel = normalizePath(relPath);
  const resolveFlags = validateResolveFlags(resolve, DEFAULT_RESOLVE_FLAGS);
  const followFinalSymlink = (numericFlags & fs.constants.O_NOFOLLOW) === 0;

  const openNativeHandle = async (native, openPromise, displayPath) => {
    const desc = await attachAbortCleanup(
      openPromise,
      signal,
      (d) => native.fhClose(d.fd, d.directSlot).catch(() => {})
    );
    return new UringFileHandle('io_uring', displayPath, numericFlags, numericMode, desc, null);
  };

  const openFallbackHandle = async (provider, rootPath, backendType) => {
    const target = await resolveFallbackBeneathPath(provider, rootPath, normalizedRel, resolveFlags, { followFinalSymlink });
    const nh = await attachAbortCleanup(
      invokeProviderMethod(provider, 'open', fsPromises.open, target, numericFlags, numericMode),
      signal,
      (fh) => {
        if (typeof fh.close === 'function') fh.close().catch(() => {});
      }
    );
    return new UringFileHandle(backendType, target, numericFlags, numericMode, null, nh);
  };

  const rootPathStr = isUringHandle(rootDirOrFh) ? null : normalizePath(rootDirOrFh);
  return executeBeneathOp({
    rootDirOrFh,
    options: opts,
    signal,
    callerFn: openBeneath,
    onNativeHandle: (native, fd, rootPath) => openNativeHandle(
      native,
      native.openHandleBeneath(fd, normalizedRel, numericFlags, numericMode, resolveFlags),
      computeClampedBeneathDisplayPath(rootPath, normalizedRel)
    ),
    onFallbackHandle: (provider, rootPath, fbBackendType) => openFallbackHandle(
      provider,
      rootPath,
      fbBackendType
    ),
    onProvider: (provider) => openFallbackHandle(provider, rootPathStr, 'provider'),
    onWorker: () => openFallbackHandle(fsPromises, rootPathStr, 'worker'),
    onNative: (native) => openNativeHandle(
      native,
      native.openHandleBeneath(rootPathStr, normalizedRel, numericFlags, numericMode, resolveFlags),
      computeClampedBeneathDisplayPath(rootPathStr, normalizedRel)
    ),
  });
}

async function readFileBeneath(rootDirOrFh, relPath, options) {
  const { encoding, signal } = parseEncodingAndSignal(options);
  const normalizedRel = normalizePath(relPath);
  const opts = typeof options === 'object' && options !== null ? options : {};
  const resolveFlags = validateResolveFlags(opts.resolve, DEFAULT_RESOLVE_FLAGS);
  const optSize = parseOptimisticReadSize(opts.optimisticReadSize);
  const rootPathStr = isUringHandle(rootDirOrFh) ? null : normalizePath(rootDirOrFh);

  const readViaProvider = async (provider, rootPath) => {
    const target = await resolveFallbackBeneathPath(provider, rootPath, normalizedRel, resolveFlags);
    return invokeProviderMethod(provider, 'readFile', fsPromises.readFile, target);
  };

  const data = await executeBeneathOp({
    rootDirOrFh,
    options: opts,
    signal,
    callerFn: readFileBeneath,
    onNativeHandle: (native, fd) => (
      optSize !== undefined
        ? native.readFileBeneath(fd, normalizedRel, resolveFlags, optSize)
        : native.readFileBeneath(fd, normalizedRel, resolveFlags)
    ),
    onFallbackHandle: readViaProvider,
    onProvider: (provider) => readViaProvider(provider, rootPathStr),
    onWorker: (pool) => execWorkerBeneath(pool, rootPathStr, normalizedRel, resolveFlags, undefined, 'readFile', (t) => [t, null]),
    onNative: (native) => (
      optSize !== undefined
        ? native.readFileBeneath(rootPathStr, normalizedRel, resolveFlags, optSize)
        : native.readFileBeneath(rootPathStr, normalizedRel, resolveFlags)
    ),
  });
  return encoding && Buffer.isBuffer(data) ? data.toString(encoding) : data;
}

async function writeFileBeneath(rootDirOrFh, relPath, data, options = {}) {
  const normalizedRel = normalizePath(relPath);
  const {
    encoding,
    mode: numericMode,
    flags: numericFlags,
    flush,
    signal,
    resolve,
    opts,
  } = parseWriteOptions(options);
  const resolveFlags = validateResolveFlags(resolve, DEFAULT_RESOLVE_FLAGS);

  let payload = data;
  if (typeof payload !== 'string') {
    validateBufferOrView(payload, 'data');
    if (isDetachedView(payload)) {
      throw createErrnoError('EINVAL', 'write', normalizedRel);
    }
    payload = toByteView(payload);
  } else if (encoding !== 'utf8' && encoding !== 'utf-8') {
    payload = Buffer.from(payload, encoding);
  }

  const followFinalSymlink = (numericFlags & fs.constants.O_NOFOLLOW) === 0;
  const fallbackFlags = ((resolveFlags & RESOLVE_NO_SYMLINKS) !== 0 && fs.constants.O_NOFOLLOW)
    ? (numericFlags | fs.constants.O_NOFOLLOW)
    : numericFlags;

  const writeViaProvider = async (provider, rootPath) => {
    const target = await resolveFallbackBeneathPath(provider, rootPath, normalizedRel, resolveFlags, { followFinalSymlink });
    if (flush) {
      await withProviderHandle(provider, target, fallbackFlags, numericMode, signal, 'writeFileBeneath', async (fh) => {
        await fh.writeFile(payload);
        await fh.sync();
      });
      return;
    }
    await invokeProviderMethod(provider, 'writeFile', fsPromises.writeFile, target, payload, {
      mode: numericMode,
      flag: fallbackFlags,
      signal,
    });
  };

  const rootPathStr = isUringHandle(rootDirOrFh) ? null : normalizePath(rootDirOrFh);
  await executeBeneathOp({
    rootDirOrFh,
    options: opts,
    signal,
    callerFn: writeFileBeneath,
    onNativeHandle: (native, fd) => native.writeFileBeneath(fd, normalizedRel, payload, numericFlags, numericMode, flush, resolveFlags),
    onFallbackHandle: writeViaProvider,
    onProvider: (provider) => writeViaProvider(provider, rootPathStr),
    onWorker: (pool) => execWorkerBeneath(
      pool, rootPathStr, normalizedRel, resolveFlags, { followFinalSymlink },
      'writeFile', (t) => [t, payload, { mode: numericMode, flag: fallbackFlags, flush }]
    ),
    onNative: (native) => native.writeFileBeneath(rootPathStr, normalizedRel, payload, numericFlags, numericMode, flush, resolveFlags),
  });
}

async function statBeneathCore(rootDirOrFh, relPath, isLstat, options = {}) {
  const normalizedRel = normalizePath(relPath);
  const opts = options && typeof options === 'object' ? options : {};
  const signal = opts.signal;
  const bigint = Boolean(opts.bigint);
  const resolveFlags = validateResolveFlags(opts.resolve, DEFAULT_RESOLVE_FLAGS);
  const callerFn = isLstat ? lstatBeneath : statBeneath;
  const opName = isLstat ? 'lstat' : 'stat';
  const rootPathStr = isUringHandle(rootDirOrFh) ? null : normalizePath(rootDirOrFh);

  const statViaProvider = async (provider, rootPath) => {
    const target = await resolveFallbackBeneathPath(provider, rootPath, normalizedRel, resolveFlags, {
      followFinalSymlink: !isLstat,
      isOPath: true,
    });
    return invokeProviderMethod(provider, opName, fsPromises[opName], target, bigint ? { bigint: true } : undefined);
  };

  const raw = await executeBeneathOp({
    rootDirOrFh,
    options: opts,
    signal,
    callerFn,
    onNativeHandle: (native, fd) => native.statBeneath(fd, normalizedRel, isLstat, resolveFlags),
    onFallbackHandle: statViaProvider,
    onProvider: (provider) => statViaProvider(provider, rootPathStr),
    onWorker: (pool) => execWorkerBeneath(
      pool, rootPathStr, normalizedRel, resolveFlags, { followFinalSymlink: !isLstat, isOPath: true },
      opName, (t) => [t, bigint ? { bigint: true } : undefined]
    ),
    onNative: (native) => native.statBeneath(rootPathStr, normalizedRel, isLstat, resolveFlags),
  });
  return new UringStats(raw, bigint);
}

function statBeneath(rootDirOrFh, relPath, options = {}) {
  return statBeneathCore(rootDirOrFh, relPath, false, options);
}

function lstatBeneath(rootDirOrFh, relPath, options = {}) {
  return statBeneathCore(rootDirOrFh, relPath, true, options);
}

module.exports = {
  openBeneath,
  readFileBeneath,
  writeFileBeneath,
  statBeneath,
  lstatBeneath,
};
