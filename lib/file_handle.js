'use strict';

const fs = require('node:fs');
const pathModule = require('node:path');
const { promisify } = require('node:util');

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
const { fhReadViewAt } = require('./ops_zerocopy');
const {
  validateNonNegInt,
  validateBufferOrView,
  toByteView,
  parseEncodingAndSignal,
  validateAbortSignal,
  parseFileMode,
  createAbortError,
  createErrnoError,
  wrapWithAbortSignal,
  validateUint32Id,
  toUnixSeconds,
} = require('./validators');
const { getNative, isShardPoolAvailable, invokeNativeWithCancel } = require('./backend');
const {
  normalizeReadArgs,
  normalizeWritePayload,
  runReadAtCore,
  runReadBatchAtCore,
  runReadvCore,
  runWritevCore,
  runFallocateCore,
} = require('./file_handle_ops');

/**
 * Persistent file handle backed by io_uring direct descriptors or Node FileHandle fallback.
 */
class UringFileHandle {
  #backend;
  #path;
  #flags;
  #mode;
  #fd;
  #directSlot;
  #nodeHandle;
  #closed = false;
  #activeOps = 0;
  #drainResolvers = [];
  #closePromise = null;
  #boundExec = (sig, fn, onNative, onNh) => this.#execHandleBackend(sig, fn, onNative, onNh);

  constructor(backend, path, flags, mode, descriptorInfo, nodeHandle = null) {
    this.#backend = backend;
    this.#path = pathModule.resolve(path);
    this.#flags = flags;
    this.#mode = mode;
    this.#fd = descriptorInfo?.fd ?? -1;
    this.#directSlot = descriptorInfo?.directSlot ?? -1;
    this.#nodeHandle = nodeHandle;
  }

  get path() { return this.#path; }
  get closed() { return this.#closed; }
  get _backend() { return this.#backend; }
  get directSlot() { return this.#closed ? -1 : this.#directSlot; }

  get fd() {
    if (this.#closed) return -1;
    if (this.#backend === 'io_uring') return this.#fd;
    return this.#nodeHandle ? this.#nodeHandle.fd : -1;
  }

  #ensureOpen() {
    if (this.#closed) {
      throw createErrnoError('EBADF', 'filehandle');
    }
  }

  #endOp() {
    this.#activeOps--;
    if (this.#activeOps === 0 && this.#drainResolvers.length > 0) {
      const resolvers = this.#drainResolvers;
      this.#drainResolvers = [];
      for (const resolve of resolvers) resolve();
    }
  }

  async #withActiveOp(signal, fn) {
    this.#ensureOpen();
    validateAbortSignal(signal);
    if (signal && signal.aborted) {
      throw createAbortError(signal);
    }
    this.#activeOps++;
    try {
      return await fn();
    } finally {
      this.#endOp();
    }
  }

  #trackRawOp(rawPromise) {
    this.#activeOps++;
    Promise.resolve(rawPromise).then(() => this.#endOp(), () => this.#endOp());
    return rawPromise;
  }

  #execHandleBackend(signal, callerFn, nativeFn, nodeFn) {
    if (this.#backend === 'io_uring') {
      const { promise, onCancel } = invokeNativeWithCancel(
        getNative(),
        signal,
        (n) => nativeFn(n, this.#fd, this.#directSlot)
      );
      return wrapWithAbortSignal(this.#trackRawOp(promise), signal, callerFn, onCancel);
    }
    return wrapWithAbortSignal(this.#trackRawOp(nodeFn(this.#nodeHandle)), signal, callerFn);
  }

  #dispatchHandleOp(signal, callerFn, nativeFn, nodeFn) {
    return this.#withActiveOp(signal, () =>
      this.#execHandleBackend(signal, callerFn, nativeFn, nodeFn)
    );
  }

  #dispatchFdPosix(methodName, signal, callerFn, prepareArgs, onNative, onFallbackFd) {
    const syscall = methodName === 'utimes' ? 'futime' : `f${methodName}`;
    return this.#withActiveOp(signal, () => {
      const args = prepareArgs();
      return this.#execHandleBackend(
        signal,
        callerFn,
        (n, fd, slot) => {
          const supportsDirectOnly = (methodName === 'truncate');
          const supported = (supportsDirectOnly || fd >= 0) && (
            isShardPoolAvailable() ||
            (supportsDirectOnly && isNativeFtruncateSupported(n))
          );
          if (supported) return onNative(n, fd, slot, ...args);
          return fd >= 0 ? onFallbackFd(fd, ...args) : Promise.reject(createErrnoError('ENOSYS', syscall));
        },
        (nh) => nh[methodName](...args)
      );
    });
  }

  _withBorrowedDescriptor(signal, fn) {
    return this.#withActiveOp(signal, () => fn(this.fd, this.#path, this.#backend, (p) => this.#trackRawOp(p)));
  }

  async #writeCore(buffer, offsetOrPosition, lengthOrEncoding, position, callerFn) {
    const { callerBuffer, data, offset, length, position: pos } = normalizeWritePayload(
      buffer,
      offsetOrPosition,
      lengthOrEncoding,
      position
    );
    const res = await this.#execHandleBackend(
      undefined,
      callerFn,
      (n, fd, slot) => n.fhWrite(fd, slot, toByteView(data), offset, length, pos, this.#flags),
      (nh) => nh.write(data, offset, length, pos < 0 ? null : pos)
    );
    return { bytesWritten: typeof res === 'number' ? res : res.bytesWritten, buffer: callerBuffer };
  }

  async read(buffer, offset, length, position) {
    return await this.#withActiveOp(undefined, async () => {
      const { callerBuffer, targetBuf, offset: bufOffset, length: readLen, position: pos } = normalizeReadArgs(
        buffer,
        offset,
        length,
        position
      );
      const res = await this.#execHandleBackend(
        undefined,
        this.read,
        (n, fd, slot) => n.fhRead(fd, slot, toByteView(targetBuf), bufOffset, readLen, pos),
        (nh) => nh.read(targetBuf, bufOffset, readLen, pos < 0 ? null : pos)
      );
      return { bytesRead: typeof res === 'number' ? res : res.bytesRead, buffer: callerBuffer };
    });
  }

  async readAt(offset, length, options) {
    const signal = options && typeof options === 'object' ? options.signal : undefined;
    return await this.#withActiveOp(signal, async () => {
      validateNonNegInt(offset, 'offset');
      validateNonNegInt(length, 'length');
      const { encoding } = parseEncodingAndSignal(options);
      return await runReadAtCore(
        this.#backend,
        this.#boundExec,
        offset,
        length,
        encoding,
        signal,
        this.readAt
      );
    });
  }

  async readViewAt(offset, length = 65536, options = undefined) {
    const signal = options && typeof options === 'object' ? options.signal : undefined;
    return await this.#withActiveOp(signal, async () =>
      await fhReadViewAt(this.#boundExec, offset, length, options, this.readViewAt)
    );
  }

  async readBatchAt(ranges, options = {}) {
    const signal = options && typeof options === 'object' ? options.signal : undefined;
    return await this.#withActiveOp(signal, () =>
      runReadBatchAtCore(this.#backend, this.#boundExec, ranges, options, signal, this.readBatchAt)
    );
  }

  async write(buffer, offsetOrPosition, lengthOrEncoding, position) {
    return await this.#withActiveOp(undefined, () =>
      this.#writeCore(buffer, offsetOrPosition, lengthOrEncoding, position, this.write)
    );
  }

  async writeAt(buffer, position) {
    return await this.#withActiveOp(undefined, async () => {
      if (typeof buffer !== 'string') validateBufferOrView(buffer, 'buffer');
      validateNonNegInt(position, 'position');
      const data = typeof buffer === 'string' ? Buffer.from(buffer, 'utf8') : buffer;
      const res = await this.#writeCore(data, 0, data.byteLength, position, this.writeAt);
      return res.bytesWritten;
    });
  }

  async readv(buffers, position = null) {
    return await this.#withActiveOp(undefined, () =>
      runReadvCore(this.#backend, this.#path, this.#boundExec, this.#nodeHandle, buffers, position, this.readv)
    );
  }

  async writev(buffers, position = null) {
    return await this.#withActiveOp(undefined, () =>
      runWritevCore(this.#backend, this.#flags, this.#boundExec, this.#nodeHandle, buffers, position, this.writev)
    );
  }

  async sync() {
    await this.#dispatchHandleOp(undefined, this.sync, (n, fd, slot) => n.fhSync(fd, slot, false), (nh) => nh.sync());
  }

  async datasync() {
    await this.#dispatchHandleOp(undefined, this.datasync, (n, fd, slot) => n.fhSync(fd, slot, true), (nh) => nh.datasync());
  }

  async fallocate(offset, length, mode = 0) {
    return await this.#withActiveOp(undefined, () =>
      runFallocateCore(this.#boundExec, offset, length, mode, this.fallocate)
    );
  }

  async fadvise(offset, length, advice) {
    return await this.#withActiveOp(undefined, async () => {
      validateNonNegInt(offset, 'offset');
      validateNonNegInt(length, 'length');
      validateNonNegInt(advice, 'advice');
      await this.#execHandleBackend(undefined, this.fadvise, (n, fd, slot) => n.fhFadvise(fd, slot, offset, length, advice), () => Promise.resolve());
    });
  }

  async stat(options) {
    const signal = options && typeof options === 'object' ? options.signal : undefined;
    const useBigInt = Boolean(options && typeof options === 'object' && options.bigint);
    const raw = await this.#dispatchHandleOp(signal, this.stat, (n, fd, slot) => n.fhStat(fd, slot), (nh) => nh.stat(options));
    return (raw instanceof UringStats) ? raw : new UringStats(raw, useBigInt);
  }

  async truncate(len = 0) {
    await this.#dispatchFdPosix(
      'truncate',
      undefined,
      this.truncate,
      () => [validateNonNegInt(len === undefined ? 0 : len, 'len')],
      (n, fd, slot, validLen) => n.fhTruncate(fd, slot, validLen),
      (fd, validLen) => ftruncateAsync(fd, validLen)
    );
  }

  async chmod(mode) {
    await this.#dispatchFdPosix(
      'chmod',
      undefined,
      this.chmod,
      () => [parseFileMode(mode)],
      (n, fd, _slot, numericMode) => n.fhChmod(fd, numericMode),
      (fd, numericMode) => fchmodAsync(fd, numericMode)
    );
  }

  async chown(uid, gid) {
    await this.#dispatchFdPosix(
      'chown',
      undefined,
      this.chown,
      () => [validateUint32Id(uid, 'uid'), validateUint32Id(gid, 'gid')],
      (n, fd, _slot, validUid, validGid) => n.fhChown(fd, validUid, validGid),
      (fd, validUid, validGid) => fchownAsync(fd, validUid, validGid)
    );
  }

  async utimes(atime, mtime) {
    await this.#dispatchFdPosix(
      'utimes',
      undefined,
      this.utimes,
      () => [toUnixSeconds(atime, 'atime'), toUnixSeconds(mtime, 'mtime')],
      (n, fd, _slot, atimeSec, mtimeSec) => n.fhUtimes(fd, atimeSec, mtimeSec),
      (fd, atimeSec, mtimeSec) => futimesAsync(fd, atimeSec, mtimeSec)
    );
  }

  async close() {
    if (this.#closed) return this.#closePromise;
    this.#closed = true;
    this.#closePromise = (async () => {
      if (this.#activeOps > 0) await new Promise((r) => this.#drainResolvers.push(r));
      if (this.#backend === 'io_uring') {
        await wrapWithAbortSignal(getNative().fhClose(this.#fd, this.#directSlot), undefined, this.close);
        return;
      }
      if (this.#nodeHandle && typeof this.#nodeHandle.close === 'function') await this.#nodeHandle.close();
    })();
    return this.#closePromise;
  }

  async [Symbol.asyncDispose]() {
    await this.close();
  }
}

module.exports = { UringFileHandle };
