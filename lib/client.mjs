// devkit/lib/client.mjs — Serialized Kindelia HTTP, DevNode & CLI Wallet Wrapper
import crypto from 'node:crypto';
import fs from 'node:fs/promises';
import path from 'node:path';
import { execFile } from 'node:child_process';
import { promisify } from 'node:util';
import { fileURLToPath } from 'node:url';
import { ensureWalletOffline } from './wallet_offline.mjs';

const execFileAsync = promisify(execFile);
const __dirname = path.dirname(fileURLToPath(import.meta.url));
const DEVKIT_ROOT = path.resolve(__dirname, '..');

export const DEFAULT_KINDELIA_BIN =
  process.env.KINDELIA_BIN || path.join(DEVKIT_ROOT, 'build', 'kindelia');

export function computeContractAddr(makerHex, saltBigInt) {
  const makerBuf = Buffer.from(makerHex, 'hex');
  if (makerBuf.length !== 32) throw new Error(`Bad maker hex: ${makerHex}`);
  const saltBuf = Buffer.alloc(8);
  saltBuf.writeBigUInt64LE(BigInt(saltBigInt), 0);
  return crypto.createHash('sha3-256').update(Buffer.concat([makerBuf, saltBuf])).digest('hex');
}

export class KindeliaClient {
  constructor({ nodeUrl = 'http://127.0.0.1:8420', binPath = DEFAULT_KINDELIA_BIN } = {}) {
    this.nodeUrl = nodeUrl.replace(/\/$/, '');
    this.nodeHostPort = this.nodeUrl.replace(/^https?:\/\//, '');
    this.binPath = binPath;
    this._queues = new Map();
  }

  async getJson(urlPath) {
    const res = await fetch(`${this.nodeUrl}${urlPath}`);
    const text = await res.text();
    let json;
    try {
      json = JSON.parse(text);
    } catch {
      throw new Error(`Non-JSON response from ${urlPath}: ${text.slice(0, 200)}`);
    }
    if (!res.ok) {
      throw new Error(`HTTP ${res.status} on ${urlPath}: ${json.why || text}`);
    }
    return json;
  }

  async postText(urlPath, body) {
    const res = await fetch(`${this.nodeUrl}${urlPath}`, {
      method: 'POST',
      headers: { 'Content-Type': 'text/plain; charset=utf-8' },
      body,
    });
    const text = await res.text();
    let json;
    try {
      json = JSON.parse(text);
    } catch {
      throw new Error(`Non-JSON response from POST ${urlPath}: ${text.slice(0, 200)}`);
    }
    return json;
  }

  async info() { return this.getJson('/info'); }
  async entry(addr) { return this.getJson(`/entry/${addr}`); }
  async tx(hash) {
    const res = await fetch(`${this.nodeUrl}/tx/${hash}`);
    if (res.status === 404) return null;
    return res.json();
  }
  async blocks(from) {
    return this.getJson(from !== undefined ? `/blocks?from=${from}` : '/blocks');
  }
  async block(id) { return this.getJson(`/block/${id}`); }
  async book(from = 0) { return this.getJson(`/book?from=${from}`); }
  async pool() { return this.getJson('/pool'); }
  async check(codeText) { return this.postText('/check', codeText); }

  async simulate(bodyText, { from, work = 33554432, size = 0 } = {}) {
    const qs = new URLSearchParams();
    if (from) qs.set('from', from);
    if (work !== undefined) qs.set('work', String(work));
    if (size > 0) qs.set('size', String(size));
    const q = qs.toString();
    return this.postText(q ? `/simulate?${q}` : '/simulate', bodyText);
  }

  async devMine({ n = 1, to } = {}) {
    const qs = new URLSearchParams();
    qs.set('n', String(n));
    if (to) qs.set('to', to);
    return this.postText(`/dev/mine?${qs.toString()}`, '');
  }

  _enqueue(walletPath, fn) {
    const key = path.resolve(walletPath);
    const prev = this._queues.get(key) || Promise.resolve();
    const next = prev.catch(() => {}).then(fn);
    this._queues.set(key, next);
    return next;
  }

  async _runCli(args) {
    try {
      const { stdout, stderr } = await execFileAsync(this.binPath, args, {
        maxBuffer: 1024 * 1024,
      });
      return { stdout: stdout.trim(), stderr: stderr.trim() };
    } catch (err) {
      const msg = (err.stderr || err.stdout || err.message || '').trim();
      throw new Error(`kindelia ${args[0]} failed: ${msg}`);
    }
  }

  async ensureWallet(walletPath) {
    await fs.mkdir(path.dirname(walletPath), { recursive: true });
    return this._enqueue(walletPath, async () => {
      const { stdout } = await this._runCli([
        'key', walletPath, '--node', this.nodeHostPort,
      ]);
      const addr = stdout.split(/\s+/).pop();
      if (!/^[0-9a-f]{64}$/i.test(addr)) {
        throw new Error(`Unexpected address from kindelia key: ${stdout}`);
      }
      return addr.toLowerCase();
    });
  }

  async ensureWalletFast(walletPath, { start, level } = {}) {
    if (start === undefined || level === undefined) {
      const inf = await this.info();
      start = inf.start;
      level = inf.level;
    }
    return this._enqueue(walletPath, () => ensureWalletOffline(walletPath, start, level));
  }

  async waitForTx(txHash, { timeoutMs = 30000, pollMs = 40 } = {}) {
    const deadline = Date.now() + timeoutMs;
    while (Date.now() < deadline) {
      const t = await this.tx(txHash);
      if (t && t.height !== undefined) {
        if (t.why && t.why.length > 0) {
          throw new Error(`Tx ${txHash} failed on-chain at block #${t.height}: ${t.why}`);
        }
        return t;
      }
      await new Promise((r) => setTimeout(r, pollMs));
    }
    throw new Error(`Timed out waiting for Tx ${txHash} after ${timeoutMs}ms`);
  }

  _parseSentHash(stdout) {
    const lines = stdout.split('\n').map((l) => l.trim()).filter(Boolean);
    for (let i = lines.length - 1; i >= 0; i--) {
      const m = lines[i].match(/^(?:sent|pending)\s+([0-9a-f]{64})\s+\((.*)\)$/i);
      if (m) return { hash: m[1].toLowerCase(), note: m[2], lines };
    }
    throw new Error(`Could not parse tx hash from output:\n${stdout}`);
  }

  async send(walletPath, toAddr, kiAmount, { work = 4194304, size = 0, wait = true } = {}) {
    return this._enqueue(walletPath, async () => {
      const args = [
        'send', toAddr, String(kiAmount),
        '--wallet', walletPath,
        '--node', this.nodeHostPort,
        '--work', String(work),
      ];
      if (size > 0) args.push('--size', String(size));
      const { stdout } = await this._runCli(args);
      const { hash, note } = this._parseSentHash(stdout);
      const receipt = wait ? await this.waitForTx(hash) : null;
      return { hash, note, receipt };
    });
  }

  async deploy(walletPath, nbFilePath, { work = 8388608, wait = true } = {}) {
    return this._enqueue(walletPath, async () => {
      const args = [
        'deploy', nbFilePath,
        '--wallet', walletPath,
        '--node', this.nodeHostPort,
        '--work', String(work),
      ];
      const { stdout } = await this._runCli(args);
      const { hash, note, lines } = this._parseSentHash(stdout);
      const entries = {};
      for (const line of lines) {
        const m = line.match(/^@(\d+)\s+([a-zA-Z0-9_]+)$/);
        if (m) entries[m[2]] = Number(m[1]);
      }
      const receipt = wait ? await this.waitForTx(hash) : null;
      return { hash, note, entries, receipt };
    });
  }

  async make(walletPath, mainIdx, initIdx, salt, dataArgs = [], { work = 16777216, size = 8192, wait = true } = {}) {
    return this._enqueue(walletPath, async () => {
      const args = [
        'make', String(mainIdx), String(initIdx), String(salt),
        ...dataArgs.map(String),
        '--wallet', walletPath,
        '--node', this.nodeHostPort,
        '--work', String(work),
        '--size', String(size),
      ];
      const { stdout } = await this._runCli(args);
      const { hash, note, lines } = this._parseSentHash(stdout);
      let contractAddr = null;
      for (const line of lines) {
        const m = line.match(/^contract\s+([0-9a-f]{64})$/i);
        if (m) contractAddr = m[1].toLowerCase();
      }
      const receipt = wait ? await this.waitForTx(hash) : null;
      return { hash, note, contractAddr, receipt };
    });
  }

  async call(walletPath, addr, kiAmount, dataArgs = [], { work = 33554432, size = 4096, wait = true } = {}) {
    return this._enqueue(walletPath, async () => {
      const args = [
        'call', addr, String(kiAmount),
        ...dataArgs.map(String),
        '--wallet', walletPath,
        '--node', this.nodeHostPort,
        '--work', String(work),
        '--size', String(size),
      ];
      const { stdout } = await this._runCli(args);
      const { hash, note } = this._parseSentHash(stdout);
      const receipt = wait ? await this.waitForTx(hash) : null;
      return { hash, note, receipt };
    });
  }

  async run(walletPath, nbFilePath, { work = 33554432, size = 4096, wait = true } = {}) {
    return this._enqueue(walletPath, async () => {
      const args = [
        'run', nbFilePath,
        '--wallet', walletPath,
        '--node', this.nodeHostPort,
        '--work', String(work),
        '--size', String(size),
      ];
      const { stdout } = await this._runCli(args);
      const { hash, note } = this._parseSentHash(stdout);
      const receipt = wait ? await this.waitForTx(hash) : null;
      return { hash, note, receipt };
    });
  }
}
