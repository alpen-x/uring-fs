'use strict';

const fsPromises = require('node:fs/promises');
const v = require('./validators');
const b = require('./backend');
const { createMicrotaskBatcher } = require('./microtask_batcher');
const { execFallbackReadv } = require('./file_handle_ops');
const { stat } = require('./ops_meta');
const { UringFileHandle } = require('./file_handle');

const REJECT_READ_FILE = v.createCallerRejectHandler(readFile);
const SHARD_AUTO_BATCH_THRESHOLD = 4;
const MAX_NATIVE_BATCH_ITEMS = 65536;

function parseOptimisticReadSize(options) {
  return v.parseOptimisticReadSize(options && typeof options === 'object' ? options.optimisticReadSize : undefined);
}

function decodeReadSlab(slabs, meta, idx, utf8OrEncoding, filePath, isolateBuffer = true) {
  const base = idx * 3;
  const s = meta[base];
  if (s < 0) throw v.createBatchErrnoError(s, meta[base + 1], filePath);
  const off = meta[base + 1];
  const len = meta[base + 2];
  if (len === 0) return utf8OrEncoding ? '' : Buffer.alloc(0);
  const slab = slabs[s];
  if (utf8OrEncoding) {
    return slab.toString(typeof utf8OrEncoding === 'string' ? utf8OrEncoding : 'utf8', off, off + len);
  }
  if (!isolateBuffer) return slab.subarray(off, off + len);
  const out = Buffer.allocUnsafeSlow(len);
  slab.copy(out, 0, off, off + len);
  return out;
}

function dispatchReadBatchChunk(chunk) {
  const native = b.getNative();
  if (chunk.length < SHARD_AUTO_BATCH_THRESHOLD) {
    for (const it of chunk) {
      try {
        native.readFile(it.path).then((buf) => it.resolve(it.utf8 ? buf.toString('utf8') : buf), it.reject);
      } catch (err) {
        it.reject(err);
      }
    }
    return;
  }
  const paths = chunk.map((it) => it.path);
  try {
    native.readFilesBatch(paths).then(
      ({ slabs, meta }) => {
        for (let i = 0; i < chunk.length; i++) {
          const it = chunk[i];
          try {
            it.resolve(decodeReadSlab(slabs, meta, i, it.utf8, it.path, true));
          } catch (err) {
            it.reject(err);
          }
        }
      },
      (err) => { for (const it of chunk) it.reject(err); }
    );
  } catch (err) {
    for (const it of chunk) it.reject(err);
  }
}

const readBatcher = createMicrotaskBatcher({
  maxItems: MAX_NATIVE_BATCH_ITEMS,
  canUseNativeBatch: () => b.isNativeFastPath() && b.isShardPoolAvailable(),
  dispatchSingleFallback: (it) => readFile(it.path, it.utf8 ? 'utf8' : undefined).then(it.resolve, it.reject),
  dispatchNativeBatch: dispatchReadBatchChunk,
});

function readFile(filePath, options) {
  try {
    const isSimpleEncoding = options === undefined || options === 'utf8' || options === 'utf-8';
    if (isSimpleEncoding && typeof filePath === 'string' && filePath.indexOf('\0') === -1 && b.isNativeFastPath()) {
      if (b.isShardPoolAvailable()) {
        return readBatcher.enqueue({ path: filePath, utf8: options !== undefined }).catch(REJECT_READ_FILE);
      }
      const p = b.getNative().readFile(filePath);
      return (options !== undefined ? p.then((buf) => buf.toString('utf8')) : p).catch(REJECT_READ_FILE);
    }

    const { encoding, signal } = v.parseEncodingAndSignal(options);
    const optimisticReadSize = parseOptimisticReadSize(options);
    const normalized = v.normalizePath(filePath);
    const p = b.executeBackendOp({
      options,
      signal,
      callerFn: readFile,
      onProvider: (provider) => b.invokeProviderMethod(
        provider,
        'readFile',
        fsPromises.readFile,
        normalized,
        encoding ? { encoding, signal } : (signal ? { signal } : undefined)
      ),
      onWorker: (pool) => pool.exec('readFile', [normalized, encoding], encoding),
      onNative: (native) => (
        optimisticReadSize !== undefined
          ? native.readFile(normalized, optimisticReadSize)
          : native.readFile(normalized)
      ),
    });
    return encoding ? p.then((res) => (Buffer.isBuffer(res) ? res.toString(encoding) : res)) : p;
  } catch (err) {
    return Promise.reject(err);
  }
}

async function ensureNotDirectory(fh, filePath) {
  if (typeof fh.stat === 'function') {
    const st = await fh.stat();
    if (st && typeof st.isDirectory === 'function' && st.isDirectory()) {
      throw v.createErrnoError('EISDIR', 'read', filePath);
    }
  }
}

async function readHandleRange(fh, offset, length) {
  if (length === 0) return Buffer.alloc(0);
  const buf = Buffer.allocUnsafe(length);
  const { bytesRead } = await fh.read(buf, 0, length, offset);
  return bytesRead < length ? buf.subarray(0, bytesRead) : buf;
}

async function readAt(filePath, offset, length, options) {
  v.validateNonNegInt(offset, 'offset');
  v.validateNonNegInt(length, 'length');
  const { encoding, signal } = v.parseEncodingAndSignal(options);
  const normalized = v.normalizePath(filePath);
  const opts = typeof options === 'object' ? options : undefined;

  const res = await b.executeBackendOp({
    options: opts,
    signal,
    callerFn: readAt,
    onProvider: async (provider) => {
      if (typeof provider.open === 'function') {
        return await b.withProviderHandle(provider, normalized, 'r', undefined, signal, 'readAt', async (fh) => {
          if (length === 0) {
            await ensureNotDirectory(fh, normalized);
            await fh.read(Buffer.alloc(1), 0, 0, offset);
            return Buffer.alloc(0);
          }
          return await readHandleRange(fh, offset, length);
        });
      }
      const fullBuf = await b.invokeProviderMethod(provider, 'readFile', fsPromises.readFile, normalized);
      const rawBuf = Buffer.isBuffer(fullBuf) ? fullBuf : Buffer.from(String(fullBuf));
      return rawBuf.subarray(Math.min(offset, rawBuf.length), Math.min(offset + length, rawBuf.length));
    },
    onWorker: (pool) => pool.exec('readAt', [normalized, offset, length]),
    onNative: (native) => native.readAt(normalized, offset, length),
  });
  return encoding && Buffer.isBuffer(res) ? res.toString(encoding) : res;
}

async function readBatchAt(filePath, ranges, options = {}) {
  const { encoding, signal } = v.parseEncodingAndSignal(options);
  const normalizedRanges = v.parseBatchRanges(ranges);
  if (normalizedRanges.length === 0) {
    await readAt(filePath, 0, 0, options);
    return [];
  }

  const normalized = v.normalizePath(filePath);
  const opts = typeof options === 'object' ? options : undefined;
  let customBatchResult = false;

  const slices = await b.executeBackendOp({
    options: opts,
    signal,
    callerFn: readBatchAt,
    onProvider: async (provider) => {
      if (typeof provider.readBatchAt === 'function') {
        customBatchResult = true;
        return await provider.readBatchAt(normalized, normalizedRanges, options);
      }
      if (provider !== fsPromises && typeof provider.open !== 'function') {
        const fullBuf = await b.invokeProviderMethod(provider, 'readFile', fsPromises.readFile, normalized);
        const buf = Buffer.isBuffer(fullBuf) ? fullBuf : Buffer.from(fullBuf);
        return normalizedRanges.map(({ offset, length }) => buf.subarray(offset, offset + length));
      }
      return await b.withProviderHandle(provider, normalized, 'r', undefined, signal, 'readBatchAt', async (fh) => {
        if (normalizedRanges.some((r) => r.length === 0)) await ensureNotDirectory(fh, normalized);
        const results = [];
        for (const { offset, length } of normalizedRanges) {
          if (signal && signal.aborted) throw v.createAbortError(signal);
          results.push(await readHandleRange(fh, offset, length));
        }
        return results;
      });
    },
    onWorker: (pool) => pool.exec('readBatchAt', [normalized, normalizedRanges]),
    onNative: (native) => native.readBatchAt(
      normalized,
      normalizedRanges.map((r) => r.offset),
      normalizedRanges.map((r) => r.length)
    ),
  });

  if (customBatchResult || !encoding) return slices;
  return slices.map((buf) => (Buffer.isBuffer(buf) ? buf.toString(encoding) : buf));
}

async function readv(filePath, buffers, position = null, options = {}) {
  let pos = position;
  let opts = options;
  if (typeof pos === 'object' && pos !== null) {
    opts = pos;
    pos = null;
  }
  v.validateNonDetachedBuffers(buffers, 'read');
  pos = v.validatePosition(pos, 0);

  const signal = opts?.signal;
  v.validateAbortSignal(signal);
  if (signal && signal.aborted) throw v.createAbortError(signal);
  const normalized = v.normalizePath(filePath);

  if (buffers.length === 0) {
    b.selectExecutionBackend(opts);
    return { bytesRead: 0, buffers };
  }

  const totalBytesToRead = buffers.reduce((acc, buf) => acc + buf.byteLength, 0);
  return await b.executeBackendOp({
    options: opts,
    signal,
    callerFn: readv,
    onProvider: async (provider) => {
      if (typeof provider.readv === 'function') return await provider.readv(normalized, buffers, pos);
      return await b.withProviderHandle(provider, normalized, 'r', undefined, signal, 'readv', async (fh) => {
        if (totalBytesToRead === 0) await ensureNotDirectory(fh, normalized);
        return await execFallbackReadv(fh, buffers, pos ?? -1, signal);
      });
    },
    onWorker: async (pool) => {
      const res = await pool.exec('readv', [normalized, buffers.map((buf) => buf.byteLength), pos]);
      if (res && res.buffers) {
        for (let i = 0; i < Math.min(buffers.length, res.buffers.length); i++) {
          const src = res.buffers[i];
          Buffer.from(src.buffer, src.byteOffset, src.byteLength).copy(v.toByteView(buffers[i]));
        }
        return { bytesRead: res.bytesRead, buffers };
      }
      return { bytesRead: res, buffers };
    },
    onNative: async (native) => {
      if (totalBytesToRead === 0) {
        const st = await stat(normalized, opts);
        if (st && typeof st.isDirectory === 'function' && st.isDirectory()) {
          throw v.createErrnoError('EISDIR', 'read', normalized);
        }
      }
      const bytesRead = await native.readv(normalized, buffers.map(v.toByteView), pos !== null ? pos : -1);
      return { bytesRead, buffers };
    },
  });
}

async function open(filePath, flags = 'r', mode = 0o666, options = {}) {
  const { flags: openFlagsStr, numericFlags, mode: numericMode, signal, opts } = v.parseOpenArgs(flags, mode, options);
  const normalized = v.normalizePath(filePath);

  const openFallbackHandle = async (backendType, openPromise) => {
    const nodeHandle = await v.attachAbortCleanup(openPromise, signal, (fh) => {
      if (typeof fh.close === 'function') fh.close().catch(() => {});
    });
    return new UringFileHandle(backendType, normalized, numericFlags, numericMode, null, nodeHandle);
  };

  return await b.executeBackendOp({
    options: opts,
    signal,
    callerFn: open,
    onProvider: (provider) => openFallbackHandle(
      'provider',
      b.invokeProviderMethod(provider, 'open', fsPromises.open, normalized, openFlagsStr, numericMode)
    ),
    onWorker: () => openFallbackHandle('worker', fsPromises.open(normalized, openFlagsStr, numericMode)),
    onNative: async (native) => {
      const desc = await v.attachAbortCleanup(native.openHandle(normalized, numericFlags, numericMode), signal, (d) =>
        native.fhClose(d.fd, d.directSlot).catch(() => {})
      );
      return new UringFileHandle('io_uring', normalized, numericFlags, numericMode, desc, null);
    },
  });
}

module.exports = {
  readFile,
  readAt,
  readBatchAt,
  readv,
  open,
  parseOptimisticReadSize,
  decodeReadSlab,
  MAX_NATIVE_BATCH_ITEMS,
};
