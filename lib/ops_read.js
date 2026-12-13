'use strict';

const fsConstants = require('node:fs').constants;
const fsPromises = require('node:fs/promises');
const {
  normalizePath,
  validateNonNegInt,
  validatePosition,
  validateAbortSignal,
  validateBuffersArray,
  toByteView,
  parseEncodingAndSignal,
  parseOpenFlags,
  createAbortError,
  createErrnoError,
  createBatchErrnoError,
  createCallerRejectHandler,
  attachCallerStack,
  parseBatchRanges,
} = require('./validators');
const { MAX_IO_CHUNK, isNativeFastPath, isShardPoolAvailable, getNative, selectExecutionBackend, executeBackendOp, withProviderHandle } = require('./backend');
const { stat } = require('./ops_meta');
const { UringFileHandle } = require('./file_handle');
const { readFileBeneath } = require('./ops_beneath');
const { RESOLVE_BENEATH, RESOLVE_NO_MAGICLINKS } = require('./constants');
const { validateResolveFlags } = require('./validators');

const REJECT_READ_FILE = createCallerRejectHandler(readFile);
const SHARD_AUTO_BATCH_THRESHOLD = 4;
const MAX_NATIVE_BATCH_ITEMS = 65536;
let pendingReadQueue = [];
let readFlushScheduled = false;

function parseOptimisticReadSize(options) {
  if (!options || typeof options !== 'object' || options.optimisticReadSize === undefined || options.optimisticReadSize === null) {
    return undefined;
  }
  if (
    typeof options.optimisticReadSize !== 'number' ||
    !Number.isSafeInteger(options.optimisticReadSize) ||
    options.optimisticReadSize < 0
  ) {
    const err = new TypeError('The "optimisticReadSize" option must be a non-negative safe integer.');
    err.code = 'ERR_INVALID_ARG_VALUE';
    throw err;
  }
  return Math.min(options.optimisticReadSize, MAX_IO_CHUNK);
}

function decodeReadSlab(slabs, meta, idx, utf8OrEncoding, filePath, isolateBuffer = true) {
  const base = idx * 3;
  const s = meta[base];
  if (s < 0) {
    throw createBatchErrnoError(s, meta[base + 1], filePath);
  }
  const off = meta[base + 1];
  const len = meta[base + 2];
  if (len === 0) {
    return utf8OrEncoding ? '' : Buffer.alloc(0);
  }
  const slab = slabs[s];
  if (utf8OrEncoding) {
    return slab.toString(typeof utf8OrEncoding === 'string' ? utf8OrEncoding : 'utf8', off, off + len);
  }
  if (isolateBuffer) {
    const out = Buffer.allocUnsafeSlow(len);
    slab.copy(out, 0, off, off + len);
    return out;
  }
  return slab.subarray(off, off + len);
}

function flushPendingReads() {
  const queue = pendingReadQueue;
  pendingReadQueue = [];
  readFlushScheduled = false;

  if (!isNativeFastPath() || !isShardPoolAvailable()) {
    for (let i = 0; i < queue.length; i++) {
      const it = queue[i];
      readFile(it.path, it.utf8 ? 'utf8' : undefined).then(it.resolve, it.reject);
    }
    return;
  }

  const native = getNative();
  if (queue.length < SHARD_AUTO_BATCH_THRESHOLD) {
    for (let i = 0; i < queue.length; i++) {
      const it = queue[i];
      try {
        native.readFile(it.path).then(
          (buf) => it.resolve(it.utf8 ? buf.toString('utf8') : buf),
          it.reject
        );
      } catch (err) {
        it.reject(err);
      }
    }
    return;
  }

  for (let start = 0; start < queue.length; start += MAX_NATIVE_BATCH_ITEMS) {
    const end = Math.min(start + MAX_NATIVE_BATCH_ITEMS, queue.length);
    const chunkLen = end - start;
    const paths = new Array(chunkLen);
    for (let i = 0; i < chunkLen; i++) {
      paths[i] = queue[start + i].path;
    }
    try {
      native.readFilesBatch(paths).then(
        ({ slabs, meta }) => {
          for (let i = 0; i < chunkLen; i++) {
            const it = queue[start + i];
            try {
              it.resolve(decodeReadSlab(slabs, meta, i, it.utf8, it.path, true));
            } catch (err) {
              it.reject(err);
            }
          }
        },
        (err) => {
          for (let i = 0; i < chunkLen; i++) {
            queue[start + i].reject(err);
          }
        }
      );
    } catch (err) {
      for (let i = 0; i < chunkLen; i++) {
        queue[start + i].reject(err);
      }
    }
  }
}

function readFile(filePath, options) {
  try {
    const isSimpleEncoding = options === undefined || options === 'utf8' || options === 'utf-8';
    if (isSimpleEncoding && typeof filePath === 'string' && filePath.indexOf('\0') === -1 && isNativeFastPath()) {
      if (isShardPoolAvailable()) {
        return new Promise((resolve, reject) => {
          pendingReadQueue.push({ path: filePath, utf8: options !== undefined, resolve, reject });
          if (!readFlushScheduled) {
            readFlushScheduled = true;
            queueMicrotask(flushPendingReads);
          }
        }).catch(REJECT_READ_FILE);
      }
      const p = getNative().readFile(filePath);
      return (options !== undefined ? p.then((b) => b.toString('utf8')) : p).catch(REJECT_READ_FILE);
    }
    const { encoding, signal } = parseEncodingAndSignal(options);
    const optimisticReadSize = parseOptimisticReadSize(options);

    const normalized = normalizePath(filePath);
    const p = executeBackendOp({
      options,
      signal,
      callerFn: readFile,
      onProvider: (provider) =>
        provider.readFile(normalized, encoding ? { encoding, signal } : (signal ? { signal } : undefined)),
      onWorker: (pool) => pool.exec('readFile', [normalized, encoding], encoding),
      onNative: (native) =>
        optimisticReadSize !== undefined
          ? native.readFile(normalized, optimisticReadSize)
          : native.readFile(normalized),
    });

    if (!encoding) {
      return p;
    }
    return p.then((res) => (Buffer.isBuffer(res) ? res.toString(encoding) : res));
  } catch (err) {
    return Promise.reject(err);
  }
}

async function readAt(filePath, offset, length, options) {
  validateNonNegInt(offset, 'offset');
  validateNonNegInt(length, 'length');

  const { encoding, signal } = parseEncodingAndSignal(options);
  const normalized = normalizePath(filePath);
  const opts = typeof options === 'object' ? options : undefined;

  const res = await executeBackendOp({
    options: opts,
    signal,
    callerFn: readAt,
    onProvider: async (provider) => {
      if (typeof provider.open === 'function') {
        return await withProviderHandle(provider, normalized, 'r', undefined, signal, 'readAt', async (fh) => {
          if (length === 0) {
            if (typeof fh.stat === 'function') {
              const st = await fh.stat();
              if (st && typeof st.isDirectory === 'function' && st.isDirectory()) {
                throw createErrnoError('EISDIR', 'read', normalized);
              }
            }
            await fh.read(Buffer.alloc(1), 0, 0, offset);
            return Buffer.alloc(0);
          }
          const buf = Buffer.allocUnsafe(length);
          const { bytesRead } = await fh.read(buf, 0, length, offset);
          return bytesRead < length ? buf.subarray(0, bytesRead) : buf;
        });
      }
      const fullBuf = await provider.readFile(normalized);
      const rawBuf = Buffer.isBuffer(fullBuf) ? fullBuf : Buffer.from(String(fullBuf));
      return rawBuf.subarray(Math.min(offset, rawBuf.length), Math.min(offset + length, rawBuf.length));
    },
    onWorker: (pool) => pool.exec('readAt', [normalized, offset, length]),
    onNative: (native) => native.readAt(normalized, offset, length),
  });

  return encoding && Buffer.isBuffer(res) ? res.toString(encoding) : res;
}

async function readBatchAt(filePath, ranges, options = {}) {
  const { encoding, signal } = parseEncodingAndSignal(options);

  const normalizedRanges = parseBatchRanges(ranges);
  if (normalizedRanges.length === 0) {
    await readAt(filePath, 0, 0, options);
    return [];
  }

  const normalized = normalizePath(filePath);
  const opts = typeof options === 'object' ? options : undefined;
  let customBatchResult = false;

  const slices = await executeBackendOp({
    options: opts,
    signal,
    callerFn: readBatchAt,
    onProvider: async (provider) => {
      if (typeof provider.readBatchAt === 'function') {
        customBatchResult = true;
        return await provider.readBatchAt(normalized, normalizedRanges, options);
      }
      if (provider !== fsPromises && typeof provider.open !== 'function') {
        const fullBuf = await provider.readFile(normalized);
        const buf = Buffer.isBuffer(fullBuf) ? fullBuf : Buffer.from(fullBuf);
        return normalizedRanges.map(({ offset, length }) => buf.subarray(offset, offset + length));
      }
      return await withProviderHandle(provider, normalized, 'r', undefined, signal, 'readBatchAt', async (fh) => {
        if (normalizedRanges.some((r) => r.length === 0) && typeof fh.stat === 'function') {
          const st = await fh.stat();
          if (st && typeof st.isDirectory === 'function' && st.isDirectory()) {
            throw createErrnoError('EISDIR', 'read', normalized);
          }
        }
        const results = [];
        for (const { offset, length } of normalizedRanges) {
          if (signal && signal.aborted) throw createAbortError(signal);
          if (length === 0) {
            results.push(Buffer.alloc(0));
            continue;
          }
          const buf = Buffer.allocUnsafe(length);
          const { bytesRead } = await fh.read(buf, 0, length, offset);
          results.push(bytesRead < length ? buf.subarray(0, bytesRead) : buf);
        }
        return results;
      });
    },
    onWorker: (pool) => pool.exec('readBatchAt', [normalized, normalizedRanges]),
    onNative: (native) =>
      native.readBatchAt(
        normalized,
        normalizedRanges.map((r) => r.offset),
        normalizedRanges.map((r) => r.length)
      ),
  });

  if (customBatchResult || !encoding) {
    return slices;
  }
  return slices.map((b) => (Buffer.isBuffer(b) ? b.toString(encoding) : b));
}

async function readv(filePath, buffers, position = null, options = {}) {
  let pos = position;
  let opts = options;
  if (typeof pos === 'object' && pos !== null) {
    opts = pos;
    pos = null;
  }
  validateBuffersArray(buffers);
  pos = validatePosition(pos, 0);

  const signal = opts?.signal;
  validateAbortSignal(signal);
  if (signal && signal.aborted) {
    throw createAbortError(signal);
  }
  const normalized = normalizePath(filePath);

  if (buffers.length === 0) {
    selectExecutionBackend(opts);
    return { bytesRead: 0, buffers };
  }

  const totalBytesToRead = buffers.reduce((acc, b) => acc + b.byteLength, 0);

  return await executeBackendOp({
    options: opts,
    signal,
    callerFn: readv,
    onProvider: async (provider) => {
      if (typeof provider.readv === 'function') {
        return await provider.readv(normalized, buffers, pos);
      }
      return await withProviderHandle(provider, normalized, 'r', undefined, signal, 'readv', async (fh) => {
        if (totalBytesToRead === 0 && typeof fh.stat === 'function') {
          const st = await fh.stat();
          if (st && typeof st.isDirectory === 'function' && st.isDirectory()) {
            throw createErrnoError('EISDIR', 'read', normalized);
          }
        }
        if (typeof fh.readv === 'function') {
          return await fh.readv(buffers, pos);
        }
        let totalBytes = 0;
        let currentPos = pos !== null && pos >= 0 ? pos : null;
        for (const b of buffers) {
          if (signal && signal.aborted) throw createAbortError(signal);
          const view = toByteView(b);
          const { bytesRead } = await fh.read(view, 0, view.byteLength, currentPos);
          totalBytes += bytesRead;
          if (currentPos !== null) currentPos += bytesRead;
          if (bytesRead < view.byteLength) break;
        }
        return { bytesRead: totalBytes, buffers };
      });
    },
    onWorker: async (pool) => {
      const res = await pool.exec('readv', [normalized, buffers, pos]);
      if (res && res.buffers) {
        for (let i = 0; i < Math.min(buffers.length, res.buffers.length); i++) {
          const src = res.buffers[i];
          const dstView = toByteView(buffers[i]);
          Buffer.from(src.buffer, src.byteOffset, src.byteLength).copy(dstView);
        }
        return { bytesRead: res.bytesRead, buffers };
      }
      return { bytesRead: res, buffers };
    },
    onNative: async (native) => {
      if (totalBytesToRead === 0) {
        const st = await stat(normalized, opts);
        if (st && typeof st.isDirectory === 'function' && st.isDirectory()) {
          throw createErrnoError('EISDIR', 'read', normalized);
        }
      }
      const bytesRead = await native.readv(normalized, buffers.map(toByteView), pos !== null ? pos : -1);
      return { bytesRead, buffers };
    },
  });
}

function attachAbortCleanup(promise, signal, cleanupFn) {
  if (signal) {
    promise.then(
      (res) => {
        if (signal.aborted && res) {
          cleanupFn(res);
        }
      },
      () => {}
    );
  }
  return promise;
}

async function open(filePath, flags = 'r', mode = 0o666, options = {}) {
  let openFlagsStr = flags;
  let fileMode = mode;
  let opts = options;

  if (typeof openFlagsStr === 'object' && openFlagsStr !== null) {
    opts = openFlagsStr;
    openFlagsStr = opts.flags ?? opts.flag ?? 'r';
    fileMode = opts.mode !== undefined ? opts.mode : 0o666;
  } else if (typeof fileMode === 'object' && fileMode !== null) {
    opts = fileMode;
    fileMode = opts.mode !== undefined ? opts.mode : 0o666;
  }

  const numericOpenFlags = parseOpenFlags(openFlagsStr);
  const normalized = normalizePath(filePath);
  const signal = opts?.signal;

  const openFallbackHandle = async (backendType, openFn) => {
    const nodeHandle = await attachAbortCleanup(
      openFn(normalized, openFlagsStr, fileMode),
      signal,
      (fh) => {
        if (typeof fh.close === 'function') fh.close().catch(() => {});
      }
    );
    return new UringFileHandle(backendType, normalized, numericOpenFlags, fileMode, null, nodeHandle);
  };

  return await executeBackendOp({
    options: opts,
    signal,
    callerFn: open,
    onProvider: (provider) => {
      if (provider !== fsPromises && typeof provider.open !== 'function') {
        const err = new Error('ERR_METHOD_NOT_IMPLEMENTED: Custom provider does not implement open');
        err.code = 'ERR_METHOD_NOT_IMPLEMENTED';
        throw err;
      }
      const openFn = typeof provider.open === 'function'
        ? provider.open.bind(provider)
        : fsPromises.open;
      return openFallbackHandle('provider', openFn);
    },
    onWorker: () => openFallbackHandle('worker', fsPromises.open),
    onNative: async (native) => {
      const desc = await attachAbortCleanup(
        native.openHandle(normalized, numericOpenFlags, fileMode),
        signal,
        (d) => native.fhClose(d.fd, d.directSlot).catch(() => {})
      );
      return new UringFileHandle('io_uring', normalized, numericOpenFlags, fileMode, desc, null);
    },
  });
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
    if (!signal && backend.type === 'io_uring' && isShardPoolAvailable()) {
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
        if (beneathRoot instanceof UringFileHandle) {
          return await beneathRoot._withBorrowedDescriptor(undefined, (dirFd) => {
            if (typeof dirFd !== 'number' || !Number.isInteger(dirFd) || dirFd < 0) {
              throw createErrnoError('EBADF', 'openat2');
            }
            return runBatchWithDirFd(dirFd);
          });
        }
        const dirFh = await open(beneathRoot, fsConstants.O_RDONLY | fsConstants.O_DIRECTORY);
        try {
          return await dirFh._withBorrowedDescriptor(undefined, (dirFd) => runBatchWithDirFd(dirFd));
        } finally {
          await dirFh.close();
        }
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
  if (
    !signal &&
    backend.type === 'io_uring' &&
    isShardPoolAvailable()
  ) {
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
  return await Promise.all(normalized.map((p) => readFile(p, options)));
}

module.exports = {
  readFile,
  readFiles,
  readAt,
  readBatchAt,
  readv,
  open,
};
