'use strict';

const fsConstants = require('node:fs').constants;
const { MAX_IO_CHUNK, O_DIRECT } = require('./constants');
const {
  createTypedError,
  createAbortError,
  createErrnoError,
  validateAbortSignal,
} = require('./errors');

function validateEncoding(encoding) {
  if (encoding !== null && encoding !== undefined) {
    if (typeof encoding !== 'string' || !Buffer.isEncoding(encoding)) {
      throw createTypedError(TypeError, `The argument 'encoding' is invalid encoding. Received '${encoding}'`, 'ERR_INVALID_ARG_VALUE');
    }
  }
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
    throw createTypedError(TypeError, `The argument 'encoding' is invalid encoding. Received '${encoding}'`, 'ERR_INVALID_ARG_VALUE');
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

function parseEncodingAndSignal(options) {
  let encoding = null;
  let signal = undefined;
  if (typeof options === 'string') {
    encoding = options;
  } else if (options && typeof options === 'object') {
    encoding = options.encoding ?? null;
    signal = options.signal;
  }
  validateEncoding(encoding);
  validateAbortSignal(signal);
  if (signal && signal.aborted) {
    throw createAbortError(signal);
  }
  return { encoding, signal };
}

function formatStringOrBuffer(val, encoding) {
  if (val instanceof Uint8Array && !Buffer.isBuffer(val)) {
    val = Buffer.from(val.buffer, val.byteOffset, val.byteLength);
  }
  if (encoding === 'buffer') {
    return Buffer.isBuffer(val) ? val : Buffer.from(val, 'utf8');
  }
  if (!encoding || encoding === 'utf8' || encoding === 'utf-8') {
    return Buffer.isBuffer(val) ? val.toString('utf8') : val;
  }
  const buf = Buffer.isBuffer(val) ? val : Buffer.from(val, 'utf8');
  return buf.toString(encoding);
}

const WRITE_FLAG_MAP = {
  w: fsConstants.O_WRONLY | fsConstants.O_CREAT | fsConstants.O_TRUNC,
  wt: fsConstants.O_WRONLY | fsConstants.O_CREAT | fsConstants.O_TRUNC,
  wx: fsConstants.O_WRONLY | fsConstants.O_CREAT | fsConstants.O_TRUNC | fsConstants.O_EXCL,
  xw: fsConstants.O_WRONLY | fsConstants.O_CREAT | fsConstants.O_TRUNC | fsConstants.O_EXCL,
  'w+': fsConstants.O_RDWR | fsConstants.O_CREAT | fsConstants.O_TRUNC,
  'wx+': fsConstants.O_RDWR | fsConstants.O_CREAT | fsConstants.O_TRUNC | fsConstants.O_EXCL,
  'xw+': fsConstants.O_RDWR | fsConstants.O_CREAT | fsConstants.O_TRUNC | fsConstants.O_EXCL,
  a: fsConstants.O_WRONLY | fsConstants.O_CREAT | fsConstants.O_APPEND,
  at: fsConstants.O_WRONLY | fsConstants.O_CREAT | fsConstants.O_APPEND,
  ax: fsConstants.O_WRONLY | fsConstants.O_CREAT | fsConstants.O_APPEND | fsConstants.O_EXCL,
  xa: fsConstants.O_WRONLY | fsConstants.O_CREAT | fsConstants.O_APPEND | fsConstants.O_EXCL,
  'a+': fsConstants.O_RDWR | fsConstants.O_CREAT | fsConstants.O_APPEND,
  'ax+': fsConstants.O_RDWR | fsConstants.O_CREAT | fsConstants.O_APPEND | fsConstants.O_EXCL,
  'xa+': fsConstants.O_RDWR | fsConstants.O_CREAT | fsConstants.O_APPEND | fsConstants.O_EXCL,
  as: fsConstants.O_WRONLY | fsConstants.O_CREAT | fsConstants.O_APPEND | fsConstants.O_SYNC,
  'as+': fsConstants.O_RDWR | fsConstants.O_CREAT | fsConstants.O_APPEND | fsConstants.O_SYNC,
  'r+': fsConstants.O_RDWR,
  'rs+': fsConstants.O_RDWR | fsConstants.O_SYNC,
  'sr+': fsConstants.O_RDWR | fsConstants.O_SYNC,
};

const OPEN_FLAG_MAP = {
  r: fsConstants.O_RDONLY,
  rs: fsConstants.O_RDONLY | fsConstants.O_SYNC,
  sr: fsConstants.O_RDONLY | fsConstants.O_SYNC,
};

function parseWriteFlags(flag = 'w') {
  if (typeof flag === 'number') {
    if (!Number.isSafeInteger(flag) || flag < 0) {
      throw createTypedError(RangeError, `The "flags" argument must be a non-negative safe integer. Received ${flag}`, 'ERR_OUT_OF_RANGE');
    }
    return flag;
  }
  if (Object.hasOwn(WRITE_FLAG_MAP, flag)) {
    return WRITE_FLAG_MAP[flag];
  }
  throw createTypedError(TypeError, `Unknown file open flag: ${flag}`, 'ERR_INVALID_OPT_VALUE');
}

function parseOpenFlags(flag = 'r') {
  if (typeof flag === 'number') {
    if (!Number.isSafeInteger(flag) || flag < 0) {
      throw createTypedError(RangeError, `The "flags" argument must be a non-negative safe integer. Received ${flag}`, 'ERR_OUT_OF_RANGE');
    }
    return flag;
  }
  if (typeof flag !== 'string') {
    throw createTypedError(TypeError, `The "flags" argument must be of type string or number. Received ${typeof flag}`, 'ERR_INVALID_ARG_TYPE');
  }
  if (Object.hasOwn(OPEN_FLAG_MAP, flag)) {
    return OPEN_FLAG_MAP[flag];
  }
  return parseWriteFlags(flag);
}

function parseFileMode(mode, defaultMode = 0o666) {
  if (mode === undefined) return defaultMode;
  if (typeof mode === 'number') {
    if (!Number.isSafeInteger(mode) || mode < 0) {
      throw createTypedError(RangeError, `The "mode" option must be a non-negative integer. Received ${mode}`, 'ERR_OUT_OF_RANGE');
    }
    return mode & 0o7777;
  }
  if (typeof mode === 'string') {
    if (!/^[0-7]{1,4}$/.test(mode)) {
      throw createTypedError(RangeError, `The "mode" string must be an octal string. Received '${mode}'`, 'ERR_OUT_OF_RANGE');
    }
    return parseInt(mode, 8);
  }
  throw createTypedError(TypeError, `The "mode" option must be an integer or octal string. Received ${typeof mode}`, 'ERR_INVALID_ARG_TYPE');
}

function validateResolveFlags(resolve, defaultFlags = 0x0a) {
  if (resolve === undefined || resolve === null) {
    return defaultFlags;
  }
  if (typeof resolve !== 'number') {
    throw createTypedError(TypeError, `The "resolve" option must be of type number. Received ${typeof resolve}`, 'ERR_INVALID_ARG_TYPE');
  }
  if (!Number.isSafeInteger(resolve) || resolve < 0) {
    throw createTypedError(RangeError, `The value of "resolve" is out of range. Received ${resolve}`, 'ERR_OUT_OF_RANGE');
  }
  if (resolve > 0x3f || (resolve & 0x18) === 0x18) {
    throw createErrnoError('EINVAL', 'openat2');
  }
  // *Beneath APIs never run unconfined: force RESOLVE_BENEATH (0x08) unless RESOLVE_IN_ROOT (0x10) is set.
  return (resolve & 0x18) !== 0 ? resolve : (resolve | 0x08);
}

function validateBatchInt(val, field, idx) {
  if (typeof val !== 'number') {
    throw createTypedError(TypeError, `The "${field}" at index ${idx} must be of type number. Received ${typeof val}`, 'ERR_INVALID_ARG_TYPE');
  }
  if (!Number.isSafeInteger(val) || val < 0) {
    throw createTypedError(RangeError, `The "${field}" at index ${idx} must be an integer >= 0. Received ${val}`, 'ERR_OUT_OF_RANGE');
  }
  return val;
}

function parseBatchRanges(ranges) {
  if (!Array.isArray(ranges)) {
    throw createTypedError(TypeError, 'The "ranges" argument must be an Array.', 'ERR_INVALID_ARG_TYPE');
  }
  return ranges.map((r, idx) => {
    let offset;
    let length;
    if (Array.isArray(r)) {
      [offset, length] = r;
    } else if (r && typeof r === 'object') {
      offset = r.offset;
      length = r.length;
    } else {
      throw createTypedError(TypeError, `Invalid range at index ${idx}`, 'ERR_INVALID_ARG_TYPE');
    }
    return {
      offset: validateBatchInt(offset, 'offset', idx),
      length: validateBatchInt(length, 'length', idx),
    };
  });
}

function parseWriteOptions(options) {
  let encoding = 'utf8';
  let mode = 0o666;
  let flag = 'w';
  let flush = false;
  let signal;
  let resolve;
  if (typeof options === 'string') {
    encoding = options;
  } else if (options && typeof options === 'object') {
    if (options.encoding !== undefined && options.encoding !== null) encoding = options.encoding;
    if (options.mode !== undefined) mode = options.mode;
    const rawFlag = options.flags ?? options.flag;
    if (rawFlag !== undefined) flag = rawFlag;
    if (options.flush !== undefined) flush = Boolean(options.flush);
    signal = options.signal;
    resolve = options.resolve;
  }
  validateEncoding(encoding);
  validateAbortSignal(signal);
  return {
    encoding,
    mode: parseFileMode(mode),
    flag,
    flags: parseWriteFlags(flag),
    flush,
    signal,
    resolve,
    opts: typeof options === 'object' ? options : undefined,
  };
}

function parseOpenArgs(flags = 'r', mode = 0o666, options = {}) {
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
  const optsObj = opts && typeof opts === 'object' ? opts : undefined;
  let numericFlags = parseOpenFlags(openFlagsStr);
  if (optsObj && optsObj.direct !== undefined) {
    if (typeof optsObj.direct !== 'boolean') {
      throw createTypedError(TypeError, `The "direct" option must be of type boolean. Received ${typeof optsObj.direct}`, 'ERR_INVALID_ARG_TYPE');
    }
    if (optsObj.direct && O_DIRECT !== 0) {
      numericFlags |= O_DIRECT;
    }
  }
  return {
    flags: openFlagsStr,
    numericFlags,
    direct: Boolean(optsObj && optsObj.direct),
    mode: parseFileMode(fileMode),
    signal: optsObj ? optsObj.signal : undefined,
    resolve: optsObj ? optsObj.resolve : undefined,
    fallback: optsObj ? optsObj.fallback : undefined,
    opts: optsObj,
  };
}

function parseOptimisticReadSize(optSize) {
  if (optSize === undefined || optSize === null) {
    return undefined;
  }
  if (typeof optSize !== 'number' || !Number.isSafeInteger(optSize) || optSize < 0) {
    throw createTypedError(TypeError, 'The "optimisticReadSize" option must be a non-negative safe integer.', 'ERR_INVALID_ARG_VALUE');
  }
  return Math.min(optSize, MAX_IO_CHUNK);
}

module.exports = {
  validateEncoding,
  parseEncodingOption,
  parseEncodingAndSignal,
  formatStringOrBuffer,
  parseWriteFlags,
  parseOpenFlags,
  parseFileMode,
  validateResolveFlags,
  parseBatchRanges,
  parseWriteOptions,
  parseOpenArgs,
  parseOptimisticReadSize,
};
