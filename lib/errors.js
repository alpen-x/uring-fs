'use strict';

const util = require('node:util');
const os = require('node:os');

function createTypedError(ErrorCtor, message, code) {
  const err = new ErrorCtor(message);
  err.code = code;
  return err;
}

function createAbortError(signal) {
  const err = new Error('The operation was aborted');
  err.name = 'AbortError';
  err.code = 'ABORT_ERR';
  if (signal && signal.reason !== undefined) {
    err.cause = signal.reason;
  }
  return err;
}

function createMethodNotImplementedError(methodName) {
  return createTypedError(
    TypeError,
    `ERR_METHOD_NOT_IMPLEMENTED: Custom provider does not implement ${methodName}`,
    'ERR_METHOD_NOT_IMPLEMENTED'
  );
}

const ERRNO_MAP = {
  ENOENT: { errno: -2, label: 'no such file or directory' },
  EBADF: { errno: -9, label: 'bad file descriptor' },
  EXDEV: { errno: -18, label: 'cross-device link' },
  ENOTDIR: { errno: -20, label: 'not a directory' },
  EISDIR: { errno: -21, label: 'illegal operation on a directory' },
  EINVAL: { errno: -22, label: 'invalid argument' },
  ENOSYS: { errno: -38, label: 'function not implemented' },
  ELOOP: { errno: -40, label: 'too many levels of symbolic links' },
};

function createErrnoError(code, syscall, path) {
  let info = ERRNO_MAP[code];
  if (!info) {
    const rawErrno = os.constants && os.constants.errno && os.constants.errno[code];
    const negErrno = typeof rawErrno === 'number' ? -Math.abs(rawErrno) : -5;
    let label = POSIX_ERRNO_MESSAGES[code];
    if (!label && util.getSystemErrorMessage) {
      try {
        label = util.getSystemErrorMessage(negErrno);
      } catch {}
    }
    info = { errno: negErrno, label: label || code };
  }
  let msg = `${code}: ${info.label}, ${syscall}`;
  if (path) {
    msg += ` '${path}'`;
  }
  const err = new Error(msg);
  err.code = code;
  err.errno = info.errno;
  err.syscall = syscall;
  if (path) {
    err.path = path;
  }
  return err;
}

const BATCH_SYSCALLS = ['open', 'read', 'fstat', 'write', 'fsync', 'close', 'stat', 'lstat', 'openat2', 'scandir'];

const POSIX_ERRNO_MESSAGES = {
  ENOENT: 'no such file or directory',
  EACCES: 'permission denied',
  EPERM: 'operation not permitted',
  EEXIST: 'file already exists',
  EISDIR: 'illegal operation on a directory',
  ENOTDIR: 'not a directory',
  EINVAL: 'invalid argument',
  ENOSPC: 'no space left on device',
  EROFS: 'read-only file system',
  EMFILE: 'too many open files',
  ENFILE: 'file table overflow',
  EBADF: 'bad file descriptor',
  ENOMEM: 'not enough memory',
  EIO: 'i/o error',
  EAGAIN: 'resource temporarily unavailable',
  ECANCELED: 'operation canceled',
  ENAMETOOLONG: 'name too long',
  ELOOP: 'too many levels of symbolic links',
  EXDEV: 'cross-device link',
};

function createBatchErrnoError(errCode, syscallOrId, filePath, errnoNum) {
  let code;
  let safeNeg;
  if (typeof errCode === 'string') {
    code = errCode;
    safeNeg = (typeof errnoNum === 'number' && Number.isInteger(errnoNum) && errnoNum < 0)
      ? errnoNum
      : (ERRNO_MAP[code] ? ERRNO_MAP[code].errno : -5);
  } else {
    safeNeg = (typeof errCode === 'number' && Number.isInteger(errCode) && errCode < 0)
      ? errCode
      : -5;
    try {
      code = util.getSystemErrorName(safeNeg) || 'EIO';
    } catch {
      code = 'EIO';
    }
  }
  const syscall = typeof syscallOrId === 'string'
    ? syscallOrId
    : (BATCH_SYSCALLS[syscallOrId] || 'io_uring');
  const desc = util.getSystemErrorMessage
    ? util.getSystemErrorMessage(safeNeg)
    : (POSIX_ERRNO_MESSAGES[code] || code);
  const msg = filePath !== undefined && filePath !== null
    ? `${code}: ${desc}, ${syscall} '${filePath}'`
    : `${code}: ${desc}, ${syscall}`;
  const err = new Error(msg);
  err.errno = safeNeg;
  err.code = code;
  err.syscall = syscall;
  if (filePath !== undefined && filePath !== null) {
    err.path = filePath;
  }
  err.stack = `Error: ${msg}`;
  return err;
}

function validateAbortSignal(signal) {
  if (signal !== undefined && signal !== null) {
    if (
      typeof signal !== 'object' ||
      typeof signal.aborted !== 'boolean' ||
      typeof signal.addEventListener !== 'function' ||
      typeof signal.removeEventListener !== 'function'
    ) {
      throw createTypedError(TypeError, 'The "signal" argument must be an instance of AbortSignal.', 'ERR_INVALID_ARG_TYPE');
    }
  }
}

/**
 * Attaches caller JS stack frames to stackless native C++ rejections.
 */
function attachCallerStack(err, callerFn = attachCallerStack) {
  if (err && typeof err === 'object' && typeof err.stack === 'string' && !err.stack.includes('\n    at ')) {
    const holder = { name: err.name, message: err.message };
    Error.captureStackTrace(holder, callerFn);
    if (!holder.stack.includes('\n    at ')) {
      Error.captureStackTrace(holder, attachCallerStack);
    }
    err.stack = holder.stack;
  }
  return err;
}

function onNativeReject(err) {
  throw attachCallerStack(err, onNativeReject);
}

function createCallerRejectHandler(callerFn) {
  if (typeof callerFn === 'function' && callerFn.constructor && callerFn.constructor.name === 'AsyncFunction') {
    return function rejectWithCallerStack(err) {
      throw attachCallerStack(err, callerFn);
    };
  }
  return onNativeReject;
}

function wrapWithAbortSignal(promise, signal, callerFn = wrapWithAbortSignal, onCancel = undefined) {
  try {
    validateAbortSignal(signal);
    if (signal && signal.aborted) {
      if (typeof onCancel === 'function') {
        try {
          onCancel();
        } catch {}
      }
      Promise.resolve(promise).catch(() => {});
      throw createAbortError(signal);
    }
  } catch (err) {
    Promise.resolve(promise).catch(() => {});
    return Promise.reject(attachCallerStack(err, callerFn));
  }

  const basePromise = Promise.resolve(promise);
  if (!signal) {
    return basePromise.catch(onNativeReject);
  }

  return new Promise((resolve, reject) => {
    const onAbort = () => {
      if (typeof onCancel === 'function') {
        try {
          onCancel();
        } catch {}
      }
      reject(attachCallerStack(createAbortError(signal), onAbort));
    };
    function onSignalReject(err) {
      signal.removeEventListener('abort', onAbort);
      reject(attachCallerStack(err, onSignalReject));
    }
    signal.addEventListener('abort', onAbort, { once: true });
    basePromise.then(
      (val) => {
        signal.removeEventListener('abort', onAbort);
        resolve(val);
      },
      onSignalReject
    );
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

function delayWithAbort(ms, signal) {
  if (signal && signal.aborted) {
    return Promise.reject(createAbortError(signal));
  }
  return new Promise((resolve, reject) => {
    let timer;
    const onAbort = () => {
      clearTimeout(timer);
      reject(createAbortError(signal));
    };
    timer = setTimeout(() => {
      if (signal) signal.removeEventListener('abort', onAbort);
      resolve();
    }, ms);
    if (signal) {
      signal.addEventListener('abort', onAbort, { once: true });
    }
  });
}

async function retryWithAbort({ fn, maxRetries = 0, retryDelay = 100, retryCodes, signal, mapError }) {
  for (let attempt = 0; ; attempt++) {
    try {
      return await fn();
    } catch (rawErr) {
      const err = mapError ? mapError(rawErr) : rawErr;
      if (attempt < maxRetries && err && retryCodes && retryCodes.has(err.code)) {
        if (retryDelay > 0) {
          await delayWithAbort(retryDelay, signal);
        } else if (signal && signal.aborted) {
          throw createAbortError(signal);
        }
        continue;
      }
      throw err;
    }
  }
}

module.exports = {
  createTypedError,
  createAbortError,
  createMethodNotImplementedError,
  createErrnoError,
  createBatchErrnoError,
  validateAbortSignal,
  attachCallerStack,
  createCallerRejectHandler,
  wrapWithAbortSignal,
  attachAbortCleanup,
  delayWithAbort,
  retryWithAbort,
};
