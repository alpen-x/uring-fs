'use strict';

const { getNative, executeBackendOp, withProviderHandle } = require('./backend');
const {
  normalizePath,
  validateNonNegInt,
  validateAbortSignal,
  createAbortError,
  createTypedError,
  createErrnoError,
} = require('./validators');

const FIXED_BUFFER_SLOT_SIZE = 65536;
const EMPTY_UINT8 = new Uint8Array(0);
const EMPTY_BUFFER = Buffer.alloc(0);

function releaseSlotSafe(native, leaseId) {
  if (leaseId && native && typeof native.releaseFixedBufferSlot === 'function') {
    try {
      native.releaseFixedBufferSlot(leaseId);
    } catch {}
  }
}

const leaseRegistry = typeof FinalizationRegistry === 'function'
  ? new FinalizationRegistry((leaseId) => releaseSlotSafe(getNative(), leaseId))
  : null;

class UringBufferLease {
  #leaseId = 0;
  #bytesRead = 0;
  #zeroCopy = false;
  #released = false;
  #view = EMPTY_UINT8;
  #buffer = EMPTY_BUFFER;

  constructor({ slot = -1, leaseId = 0, bytesRead = 0, backingBuffer = null, fallbackBuffer = null, zeroCopy = false } = {}) {
    this.#bytesRead = bytesRead;
    this.#leaseId = leaseId;
    this.#zeroCopy = Boolean(zeroCopy && slot >= 0 && backingBuffer);

    if (this.#zeroCopy) {
      if (bytesRead > 0) {
        const byteOffset = slot * FIXED_BUFFER_SLOT_SIZE;
        this.#view = new Uint8Array(backingBuffer, byteOffset, bytesRead);
        this.#buffer = Buffer.from(backingBuffer, byteOffset, bytesRead);
      }
      if (leaseRegistry && leaseId !== 0) {
        leaseRegistry.register(this, leaseId, this);
      }
    } else if (fallbackBuffer && bytesRead > 0) {
      this.#view = new Uint8Array(fallbackBuffer.buffer, fallbackBuffer.byteOffset, bytesRead);
      this.#buffer = Buffer.isBuffer(fallbackBuffer)
        ? (fallbackBuffer.byteLength === bytesRead ? fallbackBuffer : fallbackBuffer.subarray(0, bytesRead))
        : Buffer.from(fallbackBuffer.buffer, fallbackBuffer.byteOffset, bytesRead);
    }
  }

  get view() { return this.#view; }
  get buffer() { return this.#buffer; }
  get bytesRead() { return this.#bytesRead; }
  get byteLength() { return this.#released ? 0 : this.#bytesRead; }
  get zeroCopy() { return this.#zeroCopy; }
  get released() { return this.#released; }

  release() {
    if (this.#released) return;
    this.#released = true;
    this.#view = EMPTY_UINT8;
    this.#buffer = EMPTY_BUFFER;
    if (this.#zeroCopy && this.#leaseId !== 0) {
      if (leaseRegistry) {
        leaseRegistry.unregister(this);
      }
      releaseSlotSafe(getNative(), this.#leaseId);
      this.#leaseId = 0;
    }
  }

  [Symbol.dispose]() {
    this.release();
  }
}

function validateViewOffsetAndLength(offset, length) {
  const validOffset = validateNonNegInt(offset === undefined ? 0 : offset, 'offset');
  const rawLen = length === undefined ? FIXED_BUFFER_SLOT_SIZE : length;
  if (typeof rawLen !== 'number') {
    throw createTypedError(TypeError, `The "length" argument must be of type number. Received ${typeof rawLen}`, 'ERR_INVALID_ARG_TYPE');
  }
  if (!Number.isSafeInteger(rawLen) || rawLen < 0 || rawLen > FIXED_BUFFER_SLOT_SIZE) {
    throw createTypedError(
      RangeError,
      `The value of "length" is out of range. It must be >= 0 and <= ${FIXED_BUFFER_SLOT_SIZE}. Received ${rawLen}`,
      'ERR_OUT_OF_RANGE'
    );
  }
  return { offset: validOffset, length: rawLen };
}

function buildLeaseFromResult(result) {
  if (!result || result.fallbackBuffer !== undefined) {
    const buf = result && result.fallbackBuffer ? result.fallbackBuffer : EMPTY_BUFFER;
    return new UringBufferLease({
      bytesRead: buf.length,
      zeroCopy: false,
      fallbackBuffer: buf,
    });
  }
  if (result.slot < 0 || result.bytesRead === 0) {
    releaseSlotSafe(getNative(), result.leaseId);
    return new UringBufferLease({ bytesRead: 0, zeroCopy: false, fallbackBuffer: EMPTY_BUFFER });
  }
  const backingBuffer = getNative().getFixedBufferBackingBuffer();
  if (!backingBuffer) {
    releaseSlotSafe(getNative(), result.leaseId);
    throw createErrnoError('EIO', 'read');
  }
  try {
    return new UringBufferLease({
      slot: result.slot,
      leaseId: result.leaseId,
      bytesRead: result.bytesRead,
      backingBuffer,
      zeroCopy: true,
    });
  } catch (err) {
    releaseSlotSafe(getNative(), result.leaseId);
    throw err;
  }
}

function invokeNativeViewOp(native, signal, res, fallbackReadAt) {
  if (res === null) {
    return fallbackReadAt().then((buf) => ({ fallbackBuffer: buf }));
  }
  if (signal) {
    res.then((r) => {
      if (signal.aborted && r && r.leaseId) {
        releaseSlotSafe(native, r.leaseId);
      }
    }, () => {});
  }
  return res;
}

async function dispatchViewOp({ options, offset, length, run }) {
  if (options !== undefined && options !== null && typeof options !== 'object') {
    throw createTypedError(TypeError, `The "options" argument must be of type object. Received ${typeof options}`, 'ERR_INVALID_ARG_TYPE');
  }
  const { offset: validOffset, length: validLength } = validateViewOffsetAndLength(offset, length);
  const signal = options ? options.signal : undefined;

  const result = await run(validOffset, validLength, signal);
  return buildLeaseFromResult(result);
}

async function readView(filePath, options = {}) {
  const normalized = normalizePath(filePath);
  const opts = options && typeof options === 'object' ? options : {};
  return await dispatchViewOp({
    options,
    offset: opts.offset,
    length: opts.length,
    run: (validOffset, validLength, signal) => executeBackendOp({
      options: opts,
      signal,
      callerFn: readView,
      onProvider: async (provider) => {
        const buf = await withProviderHandle(provider, normalized, 'r', undefined, signal, 'readView', async (fh) => {
          if (validLength === 0) {
            if (typeof fh.stat === 'function') {
              const st = await fh.stat();
              if (st && typeof st.isDirectory === 'function' && st.isDirectory()) {
                throw createErrnoError('EISDIR', 'read', normalized);
              }
            }
            return EMPTY_BUFFER;
          }
          const target = Buffer.allocUnsafe(validLength);
          const { bytesRead } = await fh.read(target, 0, validLength, validOffset);
          return bytesRead < validLength ? target.subarray(0, bytesRead) : target;
        });
        return { fallbackBuffer: buf };
      },
      onWorker: async (pool) => ({
        fallbackBuffer: await pool.exec('readAt', [normalized, validOffset, validLength]),
      }),
      onNative: (native) => (
        validLength === 0
          ? native.readAt(normalized, validOffset, 0).then((buf) => ({ fallbackBuffer: buf }))
          : invokeNativeViewOp(
            native,
            signal,
            native.readView(normalized, validOffset, validLength),
            () => native.readAt(normalized, validOffset, validLength)
          )
      ),
    }),
  });
}

async function fhReadViewAt(execBackend, offset, length = FIXED_BUFFER_SLOT_SIZE, options = undefined, callerFn = undefined) {
  return await dispatchViewOp({
    options,
    offset,
    length,
    run: (validOffset, validLength, signal) => execBackend(
      signal,
      callerFn,
      (n, fd, slot) => (
        validLength === 0
          ? n.fhReadAt(fd, slot, validOffset, 0).then((buf) => ({ fallbackBuffer: buf }))
          : invokeNativeViewOp(
            n,
            signal,
            n.fhReadViewAt(fd, slot, validOffset, validLength),
            () => n.fhReadAt(fd, slot, validOffset, validLength)
          )
      ),
      async (nh) => {
        const buf = Buffer.allocUnsafe(validLength);
        const { bytesRead } = await nh.read(buf, 0, validLength, validOffset);
        return { fallbackBuffer: bytesRead < validLength ? buf.subarray(0, bytesRead) : buf };
      }
    ),
  });
}

module.exports = {
  FIXED_BUFFER_SLOT_SIZE,
  UringBufferLease,
  readView,
  fhReadViewAt,
};
