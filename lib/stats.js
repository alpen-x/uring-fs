'use strict';

function toStatNum(val) {
  return typeof val === 'bigint' ? Number(val) : val;
}

function toStatBigInt(val) {
  return typeof val === 'bigint' ? val : BigInt(Math.trunc(val ?? 0));
}

function resolveStatPredicate(raw, key, fmtMatch) {
  if (typeof raw[key] === 'function') return raw[key]();
  return raw[key] !== undefined ? Boolean(raw[key]) : fmtMatch;
}

function hasModeType(mode, typeMask) {
  return (Number(mode) & 0o170000) === typeMask;
}

function toStatNs(nsVal, msVal) {
  if (typeof nsVal === 'bigint') return nsVal;
  const ms = Number(msVal ?? 0);
  const whole = Math.trunc(ms);
  return BigInt(whole) * 1_000_000n + BigInt(Math.round((ms - whole) * 1e6));
}

const kPacked = Symbol('uringStatsPacked');

/**
 * Node.js fs.Stats-compatible wrapper around io_uring statx results.
 */
class UringStats {
  #atime = undefined;
  #mtime = undefined;
  #ctime = undefined;
  #birthtime = undefined;
  #isFile = false;
  #isDirectory = false;
  #isSymbolicLink = false;

  constructor(raw, bigint = false, packedF64 = null, packedBase = 0) {
    const useBigInt = Boolean(bigint);
    let dev;
    let rdev;
    let size;
    let mode;
    let uid;
    let gid;
    let ino;
    let nlink;
    let blksize;
    let blocks;
    let atimeMs;
    let mtimeMs;
    let ctimeMs;
    let birthtimeMs;
    let isPacked = false;

    if (raw === kPacked && packedF64 !== null) {
      isPacked = true;
      dev = packedF64[packedBase + 1];
      rdev = packedF64[packedBase + 2];
      size = packedF64[packedBase + 3];
      mode = packedF64[packedBase + 4];
      uid = packedF64[packedBase + 5];
      gid = packedF64[packedBase + 6];
      ino = packedF64[packedBase + 7];
      nlink = packedF64[packedBase + 8];
      blksize = packedF64[packedBase + 9];
      blocks = packedF64[packedBase + 10];
      atimeMs = packedF64[packedBase + 11];
      mtimeMs = packedF64[packedBase + 12];
      ctimeMs = packedF64[packedBase + 13];
      birthtimeMs = packedF64[packedBase + 14];
    } else {
      dev = raw.dev ?? 0;
      rdev = raw.rdev ?? 0;
      size = raw.size;
      mode = raw.mode;
      uid = raw.uid;
      gid = raw.gid;
      ino = raw.ino;
      nlink = raw.nlink;
      blksize = raw.blksize;
      blocks = raw.blocks;
      atimeMs = raw.atimeMs ?? 0;
      mtimeMs = raw.mtimeMs ?? 0;
      ctimeMs = raw.ctimeMs ?? 0;
      birthtimeMs = raw.birthtimeMs ?? 0;
    }

    const convert = useBigInt ? toStatBigInt : toStatNum;
    this.dev = convert(dev);
    this.rdev = convert(rdev);
    this.size = convert(size);
    this.mode = convert(mode);
    this.uid = convert(uid);
    this.gid = convert(gid);
    this.ino = convert(ino);
    this.nlink = convert(nlink);
    this.blksize = convert(blksize);
    this.blocks = convert(blocks);
    this.atimeMs = convert(atimeMs);
    this.mtimeMs = convert(mtimeMs);
    this.ctimeMs = convert(ctimeMs);
    this.birthtimeMs = convert(birthtimeMs);
    if (useBigInt) {
      this.atimeNs = toStatNs(isPacked ? undefined : raw.atimeNs, atimeMs);
      this.mtimeNs = toStatNs(isPacked ? undefined : raw.mtimeNs, mtimeMs);
      this.ctimeNs = toStatNs(isPacked ? undefined : raw.ctimeNs, ctimeMs);
      this.birthtimeNs = toStatNs(isPacked ? undefined : raw.birthtimeNs, birthtimeMs);
    }

    const fmt = Number(mode) & 0o170000;
    if (isPacked) {
      this.#isFile = fmt === 0o100000;
      this.#isDirectory = fmt === 0o040000;
      this.#isSymbolicLink = fmt === 0o120000;
    } else {
      this.#isFile = resolveStatPredicate(raw, 'isFile', fmt === 0o100000);
      this.#isDirectory = resolveStatPredicate(raw, 'isDirectory', fmt === 0o040000);
      this.#isSymbolicLink = resolveStatPredicate(raw, 'isSymbolicLink', fmt === 0o120000);
    }
  }

  get atime() {
    if (this.#atime === undefined) this.#atime = new Date(Number(this.atimeMs));
    return this.#atime;
  }

  set atime(v) {
    this.#atime = v;
  }

  get mtime() {
    if (this.#mtime === undefined) this.#mtime = new Date(Number(this.mtimeMs));
    return this.#mtime;
  }

  set mtime(v) {
    this.#mtime = v;
  }

  get ctime() {
    if (this.#ctime === undefined) this.#ctime = new Date(Number(this.ctimeMs));
    return this.#ctime;
  }

  set ctime(v) {
    this.#ctime = v;
  }

  get birthtime() {
    if (this.#birthtime === undefined) this.#birthtime = new Date(Number(this.birthtimeMs));
    return this.#birthtime;
  }

  set birthtime(v) {
    this.#birthtime = v;
  }

  static fromPacked(f64, base, bigint = false) {
    return new UringStats(kPacked, bigint, f64, base);
  }

  isFile() {
    return this.#isFile;
  }

  isDirectory() {
    return this.#isDirectory;
  }

  isSymbolicLink() {
    return this.#isSymbolicLink;
  }

  isBlockDevice() {
    return hasModeType(this.mode, 0o060000);
  }

  isCharacterDevice() {
    return hasModeType(this.mode, 0o020000);
  }

  isFIFO() {
    return hasModeType(this.mode, 0o010000);
  }

  isSocket() {
    return hasModeType(this.mode, 0o140000);
  }
}

module.exports = {
  UringStats,
};
