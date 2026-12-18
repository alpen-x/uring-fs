'use strict';

/**
 * Creates a per-tick microtask queue that coalesces concurrent calls into chunked
 * native batches (with optional byte-budget splitting) or single-item fallbacks.
 *
 * @param {object} opts
 * @param {number} [opts.maxItems=65536]
 * @param {number} [opts.maxBytes=0]
 * @param {(item: any) => number} [opts.getByteLength]
 * @param {(queue: any[]) => boolean} [opts.canUseNativeBatch]
 * @param {(chunk: any[]) => void} opts.dispatchNativeBatch
 * @param {(item: any) => void} opts.dispatchSingleFallback
 */
function nextBatchChunkEnd(items, start, maxItems, maxBytes, getByteLength) {
  if (!maxBytes || typeof getByteLength !== 'function') {
    return Math.min(start + maxItems, items.length);
  }
  let end = start;
  let chunkBytes = 0;
  while (end < items.length && (end - start) < maxItems) {
    const itemLen = getByteLength(items[end]);
    if (itemLen > maxBytes) {
      return end > start ? end : start + 1;
    }
    if (end > start && chunkBytes + itemLen > maxBytes) {
      break;
    }
    chunkBytes += itemLen;
    end++;
  }
  return end;
}

function createMicrotaskBatcher({
  maxItems = 65536,
  maxBytes = 0,
  getByteLength = null,
  canUseNativeBatch = null,
  dispatchNativeBatch,
  dispatchSingleFallback,
}) {
  let queue = [];
  let scheduled = false;

  function flush() {
    const batch = queue;
    queue = [];
    scheduled = false;
    if (batch.length === 0) {
      return;
    }
    if (typeof canUseNativeBatch === 'function' && !canUseNativeBatch(batch)) {
      for (let i = 0; i < batch.length; i++) {
        dispatchSingleFallback(batch[i]);
      }
      return;
    }
    for (let start = 0; start < batch.length; ) {
      const end = nextBatchChunkEnd(batch, start, maxItems, maxBytes, getByteLength);
      const chunk = (start === 0 && end === batch.length) ? batch : batch.slice(start, end);
      dispatchNativeBatch(chunk);
      start = end;
    }
  }

  function enqueue(buildItem) {
    return new Promise((resolve, reject) => {
      const item = typeof buildItem === 'function'
        ? buildItem(resolve, reject)
        : { ...buildItem, resolve, reject };
      queue.push(item);
      if (!scheduled) {
        scheduled = true;
        queueMicrotask(flush);
      }
    });
  }

  return { enqueue, flush };
}

module.exports = {
  createMicrotaskBatcher,
  nextBatchChunkEnd,
};
