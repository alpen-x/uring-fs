'use strict';

const fs = require('node:fs');
const { promisify } = require('node:util');
const { FALLOC_FL_KEEP_SIZE } = require('./constants');

const ftruncateAsync = promisify(fs.ftruncate);
const fchmodAsync = promisify(fs.fchmod);
const fchownAsync = promisify(fs.fchown);
const futimesAsync = promisify(fs.futimes);
let cachedFtruncateNative = null;
let cachedFtruncateSupported = false;

function isNativeFtruncateSupported(n) {
  if (cachedFtruncateNative !== n) {
    cachedFtruncateNative = n;
    cachedFtruncateSupported = Boolean(n && n.getRingStats && n.getRingStats().ftruncateSupported);
  }
  return cachedFtruncateSupported;
}
const { UringStats } = require('./stats');
const {
  validateNonNegInt,
  validatePosition,
  validateBufferOrView,
  isDetachedView,
  validateNonDetachedBuffers,
  toByteView,
  validateBufferSliceArgs,
  parseEncodingAndSignal,
  parseBatchRanges,
  validateAbortSignal,
  normalizePath,
  createAbortError,
  createErrnoError,
} = require('./validators');

function normalizeReadArgs(buffer, offset, length, position) {
  let callerBuffer = buffer;
  let targetBuf = buffer;
  let bufOffset = offset;
  let readLen = length;
  let pos = position;

  if (targetBuf && typeof targetBuf === 'object' && !ArrayBuffer.isView(targetBuf)) {
    bufOffset = targetBuf.offset;
    readLen = targetBuf.length;
    pos = targetBuf.position;
    targetBuf = targetBuf.buffer;
    callerBuffer = targetBuf;
  }

  if (!targetBuf) {
    targetBuf = Buffer.alloc(16384);
    callerBuffer = targetBuf;
  } else {
    validateBufferOrView(targetBuf, 'buffer');
    if (isDetachedView(targetBuf)) {
      throw createErrnoError('EINVAL', 'read');
    }
  }

  const slice = validateBufferSliceArgs(callerBuffer, bufOffset, readLen, pos);
  return {
    callerBuffer,
    targetBuf,
    offset: slice.offset,
    length: slice.length,
    position: slice.position,
  };
}

function normalizeWritePayload(buffer, offsetOrPosition, lengthOrEncoding, position) {
  const callerBuffer = buffer;
  if (typeof buffer === 'string') {
    let encoding = 'utf8';
    let posArg = offsetOrPosition;
    if (typeof offsetOrPosition === 'string') {
      encoding = offsetOrPosition;
      posArg = null;
    } else if (typeof lengthOrEncoding === 'string') {
      encoding = lengthOrEncoding;
    }
    const pos = (posArg !== undefined && posArg !== null) ? validatePosition(posArg, 0) : -1;
    const data = Buffer.from(buffer, encoding);
    return { callerBuffer, data, offset: 0, length: data.length, position: pos };
  }

  validateBufferOrView(buffer, 'buffer');
  if (isDetachedView(buffer)) {
    throw createErrnoError('EINVAL', 'write');
  }
  const slice = validateBufferSliceArgs(callerBuffer, offsetOrPosition, lengthOrEncoding, position);
  return { callerBuffer, data: buffer, offset: slice.offset, length: slice.length, position: slice.position };
}

async function execFallbackVectored(nodeHandle, buffers, pos, signal, isWrite) {
  const method = isWrite ? 'writev' : 'readv';
  if (typeof nodeHandle[method] === 'function') {
    return await nodeHandle[method](buffers, pos < 0 ? null : pos);
  }
  const singleMethod = isWrite ? 'write' : 'read';
  const countKey = isWrite ? 'bytesWritten' : 'bytesRead';
  let totalBytes = 0;
  let currentPos = pos >= 0 ? pos : null;
  for (const b of buffers) {
    if (signal && signal.aborted) throw createAbortError(signal);
    const view = toByteView(b);
    const res = await nodeHandle[singleMethod](view, 0, view.byteLength, currentPos);
    const count = res[countKey];
    totalBytes += count;
    if (currentPos !== null) currentPos += count;
    if (!isWrite && count < view.byteLength) break;
  }
  return isWrite ? { bytesWritten: totalBytes, buffers } : { bytesRead: totalBytes, buffers };
}

function execFallbackReadv(nodeHandle, buffers, pos, signal) {
  return execFallbackVectored(nodeHandle, buffers, pos, signal, false);
}

function execFallbackWritev(nodeHandle, buffers, pos, signal) {
  return execFallbackVectored(nodeHandle, buffers, pos, signal, true);
}

function prepareHandleVectoredArgs(buffers, position, syscall) {
  validateNonDetachedBuffers(buffers, syscall);
  return validatePosition(position, 0) ?? -1;
}

function parseVectoredFileArgs(filePath, buffers, position, options, syscall) {
  let pos = position;
  let opts = options;
  if (typeof pos === 'object' && pos !== null) {
    opts = pos;
    pos = null;
  }
  validateNonDetachedBuffers(buffers, syscall);
  pos = validatePosition(pos, 0);
  const signal = opts?.signal;
  validateAbortSignal(signal);
  if (signal && signal.aborted) throw createAbortError(signal);
  return { normalized: normalizePath(filePath), pos, opts, signal };
}

async function runReadAtCore(backend, execHandleBackend, offset, length, encoding, signal, callerFn) {
  if (length === 0) return encoding ? '' : Buffer.alloc(0);

  if (backend === 'io_uring') {
    const buf = await execHandleBackend(
      signal,
      callerFn,
      (n, fd, slot) => n.fhReadAt(fd, slot, offset, length),
      null
    );
    return encoding ? buf.toString(encoding) : buf;
  }

  const buf = Buffer.allocUnsafe(length);
  const { bytesRead } = await execHandleBackend(
    signal,
    callerFn,
    null,
    (nh) => nh.read(buf, 0, length, offset)
  );
  const res = bytesRead < length ? buf.subarray(0, bytesRead) : buf;
  return encoding ? res.toString(encoding) : res;
}

async function runReadBatchAtCore(backend, exec, ranges, options, signal, callerFn) {
  const { encoding } = parseEncodingAndSignal(options);
  const parsed = parseBatchRanges(ranges);
  if (parsed.length === 0) return [];
  if (backend === 'io_uring' || backend === 'worker') {
    return await Promise.all(
      parsed.map(({ offset, length }) => runReadAtCore(backend, exec, offset, length, encoding, signal, callerFn))
    );
  }
  const results = [];
  for (const { offset, length } of parsed) {
    if (signal && signal.aborted) throw createAbortError(signal);
    results.push(await runReadAtCore(backend, exec, offset, length, encoding, signal, callerFn));
  }
  return results;
}

async function runReadvCore(backend, filePath, exec, nodeHandle, buffers, position, callerFn) {
  const pos = prepareHandleVectoredArgs(buffers, position, 'read');
  if (buffers.length === 0) return { bytesRead: 0, buffers };
  if (buffers.every((b) => b.byteLength === 0)) {
    const st = backend === 'io_uring'
      ? new UringStats(await exec(undefined, callerFn, (n, fd, slot) => n.fhStat(fd, slot), null))
      : (typeof nodeHandle.stat === 'function' ? await nodeHandle.stat() : null);
    if (st && typeof st.isDirectory === 'function' && st.isDirectory()) {
      throw createErrnoError('EISDIR', 'read', filePath);
    }
  }
  if (backend === 'io_uring') {
    const nativeViews = buffers.map(toByteView);
    const bytesRead = await exec(undefined, callerFn, (n, fd, slot) => n.fhReadv(fd, slot, nativeViews, pos), null);
    return { bytesRead, buffers };
  }
  return await execFallbackReadv(nodeHandle, buffers, pos);
}

async function runWritevCore(backend, flags, exec, nodeHandle, buffers, position, callerFn) {
  const pos = prepareHandleVectoredArgs(buffers, position, 'write');
  if (buffers.length === 0) return { bytesWritten: 0, buffers };
  if (backend === 'io_uring') {
    const nativeViews = buffers.map(toByteView);
    const bytesWritten = await exec(undefined, callerFn, (n, fd, slot) => n.fhWritev(fd, slot, nativeViews, pos, flags), null);
    return { bytesWritten, buffers };
  }
  return await execFallbackWritev(nodeHandle, buffers, pos);
}

async function runFallocateCore(exec, offset, length, mode, callerFn) {
  validateNonNegInt(offset, 'offset');
  validateNonNegInt(length, 'length');
  const fallocMode = (mode !== undefined && mode !== null) ? validateNonNegInt(mode, 'mode') : 0;
  await exec(
    undefined,
    callerFn,
    (n, fd, slot) => n.fhFallocate(fd, slot, fallocMode, offset, length),
    async (nh) => {
      const st = await nh.stat();
      if (offset + length > st.size && (fallocMode & FALLOC_FL_KEEP_SIZE) === 0) {
        await nh.truncate(offset + length);
      }
    }
  );
}

module.exports = {
  normalizeReadArgs,
  normalizeWritePayload,
  execFallbackReadv,
  execFallbackWritev,
  parseVectoredFileArgs,
  runReadAtCore,
  runReadBatchAtCore,
  runReadvCore,
  runWritevCore,
  runFallocateCore,
  ftruncateAsync,
  fchmodAsync,
  fchownAsync,
  futimesAsync,
  isNativeFtruncateSupported,
};
