'use strict';

const fsPromises = require('node:fs/promises');
const {
  config,
  getNative,
  isUringSupported,
  executeBackendOp,
  withProviderHandle,
  invokeProviderMethod,
} = require('./backend');
const {
  normalizePath,
  validateNonNegInt,
  parseWriteFlags,
  parseFileMode,
  createTypedError,
  createErrnoError,
} = require('./validators');

const {
  FIXED_BUFFER_SLOT_SIZE,
  EMPTY_UINT8,
  EMPTY_BUFFER,
  releaseSlotSafe,
  createLeaseRegistry,
  validateViewLength,
} = require('./lease_base');

const writeLeaseRegistry = createLeaseRegistry();

class UringWriteLease {
  #slot = -1;
  #leaseId = 0;
  #capacity = FIXED_BUFFER_SLOT_SIZE;
  #byteLength = 0;
  #zeroCopy = false;
  #released = false;
  #inFlight = false;
  #releasePending = false;
  #view = EMPTY_UINT8;
  #buffer = EMPTY_BUFFER;

  constructor({ slot = -1, leaseId = 0, length = 0, backingBuffer = null, fallbackBuffer = null, zeroCopy = false } = {}) {
    this.#slot = slot;
    this.#leaseId = leaseId;
    this.#byteLength = length;
    this.#zeroCopy = Boolean(zeroCopy && slot >= 0 && backingBuffer);

    if (this.#zeroCopy) {
      this.#capacity = FIXED_BUFFER_SLOT_SIZE;
      if (length > 0) {
        const byteOffset = slot * FIXED_BUFFER_SLOT_SIZE;
        this.#view = new Uint8Array(backingBuffer, byteOffset, length);
        this.#buffer = Buffer.from(backingBuffer, byteOffset, length);
      }
      if (writeLeaseRegistry && leaseId !== 0) {
        writeLeaseRegistry.register(this, leaseId, this);
      }
    } else {
      const fb = fallbackBuffer || EMPTY_BUFFER;
      this.#capacity = fb.byteLength;
      if (length > 0) {
        this.#view = new Uint8Array(fb.buffer, fb.byteOffset, length);
        this.#buffer = Buffer.isBuffer(fb)
          ? (fb.byteLength === length ? fb : fb.subarray(0, length))
          : Buffer.from(fb.buffer, fb.byteOffset, length);
      }
    }
  }

  get view() { return this.#view; }
  get buffer() { return this.#buffer; }
  get byteLength() { return this.#released ? 0 : this.#byteLength; }
  get capacity() { return this.#released ? 0 : this.#capacity; }
  get zeroCopy() { return this.#zeroCopy; }
  get released() { return this.#released; }
  get inFlight() { return this.#inFlight; }
  get _slot() { return this.#slot; }
  get _leaseId() { return this.#leaseId; }

  _beginFlight() {
    this.#inFlight = true;
  }

  _endFlight(autoRelease = false) {
    this.#inFlight = false;
    if (this.#releasePending || autoRelease) {
      this.release();
    }
  }

  release() {
    if (this.#released) return;
    if (this.#inFlight) {
      this.#releasePending = true;
      return;
    }
    this.#released = true;
    this.#releasePending = false;
    this.#view = EMPTY_UINT8;
    this.#buffer = EMPTY_BUFFER;
    if (this.#zeroCopy && this.#leaseId !== 0) {
      if (writeLeaseRegistry) {
        writeLeaseRegistry.unregister(this);
      }
      releaseSlotSafe(getNative(), this.#leaseId);
      this.#leaseId = 0;
    }
  }

  [Symbol.dispose]() {
    this.release();
  }
}

function validateLeaseForWrite(lease, options) {
  if (!(lease instanceof UringWriteLease)) {
    throw createTypedError(TypeError, 'The "lease" argument must be an instance of UringWriteLease.', 'ERR_INVALID_ARG_TYPE');
  }
  if (lease.released) {
    throw createTypedError(Error, 'Cannot write from a released UringWriteLease.', 'ERR_INVALID_STATE');
  }
  if (lease.inFlight) {
    throw createTypedError(Error, 'UringWriteLease is already in flight.', 'ERR_INVALID_STATE');
  }
  if (options !== undefined && options !== null && typeof options !== 'object') {
    throw createTypedError(TypeError, `The "options" argument must be of type object. Received ${typeof options}`, 'ERR_INVALID_ARG_TYPE');
  }
  const opts = options && typeof options === 'object' ? options : {};
  const writeLen = opts.length === undefined
    ? lease.byteLength
    : validateViewLength(opts.length, lease.byteLength, 'length');
  return { opts, writeLen, autoRelease: Boolean(opts.autoRelease), signal: opts.signal };
}

async function acquireWriteView(length = FIXED_BUFFER_SLOT_SIZE) {
  const validLen = validateViewLength(length, FIXED_BUFFER_SLOT_SIZE, 'length');
  if (validLen === 0) {
    return new UringWriteLease({ length: 0, zeroCopy: false, fallbackBuffer: EMPTY_BUFFER });
  }
  const native = getNative();
  if (
    isUringSupported() &&
    !config.forceFallback &&
    config.fixedBuffers !== 'disabled' &&
    native &&
    typeof native.acquireFixedBufferSlot === 'function'
  ) {
    const acquired = native.acquireFixedBufferSlot();
    if (acquired && acquired.slot >= 0 && acquired.leaseId) {
      const backingBuffer = native.getFixedBufferBackingBuffer();
      if (backingBuffer) {
        try {
          return new UringWriteLease({
            slot: acquired.slot,
            leaseId: acquired.leaseId,
            length: validLen,
            backingBuffer,
            zeroCopy: true,
          });
        } catch (err) {
          releaseSlotSafe(native, acquired.leaseId);
          throw err;
        }
      }
      releaseSlotSafe(native, acquired.leaseId);
    }
  }
  return new UringWriteLease({
    length: validLen,
    zeroCopy: false,
    fallbackBuffer: Buffer.allocUnsafe(validLen),
  });
}

function bindRawFlightEnd(lease, autoRelease) {
  let tracked = false;
  const end = () => lease._endFlight(autoRelease);
  return {
    track(rawPromise) {
      tracked = true;
      Promise.resolve(rawPromise).then(end, end);
      return rawPromise;
    },
    cleanupIfUntracked() {
      if (!tracked) end();
    },
  };
}

async function writeView(filePath, lease, options = {}) {
  const { opts, writeLen, autoRelease, signal } = validateLeaseForWrite(lease, options);
  const normalized = normalizePath(filePath);
  const numericFlags = parseWriteFlags(opts.flags ?? opts.flag ?? 'w');
  const fileMode = parseFileMode(opts.mode);
  const flush = Boolean(opts.flush);
  const payload = lease.buffer.subarray(0, writeLen);

  lease._beginFlight();
  const flight = bindRawFlightEnd(lease, autoRelease);
  try {
    await executeBackendOp({
      options: opts,
      signal,
      callerFn: writeView,
      onProvider: async (provider) => {
        if (flush && typeof provider.open === 'function') {
          await flight.track(withProviderHandle(provider, normalized, opts.flags ?? opts.flag ?? 'w', fileMode, signal, 'writeView', async (fh) => {
            const isAppend = (numericFlags & (require('node:fs').constants.O_APPEND || 0)) !== 0;
            let written = 0;
            while (written < writeLen) {
              const res = await fh.write(payload, written, writeLen - written, isAppend ? null : written);
              const bw = typeof res === 'number' ? res : res.bytesWritten;
              if (bw <= 0) throw createErrnoError('EIO', 'write', normalized);
              written += bw;
            }
            if (typeof fh.datasync === 'function') await fh.datasync();
            else if (typeof fh.sync === 'function') await fh.sync();
          }));
          return;
        }
        await flight.track(invokeProviderMethod(provider, 'writeFile', fsPromises.writeFile, normalized, payload, {
          flag: opts.flags ?? opts.flag ?? 'w',
          mode: fileMode,
        }));
      },
      onWorker: (pool) => flight.track(pool.exec('writeFile', [normalized, payload, { flag: opts.flags ?? opts.flag ?? 'w', mode: fileMode, flush }])),
      onNative: (native) => flight.track(
        lease.zeroCopy
          ? native.writeView(normalized, lease._slot, lease._leaseId, writeLen, numericFlags, fileMode, flush)
          : native.writeFile(normalized, payload, numericFlags, fileMode, flush)
      ),
    });
  } finally {
    flight.cleanupIfUntracked();
  }
}

async function fhWriteViewAt(execBackend, openFlags, lease, offset = 0, options = {}, callerFn = undefined) {
  const validOffset = validateNonNegInt(offset === undefined ? 0 : offset, 'offset');
  const { opts, writeLen, autoRelease, signal } = validateLeaseForWrite(lease, options);

  lease._beginFlight();
  const flight = bindRawFlightEnd(lease, autoRelease);
  try {
    const res = await execBackend(
      signal,
      callerFn,
      (n, fd, slot) => flight.track(
        lease.zeroCopy
          ? n.fhWriteViewAt(fd, slot, lease._slot, lease._leaseId, writeLen, validOffset, openFlags)
          : n.fhWrite(fd, slot, lease.buffer, 0, writeLen, validOffset, openFlags)
      ),
      (nh) => flight.track(nh.write(lease.buffer, 0, writeLen, validOffset))
    );
    return typeof res === 'number' ? res : res.bytesWritten;
  } finally {
    flight.cleanupIfUntracked();
  }
}

const WASM_PAGE_BYTES = 65536;
const WASM_SLAB_PAGES = 16; // 1 MiB shared OS-page-aligned slab
const WASM_SLAB_BYTES = WASM_PAGE_BYTES * WASM_SLAB_PAGES;
const WASM_SLAB_MAX_ALLOC = 262144;
let alignedWasmSlab = null;
let alignedWasmOffset = 0;

function allocAlignedWasmFallback(size, alignment) {
  if (size <= WASM_SLAB_MAX_ALLOC && typeof WebAssembly !== 'undefined' && typeof WebAssembly.Memory === 'function') {
    const start = (alignedWasmOffset + alignment - 1) & ~(alignment - 1);
    if (!alignedWasmSlab || start + size > WASM_SLAB_BYTES) {
      alignedWasmSlab = new WebAssembly.Memory({ initial: WASM_SLAB_PAGES });
      alignedWasmOffset = size;
      return Buffer.from(alignedWasmSlab.buffer, 0, size);
    }
    alignedWasmOffset = start + size;
    return Buffer.from(alignedWasmSlab.buffer, start, size);
  }
  if (typeof WebAssembly !== 'undefined' && typeof WebAssembly.Memory === 'function') {
    const pages = Math.ceil(size / WASM_PAGE_BYTES);
    const mem = new WebAssembly.Memory({ initial: pages });
    return Buffer.from(mem.buffer, 0, size);
  }
  return Buffer.allocUnsafeSlow(size);
}

function allocAlignedBuffer(size, alignment = 4096) {
  const validSize = validateNonNegInt(size, 'size');
  if (typeof alignment !== 'number') {
    throw createTypedError(TypeError, `The "alignment" argument must be of type number. Received ${typeof alignment}`, 'ERR_INVALID_ARG_TYPE');
  }
  if (!Number.isSafeInteger(alignment) || alignment < 512 || alignment > 65536 || (alignment & (alignment - 1)) !== 0) {
    throw createTypedError(
      RangeError,
      `The value of "alignment" must be a power of 2 between 512 and 65536. Received ${alignment}`,
      'ERR_OUT_OF_RANGE'
    );
  }
  if (validSize === 0) return Buffer.alloc(0);
  const native = getNative();
  if (native && typeof native.allocAlignedBuffer === 'function') {
    const aligned = native.allocAlignedBuffer(validSize, alignment);
    if (Buffer.isBuffer(aligned)) return aligned;
  }
  return allocAlignedWasmFallback(validSize, alignment);
}

module.exports = {
  UringWriteLease,
  acquireWriteView,
  writeView,
  fhWriteViewAt,
  allocAlignedBuffer,
};
