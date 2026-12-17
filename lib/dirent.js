'use strict';

const DT_UNKNOWN = 0;
const DT_FIFO = 1;
const DT_CHR = 2;
const DT_DIR = 4;
const DT_BLK = 6;
const DT_REG = 8;
const DT_LNK = 10;
const DT_SOCK = 12;

/**
 * Node.js fs.Dirent-compatible directory entry, optionally carrying `stats` when
 * `readdir(dir, { stat: true })` is used.
 */
class UringDirent {
  #dType;

  constructor(name, parentPath, dType = DT_UNKNOWN, stats = undefined) {
    this.name = name;
    this.parentPath = parentPath;
    this.path = parentPath;
    this.#dType = dType;
    if (stats !== undefined) {
      this.stats = stats;
    }
  }

  isFile() {
    if (this.#dType === DT_UNKNOWN && this.stats) {
      return this.stats.isFile();
    }
    return this.#dType === DT_REG;
  }

  isDirectory() {
    if (this.#dType === DT_UNKNOWN && this.stats) {
      return this.stats.isDirectory();
    }
    return this.#dType === DT_DIR;
  }

  isSymbolicLink() {
    if (this.#dType === DT_UNKNOWN && this.stats) {
      return this.stats.isSymbolicLink();
    }
    return this.#dType === DT_LNK;
  }

  isBlockDevice() {
    if (this.#dType === DT_UNKNOWN && this.stats) {
      return this.stats.isBlockDevice();
    }
    return this.#dType === DT_BLK;
  }

  isCharacterDevice() {
    if (this.#dType === DT_UNKNOWN && this.stats) {
      return this.stats.isCharacterDevice();
    }
    return this.#dType === DT_CHR;
  }

  isFIFO() {
    if (this.#dType === DT_UNKNOWN && this.stats) {
      return this.stats.isFIFO();
    }
    return this.#dType === DT_FIFO;
  }

  isSocket() {
    if (this.#dType === DT_UNKNOWN && this.stats) {
      return this.stats.isSocket();
    }
    return this.#dType === DT_SOCK;
  }

  static fromNativeDirent(dirent, parentPath, stats = undefined) {
    let dType = DT_UNKNOWN;
    if (dirent.isFile()) dType = DT_REG;
    else if (dirent.isDirectory()) dType = DT_DIR;
    else if (dirent.isSymbolicLink()) dType = DT_LNK;
    else if (dirent.isFIFO()) dType = DT_FIFO;
    else if (dirent.isCharacterDevice()) dType = DT_CHR;
    else if (dirent.isBlockDevice()) dType = DT_BLK;
    else if (dirent.isSocket()) dType = DT_SOCK;
    return new UringDirent(dirent.name, parentPath, dType, stats);
  }
}

module.exports = {
  UringDirent,
  DT_UNKNOWN,
  DT_FIFO,
  DT_CHR,
  DT_DIR,
  DT_BLK,
  DT_REG,
  DT_LNK,
  DT_SOCK,
};
