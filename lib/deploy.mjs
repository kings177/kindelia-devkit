// devkit/lib/deploy.mjs — Generic incremental NanoBend module deployer with offline pre-flight check
import fs from 'node:fs/promises';
import path from 'node:path';
import { KindeliaClient } from './client.mjs';
import { resolveTemplate, minifyNanoBend, estimateDeployTxBytes } from './nanobend.mjs';
import { checkProjectModules, DEFAULT_SIM_BIN } from './sim.mjs';

async function fileExists(p) {
  try { await fs.access(p); return true; } catch { return false; }
}

export async function fetchBookIndex(client) {
  const index = new Map();
  let from = 0;
  for (;;) {
    const page = await client.book(from);
    if (!Array.isArray(page) || page.length === 0) break;
    for (const f of page) {
      if (!index.has(f.text)) {
        index.set(f.text, { from: f.from, names: f.names || [] });
      }
      from = f.from + f.size;
    }
    if (page.length < 32) break;
  }
  return index;
}

export async function deployModules({
  nodeUrl = 'http://127.0.0.1:8420',
  walletPath,
  modules,
  contractsDir,
  buildDir,
  incremental = true,
  preflight = true,
  work = 8388608,
  verbose = true,
  client: existingClient,
  simBin = DEFAULT_SIM_BIN,
} = {}) {
  if (!walletPath) throw new Error('deployModules requires walletPath');
  if (!Array.isArray(modules) || modules.length === 0) throw new Error('deployModules requires modules array');
  if (!contractsDir) throw new Error('deployModules requires contractsDir');

  const client = existingClient || new KindeliaClient({ nodeUrl });
  const outDir = buildDir || path.join(contractsDir, '.compiled');
  await fs.mkdir(outDir, { recursive: true });

  if (preflight && await fileExists(simBin)) {
    const pf = await checkProjectModules({
      modules,
      contractsDir,
      resolveTemplate,
      minifyNanoBend,
      binPath: simBin,
    });
    if (verbose) {
      console.log(`[deploy] Pre-flight verified ${pf.report.length} modules locally in ${pf.elapsedMs.toFixed(1)} ms`);
    }
  }

  const info = await client.info();
  const deployer = await client.ensureWalletFast(walletPath, {
    start: info.start,
    level: info.level,
  });
  const balEntry = await client.entry(deployer);
  if (!balEntry || balEntry.kind !== 'account' || balEntry.coin <= 0) {
    throw new Error(`Deployer account ${deployer} has no coin on ${info.start}:${info.level}`);
  }

  const existingBook = (incremental && (info.book || 0) > 3)
    ? await fetchBookIndex(client)
    : new Map();

  const bookMap = {};
  const moduleMeta = [];
  let reusedCount = 0;
  let deployedCount = 0;

  for (const mod of modules) {
    const raw = await fs.readFile(path.join(contractsDir, mod.file), 'utf8');
    const resolved = resolveTemplate(raw, bookMap);
    const minified = minifyNanoBend(resolved);

    const outNb = path.join(outDir, mod.file);
    await fs.writeFile(outNb, minified, 'utf8');

    const cached = existingBook.get(minified);
    if (cached) {
      const entries = {};
      for (let i = 0; i < cached.names.length; i++) {
        entries[cached.names[i]] = cached.from + i;
      }
      bookMap[mod.ns] = entries;
      reusedCount++;
      moduleMeta.push({
        ns: mod.ns,
        file: mod.file,
        bytes: Buffer.byteLength(minified, 'utf8'),
        cells: 0,
        txHash: null,
        block: null,
        reused: true,
        entries,
      });
      if (verbose) {
        console.log(`[deploy]   reused ${mod.ns} (@${cached.from}, ${cached.names.length} entries)`);
      }
      continue;
    }

    const chk = await client.check(minified);
    const est = estimateDeployTxBytes(minified, chk.cells || 0);
    if (!chk.ok) {
      throw new Error(`NanoBend check failed for ${mod.file}: ${chk.why}`);
    }
    if (est.estTotalSize > 16384) {
      throw new Error(`Module ${mod.file} exceeds 16 KiB block Tx size (~${est.estTotalSize} B)`);
    }

    const res = await client.deploy(walletPath, outNb, { work, wait: true });
    bookMap[mod.ns] = res.entries;
    deployedCount++;
    moduleMeta.push({
      ns: mod.ns,
      file: mod.file,
      bytes: est.fileBytes,
      cells: chk.cells,
      txHash: res.hash,
      block: res.receipt.height,
      reused: false,
      entries: res.entries,
    });
    if (verbose) {
      console.log(`[deploy]   deployed ${mod.ns} at block #${res.receipt.height} (${Object.keys(res.entries).length} entries)`);
    }
  }

  return {
    network: { start: info.start, level: info.level },
    nodeUrl: client.nodeUrl,
    deployer,
    bookMap,
    modules: moduleMeta,
    reusedCount,
    deployedCount,
  };
}
