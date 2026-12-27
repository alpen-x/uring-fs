'use strict';

const pathModule = require('node:path');
const { detectLibc } = require('./libc');
const { MAX_IO_CHUNK } = require('./constants');

const ROOT_DIR = pathModule.join(__dirname, '..');

/**
 * Resolves and loads the native io_uring addon (or stub) from the current process env.
 */
function createNativeLoader() {
  let native = null;
  let loadError = null;
  const candidates = [];

  if (process.env.URING_FS_DISABLE_NATIVE === '1') {
    loadError = new Error('Native addon disabled via URING_FS_DISABLE_NATIVE=1');
  } else if (process.env.URING_FS_DISABLE_NATIVE === 'stub') {
    native = {
      isSupported: () => false,
      getUnsupportedReason: () => 'Simulated addon_stub via URING_FS_DISABLE_NATIVE=stub',
      setOptimisticReadSize: (bytes) => Math.min(Math.max(0, Math.trunc(Number(bytes) || 0)), MAX_IO_CHUNK),
      probeDisallowedOpcode: () => ({ restricted: false, blockedSocketErrno: -38 }),
      setRestrictionsConfig: (enabled) => Boolean(enabled),
      isShardPoolAvailable: () => false,
      releaseFixedBufferSlot: () => false,
      acquireFixedBufferSlot: () => null,
      allocAlignedBuffer: () => null,
      configureFixedBuffers: () => ({ mode: 'disabled', registered: false, slots: 0, fixedReadMaxBytes: 0, fixedWriteMaxBytes: 0 }),
      getFixedBufferBackingBuffer: () => null,
    };
  } else {
    if (process.env.URING_FS_PREBUILD_ONLY !== '1') {
      candidates.push(pathModule.join(ROOT_DIR, 'build', 'Release', 'uring_fs.node'));
    }

    if (process.platform === 'linux' && process.env.URING_FS_IGNORE_PREBUILDS !== '1') {
      const libc = detectLibc();
      if (libc) {
        candidates.push(pathModule.join(ROOT_DIR, 'prebuilds', `linux-${process.arch}`, `uring_fs.${libc}.node`));
        candidates.push(`@alpenx/uring-fs-linux-${process.arch}-${libc}`);
        candidates.push(`@uring-fs/linux-${process.arch}-${libc}`);
      }
      candidates.push(pathModule.join(ROOT_DIR, 'prebuilds', `linux-${process.arch}`, 'uring_fs.node'));
      candidates.push(`@alpenx/uring-fs-linux-${process.arch}`);
      candidates.push(`@uring-fs/linux-${process.arch}`);
    }
  }

  for (const candidate of candidates) {
    try {
      native = require(candidate);
      loadError = null;
      break;
    } catch (err) {
      if (!loadError || err.code === 'ERR_DLOPEN_FAILED' || loadError.code === 'MODULE_NOT_FOUND') {
        loadError = err;
      }
    }
  }

  return { native, loadError };
}

module.exports = {
  MAX_IO_CHUNK,
  createNativeLoader,
};
