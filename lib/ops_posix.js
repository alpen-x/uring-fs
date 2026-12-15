'use strict';

const fsPromises = require('node:fs/promises');
const util = require('node:util');
const {
  normalizePath,
  validateNonNegInt,
  validateAbortSignal,
  parseFileMode,
  createAbortError,
} = require('./validators');
const {
  executeBackendOp,
  isShardPoolAvailable,
} = require('./backend');

const RETRYABLE_RM_CODES = new Set(['EBUSY', 'ENOTEMPTY', 'EPERM', 'EMFILE', 'ENFILE']);
const MAX_POSIX_BATCH = 65536;
const pathBatchQueues = { readlink: [], realpath: [] };
const pathBatchScheduled = { readlink: false, realpath: false };

function buildPosixBatchError(negErrno, syscall, filePath) {
  let code = 'EIO';
  try {
    code = util.getSystemErrorName(negErrno) || 'EIO';
  } catch {
    code = 'EIO';
  }
  const desc = util.getSystemErrorMessage ? util.getSystemErrorMessage(negErrno) : code;
  const err = new Error(`${code}: ${desc}, ${syscall} '${filePath}'`);
  err.errno = negErrno;
  err.code = code;
  err.syscall = syscall;
  err.path = filePath;
  return err;
}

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
        entry.reject(buildPosixBatchError(errs[i], opName, entry.path));
      } else {
        entry.resolve(parts[i] ?? '');
      }
    }
  }, (err) => {
    for (let i = 0; i < chunk.length; i++) {
      chunk[i].reject(err);
    }
  });
}

function flushPosixPathBatch(opName, native) {
  const batch = pathBatchQueues[opName];
  pathBatchQueues[opName] = [];
  pathBatchScheduled[opName] = false;
  if (batch.length === 0) return;
  if (!isShardPoolAvailable()) {
    for (let i = 0; i < batch.length; i++) {
      const entry = batch[i];
      fsPromises[opName](entry.path, { encoding: 'utf8' }).then(entry.resolve, entry.reject);
    }
    return;
  }
  for (let start = 0; start < batch.length; start += MAX_POSIX_BATCH) {
    const chunk = batch.length - start <= MAX_POSIX_BATCH
      ? (start === 0 ? batch : batch.slice(start))
      : batch.slice(start, start + MAX_POSIX_BATCH);
    flushPosixPathChunk(opName, native, chunk);
  }
}

function schedulePosixPathBatch(opName, filePath, native) {
  return new Promise((resolve, reject) => {
    pathBatchQueues[opName].push({ path: filePath, resolve, reject });
    if (!pathBatchScheduled[opName]) {
      pathBatchScheduled[opName] = true;
      queueMicrotask(() => flushPosixPathBatch(opName, native));
    }
  });
}

function parseEncodingOption(options, defaultEnc = 'utf8') {
  let encoding = defaultEnc;
  let signal;
  if (typeof options === 'string') {
    encoding = options;
  } else if (options && typeof options === 'object') {
    if (options.encoding !== undefined && options.encoding !== null) {
      encoding = options.encoding;
    }
    signal = options.signal;
  }
  if (encoding !== 'buffer' && (typeof encoding !== 'string' || !Buffer.isEncoding(encoding))) {
    const err = new TypeError(`The argument 'encoding' is invalid encoding. Received '${encoding}'`);
    err.code = 'ERR_INVALID_ARG_VALUE';
    throw err;
  }
  validateAbortSignal(signal);
  if (signal && signal.aborted) {
    throw createAbortError(signal);
  }
  return {
    encoding,
    signal,
    opts: typeof options === 'object' ? options : undefined,
  };
}

function formatStringOrBuffer(val, encoding) {
  if (encoding === 'buffer') {
    return Buffer.isBuffer(val) ? val : Buffer.from(val, 'utf8');
  }
  if (encoding === 'utf8' || encoding === 'utf-8') {
    return Buffer.isBuffer(val) ? val.toString('utf8') : val;
  }
  const buf = Buffer.isBuffer(val) ? val : Buffer.from(val, 'utf8');
  return buf.toString(encoding);
}

function validateUint32Id(val, name) {
  if (typeof val !== 'number') {
    const err = new TypeError(`The "${name}" argument must be of type number. Received ${typeof val}`);
    err.code = 'ERR_INVALID_ARG_TYPE';
    throw err;
  }
  if (!Number.isSafeInteger(val) || val < 0 || val > 0xffffffff) {
    const err = new RangeError(`The value of "${name}" is out of range. It must be >= 0 and <= 4294967295. Received ${val}`);
    err.code = 'ERR_OUT_OF_RANGE';
    throw err;
  }
  return val;
}

function toUnixSeconds(val, name) {
  if (val instanceof Date) {
    const ms = val.getTime();
    if (!Number.isFinite(ms)) {
      const err = new TypeError(`The "${name}" argument must be a valid Date.`);
      err.code = 'ERR_INVALID_ARG_TYPE';
      throw err;
    }
    return ms / 1000;
  }
  if (typeof val === 'number') {
    if (!Number.isFinite(val)) {
      const err = new TypeError(`The "${name}" argument must be a finite number.`);
      err.code = 'ERR_INVALID_ARG_TYPE';
      throw err;
    }
    return val;
  }
  if (typeof val === 'string' && val.trim() !== '') {
    const num = Number(val);
    if (Number.isFinite(num)) {
      return num;
    }
  }
  const err = new TypeError(`The "${name}" argument must be a number, string, or Date.`);
  err.code = 'ERR_INVALID_ARG_TYPE';
  throw err;
}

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
    onProvider: (provider) => {
      const fn = typeof provider.truncate === 'function' ? provider.truncate.bind(provider) : fsPromises.truncate;
      return fn(normalized, validLen);
    },
    onWorker: (pool) => pool.exec('truncate', [normalized, validLen]),
    onNativeShard: (native) => native.truncate(normalized, validLen),
    onNativeUnavailable: () => fsPromises.truncate(normalized, validLen),
  });
}

async function readlink(filePath, options) {
  const normalized = normalizePath(filePath);
  const { encoding, signal, opts } = parseEncodingOption(options, 'utf8');
  const wantBuffer = encoding === 'buffer';

  const res = await dispatchPosix({
    options: opts,
    signal,
    callerFn: readlink,
    onProvider: (provider) => {
      const fn = typeof provider.readlink === 'function' ? provider.readlink.bind(provider) : fsPromises.readlink;
      return fn(normalized, { encoding: wantBuffer ? 'buffer' : 'utf8' });
    },
    onWorker: (pool) => pool.exec('readlink', [normalized]),
    onNativeShard: (native) => (
      !wantBuffer && !signal
        ? schedulePosixPathBatch('readlink', normalized, native)
        : native.readlink(normalized, wantBuffer)
    ),
    onNativeUnavailable: () => fsPromises.readlink(normalized, { encoding: wantBuffer ? 'buffer' : 'utf8' }),
  });
  return formatStringOrBuffer(res, encoding);
}

async function realpath(filePath, options) {
  const normalized = normalizePath(filePath);
  const { encoding, signal, opts } = parseEncodingOption(options, 'utf8');
  const wantBuffer = encoding === 'buffer';

  const res = await dispatchPosix({
    options: opts,
    signal,
    callerFn: realpath,
    onProvider: (provider) => {
      const fn = typeof provider.realpath === 'function' ? provider.realpath.bind(provider) : fsPromises.realpath;
      return fn(normalized, { encoding: wantBuffer ? 'buffer' : 'utf8' });
    },
    onWorker: (pool) => pool.exec('realpath', [normalized]),
    onNativeShard: (native) => (
      !wantBuffer && !signal
        ? schedulePosixPathBatch('realpath', normalized, native)
        : native.realpath(normalized, wantBuffer)
    ),
    onNativeUnavailable: () => fsPromises.realpath(normalized, { encoding: wantBuffer ? 'buffer' : 'utf8' }),
  });
  return formatStringOrBuffer(res, encoding);
}

async function chmod(filePath, mode, options) {
  const normalized = normalizePath(filePath);
  const numericMode = parseFileMode(mode);
  const { opts, signal } = parseSignalOpt(options);

  await dispatchPosix({
    options: opts,
    signal,
    callerFn: chmod,
    onProvider: (provider) => {
      const fn = typeof provider.chmod === 'function' ? provider.chmod.bind(provider) : fsPromises.chmod;
      return fn(normalized, numericMode);
    },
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
    onProvider: (provider) => {
      const fn = typeof provider[opName] === 'function' ? provider[opName].bind(provider) : fsPromises[opName];
      return fn(normalized, validUid, validGid);
    },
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
    onProvider: (provider) => {
      const fn = typeof provider[opName] === 'function' ? provider[opName].bind(provider) : fsPromises[opName];
      return fn(normalized, atimeSec, mtimeSec);
    },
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

  const res = await dispatchPosix({
    options: opts,
    signal,
    callerFn: mkdtemp,
    onProvider: (provider) => {
      const fn = typeof provider.mkdtemp === 'function' ? provider.mkdtemp.bind(provider) : fsPromises.mkdtemp;
      return fn(normalized, { encoding: wantBuffer ? 'buffer' : 'utf8' });
    },
    onWorker: (pool) => pool.exec('mkdtemp', [normalized]),
    onNativeShard: (native) => native.mkdtemp(normalized, wantBuffer),
    onNativeUnavailable: () => fsPromises.mkdtemp(normalized, { encoding: wantBuffer ? 'buffer' : 'utf8' }),
  });
  return formatStringOrBuffer(res, encoding);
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
    onProvider: (provider) => {
      const fn = typeof provider.rm === 'function' ? provider.rm.bind(provider) : fsPromises.rm;
      return fn(normalized, { recursive, force, maxRetries: 0, retryDelay });
    },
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
          await new Promise((resolve, reject) => {
            const onAbort = () => {
              clearTimeout(timer);
              reject(createAbortError(signal));
            };
            const timer = setTimeout(() => {
              if (signal) signal.removeEventListener('abort', onAbort);
              resolve();
            }, retryDelay);
            if (signal) {
              if (signal.aborted) {
                clearTimeout(timer);
                reject(createAbortError(signal));
                return;
              }
              signal.addEventListener('abort', onAbort, { once: true });
            }
          });
        }
        if (signal && signal.aborted) {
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
  validateUint32Id,
  toUnixSeconds,
};
