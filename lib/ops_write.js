'use strict';

const fsConstants = require('node:fs').constants;
const fsPromises = require('node:fs/promises');
const pathModule = require('node:path');
const { COPYFILE_EXCL, FALLOC_FL_KEEP_SIZE, POSIX_FADV_NORMAL, RESOLVE_BENEATH, RESOLVE_NO_MAGICLINKS } = require('./constants');
const {
  normalizePath,
  validateEncoding,
  validateNonNegInt,
  validatePosition,
  validateAbortSignal,
  validateBuffersArray,
  toByteView,
  parseWriteFlags,
  parseFileMode,
  validateResolveFlags,
  createAbortError,
  createErrnoError,
  createBatchErrnoError,
  createCallerRejectHandler,
  attachCallerStack,
} = require('./validators');
const { isNativeFastPath, isShardPoolAvailable, getNative, selectExecutionBackend, executeBackendOp, withProviderHandle } = require('./backend');
const { UringFileHandle } = require('./file_handle');
const { rename, unlink } = require('./ops_meta');
const { open } = require('./ops_read');
const { writeFileBeneath, resolveFallbackBeneathPath } = require('./ops_beneath');

let fallbackAtomicSeq = 0;

function makeFallbackTempPath(targetPath) {
  const dir = pathModule.dirname(targetPath);
  return pathModule.join(dir, `.uring-tmp-${process.pid}-${++fallbackAtomicSeq}`);
}

const DEFAULT_WRITE_FLAGS = fsConstants.O_WRONLY | fsConstants.O_CREAT | fsConstants.O_TRUNC;
const VOID_FN = () => undefined;
const REJECT_WRITE_FILE = createCallerRejectHandler(writeFile);
const SHARD_AUTO_BATCH_THRESHOLD = 4;
const MAX_NATIVE_BATCH_ITEMS = 65536;
const MAX_NATIVE_BATCH_WRITE_BYTES = 128 * 1024 * 1024;
let pendingWriteQueue = [];
let writeFlushScheduled = false;

function isDetachedView(v) {
  return Boolean(ArrayBuffer.isView(v) && v.buffer && v.buffer.detached);
}

function flushPendingWrites() {
  const rawQueue = pendingWriteQueue;
  pendingWriteQueue = [];
  writeFlushScheduled = false;

  const queue = [];
  for (let i = 0; i < rawQueue.length; i++) {
    const it = rawQueue[i];
    if (isDetachedView(it.data)) {
      it.reject(createErrnoError('EINVAL', 'write', it.path));
    } else {
      queue.push(it);
    }
  }
  if (queue.length === 0) {
    return;
  }

  if (!isNativeFastPath() || !isShardPoolAvailable()) {
    for (let i = 0; i < queue.length; i++) {
      const it = queue[i];
      writeFile(it.path, it.data).then(it.resolve, it.reject);
    }
    return;
  }

  const native = getNative();
  if (queue.length < SHARD_AUTO_BATCH_THRESHOLD) {
    for (let i = 0; i < queue.length; i++) {
      const it = queue[i];
      try {
        native.writeFile(it.path, it.data, DEFAULT_WRITE_FLAGS, 0o666, false).then(
          () => it.resolve(),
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
    const payloads = new Array(chunkLen);
    for (let i = 0; i < chunkLen; i++) {
      paths[i] = queue[start + i].path;
      payloads[i] = queue[start + i].data;
    }
    try {
      native.writeFilesBatch(paths, payloads, DEFAULT_WRITE_FLAGS, 0o666, false).then(
        (errs) => {
          if (!errs) {
            for (let i = 0; i < chunkLen; i++) queue[start + i].resolve();
            return;
          }
          for (let i = 0; i < chunkLen; i++) {
            const neg = errs[i * 2];
            if (neg !== 0) {
              queue[start + i].reject(createBatchErrnoError(neg, errs[i * 2 + 1], queue[start + i].path));
            } else {
              queue[start + i].resolve();
            }
          }
        },
        (err) => {
          for (let i = 0; i < chunkLen; i++) queue[start + i].reject(err);
        }
      );
    } catch (err) {
      for (let i = 0; i < chunkLen; i++) queue[start + i].reject(err);
    }
  }
}

function writeFile(filePath, data, options) {
  try {
    if (
      options === undefined &&
      typeof filePath === 'string' &&
      filePath.indexOf('\0') === -1 &&
      (typeof data === 'string' || Buffer.isBuffer(data)) &&
      isNativeFastPath()
    ) {
      if (isDetachedView(data)) {
        return Promise.reject(createErrnoError('EINVAL', 'write', filePath));
      }
      if (isShardPoolAvailable()) {
        return new Promise((resolve, reject) => {
          pendingWriteQueue.push({ path: filePath, data, resolve, reject });
          if (!writeFlushScheduled) {
            writeFlushScheduled = true;
            queueMicrotask(flushPendingWrites);
          }
        }).catch(REJECT_WRITE_FILE);
      }
      return getNative().writeFile(filePath, data, DEFAULT_WRITE_FLAGS, 0o666, false).then(VOID_FN, REJECT_WRITE_FILE);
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
    const normalized = normalizePath(filePath);
    if (isDetachedView(data)) {
      return Promise.reject(createErrnoError('EINVAL', 'write', normalized));
    }

    return executeBackendOp({
      options,
      signal,
      callerFn: writeFile,
      onProvider: (provider) => provider.writeFile(normalized, data, { encoding, mode, flag, flush, signal }),
      onWorker: (pool) => pool.exec('writeFile', [normalized, data, { encoding, mode, flag, flush }]),
      onNative: (native) => {
        const numericFlags = parseWriteFlags(flag);
        let payload = data;
        if (typeof data === 'string' && encoding !== 'utf8' && encoding !== 'utf-8') {
          payload = Buffer.from(data, encoding);
        } else if (ArrayBuffer.isView(data)) {
          payload = toByteView(data);
        }
        return native.writeFile(normalized, payload, numericFlags, mode, flush);
      },
    }).then(VOID_FN);
  } catch (err) {
    return Promise.reject(err);
  }
}

async function appendFile(filePath, data, options) {
  const opts = typeof options === 'string'
    ? { encoding: options, flag: 'a' }
    : { flag: 'a', ...options };
  return await writeFile(filePath, data, opts);
}

async function copyFile(srcPath, destPath, options) {
  let mode = 0;
  let signal = undefined;
  if (typeof options === 'number') {
    mode = options;
  } else if (options && typeof options === 'object') {
    if (typeof options.mode === 'number') mode = options.mode;
    signal = options.signal;
  }

  const srcNormalized = normalizePath(srcPath);
  const destNormalized = normalizePath(destPath);
  const opts = typeof options === 'object' ? options : undefined;

  await executeBackendOp({
    options: opts,
    signal,
    callerFn: copyFile,
    onProvider: async (provider) => {
      if (typeof provider.copyFile === 'function') {
        return await provider.copyFile(srcNormalized, destNormalized, mode);
      }
      const content = await provider.readFile(srcNormalized);
      const flag = (mode & COPYFILE_EXCL) ? 'wx' : 'w';
      return await provider.writeFile(destNormalized, content, { flag });
    },
    onWorker: (pool) => pool.exec('copyFile', [srcNormalized, destNormalized, mode]),
    onNative: (native) => {
      const copyFlags = (mode & COPYFILE_EXCL) ? 1 : 0;
      return native.copyFile(srcNormalized, destNormalized, copyFlags);
    },
  });
}

async function writev(filePath, buffers, position = null, options = {}) {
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
    return { bytesWritten: 0, buffers };
  }

  const openFlagsStr = opts?.flags ?? opts?.flag ?? 'w';
  const openFlags = parseWriteFlags(openFlagsStr);
  const fileMode = opts?.mode !== undefined ? opts?.mode : 0o666;
  const flush = Boolean(opts?.flush);

  return await executeBackendOp({
    options: opts,
    signal,
    callerFn: writev,
    onProvider: async (provider) => {
      if (typeof provider.writev === 'function') {
        return await provider.writev(normalized, buffers, pos, opts);
      }
      return await withProviderHandle(provider, normalized, openFlagsStr, fileMode, signal, 'writev', async (fh) => {
        let res;
        if (typeof fh.writev === 'function') {
          res = await fh.writev(buffers, pos);
        } else {
          let totalBytes = 0;
          let currentPos = pos !== null && pos >= 0 ? pos : null;
          for (const b of buffers) {
            if (signal && signal.aborted) throw createAbortError(signal);
            const view = toByteView(b);
            const { bytesWritten } = await fh.write(view, 0, view.byteLength, currentPos);
            totalBytes += bytesWritten;
            if (currentPos !== null) currentPos += bytesWritten;
          }
          res = { bytesWritten: totalBytes, buffers };
        }
        if (flush && typeof fh.sync === 'function') {
          await fh.sync();
        }
        return res;
      });
    },
    onWorker: async (pool) => {
      const bytesWritten = await pool.exec('writev', [normalized, buffers, pos, openFlags, fileMode, flush]);
      return { bytesWritten, buffers };
    },
    onNative: async (native) => {
      const bytesWritten = await native.writev(
        normalized,
        buffers.map(toByteView),
        pos !== null ? pos : -1,
        openFlags,
        fileMode,
        flush
      );
      return { bytesWritten, buffers };
    },
  });
}

async function fallocate(filePath, offset, length, mode = 0, options = {}) {
  let fallocMode = mode;
  let opts = options;
  if (typeof fallocMode === 'object' && fallocMode !== null) {
    opts = fallocMode;
    fallocMode = 0;
  }
  validateNonNegInt(offset, 'offset');
  validateNonNegInt(length, 'length');
  if (fallocMode !== undefined && fallocMode !== null) {
    validateNonNegInt(fallocMode, 'mode');
  } else {
    fallocMode = 0;
  }

  const signal = opts?.signal;
  const normalized = normalizePath(filePath);

  await executeBackendOp({
    options: opts,
    signal,
    callerFn: fallocate,
    onProvider: async (provider) => {
      if (typeof provider.fallocate === 'function') {
        return await provider.fallocate(normalized, offset, length, fallocMode);
      }
      const runFallocate = async (fh) => {
        const st = await fh.stat();
        if (st && typeof st.isDirectory === 'function' && st.isDirectory()) {
          throw createErrnoError('EISDIR', 'fallocate', normalized);
        }
        if (offset + length > st.size && (fallocMode & FALLOC_FL_KEEP_SIZE) === 0) {
          await fh.truncate(offset + length);
        }
      };
      try {
        return await withProviderHandle(provider, normalized, 'r+', undefined, signal, 'fallocate', runFallocate);
      } catch (e) {
        if (e.code === 'ENOENT') {
          return await withProviderHandle(provider, normalized, 'w+', undefined, signal, 'fallocate', runFallocate);
        }
        throw e;
      }
    },
    onWorker: (pool) => pool.exec('fallocate', [normalized, offset, length, fallocMode]),
    onNative: (native) => native.fallocate(normalized, offset, length, fallocMode),
  });
}

async function fadvise(filePath, offset, length, advice = POSIX_FADV_NORMAL, options = {}) {
  let fadviseAdvice = advice;
  let opts = options;
  if (typeof fadviseAdvice === 'object' && fadviseAdvice !== null) {
    opts = fadviseAdvice;
    fadviseAdvice = POSIX_FADV_NORMAL;
  }
  validateNonNegInt(offset, 'offset');
  validateNonNegInt(length, 'length');
  validateNonNegInt(fadviseAdvice, 'advice');

  const signal = opts?.signal;
  const normalized = normalizePath(filePath);

  await executeBackendOp({
    options: opts,
    signal,
    callerFn: fadvise,
    onProvider: (provider) => {
      if (typeof provider.fadvise === 'function') {
        return provider.fadvise(normalized, offset, length, fadviseAdvice);
      }
      return withProviderHandle(provider, normalized, 'r', undefined, signal, 'fadvise', async () => {});
    },
    onWorker: (pool) => pool.exec('fadvise', [normalized, offset, length, fadviseAdvice]),
    onNative: (native) => native.fadvise(normalized, offset, length, fadviseAdvice),
  });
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
  if (
    !signal &&
    backend.type === 'io_uring' &&
    isShardPoolAvailable()
  ) {
    const runWriteBatch = async (dirFd) => {
      let start = 0;
      while (start < paths.length) {
        let end = start;
        let chunkBytes = 0;
        while (end < paths.length && (end - start) < MAX_NATIVE_BATCH_ITEMS) {
          const itemPayload = payloads[end];
          const itemLen = typeof itemPayload === 'string'
            ? Buffer.byteLength(itemPayload)
            : (ArrayBuffer.isView(itemPayload) ? itemPayload.byteLength : 0);
          if (end > start && chunkBytes + itemLen > MAX_NATIVE_BATCH_WRITE_BYTES) {
            break;
          }
          chunkBytes += itemLen;
          end++;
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
        if (beneathRoot instanceof UringFileHandle) {
          await beneathRoot._withBorrowedDescriptor(undefined, (dirFd) => {
            if (typeof dirFd !== 'number' || !Number.isInteger(dirFd) || dirFd < 0) {
              throw createErrnoError('EBADF', 'openat2');
            }
            return runWriteBatch(dirFd);
          });
          return;
        }
        const dirFh = await open(beneathRoot, fsConstants.O_RDONLY | fsConstants.O_DIRECTORY);
        try {
          await dirFh._withBorrowedDescriptor(undefined, (dirFd) => runWriteBatch(dirFd));
        } finally {
          await dirFh.close();
        }
        return;
      }
      await runWriteBatch(undefined);
      return;
    } catch (err) {
      throw attachCallerStack(err, writeFiles);
    }
  }

  if (atomic) {
    await Promise.all(paths.map(async (p, i) => {
      let tmpAbs = null;
      try {
        if (beneathRoot !== undefined) {
          if (beneathRoot instanceof UringFileHandle && beneathRoot.closed) {
            throw createErrnoError('EBADF', 'openat2');
          }
          const rootStr = beneathRoot instanceof UringFileHandle ? beneathRoot.path : normalizePath(beneathRoot);
          const provider = backend.type === 'custom' ? backend.provider : fsPromises;
          const resolvedTarget = await resolveFallbackBeneathPath(provider, rootStr, p, resolveFlags, {
            followFinalSymlink: false,
          });
          tmpAbs = makeFallbackTempPath(resolvedTarget);
          await writeFile(tmpAbs, payloads[i], options);
          await rename(tmpAbs, resolvedTarget, options);
        } else {
          tmpAbs = makeFallbackTempPath(p);
          await writeFile(tmpAbs, payloads[i], options);
          await rename(tmpAbs, p, options);
        }
      } catch (err) {
        if (tmpAbs !== null) {
          await unlink(tmpAbs, options).catch(() => {});
        }
        throw err;
      }
    }));
    return;
  }
  if (beneathRoot !== undefined) {
    await Promise.all(paths.map((p, i) => writeFileBeneath(beneathRoot, p, payloads[i], options)));
    return;
  }
  await Promise.all(paths.map((p, i) => writeFile(p, payloads[i], options)));
}

module.exports = {
  writeFile,
  writeFiles,
  appendFile,
  copyFile,
  writev,
  fallocate,
  fadvise,
};
