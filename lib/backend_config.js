'use strict';

const { DedicatedWorkerPool } = require('./worker_fallback');
const { createTypedError } = require('./errors');
const { MAX_IO_CHUNK } = require('./native_loader');

function resolveCustomProvider(provider) {
  if (!provider || typeof provider !== 'object') {
    return null;
  }
  // Supports both objects with .promises (e.g. graceful-fs, memfs) and direct promise objects (e.g. fs-extra)
  if (provider.promises && typeof provider.promises.readFile === 'function') {
    return provider.promises;
  }
  if (typeof provider.readFile === 'function') {
    return provider;
  }
  throw createTypedError(
    TypeError,
    'Custom fallback provider must implement fs/promises-compatible methods (e.g. readFile, writeFile).',
    'ERR_INVALID_ARG_TYPE'
  );
}

function normalizeFallbackOption(val) {
  if (val === true || val === 'fs') return 'fs';
  if (val === false || val === 'none') return false;
  if (val === 'worker') return 'worker';
  if (typeof val === 'object' && val !== null) {
    resolveCustomProvider(val);
    return val;
  }
  throw createTypedError(
    TypeError,
    'The "fallback" option must be "fs", "worker", false, true, or an fs/promises-compatible provider object.',
    'ERR_INVALID_ARG_TYPE'
  );
}

function validateIntOption(options, next, key, min, max, rangeMsg) {
  if (options[key] === undefined) return false;
  const val = options[key];
  if (typeof val !== 'number') {
    throw createTypedError(TypeError, `The "${key}" option must be of type number. Received ${typeof val}`, 'ERR_INVALID_ARG_TYPE');
  }
  if (!Number.isSafeInteger(val) || val < min || val > max) {
    throw createTypedError(
      RangeError,
      rangeMsg || `The value of "${key}" is out of range. It must be an integer between ${min} and ${max}. Received ${val}`,
      'ERR_OUT_OF_RANGE'
    );
  }
  next[key] = val;
  return true;
}

function validateCoreConfigOptions(options, next) {
  if (options.fallback !== undefined) {
    next.fallback = normalizeFallbackOption(options.fallback);
  }
  if (options.forceFallback !== undefined) {
    if (typeof options.forceFallback !== 'boolean') {
      throw createTypedError(TypeError, `The "forceFallback" option must be of type boolean. Received ${typeof options.forceFallback}`, 'ERR_INVALID_ARG_TYPE');
    }
    next.forceFallback = options.forceFallback;
  }
  validateIntOption(options, next, 'workerPoolSize', 1, 256);
  if (validateIntOption(options, next, 'optimisticReadSize', 0, Number.MAX_SAFE_INTEGER, `The value of "optimisticReadSize" is out of range. It must be a non-negative safe integer. Received ${options.optimisticReadSize}`)) {
    next.optimisticReadSize = Math.min(next.optimisticReadSize, MAX_IO_CHUNK);
  }
  if (options.restrictions !== undefined) {
    if (typeof options.restrictions !== 'boolean') {
      throw createTypedError(TypeError, `The "restrictions" option must be of type boolean. Received ${typeof options.restrictions}`, 'ERR_INVALID_ARG_TYPE');
    }
    next.restrictions = options.restrictions;
  }
}

function validateFixedBufferConfigOptions(options, next) {
  let updateFixed = false;
  if (options.fixedBuffers !== undefined) {
    if (options.fixedBuffers === true) next.fixedBuffers = 'lazy';
    else if (options.fixedBuffers === false) next.fixedBuffers = 'disabled';
    else if (options.fixedBuffers === 'lazy' || options.fixedBuffers === 'eager' || options.fixedBuffers === 'disabled') {
      next.fixedBuffers = options.fixedBuffers;
    } else {
      throw createTypedError(TypeError, 'The "fixedBuffers" option must be "lazy", "eager", "disabled", or a boolean.', 'ERR_INVALID_ARG_TYPE');
    }
    updateFixed = true;
  }
  const fixedBounds = [
    ['fixedBufferSlots', 4, 64, 'The "fixedBufferSlots" option must be an integer between 4 and 64.'],
    ['fixedReadMaxBytes', 0, 65536, 'The "fixedReadMaxBytes" option must be an integer between 0 and 65536.'],
    ['fixedWriteMaxBytes', 0, 65536, 'The "fixedWriteMaxBytes" option must be an integer between 0 and 65536.'],
  ];
  for (const [key, min, max, msg] of fixedBounds) {
    if (validateIntOption(options, next, key, min, max, msg)) {
      updateFixed = true;
    }
  }
  return updateFixed;
}

/**
 * Factory creating per-module backend configuration & pool state from a loaded native handle.
 */
function createBackendConfig(nativeState) {
  const { native, loadError } = nativeState;
  const rawEnvFixedMax = process.env.URING_FS_FIXED_READ_MAX_BYTES;
  const envFixedMax = (rawEnvFixedMax !== undefined && rawEnvFixedMax.trim() !== '') ? Number(rawEnvFixedMax) : NaN;
  const rawEnvFixedWriteMax = process.env.URING_FS_FIXED_WRITE_MAX_BYTES;
  const envFixedWriteMax = (rawEnvFixedWriteMax !== undefined && rawEnvFixedWriteMax.trim() !== '') ? Number(rawEnvFixedWriteMax) : NaN;
  const config = {
    fallback: 'fs', // 'fs' | 'worker' | CustomProvider | false | true
    forceFallback: false,
    workerPoolSize: 2,
    optimisticReadSize: 64 * 1024,
    restrictions: process.env.URING_FS_RESTRICTIONS !== '0',
    fixedBuffers: 'lazy',
    fixedBufferSlots: 64,
    fixedReadMaxBytes: Number.isFinite(envFixedMax)
      ? Math.min(Math.max(0, Math.trunc(envFixedMax)), 65536)
      : 4096,
    fixedWriteMaxBytes: Number.isFinite(envFixedWriteMax)
      ? Math.min(Math.max(0, Math.trunc(envFixedWriteMax)), 65536)
      : 4096,
  };

  if (process.env.URING_FS_FALLBACK) {
    const envFallback = process.env.URING_FS_FALLBACK.trim().toLowerCase();
    if (envFallback === 'native' || envFallback === 'fs') {
      config.forceFallback = true;
      config.fallback = 'fs';
    } else if (envFallback === 'worker') {
      config.forceFallback = true;
      config.fallback = 'worker';
    } else if (envFallback === 'none' || envFallback === 'false') {
      config.fallback = false;
    }
  }

  let workerPool = null;
  let cachedShardPoolAvailable = null;

  function refreshShardPoolCache() {
    cachedShardPoolAvailable = Boolean(
      native && typeof native.isShardPoolAvailable === 'function' && native.isShardPoolAvailable()
    );
    return cachedShardPoolAvailable;
  }

  function isShardPoolAvailable() {
    return cachedShardPoolAvailable === null ? refreshShardPoolCache() : cachedShardPoolAvailable;
  }

  function getWorkerPool() {
    if (!workerPool) {
      workerPool = new DedicatedWorkerPool(config.workerPoolSize);
    }
    return workerPool;
  }

  async function closeFallbackWorkers() {
    if (workerPool) {
      const pool = workerPool;
      workerPool = null;
      await pool.terminate();
    }
  }

  function isUringSupported() {
    return Boolean(native && typeof native.isSupported === 'function' && native.isSupported());
  }

  function getActiveBackend() {
    if (isUringSupported() && !config.forceFallback) return 'io_uring';
    if (config.fallback === false) return 'none';
    if (config.fallback === 'worker') return 'worker';
    if (typeof config.fallback === 'object' && config.fallback !== null) return 'custom';
    return 'fs';
  }

  function getUnsupportedReason() {
    if (isUringSupported()) return null;
    if (loadError) return `Failed to load native binary: ${loadError.message}`;
    if (native && typeof native.getUnsupportedReason === 'function') {
      return native.getUnsupportedReason() || 'io_uring is not supported in this environment';
    }
    return 'Unsupported platform';
  }

  function configure(options = {}) {
    if (options === null || typeof options !== 'object' || Array.isArray(options)) {
      throw createTypedError(TypeError, `The "options" argument must be of type object. Received ${options === null ? 'null' : typeof options}`, 'ERR_INVALID_ARG_TYPE');
    }

    const prev = { ...config };
    const next = { ...config };
    validateCoreConfigOptions(options, next);
    const updateFixed = validateFixedBufferConfigOptions(options, next);

    try {
      config.fallback = next.fallback;
      config.forceFallback = next.forceFallback;
      if (options.workerPoolSize !== undefined) {
        config.workerPoolSize = next.workerPoolSize;
        if (workerPool && workerPool.poolSize !== next.workerPoolSize) {
          workerPool.resize(next.workerPoolSize);
        }
      }
      if (options.optimisticReadSize !== undefined) {
        config.optimisticReadSize = next.optimisticReadSize;
        if (native && typeof native.setOptimisticReadSize === 'function') {
          native.setOptimisticReadSize(next.optimisticReadSize);
        }
      }
      if (options.restrictions !== undefined) {
        config.restrictions = next.restrictions;
        if (native && typeof native.setRestrictionsConfig === 'function') {
          const applied = native.setRestrictionsConfig(next.restrictions);
          if (typeof native.isSupported === 'function' && native.isSupported()) {
            config.restrictions = Boolean(applied);
          }
        }
        refreshShardPoolCache();
      }
      config.fixedBuffers = next.fixedBuffers;
      config.fixedBufferSlots = next.fixedBufferSlots;
      config.fixedReadMaxBytes = next.fixedReadMaxBytes;
      config.fixedWriteMaxBytes = next.fixedWriteMaxBytes;
      if (updateFixed && native && typeof native.configureFixedBuffers === 'function') {
        const appliedFixed = native.configureFixedBuffers(
          config.fixedBuffers,
          config.fixedBufferSlots,
          config.fixedReadMaxBytes,
          config.fixedWriteMaxBytes
        );
        if (appliedFixed && typeof appliedFixed === 'object' && typeof native.isSupported === 'function' && native.isSupported()) {
          if (typeof appliedFixed.mode === 'string') config.fixedBuffers = appliedFixed.mode;
          if (typeof appliedFixed.fixedReadMaxBytes === 'number') config.fixedReadMaxBytes = appliedFixed.fixedReadMaxBytes;
          if (typeof appliedFixed.fixedWriteMaxBytes === 'number') config.fixedWriteMaxBytes = appliedFixed.fixedWriteMaxBytes;
        }
      }
    } catch (err) {
      Object.assign(config, prev);
      throw err;
    }

    return {
      fallback: typeof config.fallback === 'object' ? 'custom' : config.fallback,
      forceFallback: config.forceFallback,
      workerPoolSize: config.workerPoolSize,
      optimisticReadSize: config.optimisticReadSize,
      restrictions: config.restrictions,
      fixedBuffers: config.fixedBuffers,
      fixedBufferSlots: config.fixedBufferSlots,
      fixedReadMaxBytes: config.fixedReadMaxBytes,
      fixedWriteMaxBytes: config.fixedWriteMaxBytes,
    };
  }

  function setOptimisticReadSize(bytes) {
    if (typeof bytes !== 'number' || !Number.isSafeInteger(bytes) || bytes < 0) {
      throw createTypedError(TypeError, 'The "bytes" argument must be a non-negative safe integer.', 'ERR_INVALID_ARG_VALUE');
    }
    const size = Math.min(bytes, MAX_IO_CHUNK);
    config.optimisticReadSize = size;
    if (native && typeof native.setOptimisticReadSize === 'function') {
      native.setOptimisticReadSize(size);
    }
    return size;
  }

  return {
    config,
    getNative: () => native,
    getWorkerPool,
    isShardPoolAvailable,
    closeFallbackWorkers,
    isUringSupported,
    getActiveBackend,
    getUnsupportedReason,
    configure,
    setOptimisticReadSize,
  };
}

module.exports = {
  resolveCustomProvider,
  normalizeFallbackOption,
  createBackendConfig,
};
