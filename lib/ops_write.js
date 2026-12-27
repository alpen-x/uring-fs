'use strict';

const fsConstants = require('node:fs').constants;
const fsPromises = require('node:fs/promises');
const {
  COPYFILE_EXCL,
  COPYFILE_FICLONE,
  COPYFILE_FICLONE_FORCE,
  FALLOC_FL_KEEP_SIZE,
  POSIX_FADV_NORMAL,
} = require('./constants');
const v = require('./validators');
const b = require('./backend');
const {
  createMicrotaskBatcher,
  MAX_NATIVE_BATCH_ITEMS,
  SHARD_AUTO_BATCH_THRESHOLD,
} = require('./microtask_batcher');
const { execFallbackWritev, parseVectoredFileArgs } = require('./file_handle_ops');

const DEFAULT_WRITE_FLAGS = fsConstants.O_WRONLY | fsConstants.O_CREAT | fsConstants.O_TRUNC;
const VOID_FN = () => undefined;
const REJECT_WRITE_FILE = v.createCallerRejectHandler(writeFile);
const MAX_NATIVE_BATCH_WRITE_BYTES = 128 * 1024 * 1024;

function getPayloadByteLength(payload) {
  if (typeof payload === 'string') return Buffer.byteLength(payload);
  if (ArrayBuffer.isView(payload)) return payload.byteLength;
  return 0;
}

function submitSingleNativeWrite(native, item) {
  try {
    native.writeFile(item.path, item.data, DEFAULT_WRITE_FLAGS, 0o666, false).then(() => item.resolve(), item.reject);
  } catch (err) {
    item.reject(err);
  }
}

function submitWriteBatchChunk(rawChunk) {
  const chunk = [];
  for (const it of rawChunk) {
    if (v.isDetachedView(it.data)) it.reject(v.createErrnoError('EINVAL', 'write', it.path));
    else chunk.push(it);
  }
  if (chunk.length === 0) return;

  const native = b.getNative();
  if (chunk.length < SHARD_AUTO_BATCH_THRESHOLD) {
    for (const it of chunk) submitSingleNativeWrite(native, it);
    return;
  }

  const paths = chunk.map((it) => it.path);
  const payloads = chunk.map((it) => it.data);
  try {
    native.writeFilesBatch(paths, payloads, DEFAULT_WRITE_FLAGS, 0o666, false).then(
      (errs) => {
        if (!errs) {
          for (const it of chunk) it.resolve();
          return;
        }
        for (let i = 0; i < chunk.length; i++) {
          const neg = errs[i * 2];
          if (neg !== 0) chunk[i].reject(v.createBatchErrnoError(neg, errs[i * 2 + 1], chunk[i].path));
          else chunk[i].resolve();
        }
      },
      (err) => { for (const it of chunk) it.reject(err); }
    );
  } catch (err) {
    for (const it of chunk) it.reject(err);
  }
}

const writeBatcher = createMicrotaskBatcher({
  maxItems: MAX_NATIVE_BATCH_ITEMS,
  maxBytes: MAX_NATIVE_BATCH_WRITE_BYTES,
  getByteLength: (it) => getPayloadByteLength(it.data),
  canUseNativeBatch: () => b.isNativeFastPath() && b.isShardPoolAvailable(),
  dispatchSingleFallback: (it) => writeFile(it.path, it.data).then(it.resolve, it.reject),
  dispatchNativeBatch: submitWriteBatchChunk,
});

function writeFile(filePath, data, options) {
  try {
    if (
      options === undefined &&
      typeof filePath === 'string' &&
      filePath.indexOf('\0') === -1 &&
      (typeof data === 'string' || Buffer.isBuffer(data)) &&
      b.isNativeFastPath()
    ) {
      if (v.isDetachedView(data)) return Promise.reject(v.createErrnoError('EINVAL', 'write', filePath));
      if (b.isShardPoolAvailable()) return writeBatcher.enqueue({ path: filePath, data }).catch(REJECT_WRITE_FILE);
      return b.getNative().writeFile(filePath, data, DEFAULT_WRITE_FLAGS, 0o666, false).then(VOID_FN, REJECT_WRITE_FILE);
    }

    const { encoding, mode: numericMode, flag, flags: numericFlags, flush, signal, opts } = v.parseWriteOptions(options);
    const normalized = v.normalizePath(filePath);
    if (v.isDetachedView(data)) return Promise.reject(v.createErrnoError('EINVAL', 'write', normalized));

    return b.executeBackendOp({
      options: opts,
      signal,
      callerFn: writeFile,
      onProvider: (provider) => b.invokeProviderMethod(
        provider,
        'writeFile',
        fsPromises.writeFile,
        normalized,
        data,
        { encoding, mode: numericMode, flag, flush, signal }
      ),
      onWorker: (pool) => pool.exec('writeFile', [normalized, data, { encoding, mode: numericMode, flag, flush }]),
      onNative: (native) => {
        let payload = data;
        if (typeof data === 'string' && encoding !== 'utf8' && encoding !== 'utf-8') {
          payload = Buffer.from(data, encoding);
        } else if (ArrayBuffer.isView(data)) {
          payload = v.toByteView(data);
        }
        return native.writeFile(normalized, payload, numericFlags, numericMode, flush);
      },
    }).then(VOID_FN);
  } catch (err) {
    return Promise.reject(err);
  }
}

async function appendFile(filePath, data, options) {
  const opts = typeof options === 'string' ? { encoding: options, flag: 'a' } : { flag: 'a', ...options };
  if (opts.fallback && typeof opts.fallback === 'object') {
    const provider = opts.fallback.promises || opts.fallback;
    if (provider !== fsPromises && typeof provider.appendFile === 'function') {
      const normalized = v.normalizePath(filePath);
      await b.executeBackendOp({
        options: opts,
        signal: opts.signal,
        callerFn: appendFile,
        onProvider: (pr) => pr.appendFile(normalized, data, opts),
        onWorker: () => writeFile(filePath, data, opts),
        onNative: () => writeFile(filePath, data, opts),
      });
      return;
    }
  }
  return await writeFile(filePath, data, opts);
}

async function copyFile(srcPath, destPath, options) {
  let mode = 0;
  let signal;
  if (typeof options === 'number') mode = options;
  else if (options && typeof options === 'object') {
    if (typeof options.mode === 'number') mode = options.mode;
    signal = options.signal;
  }

  const srcNormalized = v.normalizePath(srcPath);
  const destNormalized = v.normalizePath(destPath);
  const opts = typeof options === 'object' ? options : undefined;

  await b.executeBackendOp({
    options: opts,
    signal,
    callerFn: copyFile,
    onProvider: async (provider) => {
      if (typeof provider.copyFile === 'function') return await provider.copyFile(srcNormalized, destNormalized, mode);
      if ((mode & COPYFILE_FICLONE_FORCE) !== 0) {
        throw v.createErrnoError('ENOTSUP', 'copyfile', srcNormalized);
      }
      const content = await b.invokeProviderMethod(provider, 'readFile', fsPromises.readFile, srcNormalized);
      return await b.invokeProviderMethod(
        provider,
        'writeFile',
        fsPromises.writeFile,
        destNormalized,
        content,
        { flag: (mode & COPYFILE_EXCL) ? 'wx' : 'w' }
      );
    },
    onWorker: (pool) => pool.exec('copyFile', [srcNormalized, destNormalized, mode]),
    onNative: (native) => native.copyFile(
      srcNormalized,
      destNormalized,
      ((mode & COPYFILE_EXCL) ? 1 : 0) | ((mode & COPYFILE_FICLONE) ? 2 : 0) | ((mode & COPYFILE_FICLONE_FORCE) ? 4 : 0)
    ),
  });
}

async function writev(filePath, buffers, position = null, options = {}) {
  const { normalized, pos, opts, signal } = parseVectoredFileArgs(filePath, buffers, position, options, 'write');

  if (buffers.length === 0) {
    b.selectExecutionBackend(opts);
    return { bytesWritten: 0, buffers };
  }

  const openFlagsStr = opts?.flags ?? opts?.flag ?? 'w';
  const openFlags = v.parseWriteFlags(openFlagsStr);
  const fileMode = v.parseFileMode(opts?.mode);
  const flush = Boolean(opts?.flush);

  return await b.executeBackendOp({
    options: opts,
    signal,
    callerFn: writev,
    onProvider: async (provider) => {
      if (typeof provider.writev === 'function') return await provider.writev(normalized, buffers, pos, opts);
      return await b.withProviderHandle(provider, normalized, openFlagsStr, fileMode, signal, 'writev', async (fh) => {
        const res = await execFallbackWritev(fh, buffers, pos ?? -1, signal);
        if (flush && typeof fh.sync === 'function') await fh.sync();
        return res;
      });
    },
    onWorker: async (pool) => ({
      bytesWritten: await pool.exec('writev', [normalized, buffers, pos, openFlags, fileMode, flush]),
      buffers,
    }),
    onNative: async (native) => ({
      bytesWritten: await native.writev(normalized, buffers.map(v.toByteView), pos !== null ? pos : -1, openFlags, fileMode, flush),
      buffers,
    }),
  });
}

function parseRangeHintArgs(filePath, offset, length, thirdArg, options, thirdName, defaultThird) {
  let third = thirdArg;
  let opts = options;
  if (typeof third === 'object' && third !== null) {
    opts = third;
    third = defaultThird;
  }
  v.validateNonNegInt(offset, 'offset');
  v.validateNonNegInt(length, 'length');
  third = (third !== undefined && third !== null) ? v.validateNonNegInt(third, thirdName) : defaultThird;
  return { normalized: v.normalizePath(filePath), third, opts, signal: opts?.signal };
}

async function fallocate(filePath, offset, length, mode = 0, options = {}) {
  const { normalized, third: fallocMode, opts, signal } = parseRangeHintArgs(
    filePath, offset, length, mode, options, 'mode', 0
  );
  await b.executeBackendOp({
    options: opts,
    signal,
    callerFn: fallocate,
    onProvider: async (provider) => {
      if (typeof provider.fallocate === 'function') return await provider.fallocate(normalized, offset, length, fallocMode);
      const runFallocate = async (fh) => {
        const st = await fh.stat();
        if (st && typeof st.isDirectory === 'function' && st.isDirectory()) {
          throw v.createErrnoError('EISDIR', 'fallocate', normalized);
        }
        if (offset + length > st.size && (fallocMode & FALLOC_FL_KEEP_SIZE) === 0) await fh.truncate(offset + length);
      };
      try {
        return await b.withProviderHandle(provider, normalized, 'r+', undefined, signal, 'fallocate', runFallocate);
      } catch (e) {
        if (e.code === 'ENOENT') {
          return await b.withProviderHandle(provider, normalized, 'w+', undefined, signal, 'fallocate', runFallocate);
        }
        throw e;
      }
    },
    onWorker: (pool) => pool.exec('fallocate', [normalized, offset, length, fallocMode]),
    onNative: (native) => native.fallocate(normalized, offset, length, fallocMode),
  });
}

async function fadvise(filePath, offset, length, advice = POSIX_FADV_NORMAL, options = {}) {
  const { normalized, third: fadviseAdvice, opts, signal } = parseRangeHintArgs(
    filePath, offset, length, advice, options, 'advice', POSIX_FADV_NORMAL
  );
  await b.executeBackendOp({
    options: opts,
    signal,
    callerFn: fadvise,
    onProvider: (provider) => {
      if (typeof provider.fadvise === 'function') return provider.fadvise(normalized, offset, length, fadviseAdvice);
      return b.withProviderHandle(provider, normalized, 'r', undefined, signal, 'fadvise', async () => {});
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
  getPayloadByteLength,
};
