# Changelog

All notable changes to `uring-fs` are documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.1.0/),
and this project adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

## [1.7.0] - 2026-12-27

### Added
- **Zero-Copy Fixed-Buffer Writes (`IORING_OP_WRITE_FIXED`):**
  - Added `acquireWriteView(length?)`, `writeView(path, lease, options?)`, `UringFileHandle.prototype.writeViewAt(lease, offset?, options?)`, and `UringWriteLease` (`view`, `buffer`, `byteLength`, `capacity`, `zeroCopy`, `released`, `inFlight`, `release()`, `[Symbol.dispose]()`) backed by the pre-registered `SharedArrayBuffer` fixed-buffer pool (`src/internal/napi_ops_zerocopy_v17.hpp`, `lib/ops_write_view.js`) with mid-flight `release()` DMA deferral and cross-platform fallback parity (**3.90× faster** `64 KB` 64-way positional writes at **10.15 GB/s**).
  - Added opportunistic `IORING_OP_WRITE_FIXED` for small writes (`<= fixedWriteMaxBytes`, default `4096` bytes, configurable via `configure({ fixedWriteMaxBytes })` or `URING_FS_FIXED_WRITE_MAX_BYTES`) in `writeFile`, `writeFileBeneath`, `fh.write`, and `fh.writeAt` (**1.35× faster** `4 KB` positional writes at **460k ops/s**).
- **Direct I/O & Aligned Buffers (`O_DIRECT` + `posix_memalign`):**
  - Added `allocAlignedBuffer(size, alignment?)`, exported `O_DIRECT` constant, and `{ direct: true }` option on `open()` and `openBeneath()`.
- **CoW Reflink `copyFile` (`FICLONE`):**
  - Added `COPYFILE_FICLONE` and `COPYFILE_FICLONE_FORCE` constants and `ioctl(..., FICLONE, ...)` fast-path inside `copyFile` (`src/internal/completions_copy.hpp`) with seamless `IORING_OP_SPLICE` fallback when unsupported.

### Changed
- **Gold-Standard Dual-Package & Supply-Chain Packaging:**
  - Added TypeScript `nodenext` ESM declarations (`index.d.mts`) with condition-nested `exports` (`import.types`, `require.types`), `./package.json` subpath export, `"sideEffects": false`, `publishConfig.provenance: true`, `funding`, `SECURITY.md`, and `.github/FUNDING.yml` (enforced by `scripts/lint.js`).
- **Node.js & Active Linux LTS Baseline:**
  - Raised `engines.node` to `>=22.0.0` (dropping EOL Node 18 and 20) and added `Node 26.x` Active LTS to CI (`['22.x', '24.x', '26.x']`), keeping prebuilds targeted at active Linux LTS (`>= 6.1`, `ubuntu-24.04` / `glibc 2.39`).

## [1.6.0] - 2026-12-23

### Added
- **Zero-Copy Registered Fixed Buffers (`IORING_REGISTER_BUFFERS` + `IORING_OP_READ_FIXED`):**
  - Added `readView(path, options?)` and `UringFileHandle.prototype.readViewAt(offset, length?, options?)` returning a `UringBufferLease` backed by a pre-registered `64 KB`-per-slot kernel fixed buffer pool (`src/internal/fixed_buffers.hpp`, `lib/ops_zerocopy.js`).
  - `UringBufferLease` exposes `view` (`Uint8Array`), `buffer` (`Buffer`), `bytesRead`, `byteLength`, `zeroCopy`, `released`, `release()`, and `[Symbol.dispose]()` (`using lease = await readView(...)`) with `FinalizationRegistry` leak protection, idempotent `release()`, post-release empty-view isolation, and seamless 1-copy fallback when the fixed buffer pool is saturated (`> 64` concurrent leases).
  - Added `configure({ fixedBuffers, fixedBufferSlots, fixedReadMaxBytes })` (`'lazy'` | `'eager'` | `'disabled'` | `boolean`, `4..64` slots, `0..65536` opportunistic `READ_FIXED` threshold) with deferred `pending_unregister` when disabling while leases are held.
  - Added fixed-buffer telemetry (`fixedBuffersMode`, `fixedBuffersRegistered`, `fixedBufferSlots`, `fixedBuffersInUse`, `fixedReadMaxBytes`) to `getRingStatus()` and `getRingStats()`.
- **Shared Kernel Worker Pool (`IORING_SETUP_ATTACH_WQ`):**
  - Attached the 4 `ShardedRingPool` shard rings to the main ring's kernel worker pool (`IORING_SETUP_ATTACH_WQ`) with automatic fallback when unsupported, plus `shardPoolAttachedWq` telemetry in `getRingStatus()` and `getRingStats()`.
- **Runtime-Probed `IORING_OP_FTRUNCATE`:**
  - Probed `IORING_OP_FTRUNCATE` at ring initialization (`ftruncateSupported` telemetry) to execute `UringFileHandle.prototype.truncate()` directly on `io_uring` (with automatic `ftruncate` fallback when unsupported or under `forceFtruncateOpcode` fault injection).

### Changed, Optimized & Hardened (Stage 1 & Stage 2)
- **C++17 Core Refactoring (`batch_payloads.hpp`, `ring_tables.hpp`, `sqe_prep.hpp`, `uring_compat.hpp`, `napi_error_stat.hpp`, `napi_parse.hpp`):**
  - Replaced manual `ShardedBatchJob` union/destructor management with type-safe `std::variant` payloads (`src/internal/batch_payloads.hpp`) and exhaustive `std::visit(Overloaded{...})` dispatch, alongside scoped `enum class` domain types (`PosixOffloadOp`, `BatchSyscallId`).
  - Replaced `std::unordered_map` in `CancelTracker` with O(1) flat open-addressing `FlatCancelMap` (`src/internal/ring_tables.hpp`) for high-churn `AbortSignal` workloads.
  - Unified opcode allowlists (`ALLOWED_URING_FS_OPCODES_ALL`) and progressive ring initialization helpers (`InitRingRestrictedOrPlain`) across main and shard rings.
  - **Round 10–11 Modern C++17–26 Granularity (`<= 358` L across 44 files) & Builder/Combinator Architecture:**
    - Extracted `src/internal/napi_error_stat.hpp` (thread-safe `uv_strerror_r`), `src/internal/napi_parse.hpp` (`Expected<T, E>` in `compat_std.hpp`, `ParseSafeInt64Arg`), `ring_init_restrictions.hpp`, `io_request_lifecycle.hpp`, `linked_sqe_chains.hpp`, `completions_linked_core.hpp`, `completions_linked_read.hpp`, `completions_copy.hpp`, and `napi_ops_control.hpp` (automated test gate `<= 360` L, max `358` L).
    - Enforced CWE-158 null-byte rejection at all C++ N-API path entrypoints (`R10-P1-2`), fixed `ReadAtUring` credential-reset ordering before opportunistic fixed-buffer acquisition (`R10-P1-1`), converted `src/addon.cc` exports to `static` linkage with table-driven `kMethodExports[]` / `kConstantExports[]` registration, and introduced `IORequestBuilder` (`io_request_builder.hpp`) and higher-order N-API combinators (`SubmitHandleVectoredOp`, `SubmitHandleRangeOp`, `SubmitPosixPathOp`, `SubmitPosixFdOp`).
  - **Round 12–14 C++ Memory Safety, Re-Entrancy & Kernel Tiering:**
    - Backed `FixedBufferArena` (`fixed_buffers.hpp`) with a non-detachable `SharedArrayBuffer` (`shared` V8 backing, `Napi::ObjectReference`, non-copyable/non-movable), eliminating `ArrayBuffer.prototype.transfer()` DMA UAF on `UringBufferLease`.
    - Eliminated `Napi::CallbackScope` re-entrancy inside `ProcessCompletions` -> `DrainPendingQueue` -> `RejectFatalOom` (`scheduler.hpp`, `ring_loop.hpp`) by deferring `FatalOom` rejections until after `in_poll_callback = false`.
    - Staged single-op `ArrayBufferView` payloads (`writeFile`, `writeFileBeneath`, `fh.write`, `fh.read`, `readv`, `writev`, `fh.readv`, `fh.writev`) on the JS thread with post-completion view checks (`CopyStagedReadToView`, `CopyStagedReadvToViews`), preventing `ArrayBuffer.prototype.transfer()` UAF.
    - Hardened non-quiescent shard teardown (`AbortShardRingAfterError` detaches `w.scratch`; heap-allocated `slot_stx`/`slot_how` released on `!drained` in `shard_stat_ops.hpp` / `dir_ops.hpp`) and `-EBUSY` CQE reaping in `DrainRingForShutdown`.
    - Split `IORING_REGISTER_RESTRICTIONS` into 5 kernel tiers (`23` opcodes on Linux 6.9+, `22` on 5.15–6.8, `19` on 5.11+, `17` on 5.10 LTS), removed unused `IORING_REGISTER_SYNC_CANCEL`, switched `probeRingRestriction()` to `IORING_OP_CONNECT` (16) for Linux 5.10–5.18 accuracy, and fixed `ParseSafeInt64Arg` lower bounds, `FhTruncateUring` 3-arg `undefined` length handling, `HandleLinkedWriteFile` `O_NOFOLLOW` retry preservation, and `RmRecursiveOnShard` `errno`/`cached_pfd` hygiene.
  - **JS/TS Architecture (`<= 349` L across 24 `lib/*.js` files), Confinement, Worker & DRY Hardening:**
    - Decomposed `lib/` into focused single-responsibility modules (`lib/errors.js`, `lib/options.js`, `lib/native_loader.js`, `lib/backend_config.js`, `lib/microtask_batcher.js`, `lib/file_handle_ops.js`, `lib/beneath_resolver.js`), preserving `82/82` CJS/ESM/TS export parity (`94` tests; `95.95%` lines / `91.54%` branches / `92.69%` functions coverage).
    - Consolidated `createMicrotaskBatcher` (`try/catch` rejection safety), `delayWithAbort` & `retryWithAbort` (`errors.js`), `getDirentType` (`dirent.js`), `MAX_IO_CHUNK` (`constants.js`), `toWorkerBuffer` (`worker_fallback.js`), `execWorkerBeneath` & `computeClampedBeneathDisplayPath` (`beneath_resolver.js`), `parseVectoredFileArgs` (`file_handle_ops.js`), `createDualPathMetaOp` (`ops_meta.js`), and private `UringStats` predicates (`stats.js`).
    - Hardened fallback confinement & parity: `writeFileBeneath` `O_NOFOLLOW` fallback enforcement, `openBeneath` `RESOLVE_IN_ROOT` clamped `fh.path` & `writeFiles` aliased-path serialization, fail-closed `CustomProvider` when omitting `lstat`, `writeFiles` atomic `flags` + symlink replacement parity, `worker_script.js` exact-sized non-pooled buffers (`Buffer.allocUnsafeSlow`), `readView` `length: 0` routing/validation & post-release `byteLength === 0`, `statFiles` fatal-error propagation + empty-array validation, uniform `UringFileHandle` `EBADF`-first guard order & `writeAt` non-negative `position` validation, `CustomProvider.readAt`/`appendFile` hooks, `rmdir` native `maxRetries`/`retryDelay`, and sound TypeScript definitions (`UringBatchWriteOptions`, `UringBeneathStatOptions`, `UringReaddirBaseOptions`, `stat*`/`readdir` overloads).
- **CI & Lint Hardening (`.github/workflows/ci.yml`, `scripts/lint.js`):**
  - Added `concurrency` group, `npm ci`, `npm run test:fallback`, Windows path normalization in `scripts/lint.js`, and bidirectional CJS/ESM named-export parity checks.

## [1.5.0] - 2026-12-16

### Added
- **Kernel-Level Sandbox Confinement (`IORING_OP_OPENAT2` & `RESOLVE_*`):**
  - Added `openBeneath`, `readFileBeneath`, `writeFileBeneath`, `statBeneath`, and `lstatBeneath` powered by `IORING_OP_OPENAT2` / `io_uring_prep_openat2_direct` on Linux `5.6+`, enforcing `RESOLVE_BENEATH | RESOLVE_NO_MAGICLINKS` in kernel VFS with zero user-space `realpath` TOCTOU.
  - Exported `RESOLVE_NO_XDEV`, `RESOLVE_NO_MAGICLINKS`, `RESOLVE_NO_SYMLINKS`, `RESOLVE_BENEATH`, `RESOLVE_IN_ROOT`, and `RESOLVE_CACHED` constants.
  - Added `{ beneath, resolve }` confinement options to 4-shard batched `readFiles()` and `writeFiles()`, plus `UringFileHandle.prototype.path`.
- **4-Shard Batched Metadata & Off-`libuv` Directory Engine:**
  - Added `statFiles(paths, options?)` and `lstatFiles(paths, options?)` running across 4 `io_uring` shard rings (`IORING_OP_STATX`, supporting `{ bigint, throwOnError, beneath, resolve }`).
  - Added `readdir(dirPath, options?)` and `UringDirent` executing directory traversal off Node's `libuv` threadpool with native `io_uring` `STATX` enrichment (`{ withFileTypes, recursive, stat, bigint, encoding: 'buffer' | ... }`).
  - Added `{ bigint: true }` support to `stat()`, `lstat()`, `UringFileHandle.prototype.stat()`, and `UringStats`.
- **Full `node:fs/promises` POSIX Surface (Off-`libuv`):**
  - Added `truncate`, `readlink`, `realpath`, `chmod`, `chown`, `lchown`, `utimes`, `lutimes`, `mkdtemp`, and `rm` (`{ recursive, force, maxRetries, retryDelay }` using batched `IORING_OP_UNLINKAT` SQEs on shard rings).
  - Added exception-free C++ off-`libuv` `mkdir({ recursive: true })` (`mkdirRecursive`) and 4-shard intra-directory `writeFiles(entries, { atomic: true })` (via `IORING_OP_RENAMEAT`).
  - Added `truncate()`, `chmod()`, `chown()`, and `utimes()` to `UringFileHandle`.
- **True Kernel Cancellation (`IORING_OP_ASYNC_CANCEL`):**
  - Wired `AbortSignal` on native `io_uring` operations to `io_uring_prep_cancel64` (`IORING_OP_ASYNC_CANCEL`) with monotonic ABA-safe cancel tokens and DMA-safe deferred `IORequest` destruction after kernel CQEs drain.
  - Added `cancelRequests` telemetry counter to `getRingStats()`.
- **Compatibility:** Preserved `NAPI_VERSION=8` (`engines.node >= 18.0.0`) runtime compatibility with zero breaking changes while targeting active LTS Node `22.x`/`24.x` in CI.

### Optimized & Hardened
- **4-Shard Parallel Recursive Walk & Direct `SYS_getdents64` (`src/internal/getdents_walk.hpp`, `dir_ops.hpp`, `posix_offload.hpp`):** Replaced `fdopendir`/`readdir` (`32 KB` `malloc` churn per directory) with scratch-buffered `SYS_getdents64` and distributed recursive `readdir` and `rm` directory walks across all 4 shards.
- **Per-Shard Wakeups & Microtask Auto-Batching (`sharded_ring_pool.hpp`, `ops_posix.js`, `posix_offload.hpp`):** Replaced `cv_work_.notify_all()` thundering herd with per-shard `cv_shards_[SHARD_COUNT]` (`notify_one()`), added stack-buffer fast-paths for `readlink`/`realpath`, and added microtask auto-batching (`readlinkBatch` / `realpathBatch`) across 4 shards.
- **NUL-Delimited String Slab & Lazy `UringStats` Dates (`shard_complete.hpp`, `ops_dir.js`, `lib/stats.js`):** Packed `readdir` names and parent paths into a single NUL-delimited `Napi::String` (eliminating `N` per-entry N-API crossings), eliminated intermediate objects in `UringStats.fromPacked()`, and converted `atime`/`mtime`/`ctime`/`birthtime` to lazy prototype getters/setters.
- **Contiguous Write Staging Slab & 1-SQE `lstatFiles({ beneath })` Fast-Path (`napi_ops_batch.hpp`, `shard_stat_ops.hpp`, `openat2_ops.hpp`):** Replaced per-item write staging allocations with a single contiguous `write_slab`, added a 1-SQE `statx(dir_fd, name, AT_SYMLINK_NOFOLLOW)` fast-path for direct children in `lstatFiles({ beneath })`, and added C++ boundary guards (`ParseRelPathArg` NUL-byte check, negative `resolveFlags` `RangeError`, `DoubleSecToTimespec` `time_t` clamping, and `io_uring_sq_space_left` pre-check).
- **Atomic Confinement & Sandbox Hardening (`shard_atomic_write.hpp`, `shard_ops.hpp`, `lib/ops_beneath.js`, `lib/ops_batch.js`):** Pinned parent directories via `SYS_openat2(O_PATH | O_DIRECTORY)` with per-shard FD caching (`<= 256` wave bound) and duplicate-target rename serialization in `writeFiles({ beneath, atomic: true })`; enforced a mandatory `RESOLVE_BENEATH` floor when `resolve` omits `RESOLVE_BENEATH | RESOLVE_IN_ROOT`, rejected `RESOLVE_BENEATH | RESOLVE_IN_ROOT` (`EINVAL`) and `resolve > 0x3f`, and aligned `resolveFallbackBeneathPath` (`''`, trailing `/` & `/.`, intermediate `ENOTDIR`, `CustomProvider`) with Linux `openat2`.
- **DMA-Safe Ring Teardown, Re-Entrancy & Container Resilience (`ring_types.hpp`, `ring_state.hpp`, `sharded_ring_pool.hpp`, `posix_offload.hpp`, `binding.gyp`):** Added `DrainRingForShutdown` (`IORING_ASYNC_CANCEL_ALL`, CQE FD cleanup observer, Linux 5.10 `poll()` fallback), `AbortShardRingAfterError` shard isolation, `NODE_API_SWALLOW_UNTHROWABLE_EXCEPTIONS` for mid-flight `worker.terminate()`, re-entrant `DrainCompleted()` / `ProcessCompletions` state clearing, linked `FSYNC`/`OP_WRITEV` retry continuation without double-write, and read-only ancestor (`EROFS`/`0o555`) tolerance in `MkdirRecursiveOnShard`.
- **Batch Modularity, `UringFileHandle` Lifecycle & TypeScript `BigIntStats` (`lib/ops_batch.js`, `lib/file_handle.js`, `lib/stats.js`, `index.d.ts`):** Extracted `lib/ops_batch.js` with shared `128 MiB` byte-aware write chunking and atomic fallback for oversized entries; added `worker_thread` `fs.f*` fallbacks on `UringFileHandle` (`truncate`/`chmod`/`chown`/`utimes`), `#trackRawOp` abort-drain protection on `close()` and borrowed `dirFh` operations, linear abortable `rm()` retries, octal string `mode` parsing, exact BigInt nanosecond precision in `toStatNs`, and `UringBigIntStats` / `{ bigint: true }` TypeScript overloads.

## [1.4.0] - 2026-12-05

### Added
- **4-Shard C++ `io_uring` Pool & Explicit Batch APIs (`readFiles` / `writeFiles`):**
  - Added `ShardedRingPool` (`src/internal/sharded_ring_pool.hpp`) with 4 cache-line-aligned (`alignas(64)`) worker shards, `IOSQE_IO_HARDLINK` direct-FD chains, contiguous read partitioning, tail `wait_nr` coalescing, and deferred fallbacks.
  - Added `readFiles(paths, options?)` (supporting `optimisticReadSize` and opt-in `sharedSlab?: boolean`) and `writeFiles(entries, options?)` (supporting `flag`, `mode`, `flush`, duplicate-path serialization, and automatic chunking for `> 65536` items / `> 128 MiB`).
  - Added transparent microtask auto-batching for concurrent `readFile()` / `writeFile()` calls with isolated per-file `Buffer`s (`Buffer.allocUnsafeSlow`) and upfront detached-view (`EINVAL`) protection.
- **Multi-Layer Performance Lab:** Added `bench/lab.js` and `bench/native_lab.c` decomposing Kernel, V8 boundary, warm/cold NVMe, and thread-pool starvation latencies.

### Fixed & Hardened
- **Security & Memory Safety:** Enforced `ShardSlab` overflow checks + 256 MiB cap, `OnShardPoolComplete` N-API OOM exception handling + `realloc` shrink-to-fit, staging copy in `WriteFilesBatchUring` (eliminating `ArrayBuffer.prototype.transfer()` UAF), `live_jobs_` leak-free teardown in `StopThreads()`, fail-closed `require_restrictions` on shard rings, and C++ NUL-byte / batch-cap checks.
- **ELF Binary & CI Supply-Chain Hardening:** Enabled Full RELRO (`-Wl,-z,relro,-z,now`), `-fvisibility-inlines-hidden`, `-fstack-protector-strong`, and linker `--version-script` (`src/uring_fs.map`) exporting strictly `napi_register_module_v1` and `node_api_module_get_api_version_v1`; enforced `URING_FS_REQUIRE_STATIC_LIBURING=1` + `liburing-static` on Alpine, least-privilege `contents: read` on prebuild CI jobs, and `--security-opt seccomp=unconfined` (replacing `--privileged`) in Docker builds.
- **Modularization (`<= 600` Lines Gate):** Decomposed all C++ headers above 600 lines (`shard_slab.hpp`, `shard_fallbacks.hpp`, `shard_ops.hpp`, `sharded_ring_pool.hpp`, `napi_ops_batch.hpp`, `ring_tables.hpp`, `ring_lifecycle.hpp`, `sqe_prep.hpp`, `completions_unlinked_read.hpp`) so every production JS/C++ source file is `<= 491` lines, enforced automatically by `scripts/lint.js`.
- **Fallback & Parity:** Added EOF streaming for 0-size virtual `/proc/*` files in `FinishReadFallback`, preserved `O_EXCL`/`O_APPEND` and `EINTR` retries in `FinishWriteFallback`, added `POSIX_ERRNO_MESSAGES` fallback for Node 18/20 error messages, and guarded Test 23 against `FORCE_COLOR` ANSI output.

## [1.3.4] - 2026-12-05

### Added
- **Kernel Opcode Restrictions (`IORING_REGISTER_RESTRICTIONS`):**
  - Initializes `io_uring` with `IORING_SETUP_R_DISABLED`, registers an explicit allowlist of 22 filesystem SQE opcodes (`ALLOWED_URING_FS_OPCODES`) and safe register opcodes (with automatic `-EINVAL` fallback to Linux 5.10 core register ops), and activates the ring via `io_uring_enable_rings()`.
  - Added `URING_FS_RESTRICTIONS=0` environment override and `configure({ restrictions?: boolean })`.
  - Added `probeRingRestriction()` (`native.probeDisallowedOpcode()`), submitting a disallowed `IORING_OP_SOCKET` (45) SQE and verifying `{ restricted: true, blockedSocketErrno: -13 }` (`-EACCES`).
- **Progressive Ring Setup & CQ Overflow Telemetry:**
  - Updated `InitRingWithBestFlags()` to request `IORING_SETUP_CQSIZE` with `4 * depth` CQ entries alongside `IORING_SETUP_SINGLE_ISSUER | IORING_SETUP_COOP_TASKRUN | IORING_SETUP_TASKRUN_FLAG` with progressive fallbacks.
  - Added `RingHasCqOverflow(&ring)` detection and `io_uring_get_events(&ring)` flushing in `ProcessCompletions()`, tracking `stats.cq_overflows`.
  - Added `getRingStatus()` export and `restrictionsSupported`, `allowedOpcodesCount`, `cqSize`, and `cqOverflows` fields to `getRingStats()`.
- **True POSIX `fh.stat()` (`AT_EMPTY_PATH`):**
  - Implemented fd-based `fhStat` via `IORING_OP_STATX` with `AT_EMPTY_PATH`, returning accurate metadata even after a file is unlinked while open.

### Security & Isolation
- **Per-Environment `worker_threads` Isolation:** Migrated `RingContext` to `env.SetInstanceData` with leak-free `napi_add_async_cleanup_hook` teardown, enabling safe concurrent use across `worker_threads`.
- **Same-Tick CVE-2024-22017 Hardening:** Removed the per-tick `creds_checked_this_tick` cache in `EnsureCredentialsSafe()` so `geteuid()`/`getegid()` are verified on every native dispatch (closing same-tick/microtask `setuid`/`setgid` bypasses).
- **Direct-Slot Ownership & Production Fault-Injection Stripping:** Enforced strict `directSlot` ownership checks, guarded `IORequest` null-context handling, stripped `setFaultInjection` from production builds unless `URING_FS_ENABLE_FAULT_INJECTION=1` is explicitly defined at compile time, and removed global `mallopt()` mutation.

### Changed, Fixed & Optimized
- **Queue & Worker Pool Stability:** Fixed `pending_queue` / `pending_pair2_queue` deadlock and CQ advance ordering, isolated draining worker errors/exits in `DedicatedWorkerPool`, and added single-capture async caller stack traces (`err.stack`) on native rejections.
- **Kernel & Hot-Path Performance:** Added `IORING_SQ_TASKRUN` reaping via `io_uring_get_events`, tuned `DEFAULT_QUEUE_DEPTH` to `1024` (eliminating L3/pool thrashing), zero-copy optimistic reads `> 64 KB`, and zero-alloc JS `readFile`/`writeFile` fast paths.
- **O(1) Zero-Allocation Intrusive `live_requests_head` List:**
  - Replaced `std::unordered_set<IORequest*> live_requests` with an intrusive doubly-linked list (`prev_live` / `next_live` on non-copyable/non-movable `IORequest`), eliminating per-request heap allocations and simplifying `CleanupModule` teardown.
- **RAII `DirectSlotTable` & `OptimisticBufferPool` (`src/internal/ring_state.hpp`):**
  - Encapsulated direct descriptor slot management and optimistic read buffer pooling into RAII structs, removing duplicated reset blocks and preventing fallback initialization poisoning.
- **Hot-Path Promise Optimization (`lib/validators.js`, `lib/file_handle.js`):**
  - Removed redundant `async`/`await` state machines from `wrapWithAbortSignal`, `#execHandleBackend`, and `#dispatchHandleOp` to eliminate extra microtask hops on the hot path.

## [1.3.3] - 2026-11-20

### Changed & Refactored
- **Modular C++ Single-TU Architecture (`src/addon.cc` + `src/internal/*.hpp`):**
  - Decomposed `src/addon.cc` (`4,371` -> `187` lines) into 9 focused single-translation-unit headers under `src/internal/` (`uring_compat.hpp`, `ring_types.hpp`, `ring_state.hpp`, `scheduler.hpp`, `completions_linked.hpp`, `completions_stages.hpp`, `ring_loop.hpp`, `napi_ops_path.hpp`, `napi_ops_handle.hpp`), eliminating ~900 lines of duplicated SQE and N-API boilerplate while preserving `-O3` inlining.
  - Enabled strict compiler diagnostics (`-Wconversion -Wsign-conversion -Wshadow -Wformat=2 -Wundef`) in `binding.gyp` with 0 warnings under `g++ 13.3 -fanalyzer`.
- **Modular JavaScript Layer (`index.js` + `lib/*.js`):**
  - Decomposed `index.js` (`2,527` -> `122` lines) into 11 cohesive modules under `lib/` (`libc.js`, `constants.js`, `stats.js`, `validators.js`, `backend.js`, `file_handle.js`, `ops_read.js`, `ops_write.js`, `ops_meta.js`, `worker_fallback.js`, `worker_script.js`) with 100.00% line coverage across all 13 production JS files.
  - Extracted standalone `lib/libc.js` so `scripts/install.js` and `scripts/prebuild.js` run with zero native addon side effects at install time.
  - Extracted `lib/worker_script.js` to eliminate `new Worker(..., { eval: true })`, added `DedicatedWorkerPool.prototype.resize()` for dynamic worker pool scaling via `configure({ workerPoolSize })`, and parallelized `UringFileHandle.prototype.readBatchAt` via `Promise.all`.

### Fixed & Hardened
- **Linked Chain Partial-Write, Short-Read & `-ECANCELED` Continuation (`src/internal/completions_linked.hpp`, `completions_stages.hpp`):**
  - Fixed `OP_WRITE_FILE` linked chain continuation after short writes (`0 < res < size`) to reopen without `O_TRUNC` while preserving `O_APPEND | O_SYNC | O_DSYNC`, and to reject with `EIO` if `write` returns `0` bytes on a non-empty buffer.
  - Fixed `HandleLinkedSimpleOp`, `HandleLinkedReadFile` (Pair 1 & Pair 2), `HandleLinkedReadAt`, `OP_FH_READ_AT`, and `HandleLinkedBatchAt` to track explicit `close_canceled` state and retry/continue cleanly on `-ECANCELED`, `-EINTR`, `-EAGAIN`, or partial reads, verified via deterministic C++ CQE fault injection (`setFaultInjection`).
- **Security & Input Validation (`lib/validators.js`, `src/internal/napi_ops_*.hpp`):**
  - Added CWE-158 null-byte (`\0`) path truncation rejection (`ERR_INVALID_ARG_VALUE`) in `normalizePath()`.
  - Enforced `Number.isSafeInteger` across all file offsets, lengths, and modes (`ERR_OUT_OF_RANGE`), clamped `optimisticReadSize` to `MAX_IO_CHUNK` (`0x7ffff000`), and clamped `fadvise` length to `UINT32_MAX`.
  - Fixed `ExtractArrayBufferView` to check `IsDataView()` and `IsBuffer()` before `IsTypedArray()`, added detached `ArrayBuffer` and `IOV_MAX` (`1024`) guards, and extended full `ArrayBufferView` (`DataView`, `Uint16Array`, etc.) support to `fh.read`, `fh.write`, `readv`, `writev`, `fh.readv`, and `fh.writev`.
  - Preserved caller async JavaScript stack traces (`err.stack`) on native `io_uring` rejections (`attachCallerStack`).
  - Guarded `EnsureCredentialsSafe()` against live `UringFileHandle` direct descriptor slots, replaced private `poll_handle.io_watcher.fd` mutation with dynamic `uv_close` + `uv_poll_init`, and tracked all in-flight `IORequest*` instances in `live_requests` for leak-free `CleanupModule` teardown.
  - Fixed `mkdir(..., { recursive: true })` on dangling symlinks to throw `EEXIST` instead of `ENOENT`, fixed 0-byte `fh.readv` on directories to throw `EISDIR`, and sanitized `rmdir` worker options when a live `AbortSignal` is passed.

## [1.3.2] - 2026-11-17

### Added
- **Zero-Friction Prebuilds & Runtime Loader (`linux-x64` & `linux-arm64`, `glibc` & `musl`):**
  - Precompiled N-API binaries for `linux-x64` and `linux-arm64` across both `glibc` and `musl` (Alpine), plus runtime fallback resolution in `index.js` (`prebuilds/linux-${arch}/uring_fs.${libc}.node` and optional platform packages) so `uring-fs` works out-of-the-box even when installed with `--ignore-scripts`.
  - Added `scripts/install.js` fast-path loader and `scripts/prebuild.js` builder, plus a 4-target build matrix (`ubuntu-24.04`, `ubuntu-24.04-arm`, and `alpine:3.20`) in `.github/workflows/publish.yml`.
  - Exported `detectLibc()` utility to detect `'glibc'`, `'musl'`, or `null` at runtime.
- **Static `liburing.a` Linking with Hidden ELF Symbol Visibility (`binding.gyp`):**
  - Automatically links `liburing.a` statically on Linux (`-Wl,-Bstatic -luring -Wl,-Bdynamic`), eliminating the runtime dependency on `liburing.so.2`.
  - Added `-fvisibility=hidden` and `-Wl,--exclude-libs,ALL` so zero `io_uring_*` symbols leak into the addon's dynamic symbol table (`.dynsym`).
- **Host CPU-Optimized Source Compilation (`-march=native`):**
  - Added `URING_FS_MARCH_NATIVE=1` (`npm run build:native`) to compile `src/addon.cc` and inlined `<liburing.h>` ring primitives with `-O3 -march=native -mtune=native` for the exact host CPU microarchitecture, plus `URING_FS_SHARED_LIBURING=1` to opt into dynamic `liburing.so` linking.

## [1.3.1] - 2026-11-09

### Fixed
- **`UringStats` Fallback Predicate Normalization**: Fixed `UringStats` constructor when wrapping `node:fs` `Stats` objects returned by fallback `UringFileHandle.prototype.stat()` on non-`io_uring` environments (such as macOS or stub builds), ensuring `.isFile()`, `.isDirectory()`, and `.isSymbolicLink()` evaluate to booleans rather than function references.

## [1.3.0] - 2026-11-09

### Added
- **Batched Positional Reads (`readBatchAt(filePath, ranges, options?)`):**
  - Read multiple byte ranges from a file in a single kernel roundtrip via linked direct descriptor SQEs (`1 + N + 1` SQEs: `openat_direct -> N * read -> close_direct`).
  - Supports slices defined as `[offset, length]` or `{ offset, length }`.
  - Automatic unlinked single-FD fallback for large batches (>30 slices) or when direct descriptor slots are exhausted.
  - EOF clamping, 0-byte slice handling, string encodings, `AbortSignal`, and 100% parity across `worker` and `node:fs` fallbacks.
- **Persistent `UringFileHandle` via `open(filePath, flags?, mode?, options?)`:**
  - Pinned direct descriptor (`direct_slot`) or POSIX fd with 1-SQE per operation, bypassing descriptor open/close cycles for extreme throughput.
  - Dedicated 1-SQE operations: `fh.read`, `fh.readAt`, `fh.readBatchAt`, `fh.write`, `fh.writeAt`, `fh.readv`, `fh.writev`, `fh.sync`, `fh.datasync`, `fh.stat`, `fh.fallocate`, and `fh.close`.
  - Full support for `[Symbol.asyncDispose]()` (`await using fh = await open(...)`).
  - Enforced `EBADF` checks on closed handles and zero descriptor/direct-slot leaks.
- **Vectored Scatter/Gather I/O (`readv` and `writev`):**
  - High-performance scatter reads (`readv(filePath, buffers, position?, options?)`) and gather writes (`writev(filePath, buffers, position?, options?)`).
  - Available both as top-level functions and as 1-SQE methods on `UringFileHandle`.
  - Resolves with `{ bytesRead, buffers }` / `{ bytesWritten, buffers }` matching Node.js `FileHandle` conventions.
  - Seamless support across `io_uring`, dedicated worker threads, and `node:fs` fallbacks.
- **Disk Space Pre-allocation (`fallocate(filePath, offset, length, mode?, options?)`):**
  - Direct kernel disk allocation via `io_uring_prep_fallocate` without userspace write loops.
  - Available both top-level and on `UringFileHandle`.
  - Exported `FALLOC_FL_*` constants (`FALLOC_FL_KEEP_SIZE`, `FALLOC_FL_PUNCH_HOLE`, `FALLOC_FL_COLLAPSE_RANGE`, `FALLOC_FL_ZERO_RANGE`, `FALLOC_FL_INSERT_RANGE`, `FALLOC_FL_UNSHARE_RANGE`).
  - Cross-platform size extension fallback via `ftruncate` on non-io_uring platforms.
- **File Pre-declaration Access Pattern Hints (`fadvise(filePath, offset, length, advice, options?)`):**
  - Native kernel `IORING_OP_FADVISE` (`io_uring_prep_fadvise`) execution (top-level 3-SQE linked chain and 1-SQE on `UringFileHandle`).
  - Exported `POSIX_FADV_*` constants (`POSIX_FADV_NORMAL`, `POSIX_FADV_RANDOM`, `POSIX_FADV_SEQUENTIAL`, `POSIX_FADV_WILLNEED`, `POSIX_FADV_DONTNEED`, `POSIX_FADV_NOREUSE`).
  - Seamless support across `io_uring`, worker pool, and `node:fs` fallbacks with `ENOENT` and `EBADF` parity.

### Fixed
- Fixed `fh.readAt(offset, 0)` returning 1 byte instead of 0 bytes across `io_uring`, `worker`, and `node:fs`.
- Fixed `fh.write(string, encoding)` 2-argument signature to properly interpret encoding and return `{ bytesWritten, buffer: string }` matching Node.js `FileHandle.write`.

## [1.2.2] - 2026-11-09

### Fixed & Hardened
- **Strict 0-Byte `readAt` Parity (`src/addon.cc`, `index.js`, `lib/worker_fallback.js`):**
  - Unified 0-byte `readAt` behavior across `io_uring`, `worker`, and `node:fs` backends so reading 0 bytes from a missing file rejects with `ENOENT` and reading 0 bytes from a directory rejects with `EISDIR`.
  - Separated `TypeError` (`ERR_INVALID_ARG_TYPE`) from `RangeError` (`ERR_OUT_OF_RANGE`) when validating `offset` and `length`.
  - Removed suppression of `EINTR`/`EAGAIN` in linked `OP_READ_AT` CQE 1 and prevented head-of-line queue blocking for `readAt` requests exceeding `MAX_IO_CHUNK` in `DrainPendingQueue`.
- **4-Argument `symlink` & Custom Provider Hardening (`index.js`, `index.d.ts`):**
  - Added 4-argument `symlink(target, path, type, options)` support and TypeScript overload.
  - Added in-flight `AbortSignal` file handle cleanup and guarded `fh.close()` in `readAt`, `fsync`, and `fdatasync` custom provider fallbacks, plus safe `rmdir` fallback when omitted by custom providers.

## [1.2.1] - 2026-11-08

### Added
- **Positional Read (`readAt(filePath, offset, length, options?)`):**
  - High-performance random access positional file reads via a 3-SQE kernel linked chain (`openat_direct(slot) -> read(slot, len, offset) -> close_direct(slot)`).
  - Uses `IOSQE_IO_HARDLINK` on the read SQE to ensure `close_direct` executes atomically within the same kernel roundtrip even on EOF short reads.
  - Slices only the exact requested bytes, preventing unnecessary memory allocation during partial file inspection (critical for `.safetensors`, GGUF weights, parquet files, and embedded vector indices).
  - Full support for string encodings (`'utf8'`, etc.), `AbortSignal`, and 3-tier fallback parity (`worker`, `node:fs`, custom providers).
- **1-SQE `rmdir(path, options?)` via `io_uring_prep_unlinkat`:**
  - Fast empty directory removal in a single io_uring SQE using `AT_REMOVEDIR`.
  - Standard POSIX error behavior (`ENOTEMPTY`/`EEXIST` when directory is not empty, `ENOENT` when missing).
  - Supported across `io_uring`, dedicated worker threads, and `node:fs` fallbacks.
- **Uniform `AbortSignal` Support Across All APIs:**
  - Added pre-aborted signal checks and asynchronous cancellation wrapping across `copyFile`, `stat`, `lstat`, `unlink`, `rmdir`, `mkdir`, `rename`, `symlink`, `link`, `fsync`, and `fdatasync`.
  - Consistent `AbortError` (`ABORT_ERR`) with `cause` preserved from `signal.reason`.

### Changed & Optimized
- **Hot Buffer Recycling for Optimistic Reads (`src/addon.cc`):**
  - By copying small read results to V8 Buffers and recycling the underlying 64 KB buffers directly into `optimistic_buffer_pool`, subsequent reads no longer suffer `std::malloc`/`std::free` heap overhead.
- **Upgraded CI / GitHub Actions Workflows:**
  - Target Node 24 with `@v7` actions, updated provenance and trusted publishing configurations.

## [1.2.0] - 2026-11-03

### Added
- **1-SQE `access(path, mode?, options?)` and `exists(path, options?)` via `STATX`:**
  - Checks file existence (`F_OK`) and POSIX permissions (`R_OK`, `W_OK`, `X_OK`) in a single `io_uring_prep_statx` submission without opening or closing file descriptors.
  - Full POSIX permission evaluation against effective UID/GID (`geteuid`/`getegid`) and supplementary groups (`getgroups`), including root (`uid == 0`) execution bit semantics.
  - Supports `AbortSignal` and all 3 fallback tiers (`fs`, `worker`, custom provider).
- **Top-Level Permission & Copy Constants:**
  - Exported `F_OK`, `R_OK`, `W_OK`, `X_OK`, and `COPYFILE_EXCL` directly at the top level in CommonJS (`index.js`), ES Modules (`index.mjs`), and TypeScript definitions (`index.d.ts`), in addition to `constants`.
- **`DataView` Support in `writeFile` and `appendFile`:**
  - Native N-API addon (`WriteFileUring`) and JS wrapper now accept any `ArrayBufferView` (`Buffer`, `TypedArray`, and `DataView` with arbitrary `byteOffset`/`byteLength`).
- **Complete `UringStats` Parity with `node:fs.Stats`:**
  - Added `dev` and `rdev` device identifiers (computed via `makedev` from `stx_dev_major`/`minor` and `stx_rdev_major`/`minor`).
  - Added `isBlockDevice()`, `isCharacterDevice()`, `isFIFO()`, and `isSocket()` POSIX mode predicates.
- **Environment Variable Configuration (`URING_FS_FALLBACK`):**
  - Added startup support for `URING_FS_FALLBACK=worker|fs|native|none` to override the active backend without code changes.
- **Extended Open Flags in `parseWriteFlags`:**
  - Added support for `'wx+'`, `'xw+'`, `'a+'`, `'ax+'`, `'xa+'`, `'as'`, `'as+'`, `'rs+'`, and `'sr+'`.

### Fixed
- **Linked SQE Short-Write & Short-Read Resumption (`src/addon.cc`):**
  - Fixed a potential data truncation bug where a partial write or `EINTR`/`EAGAIN` inside a linked `openat_direct -> write -> [fsync ->] close_direct` chain would cancel the linked `close_direct` (`-ECANCELED`) and close the descriptor without writing the remaining bytes. It now transitions to `STAGE_WRITE` on the open direct descriptor slot until all bytes are written and flushed.
  - Fixed a potential truncation bug in `TryScheduleLinkedReadPair2` (`read -> close_direct`) where a short kernel read before EOF would overwrite `req->size` with the partial `req->offset`. It now re-schedules `STAGE_READ_DIRECT_PAIR2` until `req->offset == req->size` or true EOF (`res == 0`).
- **Recursive `mkdir(path, { recursive: true })` Return Value (`index.js`):**
  - Fixed `mkdir` in `io_uring` mode to return the *first* newly created directory path (or `undefined` if already existing), matching the exact `node:fs/promises.mkdir` contract.
- **Per-Call `{ fallback: false }` / `{ fallback: 'none' }` Selection (`index.js`):**
  - Fixed `selectExecutionBackend` falsely throwing `ERR_URING_UNSUPPORTED` when `{ fallback: false }` or `{ fallback: 'none' }` was passed per-call on a system where `io_uring` is supported and active.
- **Credential Reset `uv_poll_t` Re-initialization & CVE-2024-22017 Check (`src/addon.cc`):**
  - Removed the `unsubmitted_sqes > 0` fast-path skip in `EnsureCredentialsSafe` so UID/GID changes within the same event-loop tick are always detected.
  - Avoided calling `uv_poll_init` twice on the static `poll_handle` during credential resets (which could corrupt libuv's internal `handle_queue`), updating `poll_handle.io_watcher.fd` after `uv_poll_stop` instead.
- **Direct Descriptor Fallback Close & Module Cleanup (`src/addon.cc`):**
  - In `EnqueueAsyncCloseDirect`, if the SQ ring is completely full (`sqe == nullptr`), the kernel direct descriptor is now synchronously closed via `io_uring_register_files_update(&ring, slot, &empty_fd, 1)` before returning the slot to `direct_fd_free_list`.
  - `CleanupModule` now drains any leftover entries in `pending_queue` and `pending_pair2_queue` and destroys `napi_async_context`.
  - `FlushSubmissions` now advances any unadvanced CQEs (`unadvanced_cqes`) before invoking `io_uring_submit`.
  - Clamped individual read/write SQE lengths to `MAX_IO_CHUNK` (`0x7ffff000`).
- **Standardized Node.js Error Codes & Input Validation (`index.js`):**
  - `normalizePath` now attaches `err.code = 'ERR_INVALID_ARG_TYPE'`.
  - `exists()` now re-throws `TypeError` (`ERR_INVALID_ARG_TYPE`) on invalid path arguments (e.g., `exists(null)`) instead of returning `false`.
  - `access()` validates `mode` is an integer in `0..7` and throws `RangeError` (`ERR_OUT_OF_RANGE`) otherwise.
  - `readFile()` and `writeFile()` eagerly validate `encoding` before I/O and throw `TypeError` (`ERR_INVALID_ARG_VALUE`).
  - `setOptimisticReadSize()` and `configure()` validate `Number.isFinite()` to reject `NaN` and `Infinity`.
- **Dedicated Worker Pool Recovery (`lib/worker_fallback.js`):**
  - Added abnormal worker `'exit'` handling, automatic pool reset after worker crashes, and pending promise rejection on `terminate()`.

## [1.1.0] - 2026-11-02

### Added
- Configurable Optimistic Read (`optimisticReadSize`, default 64 KB) with a 256-slot Hot Buffer Pool and in-place `std::realloc` shrink-to-fit.
- Kernel Direct File Descriptors (`io_uring_register_files_sparse` with 1,024 slots) and `IOSQE_IO_LINK` operation chaining (`openat_direct -> read/write -> close_direct`).
- Zero-copy in-kernel `copyFile` via `io_uring_prep_splice`.
- New filesystem operations: `lstat`, `rename`, `symlink`, `link`, `fsync`, `fdatasync`, and `writeFile(..., { flush: true })`.

## [1.0.0] - 2026-11-01

### Added
- Initial release of `uring-fs` with `readFile`, `writeFile`, `appendFile`, `stat`, `mkdir`, `unlink`, automatic event-loop tick batching (`uv_prepare`/`uv_check`), 3-tier fallback system (`fs`, `worker`, custom provider), and CVE-2024-22017 mitigation.
