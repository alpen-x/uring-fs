'use strict';

const fsPromises = require('node:fs/promises');
const {
  normalizePath,
  validateNonNegInt,
  validateAbortSignal,
  parseEncodingOption,
  formatStringOrBuffer,
  parseFileMode,
  createAbortError,
  createBatchErrnoError,
  validateUint32Id,
  toUnixSeconds,
} = require('./validators');
const {
  getNative,
  executeBackendOp,
  isNativeFastPath,
  isShardPoolAvailable,
  invokeProviderMethod,
} = require('./backend');
const { createMicrotaskBatcher } = require('./microtask_batcher');

const RETRYABLE_RM_CODES = new Set(['EBUSY', 'ENOTEMPTY', 'EPERM', 'EMFILE', 'ENFILE']);
const MAX_POSIX_BATCH = 65536;

function flushPosixPathChunk(opName, native, chunk) {
  if (chunk.length === 1) {
    const entry = chunk[0];
    try {
      native[opName](entry.path, false).then(entry.resolve, entry.reject);
    } catch (err) {
      entry.reject(err);
    }
    return;
  }
  const batchFn = opName === 'readlink' ? native.readlinkBatch : native.realpathBatch;
  const paths = chunk.map((e) => e.path);
  let p;
  try {
    p = batchFn(paths);
  } catch (err) {
    for (let i = 0; i < chunk.length; i++) chunk[i].reject(err);
    return;
  }
  p.then((res) => {
    const parts = res.packed.split('\0');
    const errs = res.errs;
    for (let i = 0; i < chunk.length; i++) {
      const entry = chunk[i];
      if (errs && errs[i] < 0) {
        entry.reject(createBatchErrnoError(errs[i], opName, entry.path));
      } else {
        entry.resolve(parts[i] ?? '');
      }
    }
  }, (err) => {
    for (let i = 0; i < chunk.length; i++) chunk[i].reject(err);
  });
}

function createPathBatcher(opName) {
  return createMicrotaskBatcher({
    maxItems: MAX_POSIX_BATCH,
    canUseNativeBatch: () => isNativeFastPath() && isShardPoolAvailable(),
    dispatchSingleFallback: (entry) =>
      (opName === 'readlink' ? readlink : realpath)(entry.path, { ...(entry.options || {}), forceFallback: true })
        .then(entry.resolve, entry.reject),
    dispatchNativeBatch: (chunk) => flushPosixPathChunk(opName, getNative(), chunk),
  });
}

const pathBatchers = {
  readlink: createPathBatcher('readlink'),
  realpath: createPathBatcher('realpath'),
};

function parseSignalOpt(options) {
  const opts = options && typeof options === 'object' ? options : undefined;
  const signal = opts ? opts.signal : undefined;
  validateAbortSignal(signal);
  if (signal && signal.aborted) {
    throw createAbortError(signal);
  }
  return { opts, signal };
}

function dispatchPosix({
  options,
  signal,
  callerFn,
  onProvider,
  onWorker,
  onNativeShard,
  onNativeUnavailable,
}) {
  return executeBackendOp({
    options,
    signal,
    callerFn,
    onProvider,
    onWorker,
    onNative: (native) => (
      isShardPoolAvailable()
        ? onNativeShard(native)
        : onNativeUnavailable()
    ),
  });
}

async function truncate(filePath, len = 0, options = undefined) {
  const normalized = normalizePath(filePath);
  let targetLen = len;
  let optsArg = options;
  if (typeof len === 'object' && len !== null) {
    optsArg = len;
    targetLen = 0;
  } else if (len === undefined) {
    targetLen = 0;
  }
  const validLen = validateNonNegInt(targetLen, 'len');
  const { opts, signal } = parseSignalOpt(optsArg);

  await dispatchPosix({
    options: opts,
    signal,
    callerFn: truncate,
    onProvider: (provider) =>
      invokeProviderMethod(provider, 'truncate', fsPromises.truncate, normalized, validLen),
    onWorker: (pool) => pool.exec('truncate', [normalized, validLen]),
    onNativeShard: (native) => native.truncate(normalized, validLen),
    onNativeUnavailable: () => fsPromises.truncate(normalized, validLen),
  });
}

function createPathLookupOp(opName) {
  const callerFn = async function pathLookup(filePath, options) {
    const normalized = normalizePath(filePath);
    const { encoding, signal, opts } = parseEncodingOption(options, 'utf8');
    const wantBuffer = encoding === 'buffer';
    const encOpt = wantBuffer ? 'buffer' : 'utf8';

    const res = await dispatchPosix({
      options: opts,
      signal,
      callerFn,
      onProvider: (provider) =>
        invokeProviderMethod(provider, opName, fsPromises[opName], normalized, { encoding: encOpt }),
      onWorker: (pool) => pool.exec(opName, [normalized, encOpt]),
      onNativeShard: (native) => (
        !wantBuffer && !signal
          ? pathBatchers[opName].enqueue({ path: normalized, options: opts })
          : native[opName](normalized, wantBuffer)
      ),
      onNativeUnavailable: () => fsPromises[opName](normalized, { encoding: encOpt }),
    });
    return formatStringOrBuffer(res, encoding);
  };
  return callerFn;
}

const readlink = createPathLookupOp('readlink');
const realpath = createPathLookupOp('realpath');

async function chmod(filePath, mode, options) {
  const normalized = normalizePath(filePath);
  const numericMode = parseFileMode(mode);
  const { opts, signal } = parseSignalOpt(options);

  await dispatchPosix({
    options: opts,
    signal,
    callerFn: chmod,
    onProvider: (provider) =>
      invokeProviderMethod(provider, 'chmod', fsPromises.chmod, normalized, numericMode),
    onWorker: (pool) => pool.exec('chmod', [normalized, numericMode]),
    onNativeShard: (native) => native.chmod(normalized, numericMode),
    onNativeUnavailable: () => fsPromises.chmod(normalized, numericMode),
  });
}

async function chownCore(filePath, uid, gid, isLchown, options) {
  const normalized = normalizePath(filePath);
  const validUid = validateUint32Id(uid, 'uid');
  const validGid = validateUint32Id(gid, 'gid');
  const { opts, signal } = parseSignalOpt(options);
  const opName = isLchown ? 'lchown' : 'chown';
  const callerFn = isLchown ? lchown : chown;

  await dispatchPosix({
    options: opts,
    signal,
    callerFn,
    onProvider: (provider) =>
      invokeProviderMethod(provider, opName, fsPromises[opName], normalized, validUid, validGid),
    onWorker: (pool) => pool.exec(opName, [normalized, validUid, validGid]),
    onNativeShard: (native) => native[opName](normalized, validUid, validGid),
    onNativeUnavailable: () => fsPromises[opName](normalized, validUid, validGid),
  });
}

function chown(filePath, uid, gid, options) {
  return chownCore(filePath, uid, gid, false, options);
}

function lchown(filePath, uid, gid, options) {
  return chownCore(filePath, uid, gid, true, options);
}

async function utimesCore(filePath, atime, mtime, isLutimes, options) {
  const normalized = normalizePath(filePath);
  const atimeSec = toUnixSeconds(atime, 'atime');
  const mtimeSec = toUnixSeconds(mtime, 'mtime');
  const { opts, signal } = parseSignalOpt(options);
  const opName = isLutimes ? 'lutimes' : 'utimes';
  const callerFn = isLutimes ? lutimes : utimes;

  await dispatchPosix({
    options: opts,
    signal,
    callerFn,
    onProvider: (provider) =>
      invokeProviderMethod(provider, opName, fsPromises[opName], normalized, atimeSec, mtimeSec),
    onWorker: (pool) => pool.exec(opName, [normalized, atimeSec, mtimeSec]),
    onNativeShard: (native) => native[opName](normalized, atimeSec, mtimeSec),
    onNativeUnavailable: () => fsPromises[opName](normalized, atimeSec, mtimeSec),
  });
}

function utimes(filePath, atime, mtime, options) {
  return utimesCore(filePath, atime, mtime, false, options);
}

function lutimes(filePath, atime, mtime, options) {
  return utimesCore(filePath, atime, mtime, true, options);
}

async function mkdtemp(prefix, options) {
  const normalized = normalizePath(prefix);
  const { encoding, signal, opts } = parseEncodingOption(options, 'utf8');
  const wantBuffer = encoding === 'buffer';
  const encOpt = wantBuffer ? 'buffer' : 'utf8';

  const res = await dispatchPosix({
    options: opts,
    signal,
    callerFn: mkdtemp,
    onProvider: (provider) =>
      invokeProviderMethod(provider, 'mkdtemp', fsPromises.mkdtemp, normalized, { encoding: encOpt }),
    onWorker: (pool) => pool.exec('mkdtemp', [normalized, encOpt]),
    onNativeShard: (native) => native.mkdtemp(normalized, wantBuffer),
    onNativeUnavailable: () => fsPromises.mkdtemp(normalized, { encoding: encOpt }),
  });
  return formatStringOrBuffer(res, encoding);
}

function delayWithAbort(ms, signal) {
  if (signal && signal.aborted) {
    return Promise.reject(createAbortError(signal));
  }
  return new Promise((resolve, reject) => {
    let timer;
    const onAbort = () => {
      clearTimeout(timer);
      reject(createAbortError(signal));
    };
    timer = setTimeout(() => {
      if (signal) signal.removeEventListener('abort', onAbort);
      resolve();
    }, ms);
    if (signal) {
      signal.addEventListener('abort', onAbort, { once: true });
    }
  });
}

async function rm(targetPath, options = {}) {
  const normalized = normalizePath(targetPath);
  const { opts, signal } = parseSignalOpt(options);
  const recursive = Boolean(opts && opts.recursive);
  const force = Boolean(opts && opts.force);
  const maxRetries = opts && opts.maxRetries !== undefined
    ? validateNonNegInt(opts.maxRetries, 'maxRetries')
    : 0;
  const retryDelay = opts && opts.retryDelay !== undefined
    ? validateNonNegInt(opts.retryDelay, 'retryDelay')
    : 100;

  const runOnce = () => dispatchPosix({
    options: opts,
    signal,
    callerFn: rm,
    onProvider: (provider) =>
      invokeProviderMethod(provider, 'rm', fsPromises.rm, normalized, {
        recursive,
        force,
        maxRetries: 0,
        retryDelay,
      }),
    onWorker: (pool) => pool.exec('rm', [normalized, { recursive, force, maxRetries: 0, retryDelay }]),
    onNativeShard: (native) => native.rm(normalized, recursive, force),
    onNativeUnavailable: () => fsPromises.rm(normalized, { recursive, force, maxRetries: 0, retryDelay }),
  });

  for (let attempt = 0; ; attempt++) {
    try {
      await runOnce();
      return;
    } catch (err) {
      if (!recursive && err && err.code === 'EISDIR') {
        err.code = 'ERR_FS_EISDIR';
      }
      if (attempt < maxRetries && err && RETRYABLE_RM_CODES.has(err.code)) {
        if (retryDelay > 0) {
          await delayWithAbort(retryDelay, signal);
        } else if (signal && signal.aborted) {
          throw createAbortError(signal);
        }
        continue;
      }
      throw err;
    }
  }
}

module.exports = {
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
};
