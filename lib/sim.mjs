// devkit/lib/sim.mjs — Node.js client for kindelia-sim (offline check, eval & stateful NDJSON session)
import fs from 'node:fs/promises';
import path from 'node:path';
import { execFile, spawn } from 'node:child_process';
import { promisify } from 'node:util';
import { fileURLToPath } from 'node:url';

const execFileAsync = promisify(execFile);
const __dirname = path.dirname(fileURLToPath(import.meta.url));
const DEVKIT_ROOT = path.resolve(__dirname, '..');

export const DEFAULT_SIM_BIN =
  process.env.KINDELIA_SIM_BIN || path.join(DEVKIT_ROOT, 'build', 'kindelia-sim');

export const DEFAULT_DEVNODE_BIN =
  process.env.KINDELIA_DEVNODE_BIN || path.join(DEVKIT_ROOT, 'build', 'kindelia-devnode');

export async function simCheckFiles(files, { binPath = DEFAULT_SIM_BIN } = {}) {
  try {
    const { stdout } = await execFileAsync(binPath, ['check', ...files], {
      maxBuffer: 10 * 1024 * 1024,
    });
    return JSON.parse(stdout);
  } catch (err) {
    if (err.stdout) {
      try { return JSON.parse(err.stdout); } catch {}
    }
    throw new Error(`kindelia-sim check failed: ${err.stderr || err.message}`);
  }
}

export async function simEval(files, opts = {}, { binPath = DEFAULT_SIM_BIN } = {}) {
  const args = ['eval', ...files];
  if (opts.u64 !== undefined) args.push('--u64', String(opts.u64));
  else if (opts.data !== undefined) args.push('--data', String(opts.data));
  else if (opts.body !== undefined) args.push('--body', String(opts.body));
  else throw new Error('simEval requires one of { u64, data, body }');
  if (opts.work !== undefined) args.push('--work', String(opts.work));

  try {
    const { stdout } = await execFileAsync(binPath, args, {
      maxBuffer: 10 * 1024 * 1024,
    });
    return JSON.parse(stdout);
  } catch (err) {
    if (err.stdout) {
      try { return JSON.parse(err.stdout); } catch {}
    }
    throw new Error(`kindelia-sim eval failed: ${err.stderr || err.message}`);
  }
}

export class KindeliaSim {
  constructor(proc) {
    this.proc = proc;
    this._buf = '';
    this._pending = [];
    this._closed = false;
    this._stderr = '';

    proc.stdout.setEncoding('utf8');
    proc.stdout.on('data', (chunk) => {
      this._buf += chunk;
      let nl;
      while ((nl = this._buf.indexOf('\n')) >= 0) {
        const line = this._buf.slice(0, nl).trim();
        this._buf = this._buf.slice(nl + 1);
        if (!line) continue;
        const item = this._pending.shift();
        if (!item) continue;
        try {
          item.resolve(JSON.parse(line));
        } catch (err) {
          item.reject(new Error(`Malformed JSON from kindelia-sim: ${line} (${err.message})`));
        }
      }
    });

    proc.stderr.setEncoding('utf8');
    proc.stderr.on('data', (d) => { this._stderr += d; });

    proc.on('exit', (code, sig) => {
      this._closed = true;
      const msg = `kindelia-sim exited (code=${code}, sig=${sig})${this._stderr ? `: ${this._stderr}` : ''}`;
      while (this._pending.length) {
        this._pending.shift().reject(new Error(msg));
      }
    });
  }

  static async open({ binPath = DEFAULT_SIM_BIN } = {}) {
    const proc = spawn(binPath, ['session'], { stdio: ['pipe', 'pipe', 'pipe'] });
    await new Promise((resolve, reject) => {
      proc.once('spawn', resolve);
      proc.once('error', reject);
    });
    return new KindeliaSim(proc);
  }

  _send(obj) {
    if (this._closed) {
      return Promise.reject(new Error('KindeliaSim session is already closed'));
    }
    return new Promise((resolve, reject) => {
      this._pending.push({ resolve, reject });
      this.proc.stdin.write(`${JSON.stringify(obj)}\n`);
    });
  }

  async fund(addr, coinUnits) {
    const r = await this._send({ cmd: 'fund', addr, coin: String(coinUnits) });
    if (!r.ok) throw new Error(`sim.fund failed: ${r.why}`);
    return r;
  }

  async deploy(text, { assertOk = true } = {}) {
    const r = await this._send({ cmd: 'deploy', text });
    if (assertOk && !r.ok) throw new Error(`sim.deploy failed: ${r.why}`);
    const entries = {};
    if (Array.isArray(r.names)) {
      for (let i = 0; i < r.names.length; i++) {
        entries[r.names[i]] = r.from + i;
      }
    }
    return { ...r, entries };
  }

  async deployFile(filePath, opts) {
    const text = await fs.readFile(filePath, 'utf8');
    return this.deploy(text, opts);
  }

  async inst(from, main, init, salt, args = [], { work = 33554432, size = 0, commit = true, assertOk = true } = {}) {
    const r = await this._send({
      cmd: 'inst',
      from,
      main: Number(main),
      init: Number(init),
      salt: String(salt),
      args: args.map(String),
      work: String(work),
      size: String(size),
      commit,
    });
    if (assertOk && !r.ok) throw new Error(`sim.inst failed: ${r.why}`);
    return r;
  }

  async call(from, addr, coinUnits = 0, args = [], { work = 33554432, size = 0, commit = true, assertOk = true } = {}) {
    const r = await this._send({
      cmd: 'call',
      from,
      addr,
      coin: String(coinUnits),
      args: args.map(String),
      work: String(work),
      size: String(size),
      commit,
    });
    if (assertOk && !r.ok) throw new Error(`sim.call failed: ${r.why}`);
    return r;
  }

  async run(from, body, { work = 33554432, size = 0, commit = true, assertOk = true } = {}) {
    const r = await this._send({
      cmd: 'run',
      from,
      body,
      work: String(work),
      size: String(size),
      commit,
    });
    if (assertOk && !r.ok) throw new Error(`sim.run failed: ${r.why}`);
    return r;
  }

  async entry(addr) {
    const r = await this._send({ cmd: 'entry', addr });
    if (!r.ok) throw new Error(`sim.entry failed: ${r.why}`);
    return r;
  }

  async setHeight(h) {
    return this._send({ cmd: 'height', set: String(h) });
  }

  async addHeight(n = 1) {
    return this._send({ cmd: 'height', add: String(n) });
  }

  async snapshot() {
    const r = await this._send({ cmd: 'snapshot' });
    if (!r.ok) throw new Error(`sim.snapshot failed: ${r.why}`);
    return r.id;
  }

  async revert(id) {
    const r = await this._send({ cmd: 'revert', id });
    if (!r.ok) throw new Error(`sim.revert failed: ${r.why}`);
    return r;
  }

  async close() {
    if (this._closed) return;
    try {
      await this._send({ cmd: 'quit' });
    } catch {}
    if (!this.proc.killed) {
      this.proc.kill('SIGTERM');
    }
  }
}

export async function checkProjectModules({
  modules,
  contractsDir,
  resolveTemplate,
  minifyNanoBend,
  binPath = DEFAULT_SIM_BIN,
}) {
  const t0 = performance.now();
  const sim = await KindeliaSim.open({ binPath });
  const bookMap = {};
  const report = [];
  try {
    for (const mod of modules) {
      const raw = await fs.readFile(path.join(contractsDir, mod.file), 'utf8');
      const resolved = resolveTemplate(raw, bookMap);
      const minified = minifyNanoBend(resolved);
      const res = await sim.deploy(minified, { assertOk: false });
      if (!res.ok) {
        throw new Error(`Pre-flight NanoBend check failed for ${mod.file}: ${res.why}\n--- MINIFIED ---\n${minified}`);
      }
      if (!res.fits) {
        throw new Error(
          `Pre-flight size check failed for ${mod.file}: ${res.total_size} B > 16384 B block cap (headroom ${res.headroom} B)`
        );
      }
      bookMap[mod.ns] = res.entries;
      report.push({
        ns: mod.ns,
        file: mod.file,
        from: res.from,
        count: res.count,
        fileBytes: res.file_bytes,
        cells: res.cells,
        txBytes: res.tx_bytes,
        totalSize: res.total_size,
        headroom: res.headroom,
        entries: res.entries,
        minified,
      });
    }
    return { ok: true, bookMap, report, elapsedMs: performance.now() - t0 };
  } finally {
    await sim.close();
  }
}
