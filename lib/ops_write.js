'use strict';

const fsConstants = require('node:fs').constants;
const { COPYFILE_EXCL, FALLOC_FL_KEEP_SIZE, POSIX_FADV_NORMAL } = require('./constants');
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
  createAbortError,
  createErrnoError,
  createBatchErrnoError,
  createCallerRejectHandler,
} = require('./validators');
const { isNativeFastPath, isShardPoolAvailable, getNative, selectExecutionBackend, executeBackendOp, withProviderHandle } = require('./backend');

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

function getPayloadByteLength(payload) {
  if (typeof payload === 'string') return Buffer.byteLength(payload);
  if (ArrayBuffer.isView(payload)) return payload.byteLength;
  return 0;
}

function nextWriteBatchEnd(items, start, getPayload, maxItems = MAX_NATIVE_BATCH_ITEMS, maxBytes = MAX_NATIVE_BATCH_WRITE_BYTES) {
  let end = start;
  let chunkBytes = 0;
  while (end < items.length && (end - start) < maxItems) {
    const itemLen = getPayloadByteLength(getPayload(items[end]));
    if (itemLen > maxBytes) {
      if (end > start) break;
      return start + 1;
    }
    if (end > start && chunkBytes + itemLen > maxBytes) {
      break;
    }
    chunkBytes += itemLen;
    end++;
  }
  return end;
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

  for (let start = 0; start < queue.length; ) {
    const chunkStart = start;
    const end = nextWriteBatchEnd(queue, chunkStart, (it) => it.data);
    const chunkLen = end - chunkStart;
    if (chunkLen === 1 && getPayloadByteLength(queue[chunkStart].data) > MAX_NATIVE_BATCH_WRITE_BYTES) {
      const it = queue[chunkStart];
      try {
        native.writeFile(it.path, it.data, DEFAULT_WRITE_FLAGS, 0o666, false).then(
          () => it.resolve(),
          it.reject
        );
      } catch (err) {
        it.reject(err);
      }
      start = end;
      continue;
    }
    const paths = new Array(chunkLen);
    const payloads = new Array(chunkLen);
    for (let i = 0; i < chunkLen; i++) {
      paths[i] = queue[chunkStart + i].path;
      payloads[i] = queue[chunkStart + i].data;
    }
    try {
      native.writeFilesBatch(paths, payloads, DEFAULT_WRITE_FLAGS, 0o666, false).then(
        (errs) => {
          if (!errs) {
            for (let i = 0; i < chunkLen; i++) queue[chunkStart + i].resolve();
            return;
          }
          for (let i = 0; i < chunkLen; i++) {
            const neg = errs[i * 2];
            if (neg !== 0) {
              queue[chunkStart + i].reject(createBatchErrnoError(neg, errs[i * 2 + 1], queue[chunkStart + i].path));
            } else {
              queue[chunkStart + i].resolve();
            }
          }
        },
        (err) => {
          for (let i = 0; i < chunkLen; i++) queue[chunkStart + i].reject(err);
        }
      );
    } catch (err) {
      for (let i = 0; i < chunkLen; i++) queue[chunkStart + i].reject(err);
    }
    start = end;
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
    const numericMode = parseFileMode(mode);
    const normalized = normalizePath(filePath);
    if (isDetachedView(data)) {
      return Promise.reject(createErrnoError('EINVAL', 'write', normalized));
    }

    return executeBackendOp({
      options,
      signal,
      callerFn: writeFile,
      onProvider: (provider) => provider.writeFile(normalized, data, { encoding, mode: numericMode, flag, flush, signal }),
      onWorker: (pool) => pool.exec('writeFile', [normalized, data, { encoding, mode: numericMode, flag, flush }]),
      onNative: (native) => {
        const numericFlags = parseWriteFlags(flag);
        let payload = data;
        if (typeof data === 'string' && encoding !== 'utf8' && encoding !== 'utf-8') {
          payload = Buffer.from(data, encoding);
        } else if (ArrayBuffer.isView(data)) {
          payload = toByteView(data);
        }
        return native.writeFile(normalized, payload, numericFlags, numericMode, flush);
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
  const fileMode = parseFileMode(opts?.mode);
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

module.exports = {
  writeFile,
  appendFile,
  copyFile,
  writev,
  fallocate,
  fadvise,
  MAX_NATIVE_BATCH_ITEMS,
  MAX_NATIVE_BATCH_WRITE_BYTES,
  isDetachedView,
  getPayloadByteLength,
  nextWriteBatchEnd,
};
