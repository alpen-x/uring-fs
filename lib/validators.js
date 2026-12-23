'use strict';

const { fileURLToPath } = require('node:url');
const errors = require('./errors');
const options = require('./options');

const { createTypedError } = errors;

/**
 * Normalizes a PathLike value (string | Buffer | URL) and guards against CWE-158 null bytes.
 */
function normalizePath(p) {
  let result;
  if (typeof p === 'string') {
    result = p;
  } else if (Buffer.isBuffer(p)) {
    result = p.toString('utf8');
  } else if (p instanceof URL) {
    result = fileURLToPath(p);
  } else {
    throw createTypedError(TypeError, 'The "path" argument must be of type string, Buffer, or URL.', 'ERR_INVALID_ARG_TYPE');
  }
  if (result.indexOf('\0') !== -1) {
    throw createTypedError(
      TypeError,
      `The argument 'path' must be a string, Uint8Array, or URL without null bytes. Received ${JSON.stringify(result)}`,
      'ERR_INVALID_ARG_VALUE'
    );
  }
  return result;
}

function validateNonNegInt(val, name) {
  if (typeof val !== 'number') {
    throw createTypedError(TypeError, `The "${name}" argument must be of type number. Received ${typeof val}`, 'ERR_INVALID_ARG_TYPE');
  }
  if (!Number.isSafeInteger(val) || val < 0) {
    throw createTypedError(RangeError, `The value of "${name}" is out of range. It must be an integer >= 0. Received ${val}`, 'ERR_OUT_OF_RANGE');
  }
  return val;
}

function validatePosition(pos, min = -1) {
  if (pos === undefined || pos === null) {
    return min < 0 ? -1 : null;
  }
  if (typeof pos !== 'number') {
    throw createTypedError(TypeError, `The "position" argument must be of type number. Received ${typeof pos}`, 'ERR_INVALID_ARG_TYPE');
  }
  if (!Number.isSafeInteger(pos) || pos < min) {
    throw createTypedError(RangeError, `The value of "position" is out of range. It must be an integer >= ${min}. Received ${pos}`, 'ERR_OUT_OF_RANGE');
  }
  return pos;
}

function isDetachedView(view) {
  if (!ArrayBuffer.isView(view) || !view.buffer) {
    return false;
  }
  if (typeof SharedArrayBuffer !== 'undefined' && view.buffer instanceof SharedArrayBuffer) {
    return false;
  }
  if (view.buffer.detached === true) {
    return true;
  }
  if (view.buffer.detached === false) {
    return false;
  }
  try {
    return view.byteLength === 0 && view.byteOffset > 0;
  } catch {
    return true;
  }
}

function validateBufferOrView(buf, name = 'buffer') {
  if (!ArrayBuffer.isView(buf)) {
    throw createTypedError(TypeError, `The "${name}" argument must be an instance of Buffer, TypedArray, or DataView.`, 'ERR_INVALID_ARG_TYPE');
  }
}

/**
 * Returns a zero-copy Buffer view over any ArrayBufferView (Buffer, TypedArray, or DataView).
 */
function toByteView(view) {
  if (Buffer.isBuffer(view)) {
    return view;
  }
  return Buffer.from(view.buffer, view.byteOffset, view.byteLength);
}

function validateBufferSliceArgs(buffer, offset, length, position) {
  const bufOffset = (offset !== undefined && offset !== null)
    ? validateNonNegInt(offset, 'offset')
    : 0;
  const sliceLen = (length !== undefined && length !== null)
    ? validateNonNegInt(length, 'length')
    : (buffer.byteLength - bufOffset);

  if (bufOffset > buffer.byteLength || sliceLen > buffer.byteLength - bufOffset) {
    throw createTypedError(RangeError, 'The value of "offset" and "length" is out of range.', 'ERR_OUT_OF_RANGE');
  }

  const pos = validatePosition(position, -1);
  return { offset: bufOffset, length: sliceLen, position: pos };
}

function validateBuffersArray(buffers) {
  if (!Array.isArray(buffers)) {
    throw createTypedError(TypeError, 'The "buffers" argument must be an Array.', 'ERR_INVALID_ARG_TYPE');
  }
  for (let i = 0; i < buffers.length; i++) {
    if (!ArrayBuffer.isView(buffers[i])) {
      throw createTypedError(TypeError, `buffers[${i}] must be a Buffer, TypedArray, or DataView.`, 'ERR_INVALID_ARG_TYPE');
    }
  }
}

function validateNonDetachedBuffers(buffers, syscall = 'write') {
  validateBuffersArray(buffers);
  for (let i = 0; i < buffers.length; i++) {
    if (isDetachedView(buffers[i])) {
      throw errors.createErrnoError('EINVAL', syscall);
    }
  }
}

function validateUint32Id(val, name) {
  if (typeof val !== 'number') {
    throw createTypedError(TypeError, `The "${name}" argument must be of type number. Received ${typeof val}`, 'ERR_INVALID_ARG_TYPE');
  }
  if (!Number.isSafeInteger(val) || val < 0 || val > 0xffffffff) {
    throw createTypedError(RangeError, `The value of "${name}" is out of range. It must be >= 0 and <= 4294967295. Received ${val}`, 'ERR_OUT_OF_RANGE');
  }
  return val;
}

function toUnixSeconds(val, name) {
  if (val instanceof Date) {
    const ms = val.getTime();
    if (!Number.isFinite(ms)) {
      throw createTypedError(TypeError, `The "${name}" argument must be a valid Date.`, 'ERR_INVALID_ARG_TYPE');
    }
    return ms / 1000;
  }
  if (typeof val === 'number') {
    if (!Number.isFinite(val)) {
      throw createTypedError(TypeError, `The "${name}" argument must be a finite number.`, 'ERR_INVALID_ARG_TYPE');
    }
    return val;
  }
  if (typeof val === 'string' && val.trim() !== '') {
    const num = Number(val);
    if (Number.isFinite(num)) {
      return num;
    }
  }
  throw createTypedError(TypeError, `The "${name}" argument must be a number, string, or Date.`, 'ERR_INVALID_ARG_TYPE');
}

module.exports = {
  ...errors,
  ...options,
  normalizePath,
  validateNonNegInt,
  validatePosition,
  isDetachedView,
  validateBufferOrView,
  toByteView,
  validateBufferSliceArgs,
  validateBuffersArray,
  validateNonDetachedBuffers,
  validateUint32Id,
  toUnixSeconds,
};
