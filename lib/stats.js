'use strict';

function toStatNumOrBigInt(val, bigint) {
  if (!bigint) {
    return typeof val === 'bigint' ? Number(val) : val;
  }
  return typeof val === 'bigint' ? val : BigInt(Math.trunc(val ?? 0));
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

    if (useBigInt) {
      this.dev = toStatNumOrBigInt(dev, true);
      this.rdev = toStatNumOrBigInt(rdev, true);
      this.size = toStatNumOrBigInt(size, true);
      this.mode = toStatNumOrBigInt(mode, true);
      this.uid = toStatNumOrBigInt(uid, true);
      this.gid = toStatNumOrBigInt(gid, true);
      this.ino = toStatNumOrBigInt(ino, true);
      this.nlink = toStatNumOrBigInt(nlink, true);
      this.blksize = toStatNumOrBigInt(blksize, true);
      this.blocks = toStatNumOrBigInt(blocks, true);
      this.atimeMs = toStatNumOrBigInt(atimeMs, true);
      this.mtimeMs = toStatNumOrBigInt(mtimeMs, true);
      this.ctimeMs = toStatNumOrBigInt(ctimeMs, true);
      this.birthtimeMs = toStatNumOrBigInt(birthtimeMs, true);
      this.atimeNs = toStatNs(isPacked ? undefined : raw.atimeNs, atimeMs);
      this.mtimeNs = toStatNs(isPacked ? undefined : raw.mtimeNs, mtimeMs);
      this.ctimeNs = toStatNs(isPacked ? undefined : raw.ctimeNs, ctimeMs);
      this.birthtimeNs = toStatNs(isPacked ? undefined : raw.birthtimeNs, birthtimeMs);
    } else {
      this.dev = typeof dev === 'bigint' ? Number(dev) : dev;
      this.rdev = typeof rdev === 'bigint' ? Number(rdev) : rdev;
      this.size = typeof size === 'bigint' ? Number(size) : size;
      this.mode = typeof mode === 'bigint' ? Number(mode) : mode;
      this.uid = typeof uid === 'bigint' ? Number(uid) : uid;
      this.gid = typeof gid === 'bigint' ? Number(gid) : gid;
      this.ino = typeof ino === 'bigint' ? Number(ino) : ino;
      this.nlink = typeof nlink === 'bigint' ? Number(nlink) : nlink;
      this.blksize = typeof blksize === 'bigint' ? Number(blksize) : blksize;
      this.blocks = typeof blocks === 'bigint' ? Number(blocks) : blocks;
      this.atimeMs = typeof atimeMs === 'bigint' ? Number(atimeMs) : atimeMs;
      this.mtimeMs = typeof mtimeMs === 'bigint' ? Number(mtimeMs) : mtimeMs;
      this.ctimeMs = typeof ctimeMs === 'bigint' ? Number(ctimeMs) : ctimeMs;
      this.birthtimeMs = typeof birthtimeMs === 'bigint' ? Number(birthtimeMs) : birthtimeMs;
    }

    const numMode = Number(mode);
    const fmt = numMode & 0o170000;
    if (isPacked) {
      this._isFile = fmt === 0o100000;
      this._isDirectory = fmt === 0o040000;
      this._isSymbolicLink = fmt === 0o120000;
    } else {
      this._isFile = typeof raw.isFile === 'function' ? raw.isFile() : (raw.isFile !== undefined ? Boolean(raw.isFile) : fmt === 0o100000);
      this._isDirectory = typeof raw.isDirectory === 'function' ? raw.isDirectory() : (raw.isDirectory !== undefined ? Boolean(raw.isDirectory) : fmt === 0o040000);
      this._isSymbolicLink = typeof raw.isSymbolicLink === 'function' ? raw.isSymbolicLink() : (raw.isSymbolicLink !== undefined ? Boolean(raw.isSymbolicLink) : fmt === 0o120000);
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
    return this._isFile;
  }

  isDirectory() {
    return this._isDirectory;
  }

  isSymbolicLink() {
    return this._isSymbolicLink;
  }

  isBlockDevice() {
    return (Number(this.mode) & 0o170000) === 0o060000;
  }

  isCharacterDevice() {
    return (Number(this.mode) & 0o170000) === 0o020000;
  }

  isFIFO() {
    return (Number(this.mode) & 0o170000) === 0o010000;
  }

  isSocket() {
    return (Number(this.mode) & 0o170000) === 0o140000;
  }
}

module.exports = {
  UringStats,
};
