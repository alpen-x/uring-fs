'use strict';

const fsPromises = require('node:fs/promises');
const pathModule = require('node:path');
const { F_OK } = require('./constants');
const { UringStats } = require('./stats');
const { normalizePath, parseFileMode, createTypedError, validateNonNegInt } = require('./validators');
const { retryWithAbort } = require('./errors');
const RETRYABLE_RMDIR_CODES = new Set(['EBUSY', 'ENOTEMPTY', 'EPERM', 'EMFILE', 'ENFILE']);
const {
  isNativeFastPath,
  getNative,
  executeBackendOp,
  withProviderHandle,
  invokeProviderMethod,
  isShardPoolAvailable,
} = require('./backend');

const TRUE_FN = () => true;
const FALSE_FN = () => false;

async function dispatchSimpleMetaOp(
  opName,
  filePath,
  options,
  nativeFn,
  workerArgsFn,
  providerFn,
  transformFn,
  callerFn
) {
  const signal = options && typeof options === 'object' ? options.signal : undefined;
  const normalized = Array.isArray(filePath) ? filePath.map(normalizePath) : normalizePath(filePath);
  let isCustomProvider = false;

  const res = await executeBackendOp({
    options,
    signal,
    callerFn: callerFn || dispatchSimpleMetaOp,
    onProvider: (provider) => {
      isCustomProvider = provider !== fsPromises;
      return providerFn(provider, normalized, signal);
    },
    onWorker: (pool) => pool.exec(opName, workerArgsFn(normalized)),
    onNative: (native) => nativeFn(native, normalized),
  });

  if (isCustomProvider) {
    return res;
  }
  return transformFn ? transformFn(res) : undefined;
}

function createStatOp(isLstat) {
  const opName = isLstat ? 'lstat' : 'stat';
  const callerFn = async function statOp(filePath, options) {
    const useBigInt = Boolean(options && typeof options === 'object' && options.bigint);
    const statOpts = useBigInt ? { bigint: true } : undefined;
    return await dispatchSimpleMetaOp(
      opName,
      filePath,
      options,
      (n, p) => n[opName](p),
      (p) => (useBigInt ? [p, { bigint: true }] : [p]),
      (pr, p) => (
        isLstat && typeof pr.lstat !== 'function'
          ? invokeProviderMethod(pr, 'stat', fsPromises.stat, p, statOpts)
          : invokeProviderMethod(pr, opName, fsPromises[opName], p, statOpts)
      ),
      (raw) => new UringStats(raw, useBigInt),
      callerFn
    );
  };
  return callerFn;
}

const stat = createStatOp(false);
const lstat = createStatOp(true);

async function access(filePath, modeOrOptions, options) {
  let mode = F_OK;
  let opts = options;

  if (typeof modeOrOptions === 'number') {
    mode = modeOrOptions;
  } else if (modeOrOptions && typeof modeOrOptions === 'object') {
    opts = modeOrOptions;
    if (modeOrOptions.mode !== undefined) {
      mode = modeOrOptions.mode;
    }
  } else if (modeOrOptions !== undefined) {
    throw createTypedError(TypeError, `The "mode" argument must be of type number. Received ${typeof modeOrOptions}`, 'ERR_INVALID_ARG_TYPE');
  }

  if (typeof mode !== 'number' || !Number.isSafeInteger(mode) || mode < 0 || mode > 7) {
    throw createTypedError(RangeError, `The value of "mode" is out of range. It must be an integer >= 0 && <= 7. Received ${mode}`, 'ERR_OUT_OF_RANGE');
  }

  const signal = opts && opts.signal;
  const normalized = normalizePath(filePath);

  await executeBackendOp({
    options: opts,
    signal,
    callerFn: access,
    onProvider: (provider) => {
      if (typeof provider.access === 'function') {
        return provider.access(normalized, mode);
      }
      return invokeProviderMethod(provider, 'stat', fsPromises.stat, normalized).then(() => undefined);
    },
    onWorker: (pool) => pool.exec('access', [normalized, mode]),
    onNative: (native) => native.access(normalized, mode),
  });
}

function exists(filePath, options) {
  if (options === undefined && typeof filePath === 'string' && filePath.indexOf('\0') === -1 && isNativeFastPath()) {
    return getNative().access(filePath, F_OK).then(TRUE_FN, FALSE_FN);
  }
  return access(filePath, F_OK, options).then(TRUE_FN, (err) => {
    if (
      err instanceof TypeError ||
      (err && (err.code === 'ABORT_ERR' || err.code === 'ERR_URING_UNSUPPORTED' || err.code === 'ERR_INVALID_ARG_TYPE'))
    ) {
      throw err;
    }
    return false;
  });
}

async function unlink(filePath, options) {
  return await dispatchSimpleMetaOp(
    'unlink',
    filePath,
    options,
    (n, p) => n.unlink(p),
    (p) => [p],
    (pr, p) => invokeProviderMethod(pr, 'unlink', fsPromises.unlink, p),
    null,
    unlink
  );
}

async function rmdir(dirPath, options) {
  let safeOpts = undefined;
  let maxRetries = 0;
  let retryDelay = 100;
  const signal = options && typeof options === 'object' ? options.signal : undefined;
  if (options && typeof options === 'object') {
    safeOpts = {};
    if (options.maxRetries !== undefined) {
      maxRetries = validateNonNegInt(options.maxRetries, 'maxRetries');
      safeOpts.maxRetries = maxRetries;
    }
    if (options.retryDelay !== undefined) {
      retryDelay = validateNonNegInt(options.retryDelay, 'retryDelay');
      safeOpts.retryDelay = retryDelay;
    }
  }
  return await dispatchSimpleMetaOp(
    'rmdir',
    dirPath,
    options,
    (n, p) => retryWithAbort({
      fn: () => n.rmdir(p),
      maxRetries,
      retryDelay,
      retryCodes: RETRYABLE_RMDIR_CODES,
      signal,
    }),
    (p) => (safeOpts ? [p, safeOpts] : [p]),
    (pr, p) => invokeProviderMethod(pr, 'rmdir', fsPromises.rmdir, p, safeOpts),
    null,
    rmdir
  );
}

async function mkdirRecursiveNative(native, resolved, mode, options) {
  const checkExistingDir = async (eexistErr) => {
    let st;
    try {
      st = await stat(resolved, options);
    } catch {
      throw eexistErr;
    }
    if (st.isDirectory()) return true;
    throw eexistErr;
  };

  try {
    await native.mkdir(resolved, mode);
    return resolved;
  } catch (err) {
    if (err.code === 'EEXIST') {
      await checkExistingDir(err);
      return undefined;
    }
    if (err.code !== 'ENOENT') {
      throw err;
    }
    const parent = pathModule.dirname(resolved);
    if (parent === resolved) {
      throw err;
    }
    const firstCreated = await mkdir(parent, { ...(typeof options === 'object' ? options : {}), recursive: true, mode });
    try {
      await native.mkdir(resolved, mode);
      return firstCreated ?? resolved;
    } catch (e2) {
      if (e2.code !== 'EEXIST') {
        throw e2;
      }
      await checkExistingDir(e2);
      return firstCreated;
    }
  }
}

async function mkdir(dirPath, options) {
  let mode = 0o777;
  let recursive = false;
  let signal = undefined;

  if (typeof options === 'number') {
    mode = options;
  } else if (options && typeof options === 'object') {
    if (options.mode !== undefined) mode = options.mode;
    if (options.recursive !== undefined) recursive = Boolean(options.recursive);
    signal = options.signal;
  }

  const numericMode = parseFileMode(mode, 0o777);
  const normalized = normalizePath(dirPath);
  const opts = typeof options === 'object' ? options : undefined;

  return await executeBackendOp({
    options: opts,
    signal,
    callerFn: mkdir,
    onProvider: (provider) =>
      invokeProviderMethod(provider, 'mkdir', fsPromises.mkdir, normalized, { recursive, mode: numericMode }),
    onWorker: (pool) => pool.exec('mkdir', [normalized, { recursive, mode: numericMode }]),
    onNative: async (native) => {
      if (!recursive) {
        await native.mkdir(normalized, numericMode);
        return undefined;
      }
      const resolved = pathModule.resolve(normalized);
      if (isShardPoolAvailable() && typeof native.mkdirRecursive === 'function') {
        return await native.mkdirRecursive(resolved, numericMode);
      }
      return await mkdirRecursiveNative(native, resolved, numericMode, options);
    },
  });
}

function createDualPathMetaOp(opName) {
  const callerFn = async function dualPathOp(srcPath, destPath, options) {
    return await dispatchSimpleMetaOp(
      opName,
      [srcPath, destPath],
      options,
      (n, [a, b]) => n[opName](a, b),
      ([a, b]) => [a, b],
      (pr, [a, b]) => invokeProviderMethod(pr, opName, fsPromises[opName], a, b),
      null,
      callerFn
    );
  };
  return callerFn;
}

const rename = createDualPathMetaOp('rename');
const link = createDualPathMetaOp('link');

async function symlink(target, linkPath, typeOrOptions, optionsArg) {
  const type = typeof typeOrOptions === 'string'
    ? typeOrOptions
    : (typeOrOptions && typeof typeOrOptions === 'object' && typeof typeOrOptions.type === 'string' ? typeOrOptions.type : undefined);
  const options = typeof optionsArg === 'object' && optionsArg !== null
    ? optionsArg
    : (typeof typeOrOptions === 'object' && typeOrOptions !== null ? typeOrOptions : undefined);

  return await dispatchSimpleMetaOp(
    'symlink',
    [target, linkPath],
    options,
    (n, [t, l]) => n.symlink(t, l),
    ([t, l]) => [t, l, type],
    (pr, [t, l]) => invokeProviderMethod(pr, 'symlink', fsPromises.symlink, t, l, type),
    null,
    symlink
  );
}



async function syncFile(filePath, datasyncOnly, options, callerFn) {
  return await dispatchSimpleMetaOp(
    'fsync',
    filePath,
    options,
    (n, p) => n.fsync(p, datasyncOnly),
    (p) => [p, datasyncOnly],
    (pr, p, signal) => {
      const method = datasyncOnly ? 'fdatasync' : 'fsync';
      if (typeof pr[method] === 'function') {
        return pr[method](p);
      }
      return withProviderHandle(pr, p, 'r', undefined, signal, method, (fh) =>
        datasyncOnly ? fh.datasync() : fh.sync()
      );
    },
    null,
    callerFn
  );
}

async function fsync(filePath, options) {
  return await syncFile(filePath, false, options, fsync);
}

async function fdatasync(filePath, options) {
  return await syncFile(filePath, true, options, fdatasync);
}

module.exports = {
  stat,
  lstat,
  access,
  exists,
  unlink,
  rmdir,
  mkdir,
  rename,
  symlink,
  link,
  fsync,
  fdatasync,
};
