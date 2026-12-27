# `uring-fs` (`io_uring` File System for Node.js)

**True asynchronous filesystem I/O for Node.js on Linux powered by `io_uring` — with zero `libuv` thread-pool contention, 99% syscall reduction via Tick Auto-Batching, registered zero-copy `READ_FIXED`/`WRITE_FIXED` DMA leases, `O_DIRECT` aligned I/O, `FICLONE` CoW reflinks, in-kernel `splice`, and a 3-Tier Pluggable Fallback System.**

---

## Why `uring-fs` Exists

In Node.js, network I/O is non-blocking via `epoll`, but regular file I/O (`node:fs`) cannot use `epoll`. Because `libuv` disabled its internal `io_uring` integration by default (following `CVE-2024-22017`), Node.js routes all `fs`, `crypto`, `zlib`, and `dns.lookup` operations through a shared **4-thread pool** (`UV_THREADPOOL_SIZE=4`).

When a server performs CPU-bound thread-pool work (such as password hashing, TLS/crypto, or Gzip/Brotli compression), `fs.promises.readFile` stalls in the queue waiting for a worker thread.

**`uring-fs`** solves this by:
1. **100% Asynchronous Kernel State Machine:** Executes `openat`, `openat2`, `statx`, `read`, `read_fixed`, `write`, `write_fixed`, `ftruncate`, `splice`, `fsync`, `renameat`, `symlinkat`, `linkat`, `mkdirat`, `unlinkat`, `async_cancel`, and `close` entirely inside the Linux kernel's `io_uring` submission/completion rings (`SQ`/`CQ`), using **zero `libuv` worker threads**.
2. **Direct File Descriptors (`io_uring_register_files_sparse`) & Kernel Operation Chaining (`IOSQE_IO_LINK`):**
   - Registers a 1,024-slot in-kernel Direct File Descriptor table (`IOSQE_FIXED_FILE`), completely bypassing the POSIX process file descriptor table (`/proc/self/fd`) and eliminating kernel `files_struct` lock contention.
   - Chains multi-step lifecycles (`OPENAT_DIRECT` ➔ `WRITE` [➔ `FSYNC`] ➔ `CLOSE_DIRECT`, and linked `READ` pipelines) inside the kernel via `IOSQE_IO_LINK` in a single submission without returning to user space between steps.
3. **Configurable Optimistic Read (`optimisticReadSize`, default 64 KB):**
   - Eliminates the `STATX` roundtrip for files smaller than `optimisticReadSize` by chaining `OPENAT_DIRECT` ➔ `READ` directly, cutting SQEs by 25% (`3` instead of `4`).
   - Configurable globally (`configure({ optimisticReadSize })` / `setOptimisticReadSize(bytes)`) or per-call (`readFile(path, { optimisticReadSize })`).
4. **Tick Auto-Batching (`uv_prepare_t` + `uv_check_t`):** Automatically batches concurrent file operations issued in the same Event Loop tick into a single `io_uring_enter` syscall (saving up to **99.8% of syscalls**).
5. **Modern Kernel Optimizations (`SINGLE_ISSUER` + `COOP_TASKRUN`):** Automatically enables `IORING_SETUP_SINGLE_ISSUER` and `IORING_SETUP_COOP_TASKRUN` on Linux 6.0+ (with graceful fallback on older kernels) to eliminate kernel submission spinlocks and inter-processor interrupts (IPIs).
6. **Zero-Copy Fixed-Buffer DMA Leases, `O_DIRECT`, `FICLONE` & In-Kernel `splice`:**
   - `readFile` uses a hot pre-faulted buffer pool for small reads and zero-copy V8 external buffer handoff for large reads.
   - `readView`/`readViewAt` (`IORING_OP_READ_FIXED`) and `acquireWriteView`/`writeView`/`writeViewAt` (`IORING_OP_WRITE_FIXED`) share a registered `SharedArrayBuffer` fixed-buffer arena with mid-flight `AbortSignal` DMA-safe deferral.
   - `allocAlignedBuffer` (`posix_memalign` / `WebAssembly.Memory` fallback) pairs with `open(..., { direct: true })` (`O_DIRECT`) for direct block/NVMe I/O without double-buffering.
   - `copyFile` supports `COPYFILE_FICLONE` / `COPYFILE_FICLONE_FORCE` (`ioctl(FICLONE)` CoW reflinks on Btrfs/XFS) and zero-copy `io_uring_prep_splice` (`IORING_OP_SPLICE`) fallback.
7. **CVE-2024-22017 Credential Guard:** Verifies `geteuid()` / `getegid()` on every native operation (no per-tick cache) and automatically resets the ring if process privileges change.
8. **3-Tier Pluggable Fallback System:** Works everywhere (macOS, Windows, restricted Docker) with your choice of:
   - `'fs'` (default): `node:fs/promises`
   - `'worker'`: Built-in dedicated `worker_threads` I/O pool (still isolated from `libuv`'s 4-thread pool!)
   - Custom Provider Object: Plug in `graceful-fs`, `fs-extra`, `memfs`, or any custom adapter
   - `false`: Strict mode (throws `ERR_URING_UNSUPPORTED` if `io_uring` is inactive)

---

## Benchmarks Across Node.js 20, 22, 24, and 26 (Linux 6.8, `v1.3.4`)

| Workload / Metric | Node.js `v20` (`v20.10.0`) | Node.js `v22` (`v22.17.0`) | Node.js `v24` (`v24.22.1`) | Node.js `v26` (`v26.12.1`) |
| :--- | :---: | :---: | :---: | :---: |
| **1,000 Concurrent Reads (4 KB each)**<br>`uring-fs` vs `node:fs/promises` | **`4.70 ms`** vs `13.92 ms`<br>**(2.96x faster)** | **`5.39 ms`** vs `17.75 ms`<br>**(3.29x faster)** | **`4.62 ms`** vs `15.75 ms`<br>**(3.41x faster)** | `4.68 ms` vs **`2.37 ms`**<br>*(1.97x slower, uncontended cache)* |
| **1,000 Concurrent Writes (4 KB each)**<br>`uring-fs` vs `node:fs/promises` | **`9.35 ms`** vs `16.25 ms`<br>**(1.74x faster)** | **`8.69 ms`** vs `12.98 ms`<br>**(1.49x faster)** | **`8.26 ms`** vs `8.52 ms`<br>**(1.03x faster)** | `7.92 ms` vs **`5.13 ms`**<br>*(1.54x slower, uncontended cache)* |
| **100 Concurrent Reads (128 KB each)**<br>`uring-fs` vs `node:fs/promises` | **`2.82 ms`** vs `3.34 ms`<br>**(1.18x faster)** | `2.63 ms` vs **`2.42 ms`**<br>*(1.09x slower, uncontended cache)* | **`3.34 ms`** vs `4.34 ms`<br>**(1.30x faster)** | `2.78 ms` vs **`1.77 ms`**<br>*(1.57x slower, uncontended cache)* |
| **Auto-Batching Syscall Reduction**<br>*(15,000 SQEs dispatched)* | **99.9% saved**<br>*(20 syscalls)* | **99.9% saved**<br>*(20 syscalls)* | **99.9% saved**<br>*(20 syscalls)* | **99.9% saved**<br>*(20 syscalls)* |
| **Mixed Server Load (20x 128 KB + `pbkdf2`)**<br>`uring-fs` vs `node:fs/promises` | **`0.70 ms`** vs `1.62 ms`*<br>**(2.3x faster)** | **`0.68 ms`** vs `95.44 ms`<br>**(139.6x faster)** | **`0.66 ms`** vs `77.48 ms`<br>**(117.6x faster)** | **`0.85 ms`** vs `69.02 ms`<br>**(81.5x faster)** |
| **Thread-Pool Starvation Latency**<br>`uring-fs` vs `node:fs/promises` | **`0.54 ms`** vs `1.83 ms`*<br>*(3x faster)* | **`0.24 ms`** vs `232.88 ms`<br>**(990x faster)** | **`0.82 ms`** vs `199.62 ms`<br>**(244x faster)** | **`0.23 ms`** vs `186.20 ms`<br>**(816x faster)** |

### `v1.4.0` Sharded Batch Lab (`bench/lab.js`, Node `v22.17.0`, Linux 6.8)

| Workload | `node:fs/promises` | `uring-fs` (`readFile`/`writeFile` auto-batch) | `uring-fs` (`readFiles`/`writeFiles`) |
| :--- | :---: | :---: | :---: |
| **Warm Reads (1,000 × 4 KB)** | `17.72 ms` | **`3.32 ms`** *(5.3x faster)* | **`2.02 ms`** *(8.8x faster, CPU `34.5 ms` vs `283.7 ms`)* |
| **Cold NVMe Reads (1,000 × 4 KB)** | `23.54 ms` | **`4.98 ms`** *(4.7x faster)* | **`4.56 ms`** *(5.2x faster)* |
| **Concurrent Writes (1,000 × 4 KB)** | `8.95 ms` *(100% ELU)* | **`4.78 ms`** *(34.5% ELU)* | **`4.45 ms`** *(2.0x faster, 20.8% ELU)* |
| **Starvation (4× `pbkdf2` + 100 × 4 KB)** | `57.65 ms` | — | **`0.44 ms`** *(130x faster)* |

### `v1.5.0` Kernel Confinement, Sharded Metadata, POSIX Surface & Cancellation (Node `v22.17.0`, Linux 6.8)

| Workload | `node:fs/promises` / Baseline | `uring-fs v1.5.0` | Speedup / Outcome |
| :--- | :---: | :---: | :---: |
| **Confined Batch Read (`500 × 4 KB`)** (`readFiles({ beneath: dirFh })` vs `realpath` + `readFile`) | `11.67 ms` | **`2.21 ms`** | **5.27x faster** *(zero TOCTOU)* |
| **Batched `statFiles` (`2,000` files)** (`IORING_OP_STATX` across 4 shards) | `8.26 ms` | **`1.32 ms`** | **6.28x faster** |
| **Confined `lstatFiles` (`500` files, `{ beneath: dirFh }`)** (`1-SQE statx` fast-path) | `2.03 ms` | **`0.38 ms`** | **5.41x faster** |
| **`readdir({ withFileTypes: true, stat: true })` (`2,000` files)** | `9.97 ms` | **`1.99 ms`** | **5.02x faster** |
| **`readdir({ recursive: true })` (`3,200` files / `64` dirs)** (4-shard `SYS_getdents64`) | `9.86 ms` | **`0.41 ms`** | **23.92x faster** |
| **`readdir({ recursive: true, stat: true })` (`3,200` files / `64` dirs)** | `16.72 ms` | **`2.56 ms`** | **6.52x faster** |
| **`readdir({ stat: true })` under `libuv` `pbkdf2` storm** (`16× crypto.pbkdf2`) | `224.30 ms` | **`3.57 ms`** | **62.85x faster** *(0% `libuv` use)* |
| **`200×` concurrent `readlink`** (4-shard microtask auto-batch) | `0.72 ms` | **`0.33 ms`** | **2.16x faster** |
| **`writeFiles(640, { atomic: true })`** (intra-dir sharded `RENAMEAT`) | `12.34 ms` | **`4.29 ms`** | **2.88x faster** |
| **`rm({ recursive: true })` (`2,000` files / `20` subdirs)** (4-shard `SYS_getdents64` + `UNLINKAT`) | `13.66 ms` | **`4.81 ms`** | **2.84x faster** *(0% `libuv` use)* |
| **Kernel `IORING_OP_ASYNC_CANCEL`** (blocked FIFO `fh.readAt` -> `ac.abort()`) | N/A | **`0.30 ms`** | **Sub-ms drain, 0 leaks** |
| **`uring-cas` `snapshotTree()` (`1,000 × 1 KB`, tiered arena)** | `75.22 ms` *(v1.4)* | **`11.46 ms`** | **6.56x faster** |

### `v1.6.0–v1.7.0` Zero-Copy Registered Fixed Buffers (`READ_FIXED` / `WRITE_FIXED`), `O_DIRECT` & `FICLONE`

| Workload | Baseline | `uring-fs v1.7.0` | Speedup / Outcome |
| :--- | :---: | :---: | :---: |
| **`64 KB` 64-way positional writes** (`fh.writeViewAt` / `IORING_OP_WRITE_FIXED`) | `2.60 GB/s` | **`10.15 GB/s`** | **3.90× faster** *(zero per-op pinning)* |
| **`4 KB` positional writes** (opportunistic `fixedWriteMaxBytes`) | `341k ops/s` | **`460k ops/s`** | **1.35× faster** |
| **Registered fixed-buffer reads** (`readView` / `fh.readViewAt`) | `1`-copy V8 buffer | **Zero-copy `SharedArrayBuffer` lease** | `[Symbol.dispose]` + deferred DMA release |
| **Direct I/O & CoW reflinks** (`open({ direct: true })`, `COPYFILE_FICLONE`) | `malloc` / buffered copy | **4 KB-aligned `O_DIRECT` + `ioctl(FICLONE)`** | Safe `SPLICE` fallback on ext4/tmpfs |

> **Batch APIs & Trade-offs (`readFiles` / `writeFiles`):**
> - Use `readFiles(paths, options?)` and `writeFiles(entries, options?)` for explicit multi-file workloads (e.g., asset loaders, CAS, dataset shards).
> - By default, `readFiles()` returns isolated per-file `Buffer`s. Pass `{ sharedSlab: true }` for zero-copy `Buffer` views over a shared slab `ArrayBuffer` (do not transfer via `structuredClone`/`postMessage` or mutate shared backing memory).
> - For large medium-sized warm reads (`100 × 128 KB`), isolated slab copying (`4.51 ms`) trades extra `memcpy` safety for isolation compared to `node:fs/promises` (`1.98 ms`); use `{ sharedSlab: true }` or `open()` + `fh.read()` for zero-copy large-file streaming.

*\*Note: Early Node 20.6–20.11 releases had experimental internal `libuv` `io_uring` enabled before it was disabled in Node 20.11.1+ due to `CVE-2024-22017`. Even against `libuv`'s own internal `io_uring`, `uring-fs` is ~2.3x–3x faster while remaining protected against `CVE-2024-22017`.*

*\*\*Note on uncontended microbenchmarks: On Linux warm page cache with an idle `libuv` thread pool, Node 26's updated `fs/promises` path (`open + fstat + read + close in one thread pool round trip`) can dispatch across 4 idle worker threads faster in raw wall-clock microbenchmarks, whereas under realistic mixed server or crypto/zlib thread-pool contention `uring-fs` remains **81x–990x faster** across Node.js 22, 24, and 26.*

---

## Installation

```bash
npm install uring-fs
```

### Zero-Friction Prebuilds vs. Host CPU-Optimized Compilation (`-march=native`)

By default on Linux (`x64` and `arm64`, both `glibc` and `musl`), `uring-fs` ships with precompiled N-API binaries statically linked against `liburing.a` (with hidden ELF symbol visibility). This means `npm install uring-fs` works out-of-the-box in seconds with **zero runtime `liburing.so.2` or `build-essential` dependencies**—even in slim Docker/Alpine containers or when package managers run with `--ignore-scripts`.

> **Does static prebuilding hurt `liburing` performance on my CPU?**
> No: 95% of `liburing`'s hot path (`io_uring_get_sqe`, `io_uring_prep_*`, `io_uring_cqe_seen`, atomic memory barriers) consists of `static inline` header routines compiled with `-O3`, while the heavy I/O, DMA, and NVMe queue processing runs directly inside **your host's own Linux kernel**.
>
> However, if you want to compile `src/addon.cc` and `<liburing.h>` inline ring routines specifically tuned for your host CPU microarchitecture (`-O3 -march=native -mtune=native`) or link dynamically against your system's `liburing.so`, you can opt into source compilation at any time:

```bash
# 1. Install and compile tuned for the exact host CPU (-O3 -march=native -mtune=native)
URING_FS_MARCH_NATIVE=1 npm install uring-fs

# 2. Or rebuild an existing installation from source with standard -O3
URING_FS_BUILD_FROM_SOURCE=1 npm rebuild uring-fs

# 3. Or link dynamically against the system's shared liburing.so instead of static liburing.a
URING_FS_SHARED_LIBURING=1 URING_FS_BUILD_FROM_SOURCE=1 npm rebuild uring-fs
```

### Linux Build-From-Source Prerequisites (Only needed when compiling from source)
```bash
# Ubuntu / Debian
sudo apt update && sudo apt install -y liburing-dev build-essential

# Fedora / RHEL
sudo dnf install -y liburing-devel gcc-c++ make

# Arch Linux
sudo pacman -S liburing base-devel
```

---

## Quick Start (CommonJS & ESM)

```js
import {
  open,
  readBatchAt,
  readv,
  writev,
  fallocate,
  fadvise,
  readFile,
  readAt,
  writeFile,
  appendFile,
  copyFile,
  stat,
  lstat,
  access,
  exists,
  mkdir,
  rmdir,
  rename,
  symlink,
  link,
  fsync,
  fdatasync,
  unlink,
  isUringSupported,
  getRingStats,
  configure,
  POSIX_FADV_WILLNEED,
} from 'uring-fs';

console.log('io_uring active:', isUringSupported());

// Write with optional in-kernel fsync before close ({ flush: true })
await writeFile('hello.txt', 'Hello from Linux Kernel io_uring!\n', { flush: true });
await appendFile('hello.txt', 'Appended asynchronously.\n');

// Zero-copy in-kernel file copy via io_uring_prep_splice
await copyFile('hello.txt', 'hello_copy.txt');

// Atomic rename, symlinks, hardlinks, and lstat
await rename('hello_copy.txt', 'hello_renamed.txt');
await symlink('hello.txt', 'hello.link');
const linkInfo = await lstat('hello.link');
console.log('Is symlink:', linkInfo.isSymbolicLink());

const content = await readFile('hello.txt', 'utf8');
console.log(content);

// Inspect ring telemetry and syscall savings
console.log(getRingStats());

await unlink('hello.link');
await unlink('hello_renamed.txt');
await unlink('hello.txt');

// 1. Batched Positional Reads (readBatchAt) in 1 kernel roundtrip:
const slices = await readBatchAt('weights.bin', [
  [0, 1024],
  { offset: 4096, length: 512 },
  [8192, 2048],
]);

// 2. Persistent UringFileHandle (1-SQE operations, Symbol.asyncDispose, POSIX helpers):
{
  await using fh = await open('data.bin', 'r+');
  console.log(fh.path);
  await fh.write(Buffer.from('Header'), 0, 6, 0); // Exactly 1 SQE!
  const { bytesRead } = await fh.read(Buffer.alloc(6), 0, 6, 0);
  const st = await fh.stat();
  await fh.chmod(0o640); // also fh.truncate(), fh.chown(), fh.utimes()
  await fh.sync();
  // Automatically closed on scope exit with zero descriptor leaks!
}

// 3. Vectored Scatter/Gather I/O (readv & writev):
await writev('network_log.bin', [
  Buffer.from('HTTP/1.1 200 OK\r\n'),
  Buffer.from('Content-Type: text/plain\r\n\r\n'),
  Buffer.from('Payload body'),
]);

// 4. Disk Pre-allocation (fallocate):
await fallocate('large_database.db', 0, 1024 * 1024 * 1024); // 1 GB preallocated

// 5. Pre-declare Access Pattern Hints (fadvise):
await fadvise('large_database.db', 0, 1024 * 1024 * 1024, POSIX_FADV_WILLNEED);

// 6. v1.5.0 Kernel Sandbox Confinement (IORING_OP_OPENAT2 + RESOLVE_BENEATH):
import { openBeneath, readFiles, writeFiles, statFiles, readdir, rm, getRingStatus, probeRingRestriction, RESOLVE_BENEATH } from 'uring-fs';

await using rootFh = await open('/srv/workspace', 'r');
await using safeFh = await openBeneath(rootFh, 'nested/config.json', 'r', { resolve: RESOLVE_BENEATH });
const confinedBatch = await readFiles(['a.txt', 'b.txt'], { beneath: rootFh });
await writeFiles([['nested/out.json', '{}']], { beneath: rootFh, atomic: true });
// Ring opcode sandbox: getRingStatus() / probeRingRestriction() (IORING_REGISTER_RESTRICTIONS locks 17–23 fs opcodes by kernel version, blocking IORING_OP_CONNECT with -EACCES)

// 7. v1.5.0 4-Shard Stat Batch & Off-libuv Directory Traversal with Inline Statx:
const statsBatch = await statFiles(['a.txt', 'missing.txt'], { throwOnError: false, bigint: true });
const entriesWithStats = await readdir('/srv/workspace', { withFileTypes: true, stat: true, recursive: true });

// 8. v1.5.0 Off-libuv Recursive Removal & Real Kernel Cancellation (IORING_OP_ASYNC_CANCEL):
const ac = new AbortController();
setTimeout(() => ac.abort(), 10);
await readFile('/srv/workspace/large.bin', { signal: ac.signal }).catch(() => {});
await rm('/srv/workspace/tmp-dir', { recursive: true, force: true });

// 9. v1.6.0 Zero-Copy Registered Fixed Buffers (IORING_REGISTER_BUFFERS + READ_FIXED):
import { readView, acquireWriteView, writeView, allocAlignedBuffer, COPYFILE_FICLONE } from 'uring-fs';
configure({ fixedBuffers: 'lazy', fixedBufferSlots: 64, fixedReadMaxBytes: 4096, fixedWriteMaxBytes: 4096 });
{
  using lease = await readView('/srv/workspace/data.bin', { offset: 0, length: 4096 });
  // lease.zeroCopy === true on Linux io_uring; lease.view / lease.buffer point into a non-detachable SharedArrayBuffer arena
  console.log(lease.bytesRead, lease.zeroCopy);
} // automatically calls lease[Symbol.dispose]() -> lease.release()

// 10. v1.7.0 Zero-Copy Fixed Writes (WRITE_FIXED), O_DIRECT Aligned I/O & FICLONE Reflinks:
{
  using wLease = await acquireWriteView(4096);
  wLease.buffer.fill(0x42);
  await writeView('/srv/workspace/out.bin', wLease, { flush: true }); // or fh.writeViewAt(wLease, 0)
}
const aligned = allocAlignedBuffer(8192, 4096); // posix_memalign (native/stub) or WebAssembly.Memory (fallback)
aligned.fill(0x6c);
await using directFh = await open('/srv/workspace/direct.bin', 'w+', 0o666, { direct: true });
await directFh.write(aligned, 0, 8192, 0);
await copyFile('/srv/workspace/out.bin', '/srv/workspace/out-clone.bin', COPYFILE_FICLONE);
```

---

## Supported API

| Function | Kernel `io_uring` Opcode(s) | Description |
| :--- | :--- | :--- |
| `readBatchAt(path, ranges, options?)` | `OPENAT_DIRECT` ➔ `N * READ` ➔ `CLOSE_DIRECT` *(`IOSQE_IO_LINK`)* | Batched positional read of multiple ranges in a single kernel roundtrip |
| `readView(path, options?)` | `OPENAT_DIRECT` ➔ `READ_FIXED` ➔ `CLOSE_DIRECT` *(`IOSQE_IO_LINK`)* | Zero-copy read into kernel-registered fixed buffer returning a disposable `UringBufferLease` |
| `fh.readViewAt(offset, length?, options?)` | `READ_FIXED` *(1-SQE)* | Zero-copy positional read on `UringFileHandle` returning a disposable `UringBufferLease` |
| `UringBufferLease` | *(Class)* | Disposable lease (`view`, `buffer`, `bytesRead`, `zeroCopy`, `release()`, `[Symbol.dispose]()`) |
| `readv(path, buffers, position?, options?)` | `OPENAT_DIRECT` ➔ `READV` ➔ `CLOSE_DIRECT` *(`IOSQE_IO_LINK`)* | Vectored scatter read into multiple buffers |
| `writev(path, buffers, position?, options?)` | `OPENAT_DIRECT` ➔ `WRITEV` ➔ `CLOSE_DIRECT` *(`IOSQE_IO_LINK`)* | Vectored gather write from multiple buffers |
| `fallocate(path, offset, length, mode?, options?)` | `OPENAT_DIRECT` ➔ `FALLOCATE` ➔ `CLOSE_DIRECT` *(`IOSQE_IO_LINK`)* | Direct disk space pre-allocation |
| `fadvise(path, offset, length, advice, options?)` | `OPENAT_DIRECT` ➔ `FADVISE` ➔ `CLOSE_DIRECT` *(`IOSQE_IO_LINK`)* | Pre-declares access pattern hints (`POSIX_FADV_*`) for page cache management |
| `open(path, flags?, mode?, options?)` | `OPENAT_DIRECT` *(1-SQE)* | Opens a file returning a persistent `UringFileHandle` with 1-SQE ops |
| `readFile(path, options?)` | `OPENAT_DIRECT` ➔ `READ` ➔ `CLOSE_DIRECT` *(Optimistic <64KB)*<br>`OPENAT_DIRECT` ➔ `STATX` ➔ `READ` ➔ `CLOSE_DIRECT` *(Large)* | Reads entire file with configurable `optimisticReadSize` and zero-copy V8 handoff |
| `readAt(path, offset, length, options?)` | `OPENAT_DIRECT` ➔ `READ` ➔ `CLOSE_DIRECT` *(`IOSQE_IO_HARDLINK`)* | Reads exact file slice at byte offset without thread pool or file table overhead |
| `writeFile(path, data, options?)` | `OPENAT_DIRECT` ➔ `WRITE` (➔ `FSYNC`) ➔ `CLOSE_DIRECT` *(`IOSQE_IO_LINK`)* | Writes `string`, `Buffer`, or `Uint8Array` in a single linked kernel chain |
| `appendFile(path, data, options?)` | `OPENAT_DIRECT(O_APPEND)` ➔ `WRITE` ➔ `CLOSE_DIRECT` *(`IOSQE_IO_LINK`)* | Appends data atomically at end of file |
| `copyFile(src, dest, mode?)` | `ioctl(FICLONE)` + `OPENAT` ➔ `STATX` ➔ `SPLICE` ➔ `CLOSE` | CoW reflink (`COPYFILE_FICLONE` / `COPYFILE_FICLONE_FORCE`) with zero-copy `splice` fallback |
| `stat(path, options?)` | `STATX` (`0`) | Retrieves `UringStats` (follows symlinks) |
| `lstat(path, options?)` | `STATX` (`AT_SYMLINK_NOFOLLOW`) | Retrieves `UringStats` without following symlinks |
| `access(path, mode?, options?)` | `STATX` *(1-SQE)* | Checks file existence (`F_OK`) and permissions (`R_OK`, `W_OK`, `X_OK`) without opening an FD |
| `exists(path, options?)` | `STATX` *(1-SQE)* | Returns `Promise<boolean>` indicating whether the path exists |
| `rename(oldPath, newPath, options?)` | `RENAMEAT` | Atomically renames/moves a file or directory |
| `symlink(target, path, options?)` | `SYMLINKAT` | Creates a symbolic link |
| `link(existingPath, newPath, options?)` | `LINKAT` | Creates a hard link |
| `fsync(path, options?)` | `OPENAT_DIRECT` ➔ `FSYNC` (`0`) ➔ `CLOSE_DIRECT` *(`IOSQE_IO_LINK`)* | Flushes modified file data and metadata to disk |
| `fdatasync(path, options?)` | `OPENAT_DIRECT` ➔ `FSYNC` (`DATASYNC`) ➔ `CLOSE_DIRECT` *(`IOSQE_IO_LINK`)* | Flushes modified file data to disk |
| `mkdir(path, options?)` | `MKDIRAT` | Creates a directory (single or `{ recursive: true }`) |
| `rmdir(path, options?)` | `UNLINKAT` (`AT_REMOVEDIR`) *(1-SQE)* | Removes an empty directory |
| `unlink(path, options?)` | `UNLINKAT` | Removes a file or symbolic link |
| `readFiles(paths, options?)` | 4-Shard `OPENAT[2]_DIRECT` ➔ `READ` ➔ `CLOSE_DIRECT` | Batch-reads multiple files across 4 shard rings (supports `{ beneath, resolve, sharedSlab }`) |
| `writeFiles(entries, options?)` | 4-Shard `OPENAT[2]_DIRECT` ➔ `WRITE` (➔ `FSYNC`) ➔ `CLOSE_DIRECT` (+ `RENAMEAT`) | Batch-writes multiple files across 4 shard rings (supports `{ beneath, resolve, flush, atomic }`) |
| `openBeneath(root, relPath, flags?, mode?, opts?)` | `OPENAT2_DIRECT` *(Linux 5.6+)* | Confines path resolution inside `root` via `RESOLVE_BENEATH \| RESOLVE_NO_MAGICLINKS` |
| `readFileBeneath` / `writeFileBeneath` / `statBeneath` / `lstatBeneath` | `OPENAT2` + `READ`/`WRITE`/`STATX` | Confined single-call read, write, stat, and lstat with zero `realpath` TOCTOU |
| `statFiles(paths, options?)` / `lstatFiles(paths, options?)` | 4-Shard `STATX` *(+ `OPENAT2` when `beneath`)* | Batch-stats thousands of paths into `UringStats` (`{ bigint, throwOnError, beneath }`) |
| `readdir(path, options?)` | 4-Shard `SYS_getdents64` + `STATX` | Lists directory entries (`{ withFileTypes, recursive, stat, bigint, encoding: 'buffer' }`) |
| `truncate`, `readlink`, `realpath`, `chmod`, `chown`, `lchown`, `utimes`, `lutimes`, `mkdtemp` | Off-`libuv` Shard Pool *(+ 1-SQE `FTRUNCATE` on `fh.truncate()` for Linux 6.9+)* | Full `node:fs/promises` POSIX surface isolated from `libuv`'s 4-thread pool |
| `rm(path, options?)` | 4-Shard `SYS_getdents64` + Batched `UNLINKAT` | Removes files/trees (`{ recursive, force, maxRetries, retryDelay }`) without symlink traversal |
| `acquireWriteView(len?)` / `writeView(path, lease, opts?)` / `fh.writeViewAt(lease, off?, opts?)` | `WRITE_FIXED` *(Registered SAB)* | Zero-copy `64 KB` write lease (`UringWriteLease`, **3.90× faster** at `64 KB`) with DMA-safe deferred `release()` |
| `UringWriteLease` | *(Class)* | Disposable write lease (`view`, `buffer`, `byteLength`, `capacity`, `zeroCopy`, `inFlight`, `release()`, `[Symbol.dispose]()`) |
| `allocAlignedBuffer(size, align?)` / `open(..., { direct: true })` | `posix_memalign` + `O_DIRECT` | Page/sector-aligned buffers (`WebAssembly.Memory` fallback) for Direct I/O and raw block devices |
| `copyFile(src, dest, COPYFILE_FICLONE)` | `ioctl(FICLONE)` + `SPLICE` | Instant `O(1)` CoW reflink on Btrfs/XFS with transparent `IORING_OP_SPLICE` fallback |
| `setOptimisticReadSize(bytes)` | *(Configuration)* | Sets default optimistic read buffer size in bytes (`0` disables) |

> **Node.js & Linux LTS Compatibility (`v1.7.0`):** `uring-fs` compiles against stable `NAPI_VERSION=8` (`engines.node >= 22.0.0`), while CI tests active LTS releases (`Node 22.x`, `24.x`, and `26.x`) on Linux `io_uring` and `macOS`/`Linux` stub fallbacks. Prebuilt `glibc` binaries target active Linux LTS `>= 6.1` (`ubuntu-24.04` / `glibc 2.39`), with automatic `node-gyp` source-build compatibility for vendor-backported `5.10`/`5.15` enterprise hosts. Every `v1.7.0` build enforces `89/89` CJS/ESM/TS export parity (with `index.d.mts` for TypeScript `nodenext`, `sideEffects: false`, and npm `--provenance`), `45` C++ files `<= 353` lines (`-Werror`), `26` `lib/*.js` modules `<= 346` lines, **100** tests (`96.08%` lines / `91.11%` branches / `92.68%` functions coverage), Full RELRO (`BIND_NOW`), and static `liburing.a` linkage.

---

## Tuning & 3-Tier Fallback Configuration

You can tune the optimistic read buffer size globally or per-call, and configure how `uring-fs` behaves when running outside Linux or inside a container where `io_uring` is restricted by `seccomp`:

```js
import { configure, setOptimisticReadSize, readFile } from 'uring-fs';
import gracefulFs from 'graceful-fs';

// Tune Optimistic Read buffer size globally (default: 65536 = 64 KB; 0 disables)
configure({ optimisticReadSize: 131072 }); // 128 KB
setOptimisticReadSize(65536);              // 64 KB

// Or override per readFile call:
const data = await readFile('medium-asset.bin', { optimisticReadSize: 262144 });

// Tune Registered Fixed Buffers (default: 'lazy', 64 slots x 64 KB, opportunistic READ_FIXED/WRITE_FIXED <= 4096 B)
configure({ fixedBuffers: 'eager', fixedBufferSlots: 64, fixedReadMaxBytes: 4096, fixedWriteMaxBytes: 4096 });
// Disable fixed-buffer registration (defers unregister cleanly if leases are still held)
configure({ fixedBuffers: false });

// 1. Default: Fallback to node:fs/promises
configure({ fallback: 'fs' });

// 2. Dedicated Worker Pool: Uses node:worker_threads so file I/O STILL avoids
// competing with crypto/zlib on libuv's 4-thread pool even on macOS/Windows/Docker!
configure({ fallback: 'worker', workerPoolSize: 2 });

// 3. Custom Provider: Plug in graceful-fs, fs-extra, memfs, or a custom storage engine
configure({ fallback: gracefulFs.promises });

// 4. Strict Mode: Throw ERR_URING_UNSUPPORTED if kernel io_uring is unavailable
configure({ fallback: false });
```

---

## AlpenX Ecosystem & Commercial Engineering

`uring-fs` powers the broader **AlpenX** open-source systems suite:
- **`uring-doctor`** — Zero-config kernel, Seccomp, and container readiness CLI (`npx uring-doctor`) + Docker/K8s manifest generator.
- **`@alpenx/mcp-fs` & `@alpenx/agentbox`** — Sandboxed MCP filesystem server and copy-on-write rollback engine for AI coding agents.
- **`@alpenx/chronicle`** — Ring-buffered flight recorder that cuts observability/APM log volume by 90%+ with `<1 ms` anomaly dumps.
- **`@alpenx/cas` & `@alpenx/lsm`** — Content-addressable storage (`FICLONE` CoW snapshots) and larger-than-RAM LSM storage engine.
- **`safetensors-uring`** — Zero-copy `.safetensors` / GGUF tensor loader and LoRA slicer for Node.js AI inference gateways.

**Need help in production?** Available for Node.js/Linux tail-latency audits, cloud & APM cost-reduction sprints, AI agent sandboxing, and custom systems consulting. Reach out at **alpenx.dev@gmail.com** or support development via [GitHub Sponsors](https://github.com/sponsors/alpen-x).

---

## License

MIT
