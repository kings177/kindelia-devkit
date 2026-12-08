// devkit/lib/wallet_offline.mjs — Pure Node.js offline Kindelia wallet & Winternitz address derivation
// Matches kindelia-chain/clang/kindelia.c (wallet_nth) and sign.c (sign_key) byte-for-byte.
import crypto from 'node:crypto';
import fs from 'node:fs/promises';
import path from 'node:path';

function sha3_256(buf) {
  return crypto.createHash('sha3-256').update(buf).digest();
}

export function walletNth(walletBuf32, start, level, n = 0n) {
  if (!Buffer.isBuffer(walletBuf32) || walletBuf32.length !== 32) {
    throw new Error('walletNth requires a 32-byte Buffer');
  }
  const msg = Buffer.alloc(56);
  walletBuf32.copy(msg, 0);
  msg.writeBigUInt64LE(BigInt(start), 32);
  msg.writeBigUInt64LE(BigInt(level), 40);
  msg.writeBigUInt64LE(BigInt(n), 48);
  return sha3_256(msg);
}

export function signKey(secretBuf32) {
  if (!Buffer.isBuffer(secretBuf32) || secretBuf32.length !== 32) {
    throw new Error('signKey requires a 32-byte Buffer');
  }
  const tops = Buffer.alloc(1024);
  const seed = Buffer.alloc(33);
  secretBuf32.copy(seed, 0);
  for (let i = 0; i < 32; i++) {
    seed[32] = i;
    let x = sha3_256(seed);
    for (let k = 0; k < 255; k++) {
      x = sha3_256(x);
    }
    x.copy(tops, i * 32);
  }
  return sha3_256(tops);
}

export function deriveWalletAddress(walletHex, start, level) {
  const clean = String(walletHex).trim().toLowerCase();
  if (!/^[0-9a-f]{64}$/.test(clean)) {
    throw new Error(`Invalid 64-hex wallet secret: ${clean.slice(0, 20)}...`);
  }
  const walletBuf = Buffer.from(clean, 'hex');
  const sec0 = walletNth(walletBuf, start, level, 0n);
  return signKey(sec0).toString('hex');
}

export function parseNetString(netStr) {
  const m = String(netStr).trim().match(/^(\d+):(\d+)$/);
  if (!m) throw new Error(`Invalid network string "${netStr}" (expected START:LEVEL)`);
  return { start: BigInt(m[1]), level: BigInt(m[2]) };
}

export async function ensureWalletOffline(walletPath, start, level) {
  await fs.mkdir(path.dirname(walletPath), { recursive: true });
  let hex;
  try {
    hex = (await fs.readFile(walletPath, 'utf8')).trim();
  } catch (err) {
    if (err.code !== 'ENOENT') throw err;
    const secret = crypto.randomBytes(32);
    hex = secret.toString('hex');
    await fs.writeFile(walletPath, `${hex}\n`, { encoding: 'utf8', mode: 0o600 });
  }
  return deriveWalletAddress(hex, start, level);
}
