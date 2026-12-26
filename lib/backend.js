'use strict';

const fsPromises = require('node:fs/promises');
const {
  validateAbortSignal,
  createAbortError,
  createMethodNotImplementedError,
  wrapWithAbortSignal,
  attachAbortCleanup,
} = require('./errors');
const { MAX_IO_CHUNK, createNativeLoader } = require('./native_loader');
const {
  resolveCustomProvider,
  normalizeFallbackOption,
  createBackendConfig,
} = require('./backend_config');

const nativeState = createNativeLoader();
const {
  config,
  getNative,
  getWorkerPool,
  isShardPoolAvailable,
  closeFallbackWorkers,
  isUringSupported,
  getActiveBackend,
  getUnsupportedReason,
  configure,
  setOptimisticReadSize,
} = createBackendConfig(nativeState);

const BACKEND_IO_URING = Object.freeze({ type: 'io_uring' });
const BACKEND_WORKER = Object.freeze({ type: 'worker' });
const BACKEND_FS = Object.freeze({ type: 'provider', provider: fsPromises });

/**
 * Returns detailed io_uring ring statistics and batching telemetry.
 */
function getRingStats() {
  const native = getNative();
  if (!native || typeof native.getRingStats !== 'function') {
    return {
      supported: false,
      activeBackend: getActiveBackend(),
      queueDepth: 0,
      activeRequests: 0,
      inFlightSqes: 0,
      pendingOverflowQueue: 0,
      totalRequests: 0,
      totalSqesPrepared: 0,
      totalSubmitSyscalls: 0,
      totalCqesReaped: 0,
      peakInFlight: 0,
      overflowQueued: 0,
      credentialResets: 0,
      optimisticReadSize: config.optimisticReadSize,
      directFdsSupported: false,
      directFdTableSize: 0,
      directFdsInUse: 0,
      restrictionsSupported: false,
      allowedOpcodesCount: 0,
      cqSize: 0,
      cqOverflows: 0,
      cancelRequests: 0,
      syscallsSavedByBatching: 0,
      shardPoolAttachedWq: false,
      ftruncateSupported: false,
      fixedBuffersMode: config.fixedBuffers,
      fixedBuffersRegistered: false,
      fixedBufferSlots: 0,
      fixedBuffersInUse: 0,
      fixedReadMaxBytes: config.fixedReadMaxBytes,
      fixedWriteMaxBytes: config.fixedWriteMaxBytes,
    };
  }
  const raw = native.getRingStats();
  const syscallsSaved = Math.max(0, raw.totalSqesPrepared - raw.totalSubmitSyscalls);
  return {
    ...raw,
    activeBackend: getActiveBackend(),
    syscallsSavedByBatching: syscallsSaved,
  };
}

function probeRingRestriction() {
  const native = getNative();
  if (!isUringSupported() || !native || typeof native.probeDisallowedOpcode !== 'function') {
    return { restricted: false, blockedSocketErrno: -38 };
  }
  return native.probeDisallowedOpcode();
}

function getRingStatus() {
  const ringStats = getRingStats();
  return {
    activeBackend: ringStats.activeBackend,
    isUringSupported: isUringSupported(),
    fallbackReason: getUnsupportedReason(),
    restrictionsSupported: ringStats.restrictionsSupported,
    allowedOpcodesCount: ringStats.allowedOpcodesCount,
    queueDepth: ringStats.queueDepth,
    cqSize: ringStats.cqSize,
    optimisticReadSize: ringStats.optimisticReadSize,
    shardPoolAttachedWq: Boolean(ringStats.shardPoolAttachedWq),
    ftruncateSupported: Boolean(ringStats.ftruncateSupported),
    fixedBuffersMode: ringStats.fixedBuffersMode || config.fixedBuffers,
    fixedBuffersRegistered: Boolean(ringStats.fixedBuffersRegistered),
    fixedBufferSlots: ringStats.fixedBufferSlots || 0,
    fixedBuffersInUse: ringStats.fixedBuffersInUse || 0,
    fixedReadMaxBytes: ringStats.fixedReadMaxBytes ?? config.fixedReadMaxBytes,
    fixedWriteMaxBytes: ringStats.fixedWriteMaxBytes ?? config.fixedWriteMaxBytes,
  };
}

/**
 * Selects which execution backend should handle the current operation.
 * @returns {{ type: 'io_uring' } | { type: 'worker' } | { type: 'provider', provider: any }}
 */
function selectExecutionBackend(options) {
  const strict = options && typeof options === 'object' ? options.strict : undefined;
  const perCallFallback = options && typeof options === 'object' ? options.fallback : undefined;
  const normalizedPerCall = perCallFallback !== undefined ? normalizeFallbackOption(perCallFallback) : undefined;
  const forcePerCallFallback = normalizedPerCall !== undefined && normalizedPerCall !== false;

  if (isUringSupported() && !config.forceFallback && !forcePerCallFallback) {
    return BACKEND_IO_URING;
  }

  const effectiveFallback = normalizedPerCall !== undefined ? normalizedPerCall : config.fallback;

  if (strict === true || effectiveFallback === false) {
    const err = new Error(`io_uring is unavailable: ${getUnsupportedReason() || 'disabled by configuration'}`);
    err.code = 'ERR_URING_UNSUPPORTED';
    throw err;
  }

  if (effectiveFallback === 'worker') {
    return BACKEND_WORKER;
  }

  if (typeof effectiveFallback === 'object' && effectiveFallback !== null) {
    return { type: 'provider', provider: resolveCustomProvider(effectiveFallback) };
  }

  return BACKEND_FS;
}

function invokeNativeWithCancel(native, signal, fn) {
  if (!signal || !native || typeof native.getLastCancelToken !== 'function' || typeof native.cancelRequest !== 'function') {
    return { promise: fn(native), onCancel: undefined };
  }
  const before = native.getLastCancelToken();
  const promise = fn(native);
  const after = native.getLastCancelToken();
  const onCancel = (after > before)
    ? () => {
        try {
          native.cancelRequest(after);
        } catch {}
      }
    : undefined;
  return { promise, onCancel };
}

/**
 * Executes an operation through the selected backend strategy (provider, worker, or io_uring),
 * centralizing AbortSignal validation, pre-abort short-circuiting, and caller stack capture.
 */
function executeBackendOp({ options, signal, callerFn, onProvider, onWorker, onNative }) {
  try {
    validateAbortSignal(signal);
    if (signal && signal.aborted) {
      throw createAbortError(signal);
    }

    const backend = selectExecutionBackend(options);
    let opPromise;
    let onCancel;
    if (backend.type === 'provider') {
      opPromise = onProvider(backend.provider);
    } else if (backend.type === 'worker') {
      opPromise = onWorker(getWorkerPool());
    } else {
      const invoked = invokeNativeWithCancel(getNative(), signal, onNative);
      opPromise = invoked.promise;
      onCancel = invoked.onCancel;
    }

    return wrapWithAbortSignal(opPromise, signal, callerFn || executeBackendOp, onCancel);
  } catch (err) {
    return Promise.reject(err);
  }
}

async function withProviderHandle(provider, filePath, flags, mode, signal, methodName, fn) {
  if (typeof provider.open !== 'function') {
    throw createMethodNotImplementedError(`${methodName} or open`);
  }
  const openPromise = attachAbortCleanup(
    Promise.resolve(
      mode !== undefined
        ? provider.open(filePath, flags, mode)
        : provider.open(filePath, flags)
    ),
    signal,
    (fh) => {
      if (typeof fh.close === 'function') fh.close().catch(() => {});
    }
  );
  const fh = await wrapWithAbortSignal(openPromise, signal);
  try {
    return await wrapWithAbortSignal(Promise.resolve().then(() => fn(fh)), signal);
  } finally {
    if (fh && typeof fh.close === 'function') {
      await fh.close().catch(() => {});
    }
  }
}

function invokeProviderMethod(provider, method, fallbackFn, ...args) {
  if (typeof provider[method] === 'function') {
    return provider[method](...args);
  }
  if (provider === fsPromises && typeof fallbackFn === 'function') {
    return fallbackFn(...args);
  }
  throw createMethodNotImplementedError(method);
}

function isNativeFastPath(options) {
  if (!isUringSupported() || config.forceFallback) {
    return false;
  }
  if (options !== undefined && typeof options === 'object' && options !== null) {
    const fb = options.fallback;
    if (fb !== undefined && fb !== false && fb !== 'none') {
      return false;
    }
  }
  return true;
}

module.exports = {
  MAX_IO_CHUNK,
  config,
  getNative,
  getWorkerPool,
  resolveCustomProvider,
  configure,
  setOptimisticReadSize,
  closeFallbackWorkers,
  isUringSupported,
  isNativeFastPath,
  isShardPoolAvailable,
  getActiveBackend,
  getUnsupportedReason,
  getRingStats,
  probeRingRestriction,
  getRingStatus,
  selectExecutionBackend,
  invokeNativeWithCancel,
  executeBackendOp,
  withProviderHandle,
  invokeProviderMethod,
};
