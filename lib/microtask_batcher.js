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
  const safeMaxItems = Math.max(1, maxItems | 0);
  let queue = [];
  let scheduled = false;

  function rejectSlice(items, startIdx, err) {
    for (let i = startIdx; i < items.length; i++) {
      try {
        items[i].reject(err);
      } catch {}
    }
  }

  function flush() {
    const batch = queue;
    queue = [];
    scheduled = false;
    if (batch.length === 0) {
      return;
    }
    let useNative = true;
    if (typeof canUseNativeBatch === 'function') {
      try {
        useNative = Boolean(canUseNativeBatch(batch));
      } catch (err) {
        rejectSlice(batch, 0, err);
        return;
      }
    }
    if (!useNative) {
      for (let i = 0; i < batch.length; i++) {
        try {
          dispatchSingleFallback(batch[i]);
        } catch (err) {
          batch[i].reject(err);
        }
      }
      return;
    }
    for (let start = 0; start < batch.length; ) {
      try {
        const end = nextBatchChunkEnd(batch, start, safeMaxItems, maxBytes, getByteLength);
        const chunk = (start === 0 && end === batch.length) ? batch : batch.slice(start, end);
        dispatchNativeBatch(chunk);
        start = end;
      } catch (err) {
        rejectSlice(batch, start, err);
        return;
      }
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

const MAX_NATIVE_BATCH_ITEMS = 65536;
const SHARD_AUTO_BATCH_THRESHOLD = 4;

module.exports = {
  createMicrotaskBatcher,
  nextBatchChunkEnd,
  MAX_NATIVE_BATCH_ITEMS,
  SHARD_AUTO_BATCH_THRESHOLD,
};
