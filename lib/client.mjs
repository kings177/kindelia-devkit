// devkit/lib/client.mjs — Serialized Kindelia HTTP, DevNode & CLI Wallet Wrapper
import crypto from 'node:crypto';
import fs from 'node:fs/promises';
import os from 'node:os';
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

// The chain's wallet (`kindelia key|send|deploy|run`) has no verb for a make or
// a call: each is a `run` of a body that does that one action, then is Done.
// These are kindelia.c's BODY_HEAD and BODY_TAIL.
const BODY_HEAD =
  'S = ⊤ | ⊤;\n' +
  'main : S & @0 & U64 & U64 & @1 → (S & @1) | (@2 & S) = λ! λ{\n' +
  '  -: λ$ λ-x. +(';
const BODY_TAIL =
  ', +$);\n' +
  '  +: λ$ λ-x. -(-$, -$);\n' +
  '};\n';

const KI_UNITS = 1000000n;
const TX_BYTES = 1128;     // a Tx with an empty body (tx.c)
const LEAST_ROOM = 64;     // the cells of an account's set, at most (exec.c)
const BLOCK_SIZE = 16384;  // the size that a block holds (block.c)

// A number of Ki, as "12" or "0.5", in units (kindelia.c's wallet_units).
export function kiToUnits(ki) {
  const m = String(ki).trim().match(/^(\d+)(?:\.(\d*))?$/);
  if (!m) throw new Error(`Not an amount of Ki: ${ki}`);
  const frac = (m[2] || '').slice(0, 6).padEnd(6, '0');
  return BigInt(m[1]) * KI_UNITS + BigInt(frac);
}

// An address as a program writes it: its four numbers.
function addrNumbers(hex) {
  const buf = Buffer.from(hex, 'hex');
  if (buf.length !== 32) throw new Error(`Not an address: ${hex}`);
  return [0, 1, 2, 3].map((i) => buf.readBigUInt64LE(i * 8).toString());
}

// Words as a list of numbers. A word of 64 hex digits is an address: its
// four numbers.
function dataList(dataArgs) {
  const numbers = [];
  for (const word of dataArgs.map(String)) {
    if (/^[0-9a-f]{64}$/i.test(word)) numbers.push(...addrNumbers(word));
    else numbers.push(BigInt(word).toString());
  }
  return numbers.map((x) => `+(${x}, `).join('') + '-$' + ')'.repeat(numbers.length);
}

export function makeBody(mainIdx, initIdx, salt, dataArgs = []) {
  return `${BODY_HEAD}+-(${BigInt(mainIdx)}, ${BigInt(initIdx)}, ${BigInt(salt)}, ${dataList(dataArgs)})${BODY_TAIL}`;
}

export function callBody(addr, kiAmount, dataArgs = []) {
  return `${BODY_HEAD}++-((${addrNumbers(addr).join(', ')}), ${kiToUnits(kiAmount)}, ${dataList(dataArgs)})${BODY_TAIL}`;
}

// The bytes of the Tx that `kindelia deploy` signs for a file: a Tx's own, and
// its body's, which holds the file as numbers of 8 bytes (kindelia.c).
export function deployTxBytes(fileBuf) {
  const numbers = Math.ceil(fileBuf.length / 8);
  const padded = Buffer.concat([fileBuf, Buffer.alloc(8)]);
  let actn = '-';
  for (let i = 0; i < numbers; i++) actn += `+(0x${padded.readBigUInt64LE(i * 8).toString(16)},`;
  actn += '-$' + ')'.repeat(numbers);
  return TX_BYTES + Buffer.byteLength(BODY_HEAD + actn + BODY_TAIL, 'utf8');
}

export class KindeliaClient {
  // nodeUrl is the devnode's HTTP door. The wallet commands speak the node's
  // peer port (TCP), which the devnode's /info says; peerPort names it for a
  // node that does not.
  constructor({ nodeUrl = 'http://127.0.0.1:8420', binPath = DEFAULT_KINDELIA_BIN, peerPort } = {}) {
    this.nodeUrl = nodeUrl.replace(/\/$/, '');
    this.nodeHostPort = this.nodeUrl.replace(/^https?:\/\//, '');
    this.binPath = binPath;
    this.peerPort = peerPort;
    this._peer = null;
    this._queues = new Map();
  }

  // HOST:PORT of the node's peer port, for the wallet's --node: an address in
  // numbers, as the chain reads no name.
  async peerHostPort() {
    if (!this._peer) {
      const host = new URL(this.nodeUrl).hostname.replace(/^localhost$/, '127.0.0.1');
      const port = this.peerPort || (await this.info()).port;
      if (!port) {
        throw new Error(`${this.nodeUrl}/info does not say the node's peer port: pass peerPort`);
      }
      this._peer = `${host}:${port}`;
    }
    return this._peer;
  }

  // Runs a body as one Tx (`kindelia run`), from a file made for it.
  async _runBody(walletPath, body, { work, size }) {
    const dir = await fs.mkdtemp(path.join(os.tmpdir(), 'kindelia-body-'));
    try {
      const file = path.join(dir, 'body.nb');
      await fs.writeFile(file, body, 'utf8');
      const args = [
        'run', file,
        '--wallet', walletPath,
        '--node', await this.peerHostPort(),
        '--work', String(work),
      ];
      if (size > 0) args.push('--size', String(size));
      const { stdout } = await this._runCli(args);
      return this._parseSentHash(stdout);
    } finally {
      await fs.rm(dir, { recursive: true, force: true });
    }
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
        'key', walletPath, '--node', await this.peerHostPort(),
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
        '--node', await this.peerHostPort(),
        '--work', String(work),
      ];
      if (size > 0) args.push('--size', String(size));
      const { stdout } = await this._runCli(args);
      const { hash, note } = this._parseSentHash(stdout);
      const receipt = wait ? await this.waitForTx(hash) : null;
      return { hash, note, receipt };
    });
  }

  async deploy(walletPath, nbFilePath, { work = 8388608, size = 0, wait = true } = {}) {
    return this._enqueue(walletPath, async () => {
      // The wallet signs without asking, and asks room for the file's numbers
      // alone: a file that the Book refuses, or whose definitions and types
      // need more cells, loses its fee. So the node is asked first. It says the
      // cells that the Defn pays, which with its account's set are the size
      // asked; and the numbers that the file's definitions take if its Tx is
      // the next to add to the Book.
      const file = await fs.readFile(nbFilePath);
      const text = file.toString('utf8');
      const chk = await this.check(text);
      if (!chk.ok) {
        throw new Error(`kindelia deploy: the Book refuses ${nbFilePath}: ${chk.why}`);
      }
      // A file near a block's size asks all of a block: it lands if its
      // account's set takes no more cells than are left (64 at most).
      const least = deployTxBytes(file) + 16 * chk.cells;
      if (least > BLOCK_SIZE) {
        throw new Error(`kindelia deploy: no block can hold ${nbFilePath}: its Tx and cells are ${least} of size, a block holds ${BLOCK_SIZE}`);
      }
      const asks = size > 0 ? size : Math.min(BLOCK_SIZE, least + 16 * LEAST_ROOM);
      const args = [
        'deploy', nbFilePath,
        '--wallet', walletPath,
        '--node', await this.peerHostPort(),
        '--work', String(work),
        '--size', String(asks),
      ];
      const { stdout } = await this._runCli(args);
      const { hash, note } = this._parseSentHash(stdout);
      const receipt = wait ? await this.waitForTx(hash) : null;
      let from = chk.from;
      if (receipt) {
        // In a block: the Book says where the file is (another Tx may have
        // added to the Book first).
        const page = await this.book(from);
        const mine = Array.isArray(page) ? page.find((f) => f.text === text) : null;
        if (!mine) {
          throw new Error(`kindelia deploy: ${nbFilePath} is not in the Book at @${from}`);
        }
        from = mine.from;
      }
      const entries = {};
      (chk.names || []).forEach((name, i) => { entries[name] = from + i; });
      return { hash, note, entries, receipt };
    });
  }

  async make(walletPath, mainIdx, initIdx, salt, dataArgs = [], { work = 16777216, size = 8192, wait = true } = {}) {
    const maker = await this.ensureWalletFast(walletPath);
    return this._enqueue(walletPath, async () => {
      const contractAddr = computeContractAddr(maker, salt);
      const body = makeBody(mainIdx, initIdx, salt, dataArgs);
      const { hash, note } = await this._runBody(walletPath, body, { work, size });
      const receipt = wait ? await this.waitForTx(hash) : null;
      return { hash, note, contractAddr, receipt };
    });
  }

  async call(walletPath, addr, kiAmount, dataArgs = [], { work = 33554432, size = 4096, wait = true } = {}) {
    return this._enqueue(walletPath, async () => {
      const body = callBody(addr, kiAmount, dataArgs);
      const { hash, note } = await this._runBody(walletPath, body, { work, size });
      const receipt = wait ? await this.waitForTx(hash) : null;
      return { hash, note, receipt };
    });
  }

  async run(walletPath, nbFilePath, { work = 33554432, size = 4096, wait = true } = {}) {
    return this._enqueue(walletPath, async () => {
      const args = [
        'run', nbFilePath,
        '--wallet', walletPath,
        '--node', await this.peerHostPort(),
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
