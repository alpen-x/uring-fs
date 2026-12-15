'use strict';

const fsConstants = require('node:fs').constants;
const fsPromises = require('node:fs/promises');
const pathModule = require('node:path');
const { RESOLVE_BENEATH, RESOLVE_NO_MAGICLINKS } = require('./constants');
const {
  normalizePath,
  validateAbortSignal,
  validateResolveFlags,
  createAbortError,
  createErrnoError,
  createBatchErrnoError,
  attachCallerStack,
  wrapWithAbortSignal,
} = require('./validators');
const {
  getNative,
  selectExecutionBackend,
  executeBackendOp,
  isShardPoolAvailable,
} = require('./backend');
const { UringStats } = require('./stats');
const { UringDirent, DT_DIR } = require('./dirent');
const { UringFileHandle } = require('./file_handle');
const { open } = require('./ops_read');
const { stat, lstat } = require('./ops_meta');
const { statBeneath, lstatBeneath } = require('./ops_beneath');

const MAX_NATIVE_BATCH_ITEMS = 65536;
const STAT_PACKED_STRIDE = 16;

function formatEntryName(name, encoding) {
  if (encoding === 'buffer') {
    return Buffer.isBuffer(name) ? name : Buffer.from(name, 'utf8');
  }
  if (!encoding || encoding === 'utf8' || encoding === 'utf-8') {
    return Buffer.isBuffer(name) ? name.toString('utf8') : name;
  }
  const buf = Buffer.isBuffer(name) ? name : Buffer.from(name, 'utf8');
  return buf.toString(encoding);
}

function parseReaddirOptions(options) {
  let encoding = 'utf8';
  let withFileTypes = false;
  let recursive = false;
  let withStat = false;
  let bigint = false;
  let signal;
  if (typeof options === 'string') {
    encoding = options;
  } else if (options && typeof options === 'object') {
    if (options.encoding !== undefined && options.encoding !== null) {
      encoding = options.encoding;
    }
    withFileTypes = Boolean(options.withFileTypes);
    recursive = Boolean(options.recursive);
    withStat = Boolean(options.stat);
    bigint = Boolean(options.bigint);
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
  return { encoding, withFileTypes, recursive, withStat, bigint, signal };
}

function unpackStatBatch(packed, paths, bigint, throwOnError, callerFn) {
  const out = new Array(paths.length);
  for (let i = 0; i < paths.length; i++) {
    const base = i * STAT_PACKED_STRIDE;
    if (packed[base] < 0) {
      if (throwOnError) {
        throw attachCallerStack(createBatchErrnoError(packed[base], packed[base + 1], paths[i]), callerFn);
      }
      out[i] = null;
    } else {
      out[i] = UringStats.fromPacked(packed, base, bigint);
    }
  }
  return out;
}

async function statFilesCore(paths, isLstat, options, callerFn) {
  if (!Array.isArray(paths)) {
    const err = new TypeError('The "paths" argument must be an Array.');
    err.code = 'ERR_INVALID_ARG_TYPE';
    throw err;
  }
  const opts = options && typeof options === 'object' ? options : {};
  const signal = opts.signal;
  validateAbortSignal(signal);
  if (signal && signal.aborted) {
    throw createAbortError(signal);
  }
  if (paths.length === 0) {
    return [];
  }

  const bigint = Boolean(opts.bigint);
  const throwOnError = opts.throwOnError !== false;
  const beneathRoot = opts.beneath;
  const normalized = paths.map(normalizePath);
  const backend = selectExecutionBackend(opts);
  const native = getNative();

  const canUseNativeBeneath = !(beneathRoot instanceof UringFileHandle && beneathRoot._backend !== 'io_uring');
  if (!signal && backend.type === 'io_uring' && isShardPoolAvailable() && canUseNativeBeneath) {
    const runChunks = async (dirFd, resolveFlags) => {
      const results = new Array(normalized.length);
      for (let start = 0; start < normalized.length; start += MAX_NATIVE_BATCH_ITEMS) {
        const chunk = normalized.length <= MAX_NATIVE_BATCH_ITEMS
          ? normalized
          : normalized.slice(start, start + MAX_NATIVE_BATCH_ITEMS);
        const packed = dirFd !== undefined
          ? await native.statFilesBatch(chunk, isLstat, dirFd, resolveFlags)
          : await native.statFilesBatch(chunk, isLstat);
        const decoded = unpackStatBatch(packed, chunk, bigint, throwOnError, callerFn);
        for (let i = 0; i < decoded.length; i++) {
          results[start + i] = decoded[i];
        }
      }
      return results;
    };

    try {
      if (beneathRoot !== undefined) {
        const resolveFlags = validateResolveFlags(opts.resolve, RESOLVE_BENEATH | RESOLVE_NO_MAGICLINKS);
        if (beneathRoot instanceof UringFileHandle) {
          return await beneathRoot._withBorrowedDescriptor(undefined, (fd) => {
            if (typeof fd !== 'number' || !Number.isInteger(fd) || fd < 0) {
              throw createErrnoError('EBADF', 'openat2');
            }
            return runChunks(fd, resolveFlags);
          });
        }
        const dirFh = await open(beneathRoot, fsConstants.O_RDONLY | fsConstants.O_DIRECTORY);
        try {
          return await dirFh._withBorrowedDescriptor(undefined, (fd) => runChunks(fd, resolveFlags));
        } finally {
          await dirFh.close();
        }
      }
      return await runChunks(undefined, undefined);
    } catch (err) {
      throw attachCallerStack(err, callerFn);
    }
  }

  const singleStat = (p) => (
    beneathRoot !== undefined
      ? (isLstat ? lstatBeneath(beneathRoot, p, opts) : statBeneath(beneathRoot, p, opts))
      : (isLstat ? lstat(p, opts) : stat(p, opts))
  );

  return await Promise.all(normalized.map(async (p) => {
    try {
      const res = await singleStat(p);
      return res instanceof UringStats ? res : new UringStats(res, bigint);
    } catch (err) {
      if (!throwOnError && (!err || err.name !== 'AbortError')) {
        return null;
      }
      throw err;
    }
  }));
}

async function statFiles(paths, options) {
  try {
    return await statFilesCore(paths, false, options, statFiles);
  } catch (err) {
    throw attachCallerStack(err, statFiles);
  }
}

async function lstatFiles(paths, options) {
  try {
    return await statFilesCore(paths, true, options, lstatFiles);
  } catch (err) {
    throw attachCallerStack(err, lstatFiles);
  }
}

async function readdirFallback(rootPath, opts, readDirLevelFn, lstatEntryFn) {
  const { encoding, withFileTypes, recursive, withStat, bigint } = opts;
  const wantDirents = withFileTypes || withStat;
  const results = [];
  const queue = [''];

  while (queue.length > 0) {
    if (opts.signal?.aborted) {
      throw createAbortError(opts.signal);
    }
    const rel = queue.shift();
    const curDir = rel === '' ? rootPath : pathModule.join(rootPath, rel);
    const levelDirents = await readDirLevelFn(curDir);

    let levelStats = null;
    if (withStat && levelDirents.length > 0) {
      levelStats = await Promise.all(levelDirents.map(async (d) => {
        try {
          const raw = await lstatEntryFn(pathModule.join(curDir, d.name), bigint);
          return raw instanceof UringStats ? raw : new UringStats(raw, bigint);
        } catch {
          return null;
        }
      }));
    }

    for (let i = 0; i < levelDirents.length; i++) {
      const d = levelDirents[i];
      const st = levelStats ? levelStats[i] : undefined;
      if (wantDirents) {
        const entryName = formatEntryName(d.name, encoding);
        const dirent = UringDirent.fromNativeDirent({
          name: entryName,
          isFile: () => d.isFile(),
          isDirectory: () => d.isDirectory(),
          isSymbolicLink: () => d.isSymbolicLink(),
          isFIFO: () => d.isFIFO(),
          isCharacterDevice: () => d.isCharacterDevice(),
          isBlockDevice: () => d.isBlockDevice(),
          isSocket: () => d.isSocket(),
        }, curDir, st);
        results.push(dirent);
      } else {
        const fullRel = rel === '' ? d.name : pathModule.join(rel, d.name);
        results.push(formatEntryName(fullRel, encoding));
      }

      if (recursive && !d.isSymbolicLink() && d.isDirectory()) {
        queue.push(rel === '' ? d.name : pathModule.join(rel, d.name));
      }
    }
  }
  return results;
}

async function readdir(dirPath, options) {
  const normalized = normalizePath(dirPath);
  const parsed = parseReaddirOptions(options);
  const { encoding, withFileTypes, recursive, withStat, bigint, signal } = parsed;
  const wantDirents = withFileTypes || withStat;
  const wantBufferNames = encoding === 'buffer';
  const backendOpts = typeof options === 'object' ? options : undefined;

  return executeBackendOp({
    options: backendOpts,
    signal,
    callerFn: readdir,
    onProvider: (provider) => readdirFallback(
      normalized,
      parsed,
      async (dir) => {
        const fn = typeof provider.readdir === 'function' ? provider.readdir.bind(provider) : fsPromises.readdir;
        return await fn(dir, { withFileTypes: true });
      },
      (p, useBig) => (typeof provider.lstat === 'function'
        ? provider.lstat(p, useBig ? { bigint: true } : undefined)
        : fsPromises.lstat(p, useBig ? { bigint: true } : undefined))
    ),
    onWorker: (pool) => readdirFallback(
      normalized,
      parsed,
      async (dir) => {
        const rawList = await pool.exec('readdir', [dir]);
        return rawList.map((r) => new UringDirent(r.name, dir, r.dType));
      },
      (p, useBig) => pool.exec('lstat', [p]).then((raw) => new UringStats(raw, useBig))
    ),
    onNative: async (native) => {
      if (!isShardPoolAvailable()) {
        return await readdirFallback(
          normalized,
          parsed,
          (dir) => fsPromises.readdir(dir, { withFileTypes: true }),
          (p, useBig) => fsPromises.lstat(p, useBig ? { bigint: true } : undefined)
        );
      }
      const res = await wrapWithAbortSignal(
        native.readdirBatch(normalized, withFileTypes, withStat, recursive, wantBufferNames),
        signal
      );
      const { dtypes, stats } = res;
      const names = res.namesPacked !== null && res.namesPacked !== undefined
        ? res.namesPacked.split('\0')
        : res.names;
      const parentRels = res.parentRelsPacked !== null && res.parentRelsPacked !== undefined
        ? res.parentRelsPacked.split('\0')
        : res.parentRels;
      if (!wantDirents) {
        if (!wantBufferNames && encoding !== 'utf8' && encoding !== 'utf-8') {
          return names.map((n) => formatEntryName(n, encoding));
        }
        return names;
      }
      const out = new Array(names.length);
      for (let i = 0; i < names.length; i++) {
        const parentPath = parentRels && parentRels[i]
          ? pathModule.join(normalized, parentRels[i])
          : normalized;
        const entryName = (!wantBufferNames && encoding !== 'utf8' && encoding !== 'utf-8')
          ? formatEntryName(names[i], encoding)
          : names[i];
        let entryStats;
        if (withStat) {
          const base = i * STAT_PACKED_STRIDE;
          entryStats = stats[base] < 0 ? null : UringStats.fromPacked(stats, base, bigint);
        }
        out[i] = new UringDirent(entryName, parentPath, dtypes[i], entryStats);
      }
      return out;
    },
  });
}

module.exports = {
  statFiles,
  lstatFiles,
  readdir,
};
