/// <reference types="node" />
import { URL } from 'node:url';

export type PathLike = string | Buffer | URL;

export interface CustomFsProvider {
  open?: (path: string, flags?: string | number, mode?: number) => Promise<any>;
  readFile: (path: string, options?: any) => Promise<Buffer | string>;
  readAt?: (path: string, offset: number, length: number, options?: any) => Promise<Buffer | string>;
  readBatchAt?: (path: string, ranges: any[], options?: any) => Promise<any[]>;
  readv?: (path: string, buffers: any[], position?: number | null) => Promise<any>;
  writev?: (path: string, buffers: any[], position?: number | null, options?: any) => Promise<any>;
  fallocate?: (path: string, offset: number, length: number, mode?: number) => Promise<void>;
  fadvise?: (path: string, offset: number, length: number, advice: number) => Promise<void>;
  writeFile: (path: string, data: any, options?: any) => Promise<void>;
  appendFile?: (path: string, data: any, options?: any) => Promise<void>;
  copyFile?: (src: string, dest: string, mode?: number) => Promise<void>;
  stat: (path: string, options?: any) => Promise<any>;
  lstat?: (path: string, options?: any) => Promise<any>;
  readdir?: (path: string, options?: any) => Promise<any>;
  access?: (path: string, mode?: number) => Promise<void>;
  unlink: (path: string) => Promise<void>;
  rmdir?: (path: string, options?: any) => Promise<void>;
  mkdir: (path: string, options?: any) => Promise<string | undefined>;
  rename?: (oldPath: string, newPath: string) => Promise<void>;
  symlink?: (target: string, path: string, type?: string) => Promise<void>;
  link?: (existingPath: string, newPath: string) => Promise<void>;
  fsync?: (path: string) => Promise<void>;
  fdatasync?: (path: string) => Promise<void>;
  truncate?: (path: string, len?: number) => Promise<void>;
  readlink?: (path: string, options?: any) => Promise<string | Buffer>;
  realpath?: (path: string, options?: any) => Promise<string | Buffer>;
  chmod?: (path: string, mode: number) => Promise<void>;
  chown?: (path: string, uid: number, gid: number) => Promise<void>;
  lchown?: (path: string, uid: number, gid: number) => Promise<void>;
  utimes?: (path: string, atime: number | string | Date, mtime: number | string | Date) => Promise<void>;
  lutimes?: (path: string, atime: number | string | Date, mtime: number | string | Date) => Promise<void>;
  mkdtemp?: (prefix: string, options?: any) => Promise<string | Buffer>;
  rm?: (path: string, options?: any) => Promise<void>;
}

export type FallbackStrategy =
  | 'fs'
  | 'worker'
  | 'none'
  | boolean
  | CustomFsProvider
  | { promises: CustomFsProvider };

export type BatchSliceRange =
  | { offset: number; length: number }
  | [number, number];

export interface UringReadBatchOptions extends UringCommonOptions {
  encoding?: BufferEncoding | null;
}

export interface UringReadvOptions extends UringCommonOptions {}

export interface UringWritevOptions extends UringCommonOptions {
  flag?: string | number;
  flags?: string | number;
  mode?: number | string;
  flush?: boolean;
}

export interface UringFallocateOptions extends UringCommonOptions {}

export interface UringFadviseOptions extends UringCommonOptions {}

export interface UringOpenOptions extends UringCommonOptions {
  flag?: string | number;
  flags?: string | number;
  mode?: number | string;
  direct?: boolean;
}

export interface ReadvResult<T extends NodeJS.ArrayBufferView[] = NodeJS.ArrayBufferView[]> {
  bytesRead: number;
  buffers: T;
}

export interface WritevResult<T extends NodeJS.ArrayBufferView[] = NodeJS.ArrayBufferView[]> {
  bytesWritten: number;
  buffers: T;
}

export interface ReadHandleResult<T extends NodeJS.ArrayBufferView = NodeJS.ArrayBufferView> {
  bytesRead: number;
  buffer: T;
}

export interface WriteHandleResult<T = NodeJS.ArrayBufferView | string> {
  bytesWritten: number;
  buffer: T;
}

export class UringBufferLease {
  private constructor();
  readonly view: Uint8Array;
  readonly buffer: Buffer;
  readonly bytesRead: number;
  readonly byteLength: number;
  readonly zeroCopy: boolean;
  readonly released: boolean;
  release(): void;
  [Symbol.dispose](): void;
}

export class UringWriteLease {
  private constructor();
  readonly view: Uint8Array;
  readonly buffer: Buffer;
  readonly byteLength: number;
  readonly capacity: number;
  readonly zeroCopy: boolean;
  readonly released: boolean;
  readonly inFlight: boolean;
  release(): void;
  [Symbol.dispose](): void;
}

export interface WriteViewOptions extends UringWriteOptions {
  length?: number;
  autoRelease?: boolean;
}

export interface HandleWriteViewOptions extends UringCommonOptions {
  length?: number;
  autoRelease?: boolean;
}

export interface ReadViewOptions extends UringCommonOptions {
  offset?: number;
  length?: number;
}

export class UringFileHandle {
  private constructor();
  readonly path: string;
  readonly fd: number;
  readonly directSlot: number;
  readonly closed: boolean;

  read<T extends NodeJS.ArrayBufferView = Buffer>(
    buffer?: T,
    offset?: number | null,
    length?: number | null,
    position?: number | null
  ): Promise<ReadHandleResult<T>>;
  read<T extends NodeJS.ArrayBufferView = Buffer>(
    options?: {
      buffer?: T;
      offset?: number | null;
      length?: number | null;
      position?: number | null;
    }
  ): Promise<ReadHandleResult<T>>;

  readAt(
    offset: number,
    length: number,
    options?: { encoding?: null; signal?: AbortSignal } | null
  ): Promise<Buffer>;
  readAt(
    offset: number,
    length: number,
    options: BufferEncoding | { encoding: BufferEncoding; signal?: AbortSignal }
  ): Promise<string>;
  readAt(
    offset: number,
    length: number,
    options?: BufferEncoding | UringReadAtOptions | null
  ): Promise<Buffer | string>;

  readViewAt(
    offset: number,
    length?: number,
    options?: UringCommonOptions | null
  ): Promise<UringBufferLease>;

  readBatchAt(
    ranges: BatchSliceRange[],
    options?: { encoding?: null; signal?: AbortSignal } | null
  ): Promise<Buffer[]>;
  readBatchAt(
    ranges: BatchSliceRange[],
    options: BufferEncoding | { encoding: BufferEncoding; signal?: AbortSignal }
  ): Promise<string[]>;
  readBatchAt(
    ranges: BatchSliceRange[],
    options?: BufferEncoding | UringReadBatchOptions | null
  ): Promise<(Buffer | string)[]>;

  write<T extends NodeJS.ArrayBufferView>(
    buffer: T,
    offset?: number | null,
    length?: number | null,
    position?: number | null
  ): Promise<WriteHandleResult<T>>;
  write(
    string: string,
    position?: number | null,
    encoding?: BufferEncoding | null
  ): Promise<WriteHandleResult<string>>;
  write(
    string: string,
    encoding?: BufferEncoding | null
  ): Promise<WriteHandleResult<string>>;

  writeAt(
    buffer: NodeJS.ArrayBufferView | string,
    position?: number | null
  ): Promise<number>;

  writeViewAt(
    lease: UringWriteLease,
    offset?: number,
    options?: HandleWriteViewOptions | null
  ): Promise<number>;

  readv<T extends NodeJS.ArrayBufferView[]>(
    buffers: T,
    position?: number | null
  ): Promise<ReadvResult<T>>;

  writev<T extends NodeJS.ArrayBufferView[]>(
    buffers: T,
    position?: number | null
  ): Promise<WritevResult<T>>;

  sync(): Promise<void>;
  datasync(): Promise<void>;

  fallocate(
    offset: number,
    length: number,
    mode?: number
  ): Promise<void>;

  fadvise(
    offset: number,
    length: number,
    advice: number
  ): Promise<void>;

  stat(options: UringStatOptions & { bigint: true }): Promise<UringBigIntStats>;
  stat(options?: UringStatOptions & { bigint?: false }): Promise<UringStats>;
  stat(options?: UringStatOptions): Promise<UringStats | UringBigIntStats>;

  truncate(len?: number): Promise<void>;
  chmod(mode: number | string): Promise<void>;
  chown(uid: number, gid: number): Promise<void>;
  utimes(atime: number | string | Date, mtime: number | string | Date): Promise<void>;

  close(): Promise<void>;

  [Symbol.asyncDispose](): Promise<void>;
}

export interface UringCommonOptions {
  /**
   * When `true`, throws `ERR_URING_UNSUPPORTED` if `io_uring` is inactive on the current system.
   */
  strict?: boolean;
  /**
   * Overrides the fallback strategy for this specific call.
   */
  fallback?: FallbackStrategy;
  /**
   * An optional AbortSignal to cancel the operation.
   */
  signal?: AbortSignal;
}

export interface UringReadOptions extends UringCommonOptions {
  encoding?: BufferEncoding | null;
  signal?: AbortSignal;
  /**
   * Size of the initial optimistic read buffer in bytes (default: 65536).
   * Setting to 0 disables optimistic read and queries file size via statx first.
   */
  optimisticReadSize?: number;
}

export interface UringReadAtOptions extends UringCommonOptions {
  encoding?: BufferEncoding | null;
  signal?: AbortSignal;
}

export interface UringRmdirOptions extends UringCommonOptions {
  maxRetries?: number;
  retryDelay?: number;
  signal?: AbortSignal;
}

export interface UringWriteOptions extends UringCommonOptions {
  encoding?: BufferEncoding | null;
  mode?: number | string;
  flag?: string | number;
  flags?: string | number;
  /**
   * When `true`, flushes all data to the underlying storage device via `io_uring_prep_fsync` before closing.
   */
  flush?: boolean;
  signal?: AbortSignal;
}

export interface UringBatchWriteOptions extends UringWriteOptions {
  /**
   * When `true` in `writeFiles()`, writes each file to a per-target-directory temp file and performs an
   * intra-directory `IORING_OP_RENAMEAT` across the 4 shards (bypassing central `tmp/` contention and `s_vfs_rename_mutex`).
   */
  atomic?: boolean;
}

export interface UringMkdirOptions extends UringCommonOptions {
  recursive?: boolean;
  mode?: number | string;
}

export interface UringCopyOptions extends UringCommonOptions {
  mode?: number;
}

export interface UringFsConfig {
  /**
   * Strategy when `io_uring` is unavailable:
   * - `'fs'` or `true` (default): uses `node:fs/promises`
   * - `'worker'`: uses a dedicated `worker_threads` pool (isolated from libuv's 4-thread pool)
   * - Provider object (e.g. `graceful-fs`, `fs-extra`, `memfs`)
   * - `false` or `'none'`: throws an error if `io_uring` is inactive
   */
  fallback?: FallbackStrategy;
  /**
   * When `true`, forces the configured fallback backend even on Linux systems with active `io_uring`.
   */
  forceFallback?: boolean;
  /**
   * Number of worker threads for `fallback: 'worker'` mode (default: 2).
   */
  workerPoolSize?: number;
  /**
   * Default size of the initial optimistic read buffer in bytes (default: 65536).
   * Setting to 0 disables optimistic read globally.
   */
  optimisticReadSize?: number;
  /**
   * Enables or disables kernel opcode restrictions (`IORING_REGISTER_RESTRICTIONS`, default: true unless `URING_FS_RESTRICTIONS=0`).
   */
  restrictions?: boolean;
  fixedBuffers?: 'lazy' | 'eager' | 'disabled' | boolean;
  fixedBufferSlots?: number;
  fixedReadMaxBytes?: number;
  fixedWriteMaxBytes?: number;
}

export type ConfigureOptions = UringFsConfig;

export interface RingStats {
  supported: boolean;
  activeBackend: 'io_uring' | 'worker' | 'custom' | 'fs' | 'none';
  queueDepth: number;
  activeRequests: number;
  inFlightSqes: number;
  pendingOverflowQueue: number;
  totalRequests: number;
  totalSqesPrepared: number;
  totalSubmitSyscalls: number;
  totalCqesReaped: number;
  peakInFlight: number;
  overflowQueued: number;
  credentialResets: number;
  optimisticReadSize: number;
  directFdsSupported: boolean;
  directFdTableSize: number;
  directFdsInUse: number;
  restrictionsSupported: boolean;
  allowedOpcodesCount: number;
  cqSize: number;
  cqOverflows: number;
  cancelRequests: number;
  syscallsSavedByBatching: number;
  shardPoolAttachedWq: boolean;
  ftruncateSupported: boolean;
  fixedBuffersMode: 'lazy' | 'eager' | 'disabled';
  fixedBuffersRegistered: boolean;
  fixedBufferSlots: number;
  fixedBuffersInUse: number;
  fixedReadMaxBytes: number;
  fixedWriteMaxBytes: number;
}

export interface RingRestrictionProbe {
  restricted: boolean;
  blockedSocketErrno: number;
}

export interface RingStatus {
  activeBackend: 'io_uring' | 'worker' | 'custom' | 'fs' | 'none';
  isUringSupported: boolean;
  fallbackReason: string | null;
  restrictionsSupported: boolean;
  allowedOpcodesCount: number;
  queueDepth: number;
  cqSize: number;
  optimisticReadSize: number;
  shardPoolAttachedWq: boolean;
  ftruncateSupported: boolean;
  fixedBuffersMode: 'lazy' | 'eager' | 'disabled';
  fixedBuffersRegistered: boolean;
  fixedBufferSlots: number;
  fixedBuffersInUse: number;
  fixedReadMaxBytes: number;
  fixedWriteMaxBytes: number;
}

export class UringStats {
  private constructor();
  readonly dev: number;
  readonly rdev: number;
  readonly size: number;
  readonly mode: number;
  readonly uid: number;
  readonly gid: number;
  readonly ino: number;
  readonly nlink: number;
  readonly blksize: number;
  readonly blocks: number;
  readonly atimeMs: number;
  readonly mtimeMs: number;
  readonly ctimeMs: number;
  readonly birthtimeMs: number;
  readonly atime: Date;
  readonly mtime: Date;
  readonly ctime: Date;
  readonly birthtime: Date;

  isFile(): boolean;
  isDirectory(): boolean;
  isSymbolicLink(): boolean;
  isBlockDevice(): boolean;
  isCharacterDevice(): boolean;
  isFIFO(): boolean;
  isSocket(): boolean;
}

export interface UringBigIntStats {
  readonly dev: bigint;
  readonly rdev: bigint;
  readonly size: bigint;
  readonly mode: bigint;
  readonly uid: bigint;
  readonly gid: bigint;
  readonly ino: bigint;
  readonly nlink: bigint;
  readonly blksize: bigint;
  readonly blocks: bigint;
  readonly atimeMs: bigint;
  readonly mtimeMs: bigint;
  readonly ctimeMs: bigint;
  readonly birthtimeMs: bigint;
  readonly atimeNs: bigint;
  readonly mtimeNs: bigint;
  readonly ctimeNs: bigint;
  readonly birthtimeNs: bigint;
  readonly atime: Date;
  readonly mtime: Date;
  readonly ctime: Date;
  readonly birthtime: Date;

  isFile(): boolean;
  isDirectory(): boolean;
  isSymbolicLink(): boolean;
  isBlockDevice(): boolean;
  isCharacterDevice(): boolean;
  isFIFO(): boolean;
  isSocket(): boolean;
}

export function readFile(
  path: PathLike,
  options?: { encoding?: null; signal?: AbortSignal; strict?: boolean; fallback?: FallbackStrategy; optimisticReadSize?: number } | null
): Promise<Buffer>;
export function readFile(
  path: PathLike,
  options: BufferEncoding | { encoding: BufferEncoding; signal?: AbortSignal; strict?: boolean; fallback?: FallbackStrategy; optimisticReadSize?: number }
): Promise<string>;
export function readFile(
  path: PathLike,
  options?: BufferEncoding | UringReadOptions | null
): Promise<Buffer | string>;

/**
 * Batch-reads multiple files using the 4-shard C++ `io_uring` pool (with contiguous shard partitioning).
 * By default, each returned `Buffer` is isolated (`sharedSlab: false`). Passing `{ sharedSlab: true }`
 * returns zero-copy `Buffer` views over a shared slab `ArrayBuffer` — do not transfer them via
 * `structuredClone`/`postMessage` or mutate shared backing memory.
 */
export function readFiles(
  paths: PathLike[],
  options?: { encoding?: null; signal?: AbortSignal; strict?: boolean; fallback?: FallbackStrategy; optimisticReadSize?: number; sharedSlab?: boolean; beneath?: PathLike | UringFileHandle; resolve?: number } | null
): Promise<Buffer[]>;
/**
 * Batch-reads multiple files using the 4-shard C++ `io_uring` pool (with contiguous shard partitioning).
 * By default, each returned `Buffer` is isolated (`sharedSlab: false`). Passing `{ sharedSlab: true }`
 * returns zero-copy `Buffer` views over a shared slab `ArrayBuffer` — do not transfer them via
 * `structuredClone`/`postMessage` or mutate shared backing memory.
 */
export function readFiles(
  paths: PathLike[],
  options: BufferEncoding | { encoding: BufferEncoding; signal?: AbortSignal; strict?: boolean; fallback?: FallbackStrategy; optimisticReadSize?: number; sharedSlab?: boolean; beneath?: PathLike | UringFileHandle; resolve?: number }
): Promise<string[]>;
/**
 * Batch-reads multiple files using the 4-shard C++ `io_uring` pool (with contiguous shard partitioning).
 * By default, each returned `Buffer` is isolated (`sharedSlab: false`). Passing `{ sharedSlab: true }`
 * returns zero-copy `Buffer` views over a shared slab `ArrayBuffer` — do not transfer them via
 * `structuredClone`/`postMessage` or mutate shared backing memory.
 */
export function readFiles(
  paths: PathLike[],
  options?: BufferEncoding | (UringReadOptions & { sharedSlab?: boolean; beneath?: PathLike | UringFileHandle; resolve?: number }) | null
): Promise<Array<Buffer | string>>;

export function readAt(
  path: PathLike,
  offset: number,
  length: number,
  options?: { encoding?: null; signal?: AbortSignal; strict?: boolean; fallback?: FallbackStrategy } | null
): Promise<Buffer>;
export function readAt(
  path: PathLike,
  offset: number,
  length: number,
  options: BufferEncoding | { encoding: BufferEncoding; signal?: AbortSignal; strict?: boolean; fallback?: FallbackStrategy }
): Promise<string>;
export function readAt(
  path: PathLike,
  offset: number,
  length: number,
  options?: BufferEncoding | UringReadAtOptions | null
): Promise<Buffer | string>;

export function writeFile(
  path: PathLike,
  data: string | Buffer | NodeJS.ArrayBufferView,
  options?: BufferEncoding | UringWriteOptions | null
): Promise<void>;

export function writeFiles(
  entries: Array<{ path: PathLike; data: string | Buffer | NodeJS.ArrayBufferView } | [PathLike, string | Buffer | NodeJS.ArrayBufferView]>,
  options?: BufferEncoding | (UringBatchWriteOptions & { beneath?: PathLike | UringFileHandle; resolve?: number }) | null
): Promise<void>;

export function appendFile(
  path: PathLike,
  data: string | Buffer | NodeJS.ArrayBufferView,
  options?: BufferEncoding | UringWriteOptions | null
): Promise<void>;

export function copyFile(
  src: PathLike,
  dest: PathLike,
  options?: number | UringCopyOptions
): Promise<void>;

export interface UringAccessOptions extends UringCommonOptions {
  mode?: number;
  signal?: AbortSignal;
}

export interface UringStatOptions extends UringCommonOptions {
  bigint?: boolean;
}

export interface UringBatchStatOptions extends UringStatOptions {
  throwOnError?: boolean;
  beneath?: PathLike | UringFileHandle;
  resolve?: number;
}

export interface UringReaddirOptions extends UringCommonOptions {
  encoding?: BufferEncoding | 'buffer' | null;
  withFileTypes?: boolean;
  recursive?: boolean;
  stat?: boolean;
  bigint?: boolean;
}

export class UringDirent<NameT extends string | Buffer = string> {
  private constructor();
  readonly name: NameT;
  readonly parentPath: string;
  readonly path: string;
  readonly stats?: UringStats | UringBigIntStats | null;

  isFile(): boolean;
  isDirectory(): boolean;
  isSymbolicLink(): boolean;
  isBlockDevice(): boolean;
  isCharacterDevice(): boolean;
  isFIFO(): boolean;
  isSocket(): boolean;
}

export function stat(path: PathLike, options: UringStatOptions & { bigint: true }): Promise<UringBigIntStats>;
export function stat(path: PathLike, options?: UringStatOptions & { bigint?: false }): Promise<UringStats>;
export function stat(path: PathLike, options?: UringStatOptions): Promise<UringStats | UringBigIntStats>;

export function lstat(path: PathLike, options: UringStatOptions & { bigint: true }): Promise<UringBigIntStats>;
export function lstat(path: PathLike, options?: UringStatOptions & { bigint?: false }): Promise<UringStats>;
export function lstat(path: PathLike, options?: UringStatOptions): Promise<UringStats | UringBigIntStats>;

export function statFiles(
  paths: PathLike[],
  options: UringBatchStatOptions & { bigint: true; throwOnError?: true }
): Promise<UringBigIntStats[]>;
export function statFiles(
  paths: PathLike[],
  options: UringBatchStatOptions & { bigint: true; throwOnError: false }
): Promise<Array<UringBigIntStats | null>>;
export function statFiles(
  paths: PathLike[],
  options: UringBatchStatOptions & { bigint: true }
): Promise<Array<UringBigIntStats | null>>;
export function statFiles(
  paths: PathLike[],
  options?: UringBatchStatOptions & { bigint?: false; throwOnError?: true }
): Promise<UringStats[]>;
export function statFiles(
  paths: PathLike[],
  options: UringBatchStatOptions & { bigint?: false; throwOnError: false }
): Promise<Array<UringStats | null>>;
export function statFiles(
  paths: PathLike[],
  options?: UringBatchStatOptions & { bigint?: false }
): Promise<Array<UringStats | null>>;
export function statFiles(
  paths: PathLike[],
  options?: UringBatchStatOptions
): Promise<Array<UringStats | UringBigIntStats | null>>;

export function lstatFiles(
  paths: PathLike[],
  options: UringBatchStatOptions & { bigint: true; throwOnError?: true }
): Promise<UringBigIntStats[]>;
export function lstatFiles(
  paths: PathLike[],
  options: UringBatchStatOptions & { bigint: true; throwOnError: false }
): Promise<Array<UringBigIntStats | null>>;
export function lstatFiles(
  paths: PathLike[],
  options: UringBatchStatOptions & { bigint: true }
): Promise<Array<UringBigIntStats | null>>;
export function lstatFiles(
  paths: PathLike[],
  options?: UringBatchStatOptions & { bigint?: false; throwOnError?: true }
): Promise<UringStats[]>;
export function lstatFiles(
  paths: PathLike[],
  options: UringBatchStatOptions & { bigint?: false; throwOnError: false }
): Promise<Array<UringStats | null>>;
export function lstatFiles(
  paths: PathLike[],
  options?: UringBatchStatOptions & { bigint?: false }
): Promise<Array<UringStats | null>>;
export function lstatFiles(
  paths: PathLike[],
  options?: UringBatchStatOptions
): Promise<Array<UringStats | UringBigIntStats | null>>;

interface UringReaddirBaseOptions extends UringCommonOptions {
  recursive?: boolean;
  bigint?: boolean;
}

export function readdir(
  path: PathLike,
  options?: (UringReaddirBaseOptions & { encoding?: BufferEncoding | null; withFileTypes?: false; stat?: false }) | BufferEncoding | null
): Promise<string[]>;
export function readdir(
  path: PathLike,
  options: (UringReaddirBaseOptions & { encoding: 'buffer'; withFileTypes?: false; stat?: false }) | 'buffer'
): Promise<Buffer[]>;
export function readdir(
  path: PathLike,
  options:
    | (UringReaddirBaseOptions & { encoding?: BufferEncoding | null; withFileTypes: true; stat?: boolean })
    | (UringReaddirBaseOptions & { encoding?: BufferEncoding | null; withFileTypes?: boolean; stat: true })
): Promise<UringDirent<string>[]>;
export function readdir(
  path: PathLike,
  options:
    | (UringReaddirBaseOptions & { encoding: 'buffer'; withFileTypes: true; stat?: boolean })
    | (UringReaddirBaseOptions & { encoding: 'buffer'; withFileTypes?: boolean; stat: true })
): Promise<UringDirent<Buffer>[]>;
export function readdir(
  path: PathLike,
  options?: BufferEncoding | 'buffer' | UringReaddirOptions | null
): Promise<string[] | Buffer[] | UringDirent<string | Buffer>[]>;

export function access(
  path: PathLike,
  modeOrOptions?: number | UringAccessOptions,
  options?: UringAccessOptions
): Promise<void>;

export function exists(path: PathLike, options?: UringCommonOptions): Promise<boolean>;

export function unlink(path: PathLike, options?: UringCommonOptions): Promise<void>;

export function rmdir(path: PathLike, options?: UringRmdirOptions): Promise<void>;

export function mkdir(
  path: PathLike,
  options?: number | UringMkdirOptions
): Promise<string | undefined>;

export function rename(
  oldPath: PathLike,
  newPath: PathLike,
  options?: UringCommonOptions
): Promise<void>;

export interface UringSymlinkOptions extends UringCommonOptions {
  type?: 'dir' | 'file' | 'junction' | string | null;
}

export function symlink(
  target: PathLike,
  path: PathLike,
  type?: 'dir' | 'file' | 'junction' | string | null | UringSymlinkOptions,
  options?: UringSymlinkOptions
): Promise<void>;

export function link(
  existingPath: PathLike,
  newPath: PathLike,
  options?: UringCommonOptions
): Promise<void>;

export function fsync(path: PathLike, options?: UringCommonOptions): Promise<void>;

export function fdatasync(path: PathLike, options?: UringCommonOptions): Promise<void>;

export interface UringRmOptions extends UringCommonOptions {
  recursive?: boolean;
  force?: boolean;
  maxRetries?: number;
  retryDelay?: number;
}

export interface UringEncodingOptions extends UringCommonOptions {
  encoding?: BufferEncoding | 'buffer' | null;
}

export function truncate(
  path: PathLike,
  len?: number | UringCommonOptions,
  options?: UringCommonOptions
): Promise<void>;

export function readlink(
  path: PathLike,
  options?: { encoding?: BufferEncoding | null; signal?: AbortSignal; strict?: boolean; fallback?: FallbackStrategy } | BufferEncoding | null
): Promise<string>;
export function readlink(
  path: PathLike,
  options: { encoding: 'buffer'; signal?: AbortSignal; strict?: boolean; fallback?: FallbackStrategy } | 'buffer'
): Promise<Buffer>;
export function readlink(
  path: PathLike,
  options?: BufferEncoding | 'buffer' | UringEncodingOptions | null
): Promise<string | Buffer>;

export function realpath(
  path: PathLike,
  options?: { encoding?: BufferEncoding | null; signal?: AbortSignal; strict?: boolean; fallback?: FallbackStrategy } | BufferEncoding | null
): Promise<string>;
export function realpath(
  path: PathLike,
  options: { encoding: 'buffer'; signal?: AbortSignal; strict?: boolean; fallback?: FallbackStrategy } | 'buffer'
): Promise<Buffer>;
export function realpath(
  path: PathLike,
  options?: BufferEncoding | 'buffer' | UringEncodingOptions | null
): Promise<string | Buffer>;

export function chmod(path: PathLike, mode: number | string, options?: UringCommonOptions): Promise<void>;

export function chown(path: PathLike, uid: number, gid: number, options?: UringCommonOptions): Promise<void>;

export function lchown(path: PathLike, uid: number, gid: number, options?: UringCommonOptions): Promise<void>;

export function utimes(
  path: PathLike,
  atime: number | string | Date,
  mtime: number | string | Date,
  options?: UringCommonOptions
): Promise<void>;

export function lutimes(
  path: PathLike,
  atime: number | string | Date,
  mtime: number | string | Date,
  options?: UringCommonOptions
): Promise<void>;

export function mkdtemp(
  prefix: PathLike,
  options?: { encoding?: BufferEncoding | null; signal?: AbortSignal; strict?: boolean; fallback?: FallbackStrategy } | BufferEncoding | null
): Promise<string>;
export function mkdtemp(
  prefix: PathLike,
  options: { encoding: 'buffer'; signal?: AbortSignal; strict?: boolean; fallback?: FallbackStrategy } | 'buffer'
): Promise<Buffer>;
export function mkdtemp(
  prefix: PathLike,
  options?: BufferEncoding | 'buffer' | UringEncodingOptions | null
): Promise<string | Buffer>;

export function rm(path: PathLike, options?: UringRmOptions): Promise<void>;

export function isUringSupported(): boolean;
export function getActiveBackend(): 'io_uring' | 'worker' | 'custom' | 'fs' | 'none';
export function getUnsupportedReason(): string | null;
export function readView(
  path: PathLike,
  options?: ReadViewOptions | null
): Promise<UringBufferLease>;

export function acquireWriteView(length?: number): Promise<UringWriteLease>;

export function writeView(
  path: PathLike,
  lease: UringWriteLease,
  options?: WriteViewOptions | null
): Promise<void>;

export function allocAlignedBuffer(size: number, alignment?: number): Buffer;

export function getRingStats(): RingStats;
export function probeRingRestriction(): RingRestrictionProbe;
export function getRingStatus(): RingStatus;
export function configure(options?: UringFsConfig): {
  fallback: 'fs' | 'worker' | 'custom' | false;
  forceFallback: boolean;
  workerPoolSize: number;
  optimisticReadSize: number;
  restrictions: boolean;
  fixedBuffers: 'lazy' | 'eager' | 'disabled';
  fixedBufferSlots: number;
  fixedReadMaxBytes: number;
  fixedWriteMaxBytes: number;
};
export function setOptimisticReadSize(bytes: number): number;
export function closeFallbackWorkers(): Promise<void>;
export function detectLibc(): 'glibc' | 'musl' | null;
export function readBatchAt(
  path: PathLike,
  ranges: BatchSliceRange[],
  options?: { encoding?: null; signal?: AbortSignal; strict?: boolean; fallback?: FallbackStrategy } | null
): Promise<Buffer[]>;
export function readBatchAt(
  path: PathLike,
  ranges: BatchSliceRange[],
  options: BufferEncoding | { encoding: BufferEncoding; signal?: AbortSignal; strict?: boolean; fallback?: FallbackStrategy }
): Promise<string[]>;
export function readBatchAt(
  path: PathLike,
  ranges: BatchSliceRange[],
  options?: BufferEncoding | UringReadBatchOptions | null
): Promise<(Buffer | string)[]>;

export function readv<T extends NodeJS.ArrayBufferView[]>(
  path: PathLike,
  buffers: T,
  position?: number | null | UringReadvOptions,
  options?: UringReadvOptions
): Promise<ReadvResult<T>>;

export function writev<T extends NodeJS.ArrayBufferView[]>(
  path: PathLike,
  buffers: T,
  position?: number | null | UringWritevOptions,
  options?: UringWritevOptions
): Promise<WritevResult<T>>;

export function fallocate(
  path: PathLike,
  offset: number,
  length: number,
  mode?: number | UringFallocateOptions,
  options?: UringFallocateOptions
): Promise<void>;

export function fadvise(
  path: PathLike,
  offset: number,
  length: number,
  advice?: number | UringFadviseOptions,
  options?: UringFadviseOptions
): Promise<void>;

export function open(
  path: PathLike,
  flags?: string | number | UringOpenOptions,
  mode?: number | string | UringOpenOptions,
  options?: UringOpenOptions
): Promise<UringFileHandle>;

export interface UringBeneathOptions extends UringCommonOptions {
  resolve?: number;
}

export function openBeneath(
  rootDirOrFh: PathLike | UringFileHandle,
  relPath: string,
  flags?: string | number | (UringOpenOptions & { resolve?: number }),
  mode?: number | string | (UringOpenOptions & { resolve?: number }),
  options?: UringOpenOptions & { resolve?: number }
): Promise<UringFileHandle>;

export function readFileBeneath(
  rootDirOrFh: PathLike | UringFileHandle,
  relPath: string,
  options?: ({ encoding?: null | undefined } & UringReadOptions & { resolve?: number }) | null
): Promise<Buffer>;
export function readFileBeneath(
  rootDirOrFh: PathLike | UringFileHandle,
  relPath: string,
  options: BufferEncoding | ({ encoding: BufferEncoding } & UringReadOptions & { resolve?: number })
): Promise<string>;
export function readFileBeneath(
  rootDirOrFh: PathLike | UringFileHandle,
  relPath: string,
  options?: BufferEncoding | (UringReadOptions & { resolve?: number }) | null
): Promise<Buffer | string>;

export function writeFileBeneath(
  rootDirOrFh: PathLike | UringFileHandle,
  relPath: string,
  data: string | NodeJS.ArrayBufferView,
  options?: BufferEncoding | (UringWriteOptions & { resolve?: number }) | null
): Promise<void>;

export interface UringBeneathStatOptions extends UringStatOptions {
  resolve?: number;
}

export function statBeneath(
  rootDirOrFh: PathLike | UringFileHandle,
  relPath: string,
  options: UringBeneathStatOptions & { bigint: true }
): Promise<UringBigIntStats>;
export function statBeneath(
  rootDirOrFh: PathLike | UringFileHandle,
  relPath: string,
  options?: UringBeneathStatOptions & { bigint?: false }
): Promise<UringStats>;
export function statBeneath(
  rootDirOrFh: PathLike | UringFileHandle,
  relPath: string,
  options?: UringBeneathStatOptions
): Promise<UringStats | UringBigIntStats>;

export function lstatBeneath(
  rootDirOrFh: PathLike | UringFileHandle,
  relPath: string,
  options: UringBeneathStatOptions & { bigint: true }
): Promise<UringBigIntStats>;
export function lstatBeneath(
  rootDirOrFh: PathLike | UringFileHandle,
  relPath: string,
  options?: UringBeneathStatOptions & { bigint?: false }
): Promise<UringStats>;
export function lstatBeneath(
  rootDirOrFh: PathLike | UringFileHandle,
  relPath: string,
  options?: UringBeneathStatOptions
): Promise<UringStats | UringBigIntStats>;

export const RESOLVE_NO_XDEV: number;
export const RESOLVE_NO_MAGICLINKS: number;
export const RESOLVE_NO_SYMLINKS: number;
export const RESOLVE_BENEATH: number;
export const RESOLVE_IN_ROOT: number;
export const RESOLVE_CACHED: number;

export const FALLOC_FL_KEEP_SIZE: number;
export const FALLOC_FL_PUNCH_HOLE: number;
export const FALLOC_FL_COLLAPSE_RANGE: number;
export const FALLOC_FL_ZERO_RANGE: number;
export const FALLOC_FL_INSERT_RANGE: number;
export const FALLOC_FL_UNSHARE_RANGE: number;

export const POSIX_FADV_NORMAL: number;
export const POSIX_FADV_RANDOM: number;
export const POSIX_FADV_SEQUENTIAL: number;
export const POSIX_FADV_WILLNEED: number;
export const POSIX_FADV_DONTNEED: number;
export const POSIX_FADV_NOREUSE: number;

export const constants: typeof import('node:fs').constants & {
  FALLOC_FL_KEEP_SIZE: number;
  FALLOC_FL_PUNCH_HOLE: number;
  FALLOC_FL_COLLAPSE_RANGE: number;
  FALLOC_FL_ZERO_RANGE: number;
  FALLOC_FL_INSERT_RANGE: number;
  FALLOC_FL_UNSHARE_RANGE: number;
  POSIX_FADV_NORMAL: number;
  POSIX_FADV_RANDOM: number;
  POSIX_FADV_SEQUENTIAL: number;
  POSIX_FADV_WILLNEED: number;
  POSIX_FADV_DONTNEED: number;
  POSIX_FADV_NOREUSE: number;
  RESOLVE_NO_XDEV: number;
  RESOLVE_NO_MAGICLINKS: number;
  RESOLVE_NO_SYMLINKS: number;
  RESOLVE_BENEATH: number;
  RESOLVE_IN_ROOT: number;
  RESOLVE_CACHED: number;
  COPYFILE_FICLONE: number;
  COPYFILE_FICLONE_FORCE: number;
  O_DIRECT: number;
};
export const F_OK: number;
export const R_OK: number;
export const W_OK: number;
export const X_OK: number;
export const COPYFILE_EXCL: number;
export const COPYFILE_FICLONE: number;
export const COPYFILE_FICLONE_FORCE: number;
export const O_DIRECT: number;

declare const _default: {
  open: typeof open;
  UringFileHandle: typeof UringFileHandle;
  UringBufferLease: typeof UringBufferLease;
  UringWriteLease: typeof UringWriteLease;
  readView: typeof readView;
  acquireWriteView: typeof acquireWriteView;
  writeView: typeof writeView;
  allocAlignedBuffer: typeof allocAlignedBuffer;
  readBatchAt: typeof readBatchAt;
  readv: typeof readv;
  writev: typeof writev;
  fallocate: typeof fallocate;
  fadvise: typeof fadvise;
  FALLOC_FL_KEEP_SIZE: typeof FALLOC_FL_KEEP_SIZE;
  FALLOC_FL_PUNCH_HOLE: typeof FALLOC_FL_PUNCH_HOLE;
  FALLOC_FL_COLLAPSE_RANGE: typeof FALLOC_FL_COLLAPSE_RANGE;
  FALLOC_FL_ZERO_RANGE: typeof FALLOC_FL_ZERO_RANGE;
  FALLOC_FL_INSERT_RANGE: typeof FALLOC_FL_INSERT_RANGE;
  FALLOC_FL_UNSHARE_RANGE: typeof FALLOC_FL_UNSHARE_RANGE;
  POSIX_FADV_NORMAL: typeof POSIX_FADV_NORMAL;
  POSIX_FADV_RANDOM: typeof POSIX_FADV_RANDOM;
  POSIX_FADV_SEQUENTIAL: typeof POSIX_FADV_SEQUENTIAL;
  POSIX_FADV_WILLNEED: typeof POSIX_FADV_WILLNEED;
  POSIX_FADV_DONTNEED: typeof POSIX_FADV_DONTNEED;
  POSIX_FADV_NOREUSE: typeof POSIX_FADV_NOREUSE;
  readFile: typeof readFile;
  readFiles: typeof readFiles;
  readAt: typeof readAt;
  writeFile: typeof writeFile;
  writeFiles: typeof writeFiles;
  openBeneath: typeof openBeneath;
  readFileBeneath: typeof readFileBeneath;
  writeFileBeneath: typeof writeFileBeneath;
  statBeneath: typeof statBeneath;
  lstatBeneath: typeof lstatBeneath;
  RESOLVE_NO_XDEV: typeof RESOLVE_NO_XDEV;
  RESOLVE_NO_MAGICLINKS: typeof RESOLVE_NO_MAGICLINKS;
  RESOLVE_NO_SYMLINKS: typeof RESOLVE_NO_SYMLINKS;
  RESOLVE_BENEATH: typeof RESOLVE_BENEATH;
  RESOLVE_IN_ROOT: typeof RESOLVE_IN_ROOT;
  RESOLVE_CACHED: typeof RESOLVE_CACHED;
  appendFile: typeof appendFile;
  copyFile: typeof copyFile;
  stat: typeof stat;
  lstat: typeof lstat;
  statFiles: typeof statFiles;
  lstatFiles: typeof lstatFiles;
  readdir: typeof readdir;
  access: typeof access;
  exists: typeof exists;
  unlink: typeof unlink;
  rmdir: typeof rmdir;
  mkdir: typeof mkdir;
  rename: typeof rename;
  symlink: typeof symlink;
  link: typeof link;
  fsync: typeof fsync;
  fdatasync: typeof fdatasync;
  truncate: typeof truncate;
  readlink: typeof readlink;
  realpath: typeof realpath;
  chmod: typeof chmod;
  chown: typeof chown;
  lchown: typeof lchown;
  utimes: typeof utimes;
  lutimes: typeof lutimes;
  mkdtemp: typeof mkdtemp;
  rm: typeof rm;
  isUringSupported: typeof isUringSupported;
  getActiveBackend: typeof getActiveBackend;
  getUnsupportedReason: typeof getUnsupportedReason;
  getRingStats: typeof getRingStats;
  probeRingRestriction: typeof probeRingRestriction;
  getRingStatus: typeof getRingStatus;
  configure: typeof configure;
  setOptimisticReadSize: typeof setOptimisticReadSize;
  closeFallbackWorkers: typeof closeFallbackWorkers;
  UringStats: typeof UringStats;
  UringDirent: typeof UringDirent;
  constants: typeof constants;
  detectLibc: typeof detectLibc;
  F_OK: typeof F_OK;
  R_OK: typeof R_OK;
  W_OK: typeof W_OK;
  X_OK: typeof X_OK;
  COPYFILE_EXCL: typeof COPYFILE_EXCL;
  COPYFILE_FICLONE: typeof COPYFILE_FICLONE;
  COPYFILE_FICLONE_FORCE: typeof COPYFILE_FICLONE_FORCE;
  O_DIRECT: typeof O_DIRECT;
};

export default _default;
