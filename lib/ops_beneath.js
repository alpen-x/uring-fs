'use strict';

const fs = require('node:fs');
const fsPromises = require('node:fs/promises');
const pathModule = require('node:path');
const {
  RESOLVE_NO_XDEV,
  RESOLVE_NO_SYMLINKS,
  RESOLVE_BENEATH,
  RESOLVE_IN_ROOT,
} = require('./constants');
const {
  normalizePath,
  validateEncoding,
  validateAbortSignal,
  validateBufferOrView,
  toByteView,
  parseEncodingAndSignal,
  parseOpenFlags,
  parseWriteFlags,
  parseFileMode,
  validateResolveFlags,
  createErrnoError,
  attachCallerStack,
} = require('./validators');
const {
  getNative,
  selectExecutionBackend,
  executeBackendOp,
  withProviderHandle,
  isNativeFastPath,
} = require('./backend');
const { UringFileHandle } = require('./file_handle');
const { UringStats } = require('./stats');

const DEFAULT_RESOLVE_FLAGS = RESOLVE_BENEATH | 0x02; // RESOLVE_BENEATH | RESOLVE_NO_MAGICLINKS
const MAX_SYMLINK_HOPS = 40;

function isUringHandle(val) {
  return val instanceof UringFileHandle;
}

function isWithinRoot(candidate, root) {
  if (candidate === root) return true;
  const prefix = root.endsWith(pathModule.sep) ? root : root + pathModule.sep;
  return candidate.startsWith(prefix);
}

async function resolveFallbackBeneathPath(provider, rawRoot, rawRelPath, resolveFlags, {
  followFinalSymlink = true,
  isOPath = false,
} = {}) {
  const rootAbs = pathModule.resolve(rawRoot);
  const rootSt = await provider.stat(rootAbs);
  if (!rootSt.isDirectory()) {
    throw createErrnoError('ENOTDIR', 'openat2', rootAbs);
  }
  const canonicalRoot = typeof provider.realpath === 'function'
    ? await provider.realpath(rootAbs)
    : rootAbs;

  const isInRoot = (resolveFlags & RESOLVE_IN_ROOT) !== 0;
  const isBeneath = (resolveFlags & RESOLVE_BENEATH) !== 0;
  const noSymlinks = (resolveFlags & RESOLVE_NO_SYMLINKS) !== 0;
  const noXdev = (resolveFlags & RESOLVE_NO_XDEV) !== 0;

  if (isBeneath && pathModule.isAbsolute(rawRelPath)) {
    throw createErrnoError('EXDEV', 'openat2', rawRelPath);
  }

  let current = canonicalRoot;
  let queue = rawRelPath.split(/[/\\]+/).filter((s) => s.length > 0 && s !== '.');
  let hops = 0;

  for (let i = 0; i < queue.length; i++) {
    const seg = queue[i];
    const isLast = i === queue.length - 1;
    if (seg === '..') {
      if (current === canonicalRoot) {
        if (isBeneath) {
          throw createErrnoError('EXDEV', 'openat2', rawRelPath);
        }
        continue;
      }
      const parent = pathModule.dirname(current);
      if (isBeneath && !isWithinRoot(parent, canonicalRoot)) {
        throw createErrnoError('EXDEV', 'openat2', rawRelPath);
      }
      current = isWithinRoot(parent, canonicalRoot) ? parent : canonicalRoot;
      continue;
    }

    const next = pathModule.join(current, seg);
    if ((isBeneath || isInRoot) && !isWithinRoot(next, canonicalRoot)) {
      throw createErrnoError('EXDEV', 'openat2', rawRelPath);
    }

    let lst = null;
    try {
      lst = typeof provider.lstat === 'function'
        ? await provider.lstat(next)
        : await provider.stat(next);
    } catch (err) {
      if (err && err.code === 'ENOENT' && isLast) {
        return next;
      }
      throw err;
    }

    if (noXdev && lst.dev !== rootSt.dev) {
      throw createErrnoError('EXDEV', 'openat2', rawRelPath);
    }

    if (lst.isSymbolicLink()) {
      if (isLast && !followFinalSymlink && isOPath) {
        return next;
      }
      if (noSymlinks || (isLast && !followFinalSymlink)) {
        throw createErrnoError('ELOOP', 'openat2', rawRelPath);
      }
      if (++hops > MAX_SYMLINK_HOPS) {
        throw createErrnoError('ELOOP', 'openat2', rawRelPath);
      }
      if (typeof provider.readlink !== 'function') {
        throw createErrnoError('ELOOP', 'openat2', rawRelPath);
      }
      const target = await provider.readlink(next);
      if (pathModule.isAbsolute(target)) {
        if (isBeneath) {
          throw createErrnoError('EXDEV', 'openat2', rawRelPath);
        }
        current = canonicalRoot;
        const targetParts = target.split(/[/\\]+/).filter((s) => s.length > 0 && s !== '.');
        queue = [...targetParts, ...queue.slice(i + 1)];
        i = -1;
        continue;
      }
      const targetParts = target.split(/[/\\]+/).filter((s) => s.length > 0 && s !== '.');
      queue = [...targetParts, ...queue.slice(i + 1)];
      i = -1;
      continue;
    }

    current = next;
  }

  return current;
}

function parseOptimisticSizeOption(options) {
  if (!options || typeof options !== 'object' || options.optimisticReadSize === undefined) {
    return undefined;
  }
  const val = options.optimisticReadSize;
  if (typeof val !== 'number' || !Number.isSafeInteger(val) || val < 0) {
    const err = new TypeError('The "optimisticReadSize" option must be a non-negative safe integer.');
    err.code = 'ERR_INVALID_ARG_VALUE';
    throw err;
  }
  return val;
}

async function openBeneath(rootDirOrFh, relPath, flags = 'r', mode = 0o666, options = {}) {
  let flagVal = flags;
  let modeVal = mode;
  let opts = options;
  if (typeof flagVal === 'object' && flagVal !== null) {
    opts = flagVal;
    flagVal = opts.flag ?? 'r';
    modeVal = opts.mode ?? 0o666;
  } else if (typeof modeVal === 'object' && modeVal !== null) {
    opts = modeVal;
    modeVal = opts.mode ?? 0o666;
  }
  const normalizedRel = normalizePath(relPath);
  const numericFlags = parseOpenFlags(flagVal);
  const numericMode = parseFileMode(modeVal);
  const signal = opts && opts.signal;
  const resolveFlags = validateResolveFlags(opts && opts.resolve, DEFAULT_RESOLVE_FLAGS);
  const followFinalSymlink = (numericFlags & fs.constants.O_NOFOLLOW) === 0;

  if (isUringHandle(rootDirOrFh)) {
    const backend = selectExecutionBackend(opts);
    return rootDirOrFh._withBorrowedDescriptor(signal, async (fd, rootPath) => {
      const displayPath = pathModule.resolve(rootPath, normalizedRel.replace(/^[/\\]+/, ''));
      if (backend.type === 'io_uring') {
        const desc = await getNative().openHandleBeneath(fd, normalizedRel, numericFlags, numericMode, resolveFlags);
        return new UringFileHandle('io_uring', displayPath, numericFlags, numericMode, desc, null);
      }
      const target = await resolveFallbackBeneathPath(fsPromises, rootPath, normalizedRel, resolveFlags, { followFinalSymlink });
      const nh = await fsPromises.open(target, numericFlags, numericMode);
      return new UringFileHandle('fs', target, numericFlags, numericMode, null, nh);
    }).catch((err) => {
      throw attachCallerStack(err, openBeneath);
    });
  }

  const rootPath = normalizePath(rootDirOrFh);
  const displayPath = pathModule.resolve(rootPath, normalizedRel.replace(/^[/\\]+/, ''));
  return executeBackendOp({
    options: opts,
    signal,
    callerFn: openBeneath,
    onProvider: async (provider) => {
      const target = await resolveFallbackBeneathPath(provider, rootPath, normalizedRel, resolveFlags, { followFinalSymlink });
      const openFn = typeof provider.open === 'function' ? provider.open.bind(provider) : fsPromises.open;
      const nh = await openFn(target, numericFlags, numericMode);
      return new UringFileHandle('provider', target, numericFlags, numericMode, null, nh);
    },
    onWorker: async () => {
      const target = await resolveFallbackBeneathPath(fsPromises, rootPath, normalizedRel, resolveFlags, { followFinalSymlink });
      const nh = await fsPromises.open(target, numericFlags, numericMode);
      return new UringFileHandle('fs', target, numericFlags, numericMode, null, nh);
    },
    onNative: async (native) => {
      const desc = await native.openHandleBeneath(rootPath, normalizedRel, numericFlags, numericMode, resolveFlags);
      return new UringFileHandle('io_uring', displayPath, numericFlags, numericMode, desc, null);
    },
  });
}

async function readFileBeneath(rootDirOrFh, relPath, options) {
  const { encoding, signal } = parseEncodingAndSignal(options);
  const normalizedRel = normalizePath(relPath);
  const opts = typeof options === 'object' && options !== null ? options : {};
  const resolveFlags = validateResolveFlags(opts.resolve, DEFAULT_RESOLVE_FLAGS);
  const optSize = parseOptimisticSizeOption(opts);

  if (isUringHandle(rootDirOrFh)) {
    const backend = selectExecutionBackend(opts);
    const data = await rootDirOrFh._withBorrowedDescriptor(signal, async (fd, rootPath) => {
      if (backend.type === 'io_uring') {
        return optSize !== undefined
          ? getNative().readFileBeneath(fd, normalizedRel, resolveFlags, optSize)
          : getNative().readFileBeneath(fd, normalizedRel, resolveFlags);
      }
      const target = await resolveFallbackBeneathPath(fsPromises, rootPath, normalizedRel, resolveFlags);
      return fsPromises.readFile(target);
    }).catch((err) => {
      throw attachCallerStack(err, readFileBeneath);
    });
    return encoding && Buffer.isBuffer(data) ? data.toString(encoding) : data;
  }

  const rootPath = normalizePath(rootDirOrFh);
  const data = await executeBackendOp({
    options: opts,
    signal,
    callerFn: readFileBeneath,
    onProvider: async (provider) => {
      const target = await resolveFallbackBeneathPath(provider, rootPath, normalizedRel, resolveFlags);
      return provider.readFile(target);
    },
    onWorker: async (pool) => {
      const target = await resolveFallbackBeneathPath(fsPromises, rootPath, normalizedRel, resolveFlags);
      return pool.exec('readFile', [target, null]);
    },
    onNative: (native) => (
      optSize !== undefined
        ? native.readFileBeneath(rootPath, normalizedRel, resolveFlags, optSize)
        : native.readFileBeneath(rootPath, normalizedRel, resolveFlags)
    ),
  });
  return encoding && Buffer.isBuffer(data) ? data.toString(encoding) : data;
}

async function writeFileBeneath(rootDirOrFh, relPath, data, options = {}) {
  const normalizedRel = normalizePath(relPath);
  let encoding = 'utf8';
  let mode = 0o666;
  let flag = 'w';
  let flush = false;
  let signal;
  let resolve;
  if (typeof options === 'string') {
    encoding = options;
  } else if (options && typeof options === 'object') {
    encoding = options.encoding ?? 'utf8';
    mode = options.mode ?? 0o666;
    flag = options.flag ?? 'w';
    flush = Boolean(options.flush);
    signal = options.signal;
    resolve = options.resolve;
  }
  validateEncoding(encoding);
  validateAbortSignal(signal);
  const numericFlags = parseWriteFlags(flag);
  const numericMode = parseFileMode(mode);
  const resolveFlags = validateResolveFlags(resolve, DEFAULT_RESOLVE_FLAGS);
  const opts = typeof options === 'object' ? options : undefined;

  let payload = data;
  if (typeof payload !== 'string') {
    validateBufferOrView(payload, 'data');
    payload = toByteView(payload);
  } else if (encoding !== 'utf8' && encoding !== 'utf-8') {
    payload = Buffer.from(payload, encoding);
  }

  if (isUringHandle(rootDirOrFh)) {
    const backend = selectExecutionBackend(opts);
    return rootDirOrFh._withBorrowedDescriptor(signal, async (fd, rootPath) => {
      if (backend.type === 'io_uring') {
        return getNative().writeFileBeneath(fd, normalizedRel, payload, numericFlags, numericMode, flush, resolveFlags);
      }
      const target = await resolveFallbackBeneathPath(fsPromises, rootPath, normalizedRel, resolveFlags);
      return withProviderHandle(fsPromises, target, numericFlags, numericMode, signal, 'writeFileBeneath', async (fh) => {
        await fh.writeFile(payload);
        if (flush) await fh.sync();
      });
    }).catch((err) => {
      throw attachCallerStack(err, writeFileBeneath);
    });
  }

  const rootPath = normalizePath(rootDirOrFh);
  return executeBackendOp({
    options: opts,
    signal,
    callerFn: writeFileBeneath,
    onProvider: async (provider) => {
      const target = await resolveFallbackBeneathPath(provider, rootPath, normalizedRel, resolveFlags);
      if (flush) {
        await withProviderHandle(provider, target, numericFlags, numericMode, signal, 'writeFileBeneath', async (fh) => {
          await fh.writeFile(payload);
          await fh.sync();
        });
        return;
      }
      await provider.writeFile(target, payload, { mode: numericMode, flag: numericFlags, signal });
    },
    onWorker: async (pool) => {
      const target = await resolveFallbackBeneathPath(fsPromises, rootPath, normalizedRel, resolveFlags);
      return pool.exec('writeFile', [target, payload, { mode: numericMode, flag: numericFlags, flush }]);
    },
    onNative: (native) => native.writeFileBeneath(rootPath, normalizedRel, payload, numericFlags, numericMode, flush, resolveFlags),
  });
}

async function statBeneathCore(rootDirOrFh, relPath, isLstat, options = {}) {
  const normalizedRel = normalizePath(relPath);
  const opts = options && typeof options === 'object' ? options : {};
  const signal = opts.signal;
  const bigint = Boolean(opts.bigint);
  const resolveFlags = validateResolveFlags(opts.resolve, DEFAULT_RESOLVE_FLAGS);
  const callerFn = isLstat ? lstatBeneath : statBeneath;

  const wrap = (raw) => new UringStats(raw, bigint);
  if (isUringHandle(rootDirOrFh)) {
    const backend = selectExecutionBackend(opts);
    const raw = await rootDirOrFh._withBorrowedDescriptor(signal, async (fd, rootPath) => {
      if (backend.type === 'io_uring') {
        return getNative().statBeneath(fd, normalizedRel, isLstat, resolveFlags);
      }
      const target = await resolveFallbackBeneathPath(fsPromises, rootPath, normalizedRel, resolveFlags, {
        followFinalSymlink: !isLstat,
        isOPath: true,
      });
      return isLstat ? fsPromises.lstat(target) : fsPromises.stat(target);
    }).catch((err) => {
      throw attachCallerStack(err, callerFn);
    });
    return wrap(raw);
  }

  const rootPath = normalizePath(rootDirOrFh);
  const raw = await executeBackendOp({
    options: opts,
    signal,
    callerFn,
    onProvider: async (provider) => {
      const target = await resolveFallbackBeneathPath(provider, rootPath, normalizedRel, resolveFlags, {
        followFinalSymlink: !isLstat,
        isOPath: true,
      });
      return isLstat ? provider.lstat(target) : provider.stat(target);
    },
    onWorker: async (pool) => {
      const target = await resolveFallbackBeneathPath(fsPromises, rootPath, normalizedRel, resolveFlags, {
        followFinalSymlink: !isLstat,
        isOPath: true,
      });
      return pool.exec(isLstat ? 'lstat' : 'stat', [target]);
    },
    onNative: (native) => native.statBeneath(rootPath, normalizedRel, isLstat, resolveFlags),
  });
  return wrap(raw);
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
  resolveFallbackBeneathPath,
};
