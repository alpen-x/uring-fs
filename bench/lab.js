'use strict';

const fs = require('node:fs');
const fsPromises = require('node:fs/promises');
const path = require('node:path');
const os = require('node:os');
const crypto = require('node:crypto');
const { spawnSync } = require('node:child_process');
const { monitorEventLoopDelay, performance } = require('node:perf_hooks');
const uringFs = require('../index.js');

const ROOT_DIR = path.resolve(__dirname, '..');
const LAB_DIR = path.join(ROOT_DIR, 'bench_tmp', 'lab');
const NATIVE_BIN = path.join(ROOT_DIR, 'build', 'native_lab');
const NATIVE_SRC = path.join(ROOT_DIR, 'bench', 'native_lab.c');

const NUM_SMALL = 1000;
const SMALL_SIZE = 4 * 1024;
const NUM_MED = 100;
const MED_SIZE = 128 * 1024;
const WARM_ROUNDS = 7;
const COLD_ROUNDS = 5;

function readSysCpuList(sysPath) {
  try {
    return fs.readFileSync(sysPath, 'utf8').trim();
  } catch {
    return null;
  }
}

function maybePinToPCores() {
  if (process.platform !== 'linux') return null;
  const pCores = readSysCpuList('/sys/devices/cpu_core/cpus');
  const eCores = readSysCpuList('/sys/devices/cpu_atom/cpus');
  if (pCores && process.env.URING_FS_LAB_PINNED !== '1' && !process.argv.includes('--no-pin')) {
    const hasTaskset = spawnSync('which', ['taskset'], { encoding: 'utf8' });
    if (hasTaskset.status === 0) {
      const res = spawnSync(
        'taskset',
        ['-c', pCores, process.execPath, __filename, ...process.argv.slice(2)],
        {
          stdio: 'inherit',
          env: { ...process.env, URING_FS_LAB_PINNED: '1' },
        }
      );
      process.exit(res.status ?? 0);
    }
  }
  return { pCores, eCores, pinned: process.env.URING_FS_LAB_PINNED === '1' };
}

function summarize(samples) {
  const sorted = [...samples].sort((a, b) => a - b);
  const sum = sorted.reduce((a, b) => a + b, 0);
  const avg = sum / sorted.length;
  const variance = sorted.length > 1
    ? sorted.reduce((acc, v) => acc + (v - avg) ** 2, 0) / (sorted.length - 1)
    : 0;
  const sd = Math.sqrt(variance);
  return {
    minMs: sorted[0],
    p50Ms: sorted[Math.floor(sorted.length / 2)],
    avgMs: avg,
    maxMs: sorted[sorted.length - 1],
    cvPct: avg > 0 ? (sd / avg) * 100 : 0,
  };
}

function compileNativeProbe() {
  fs.mkdirSync(path.dirname(NATIVE_BIN), { recursive: true });
  const res = spawnSync(
    'gcc',
    ['-O3', '-Wall', '-Wextra', '-Werror', NATIVE_SRC, '-lpthread', '-luring', '-lm', '-o', NATIVE_BIN],
    { encoding: 'utf8' }
  );
  if (res.status !== 0) {
    throw new Error(`Failed to compile native_lab.c:\n${res.stderr}`);
  }
}

function setupDataset() {
  fs.rmSync(LAB_DIR, { recursive: true, force: true });
  fs.mkdirSync(LAB_DIR, { recursive: true });
  const smallBuf = Buffer.alloc(SMALL_SIZE, 0x61);
  const medBuf = Buffer.alloc(MED_SIZE, 0x78);

  const smallFiles = [];
  for (let i = 0; i < NUM_SMALL; i++) {
    const p = path.join(LAB_DIR, `f_${i}.dat`);
    const fd = fs.openSync(p, 'w');
    fs.writeSync(fd, smallBuf);
    fs.fsyncSync(fd);
    fs.closeSync(fd);
    smallFiles.push(p);
  }

  const medFiles = [];
  for (let i = 0; i < NUM_MED; i++) {
    const p = path.join(LAB_DIR, `m_${i}.dat`);
    const fd = fs.openSync(p, 'w');
    fs.writeSync(fd, medBuf);
    fs.fsyncSync(fd);
    fs.closeSync(fd);
    medFiles.push(p);
  }

  const writeFiles = [];
  for (let i = 0; i < NUM_SMALL; i++) {
    writeFiles.push(path.join(LAB_DIR, `w_${i}.dat`));
  }

  return { smallFiles, medFiles, writeFiles, smallBuf };
}

function evictDataset(count) {
  const res = spawnSync(NATIVE_BIN, ['--evict', LAB_DIR, String(count)], { encoding: 'utf8' });
  if (res.status !== 0) {
    throw new Error(`Failed to evict page cache: ${res.stderr}`);
  }
  return JSON.parse(res.stdout.trim());
}

async function measureWorkload(rounds, fn, beforeRoundFn = null, warmupRounds = 2) {
  for (let w = 0; w < warmupRounds; w++) {
    if (beforeRoundFn) beforeRoundFn();
    await fn();
  }

  const samples = [];
  const eld = monitorEventLoopDelay({ resolution: 1 });
  eld.enable();
  const eluStart = performance.eventLoopUtilization();
  const cpuStart = process.cpuUsage();

  for (let r = 0; r < rounds; r++) {
    if (beforeRoundFn) beforeRoundFn();
    const t0 = performance.now();
    const customMs = await fn();
    samples.push(typeof customMs === 'number' ? customMs : (performance.now() - t0));
  }

  const cpuDelta = process.cpuUsage(cpuStart);
  const eluDelta = performance.eventLoopUtilization(eluStart);
  eld.disable();

  const stats = summarize(samples);
  return {
    ...stats,
    cpuMs: (cpuDelta.user + cpuDelta.system) / 1000,
    eluPct: eluDelta.utilization * 100,
    eldP99Ms: eld.percentile(99) / 1e6,
  };
}

function fmtRow(label, m) {
  const cpuStr = m.cpuMs !== undefined ? `${m.cpuMs.toFixed(1)} ms` : '-';
  const eluStr = m.eluPct !== undefined ? `${m.eluPct.toFixed(1)}%` : '-';
  const eldStr = m.eldP99Ms !== undefined ? `${m.eldP99Ms.toFixed(2)} ms` : '-';
  return `| ${label.padEnd(36)} | ${m.p50Ms.toFixed(3).padStart(7)} ms | ${m.avgMs.toFixed(3).padStart(7)} ms | ${m.minMs.toFixed(3)}..${m.maxMs.toFixed(3)} | ${m.cvPct.toFixed(1).padStart(5)}% | ${cpuStr.padStart(8)} | ${eluStr.padStart(6)} | ${eldStr.padStart(8)} |`;
}

function printTableHeader(title) {
  console.log(`\n### ${title}`);
  console.log('| Implementation / Layer               |     p50    |     avg    |    min..max    |   CV%  |   CPU    |  ELU%  |  ELD p99 |');
  console.log('| :----------------------------------- | ---------: | ---------: | :------------: | -----: | -------: | -----: | -------: |');
}

function runPbkdf2Background(count = 4) {
  const tasks = [];
  for (let i = 0; i < count; i++) {
    tasks.push(
      new Promise((resolve) => {
        crypto.pbkdf2('lab-secret', 'salt', 120000, 64, 'sha512', () => resolve());
      })
    );
  }
  return Promise.all(tasks);
}

async function main() {
  const topo = maybePinToPCores();
  const cpus = os.cpus();
  console.log(`=== uring-fs Performance & Architecture Decomposition Lab ===`);
  console.log(`Node: ${process.version} | Kernel: ${os.release()} | Arch: ${os.arch()} | Host CPUs: ${cpus.length} (${cpus[0]?.model || 'unknown'})`);
  if (topo) {
    console.log(`Hybrid Topology: P-cores=${topo.pCores || 'n/a'} | E-cores=${topo.eCores || 'n/a'} | Pinned=${topo.pinned}`);
  }
  console.log(`uring-fs backend: ${uringFs.getActiveBackend()} | queueDepth=${uringFs.getRingStats().queueDepth}`);

  try {
    compileNativeProbe();
    const { smallFiles, medFiles, writeFiles, smallBuf } = setupDataset();

    // Layer 0: Native C Kernel Probe
    const nativeRes = spawnSync(
      NATIVE_BIN,
      ['--bench', LAB_DIR, String(NUM_SMALL), String(WARM_ROUNDS), String(COLD_ROUNDS)],
      { encoding: 'utf8' }
    );
    if (nativeRes.status !== 0) {
      throw new Error(`native_lab failed:\n${nativeRes.stderr}`);
    }
    const layer0 = JSON.parse(nativeRes.stdout);
    printTableHeader(`Layer 0: Pure C Kernel Ceiling (1,000 x 4 KB, mincoreVerified=${layer0.mincoreVerified})`);
    for (const [k, v] of Object.entries(layer0.results)) {
      console.log(fmtRow(k, v));
    }

    // Layer 1: Pure V8 / Promise / Buffer overhead (zero disk I/O)
    const v8PerOp = await measureWorkload(WARM_ROUNDS, () =>
      Promise.all(smallFiles.map(() => new Promise((res) => queueMicrotask(() => res(Buffer.allocUnsafe(SMALL_SIZE))))))
    );
    const v8BatchSlab = await measureWorkload(WARM_ROUNDS, async () => {
      const slab = await new Promise((res) => queueMicrotask(() => res(Buffer.allocUnsafe(NUM_SMALL * SMALL_SIZE))));
      const out = new Array(NUM_SMALL);
      for (let i = 0; i < NUM_SMALL; i++) {
        out[i] = slab.subarray(i * SMALL_SIZE, (i + 1) * SMALL_SIZE);
      }
      return out;
    });
    printTableHeader('Layer 1: Pure V8/JS Boundary Cost (Zero Disk I/O, 1,000 x 4 KB)');
    console.log(fmtRow('1000 Promises + 1000 Buffer(4KB)', v8PerOp));
    console.log(fmtRow('1 Promise + 1 Slab(4MB) + subarray', v8BatchSlab));

    // Layer 2A: Warm Cache 1000 x 4 KB Reads
    const wFs = await measureWorkload(WARM_ROUNDS, () => Promise.all(smallFiles.map((f) => fsPromises.readFile(f))));
    const wUring = await measureWorkload(WARM_ROUNDS, () => Promise.all(smallFiles.map((f) => uringFs.readFile(f))));
    const wBatch = await measureWorkload(WARM_ROUNDS, () => uringFs.readFiles(smallFiles));
    printTableHeader('Layer 2A: Warm Cache Reads (1,000 x 4 KB)');
    console.log(fmtRow('node:fs/promises (warm)', wFs));
    console.log(fmtRow('uring-fs readFile (auto-batch)', wUring));
    console.log(fmtRow('uring-fs readFiles (Batch Slab)', wBatch));

    // Layer 2B: Cold NVMe Cache 1000 x 4 KB Reads (evict before EVERY round)
    let evictVerified = true;
    const evictBefore = () => {
      const ev = evictDataset(NUM_SMALL);
      if (!ev.evicted) evictVerified = false;
    };
    const cFs = await measureWorkload(COLD_ROUNDS, () => Promise.all(smallFiles.map((f) => fsPromises.readFile(f))), evictBefore, 1);
    const cUring = await measureWorkload(COLD_ROUNDS, () => Promise.all(smallFiles.map((f) => uringFs.readFile(f))), evictBefore, 1);
    const cBatch = await measureWorkload(COLD_ROUNDS, () => uringFs.readFiles(smallFiles), evictBefore, 1);
    printTableHeader(`Layer 2B: Cold NVMe Cache Reads (1,000 x 4 KB, mincoreVerified=${evictVerified})`);
    console.log(fmtRow('node:fs/promises (cold NVMe)', cFs));
    console.log(fmtRow('uring-fs readFile (cold NVMe)', cUring));
    console.log(fmtRow('uring-fs readFiles (cold NVMe)', cBatch));

    // Layer 2C: Warm Cache 100 x 128 KB Reads
    const mFs = await measureWorkload(WARM_ROUNDS, () => Promise.all(medFiles.map((f) => fsPromises.readFile(f))));
    uringFs.setOptimisticReadSize(262144);
    const mUring = await measureWorkload(WARM_ROUNDS, () => Promise.all(medFiles.map((f) => uringFs.readFile(f))));
    const mBatch = await measureWorkload(WARM_ROUNDS, () => uringFs.readFiles(medFiles));
    uringFs.setOptimisticReadSize(65536);
    printTableHeader('Layer 2C: Warm Cache Medium Reads (100 x 128 KB)');
    console.log(fmtRow('node:fs/promises (100x128KB)', mFs));
    console.log(fmtRow('uring-fs readFile (100x128KB)', mUring));
    console.log(fmtRow('uring-fs readFiles (100x128KB)', mBatch));

    // Layer 2D: Concurrent Writes 1000 x 4 KB
    const writeEntries = writeFiles.map((f) => [f, smallBuf]);
    const wrFs = await measureWorkload(COLD_ROUNDS, () => Promise.all(writeFiles.map((f) => fsPromises.writeFile(f, smallBuf))));
    const wrUring = await measureWorkload(COLD_ROUNDS, () => Promise.all(writeFiles.map((f) => uringFs.writeFile(f, smallBuf))));
    const wrBatch = await measureWorkload(COLD_ROUNDS, () => uringFs.writeFiles(writeEntries));
    printTableHeader('Layer 2D: Concurrent Writes (1,000 x 4 KB)');
    console.log(fmtRow('node:fs/promises (1000x4KB write)', wrFs));
    console.log(fmtRow('uring-fs writeFile (auto-batch)', wrUring));
    console.log(fmtRow('uring-fs writeFiles (Batch)', wrBatch));

    // Layer 2E: Contended Thread Pool (4x pbkdf2 + 100x 4 KB Reads)
    const slice100 = smallFiles.slice(0, 100);
    const ctFs = await measureWorkload(COLD_ROUNDS, async () => {
      const bg = runPbkdf2Background(4);
      const t0 = performance.now();
      await Promise.all(slice100.map((f) => fsPromises.readFile(f)));
      const ioMs = performance.now() - t0;
      await bg;
      return ioMs;
    }, null, 1);
    const ctUring = await measureWorkload(COLD_ROUNDS, async () => {
      const bg = runPbkdf2Background(4);
      const t0 = performance.now();
      await Promise.all(slice100.map((f) => uringFs.readFile(f)));
      const ioMs = performance.now() - t0;
      await bg;
      return ioMs;
    }, null, 1);
    printTableHeader('Layer 2E: Starvation Resistance (4x pbkdf2 + 100 x 4 KB Reads, pure I/O ms)');
    console.log(fmtRow('node:fs/promises (contended)', ctFs));
    console.log(fmtRow('uring-fs io_uring (contended)', ctUring));
  } finally {
    fs.rmSync(LAB_DIR, { recursive: true, force: true });
  }
}

main().catch((err) => {
  console.error(err);
  process.exit(1);
});
