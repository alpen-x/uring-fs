'use strict';

const { parentPort } = require('node:worker_threads');
const fs = require('node:fs');
const { toByteView, createErrnoError } = require('./validators');

function serializeStats(st) {
  return {
    dev: st.dev,
    rdev: st.rdev,
    size: st.size,
    mode: st.mode,
    uid: st.uid,
    gid: st.gid,
    ino: st.ino,
    nlink: st.nlink,
    blksize: st.blksize,
    blocks: st.blocks,
    atimeMs: st.atimeMs,
    mtimeMs: st.mtimeMs,
    ctimeMs: st.ctimeMs,
    birthtimeMs: st.birthtimeMs,
    atimeNs: st.atimeNs,
    mtimeNs: st.mtimeNs,
    ctimeNs: st.ctimeNs,
    birthtimeNs: st.birthtimeNs,
    isFile: st.isFile(),
    isDirectory: st.isDirectory(),
    isSymbolicLink: st.isSymbolicLink(),
  };
}

function withReadFd(filePath, fn) {
  const fd = fs.openSync(filePath, 'r');
  try {
    const st = fs.fstatSync(fd);
    if (st.isDirectory()) {
      throw createErrnoError('EISDIR', 'read', filePath);
    }
    return fn(fd);
  } finally {
    fs.closeSync(fd);
  }
}

function copyToExactSlowBuffer(src, len) {
  const out = Buffer.allocUnsafeSlow(len);
  src.copy(out, 0, 0, len);
  return out;
}

function readRangeSync(fd, offset, length) {
  if (length === 0) return Buffer.alloc(0);
  const buf = Buffer.allocUnsafeSlow(length);
  const bytesRead = fs.readSync(fd, buf, 0, length, offset);
  return bytesRead < length ? copyToExactSlowBuffer(buf, bytesRead) : buf;
}

const OP_HANDLERS = {
  readFile(filePath, encoding) {
    return fs.readFileSync(filePath, encoding ? { encoding } : undefined);
  },

  readAt(filePath, offset, length) {
    return withReadFd(filePath, (fd) => readRangeSync(fd, offset, length));
  },

  writeFile(filePath, data, options) {
    if (options && options.flush) {
      const flag = options.flag ?? 'w';
      const mode = options.mode !== undefined ? options.mode : 0o666;
      const fd = fs.openSync(filePath, flag, mode);
      try {
        const writeOpts = options.encoding ? { encoding: options.encoding } : undefined;
        fs.writeFileSync(fd, data, writeOpts);
        fs.fsyncSync(fd);
      } finally {
        fs.closeSync(fd);
      }
      return;
    }
    fs.writeFileSync(filePath, data, options);
  },

  appendFile(filePath, data, options) {
    fs.appendFileSync(filePath, data, options);
  },

  stat(filePath, opts) {
    const useBigInt = Boolean(opts && opts.bigint);
    return serializeStats(fs.statSync(filePath, useBigInt ? { bigint: true } : undefined));
  },

  lstat(filePath, opts) {
    const useBigInt = Boolean(opts && opts.bigint);
    return serializeStats(fs.lstatSync(filePath, useBigInt ? { bigint: true } : undefined));
  },

  access(filePath, mode) {
    fs.accessSync(filePath, mode);
  },

  unlink(filePath) {
    fs.unlinkSync(filePath);
  },

  rmdir(dirPath, options) {
    fs.rmdirSync(dirPath, options);
  },

  mkdir(dirPath, options) {
    return fs.mkdirSync(dirPath, options);
  },

  copyFile(src, dest, mode) {
    fs.copyFileSync(src, dest, mode);
  },

  rename(oldPath, newPath) {
    fs.renameSync(oldPath, newPath);
  },

  symlink(target, linkPath, type) {
    fs.symlinkSync(target, linkPath, type);
  },

  link(existingPath, newPath) {
    fs.linkSync(existingPath, newPath);
  },

  fsync(filePath, datasyncOnly) {
    const fd = fs.openSync(filePath, 'r');
    try {
      if (datasyncOnly) {
        fs.fdatasyncSync(fd);
      } else {
        fs.fsyncSync(fd);
      }
    } finally {
      fs.closeSync(fd);
    }
  },

  readBatchAt(filePath, ranges) {
    return withReadFd(filePath, (fd) =>
      ranges.map((r) => {
        const offset = Array.isArray(r) ? r[0] : r.offset;
        const length = Array.isArray(r) ? r[1] : r.length;
        return readRangeSync(fd, offset, length);
      })
    );
  },

  readv(filePath, buffersOrLengths, position) {
    return withReadFd(filePath, (fd) => {
      let totalBytes = 0;
      let currentPos = position !== undefined && position !== null && position >= 0 ? position : 0;
      const readBuffers = [];
      for (let i = 0; i < buffersOrLengths.length; i++) {
        const item = buffersOrLengths[i];
        const view = typeof item === 'number' ? Buffer.allocUnsafeSlow(item) : toByteView(item);
        const n = fs.readSync(fd, view, 0, view.byteLength, currentPos);
        totalBytes += n;
        currentPos += n;
        const slice = typeof item === 'number' && n < view.byteLength
          ? copyToExactSlowBuffer(view, n)
          : (n < view.byteLength ? view.subarray(0, n) : view);
        readBuffers.push(slice);
        if (n < view.byteLength) break;
      }
      return { bytesRead: totalBytes, buffers: readBuffers };
    });
  },

  writev(filePath, buffers, position, openFlags, mode, flush) {
    const flags = openFlags !== undefined && openFlags !== null ? openFlags : 'w';
    const fileMode = mode !== undefined && mode !== null ? mode : 0o666;
    const fd = fs.openSync(filePath, flags, fileMode);
    try {
      let totalBytes = 0;
      let currentPos = position !== undefined && position !== null && position >= 0 ? position : null;
      for (let i = 0; i < buffers.length; i++) {
        const view = toByteView(buffers[i]);
        const n = fs.writeSync(fd, view, 0, view.byteLength, currentPos);
        totalBytes += n;
        if (currentPos !== null) {
          currentPos += n;
        }
      }
      if (flush) {
        fs.fsyncSync(fd);
      }
      return totalBytes;
    } finally {
      fs.closeSync(fd);
    }
  },

  fallocate(filePath, offset, length, mode) {
    const fd = fs.openSync(filePath, fs.constants.O_RDWR | fs.constants.O_CREAT, 0o666);
    try {
      const st = fs.fstatSync(fd);
      const targetSize = offset + length;
      if ((mode & 0x01) === 0 && targetSize > st.size) {
        fs.ftruncateSync(fd, targetSize);
      }
    } finally {
      fs.closeSync(fd);
    }
  },

  fadvise(filePath) {
    const fd = fs.openSync(filePath, fs.constants.O_RDONLY);
    fs.closeSync(fd);
  },

  readdir(dirPath) {
    const dirents = fs.readdirSync(dirPath, { withFileTypes: true });
    return dirents.map((d) => {
      let dType = 0;
      if (d.isFile()) dType = 8;
      else if (d.isDirectory()) dType = 4;
      else if (d.isSymbolicLink()) dType = 10;
      else if (d.isFIFO()) dType = 1;
      else if (d.isCharacterDevice()) dType = 2;
      else if (d.isBlockDevice()) dType = 6;
      else if (d.isSocket()) dType = 12;
      return { name: d.name, dType };
    });
  },

  truncate(filePath, len) {
    fs.truncateSync(filePath, len);
  },

  readlink(filePath, encoding) {
    return fs.readlinkSync(filePath, encoding === 'buffer' ? 'buffer' : 'utf8');
  },

  realpath(filePath, encoding) {
    return fs.realpathSync(filePath, encoding === 'buffer' ? 'buffer' : 'utf8');
  },

  chmod(filePath, mode) {
    fs.chmodSync(filePath, mode);
  },

  chown(filePath, uid, gid) {
    fs.chownSync(filePath, uid, gid);
  },

  lchown(filePath, uid, gid) {
    fs.lchownSync(filePath, uid, gid);
  },

  utimes(filePath, atimeSec, mtimeSec) {
    fs.utimesSync(filePath, atimeSec, mtimeSec);
  },

  lutimes(filePath, atimeSec, mtimeSec) {
    fs.lutimesSync(filePath, atimeSec, mtimeSec);
  },

  mkdtemp(prefix, encoding) {
    return fs.mkdtempSync(prefix, encoding === 'buffer' ? 'buffer' : 'utf8');
  },

  rm(targetPath, options) {
    fs.rmSync(targetPath, options);
  },
};

parentPort.on('message', (msg) => {
  const { id, op, args } = msg;
  try {
    if (!Object.hasOwn(OP_HANDLERS, op)) {
      throw new Error('Unknown worker operation: ' + op);
    }
    const normalizedArgs = args.map((arg) =>
      (arg instanceof Uint8Array && !Buffer.isBuffer(arg))
        ? Buffer.from(arg.buffer, arg.byteOffset, arg.byteLength)
        : arg
    );
    const result = OP_HANDLERS[op](...normalizedArgs);
    parentPort.postMessage({ id, ok: true, result });
  } catch (err) {
    parentPort.postMessage({
      id,
      ok: false,
      error: {
        name: err.name,
        message: err.message,
        code: err.code,
        errno: err.errno,
        syscall: err.syscall,
        path: err.path,
        dest: err.dest,
      },
    });
  }
});
