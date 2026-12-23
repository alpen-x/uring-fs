'use strict';

const fsConstants = require('node:fs').constants;
const fsPromises = require('node:fs/promises');
const pathModule = require('node:path');
const {
  RESOLVE_NO_XDEV,
  RESOLVE_NO_SYMLINKS,
  RESOLVE_BENEATH,
  RESOLVE_IN_ROOT,
} = require('./constants');
const { createErrnoError } = require('./errors');
const { invokeProviderMethod } = require('./backend');
const { UringFileHandle } = require('./file_handle');
const { open } = require('./ops_read');

const MAX_SYMLINK_HOPS = 40;
const SPLIT_RE = process.platform === 'win32' ? /[/\\]+/ : /\/+/;

function isWithinRoot(candidate, root) {
  if (candidate === root) return true;
  const prefix = root.endsWith(pathModule.sep) ? root : root + pathModule.sep;
  return candidate.startsWith(prefix);
}

function hasTrailingDirSegment(p) {
  return (
    p.endsWith('/') ||
    p.endsWith('/.') ||
    (process.platform === 'win32' && (p.endsWith('\\') || p.endsWith('\\.')))
  );
}

function stepParentDir(state, canonicalRoot, isBeneath, rawRelPath) {
  if (state.current === canonicalRoot) {
    if (isBeneath) {
      throw createErrnoError('EXDEV', 'openat2', rawRelPath);
    }
    return;
  }
  const parent = pathModule.dirname(state.current);
  if (isBeneath && !isWithinRoot(parent, canonicalRoot)) {
    throw createErrnoError('EXDEV', 'openat2', rawRelPath);
  }
  state.current = isWithinRoot(parent, canonicalRoot) ? parent : canonicalRoot;
}

async function resolveSymlinkStep(provider, state, next, isLast, rawRelPath, opts) {
  const { followFinalSymlink, isOPath, noSymlinks, isBeneath, canonicalRoot } = opts;
  if (isLast && !state.hasTrailingSlash && !followFinalSymlink && isOPath) {
    return { done: true, resolved: next };
  }
  if (noSymlinks || (isLast && !state.hasTrailingSlash && !followFinalSymlink)) {
    throw createErrnoError('ELOOP', 'openat2', rawRelPath);
  }
  if (++state.hops > MAX_SYMLINK_HOPS || typeof provider.readlink !== 'function') {
    throw createErrnoError('ELOOP', 'openat2', rawRelPath);
  }
  const target = await provider.readlink(next);
  if (isLast && hasTrailingDirSegment(target)) {
    state.hasTrailingSlash = true;
  }
  if (pathModule.isAbsolute(target)) {
    if (isBeneath) {
      throw createErrnoError('EXDEV', 'openat2', rawRelPath);
    }
    state.current = canonicalRoot;
  }
  const targetParts = target.split(SPLIT_RE).filter((s) => s.length > 0 && s !== '.');
  state.queue = [...targetParts, ...state.queue.slice(state.index + 1)];
  state.index = -1;
  return { done: false };
}

async function resolveFallbackBeneathPath(provider, rawRoot, rawRelPath, resolveFlags, {
  followFinalSymlink = true,
  isOPath = false,
} = {}) {
  if (rawRelPath === '') {
    throw createErrnoError('ENOENT', 'openat2', rawRelPath);
  }
  const rootAbs = pathModule.resolve(rawRoot);
  const rootSt = await invokeProviderMethod(provider, 'stat', fsPromises.stat, rootAbs);
  if (!rootSt.isDirectory()) {
    throw createErrnoError('ENOTDIR', 'openat2', rootAbs);
  }
  const canonicalRoot = typeof provider.realpath === 'function'
    ? await provider.realpath(rootAbs)
    : rootAbs;

  const isInRoot = (resolveFlags & RESOLVE_IN_ROOT) !== 0;
  const isBeneath = (resolveFlags & RESOLVE_BENEATH) !== 0;
  const noSymlinks = (resolveFlags & RESOLVE_NO_SYMLINKS) !== 0;
  const noXdev = (resolveFlags & RESOLVE_NO_XDEV) !== 0;

  if (isBeneath && pathModule.isAbsolute(rawRelPath)) {
    throw createErrnoError('EXDEV', 'openat2', rawRelPath);
  }

  const state = {
    hasTrailingSlash: rawRelPath !== '.' && hasTrailingDirSegment(rawRelPath),
    current: canonicalRoot,
    queue: rawRelPath.split(SPLIT_RE).filter((s) => s.length > 0 && s !== '.'),
    index: 0,
    hops: 0,
  };
  const stepOpts = { followFinalSymlink, isOPath, noSymlinks, isBeneath, canonicalRoot };

  for (state.index = 0; state.index < state.queue.length; state.index++) {
    const seg = state.queue[state.index];
    const isLast = state.index === state.queue.length - 1;
    if (seg === '..') {
      stepParentDir(state, canonicalRoot, isBeneath, rawRelPath);
      continue;
    }

    const next = pathModule.join(state.current, seg);
    if ((isBeneath || isInRoot) && !isWithinRoot(next, canonicalRoot)) {
      throw createErrnoError('EXDEV', 'openat2', rawRelPath);
    }

    let lst;
    try {
      lst = await invokeProviderMethod(provider, 'lstat', fsPromises.lstat, next);
    } catch (err) {
      if (err && err.code === 'ENOENT' && isLast && !state.hasTrailingSlash) {
        return next;
      }
      throw err;
    }

    if (noXdev && lst.dev !== rootSt.dev) {
      throw createErrnoError('EXDEV', 'openat2', rawRelPath);
    }

    if (lst.isSymbolicLink()) {
      const symRes = await resolveSymlinkStep(provider, state, next, isLast, rawRelPath, stepOpts);
      if (symRes.done) {
        return symRes.resolved;
      }
      continue;
    }

    if ((!isLast || state.hasTrailingSlash) && !lst.isDirectory()) {
      throw createErrnoError('ENOTDIR', 'openat2', rawRelPath);
    }

    state.current = next;
  }

  return state.current;
}

async function withBeneathDirFd(beneathRoot, fn) {
  if (beneathRoot instanceof UringFileHandle) {
    return await beneathRoot._withBorrowedDescriptor(undefined, (dirFd) => {
      if (typeof dirFd !== 'number' || !Number.isInteger(dirFd) || dirFd < 0) {
        throw createErrnoError('EBADF', 'openat2');
      }
      return fn(dirFd);
    });
  }
  const dirFh = await open(beneathRoot, fsConstants.O_RDONLY | fsConstants.O_DIRECTORY);
  try {
    return await dirFh._withBorrowedDescriptor(undefined, (dirFd) => fn(dirFd));
  } finally {
    await dirFh.close();
  }
}

function computeClampedBeneathDisplayPath(rootPath, normalizedRel) {
  const parts = [];
  for (const seg of normalizedRel.split(/[/\\]+/)) {
    if (!seg || seg === '.') continue;
    if (seg === '..') {
      if (parts.length > 0) parts.pop();
    } else {
      parts.push(seg);
    }
  }
  return pathModule.resolve(rootPath, ...parts);
}

module.exports = {
  isWithinRoot,
  computeClampedBeneathDisplayPath,
  resolveSymlinkStep,
  resolveFallbackBeneathPath,
  withBeneathDirFd,
};
