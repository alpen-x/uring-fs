'use strict';

const { getNative } = require('./backend');
const { createTypedError } = require('./validators');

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

function createLeaseRegistry() {
  return typeof FinalizationRegistry === 'function'
    ? new FinalizationRegistry((leaseId) => releaseSlotSafe(getNative(), leaseId))
    : null;
}

function validateViewLength(length, maxLen = FIXED_BUFFER_SLOT_SIZE, name = 'length') {
  if (typeof length !== 'number') {
    throw createTypedError(TypeError, `The "${name}" argument must be of type number. Received ${typeof length}`, 'ERR_INVALID_ARG_TYPE');
  }
  if (!Number.isSafeInteger(length) || length < 0 || length > maxLen) {
    throw createTypedError(
      RangeError,
      `The value of "${name}" is out of range. It must be >= 0 and <= ${maxLen}. Received ${length}`,
      'ERR_OUT_OF_RANGE'
    );
  }
  return length;
}

module.exports = {
  FIXED_BUFFER_SLOT_SIZE,
  EMPTY_UINT8,
  EMPTY_BUFFER,
  releaseSlotSafe,
  createLeaseRegistry,
  validateViewLength,
};
