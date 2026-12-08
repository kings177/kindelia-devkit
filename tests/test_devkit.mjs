// tests/test_devkit.mjs — Standalone test suite for kindelia-devkit
import assert from 'node:assert/strict';
import fs from 'node:fs/promises';
import os from 'node:os';
import path from 'node:path';
import { execFile, spawn } from 'node:child_process';
import { promisify } from 'node:util';
import { fileURLToPath } from 'node:url';

import {
  DEFAULT_DEVNODE_BIN,
  DEFAULT_KINDELIA_BIN,
  KindeliaClient,
  KindeliaSim,
  computeContractAddr,
  deployModules,
  deriveWalletAddress,
  ensureWalletOffline,
  minifyNanoBend,
  resolveTemplate,
  simCheckFiles,
  simEval,
} from '../lib/index.mjs';

const execFileAsync = promisify(execFile);
const __dirname = path.dirname(fileURLToPath(import.meta.url));
const COUNTER_DIR = path.resolve(__dirname, '..', 'examples', 'counter');
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));

const COUNTER_MODULES = [
  { ns: 'MATH', file: '01_math.nb' },
  { ns: 'CTR',  file: '02_counter.nb' },
];

async function waitForHttp(client, timeoutMs = 15000) {
  const deadline = Date.now() + timeoutMs;
  while (Date.now() < deadline) {
    try { return await client.info(); } catch { await sleep(30); }
  }
  throw new Error('Timed out waiting for devnode HTTP');
}

async function main() {
  const tmpDir = await fs.mkdtemp(path.join(os.tmpdir(), 'kindelia-devkit-test-'));
  const chainDir = path.join(tmpDir, 'devchain');
  const deployerKey = path.join(tmpDir, 'deployer.key');
  const port = 18521;
  const udp = 42521;
  const nodeUrl = `http://127.0.0.1:${port}`;
  const start = Math.floor(Date.now() / 1000) - 5;
  const level = 1;
  const net = `${start}:${level}`;

  let devProc = null;
  const client = new KindeliaClient({ nodeUrl });

  try {
    // 1. Instant devnode startup with --mine-init 3
    const deployerAddr = await ensureWalletOffline(deployerKey, start, level);
    const tBoot = performance.now();
    devProc = spawn(DEFAULT_DEVNODE_BIN, [
      '--dir', chainDir,
      '--net', net,
      '--port', String(udp),
      '--http', String(port),
      '--mine', deployerAddr,
      '--instant',
      '--mine-init', '3',
    ], { stdio: ['ignore', 'pipe', 'pipe'] });
    devProc.stderr.on('data', (d) => process.stderr.write(`[devnode] ${d}`));

    const info = await waitForHttp(client);
    assert.equal(info.best.height, 2, 'mine-init 3 must produce blocks 0, 1, 2');
    const bal = await client.entry(deployerAddr);
    assert.equal(bal.coin, 30_000_000, '3 blocks = 30 Ki');
    console.log(`[devkit] Test 1: devnode booted funded (30 Ki, height=2) in ${(performance.now() - tBoot).toFixed(1)} ms ✓`);

    // 2. Offline wallet derivation matches `kindelia key` CLI
    for (let i = 0; i < 3; i++) {
      const kPath = path.join(tmpDir, `key_${i}.key`);
      const offAddr = await ensureWalletOffline(kPath, start, level);
      const { stdout } = await execFileAsync(DEFAULT_KINDELIA_BIN, ['key', kPath, '--node', `127.0.0.1:${port}`]);
      const cliAddr = stdout.trim().split(/\s+/).pop().toLowerCase();
      assert.equal(offAddr, cliAddr);
      const rawHex = (await fs.readFile(kPath, 'utf8')).trim();
      assert.equal(deriveWalletAddress(rawHex, start, level), cliAddr);
    }
    console.log('[devkit] Test 2: wallet_offline matches `kindelia key` CLI 3/3 ✓');

    // 3. kindelia-sim check + eval matches node POST /check
    const mathPath = path.join(COUNTER_DIR, '01_math.nb');
    const chkSim = await simCheckFiles([mathPath]);
    assert.equal(chkSim.ok, true);
    assert.deepEqual(chkSim.files[0].names, ['U', 'B', 'add', 'sub_go', 'sub_sat']);
    const chkNode = await client.check(await fs.readFile(mathPath, 'utf8'));
    assert.equal(chkSim.files[0].cells, chkNode.cells);
    assert.equal(chkSim.files[0].from, chkNode.from);

    const addIdx = chkSim.files[0].from + 2;
    const subIdx = chkSim.files[0].from + 4;
    const evalRes = await simEval([mathPath], { u64: `@${subIdx}(@${addIdx}(30, 15), 3)` });
    assert.equal(evalRes.ok, true, `simEval failed: ${evalRes.why}`);
    assert.equal(evalRes.u64, '42');
    assert.ok(evalRes.work_used > 0);
    console.log(`[devkit] Test 3: kindelia-sim check + eval = ${evalRes.u64} (work=${evalRes.work_used}) ✓`);

    // 4. KindeliaSim stateful session with snapshot/revert on Counter
    const sim = await KindeliaSim.open();
    try {
      await sim.fund(deployerAddr, 50_000_000);
      const mRes = await sim.deploy(minifyNanoBend(await fs.readFile(mathPath, 'utf8')));
      const cRaw = await fs.readFile(path.join(COUNTER_DIR, '02_counter.nb'), 'utf8');
      const cRes = await sim.deploy(minifyNanoBend(resolveTemplate(cRaw, { MATH: mRes.entries })));
      const inst = await sim.inst(deployerAddr, cRes.entries.counter_main, cRes.entries.counter_init, 99, [7]);
      const snap = await sim.snapshot();
      const call1 = await sim.call(deployerAddr, inst.contract, 0, [1, 5]);
      assert.deepEqual(call1.retr_u64s, ['12']);
      await sim.revert(snap);
      const call2 = await sim.call(deployerAddr, inst.contract, 0, [0]);
      assert.deepEqual(call2.retr_u64s, ['7']);
      console.log(`[devkit] Test 4: KindeliaSim session + snapshot/revert OK ✓`);
    } finally {
      await sim.close();
    }

    // 5. Generic incremental deployModules onto devnode --instant
    const tDep1 = performance.now();
    const dep1 = await deployModules({
      nodeUrl,
      walletPath: deployerKey,
      modules: COUNTER_MODULES,
      contractsDir: COUNTER_DIR,
      buildDir: path.join(tmpDir, 'compiled'),
      verbose: false,
    });
    assert.equal(dep1.deployedCount, 2);
    assert.equal(dep1.reusedCount, 0);

    const ctrAddr = computeContractAddr(deployerAddr, 1n);
    const mk = await client.make(
      deployerKey,
      dep1.bookMap.CTR.counter_main,
      dep1.bookMap.CTR.counter_init,
      1n,
      [10],
      { work: 4194304, size: 4096, wait: true }
    );
    assert.equal(mk.contractAddr, ctrAddr);
    await client.call(deployerKey, ctrAddr, 0, [1, 5], { work: 4194304, size: 4096, wait: true });
    const ctrEntry = await client.entry(ctrAddr);
    assert.equal(ctrEntry.stat, '15');
    console.log(`[devkit] Test 5: deployModules + make + call Counter (10+5=15) in ${(performance.now() - tDep1).toFixed(1)} ms ✓`);

    // 6. Second deployModules reuses 2/2 Book modules
    const dep2 = await deployModules({
      nodeUrl,
      walletPath: deployerKey,
      modules: COUNTER_MODULES,
      contractsDir: COUNTER_DIR,
      buildDir: path.join(tmpDir, 'compiled'),
      verbose: false,
    });
    assert.equal(dep2.reusedCount, 2);
    assert.equal(dep2.deployedCount, 0);
    assert.deepEqual(dep2.bookMap, dep1.bookMap);
    console.log('[devkit] Test 6: Incremental re-deploy reused 2/2 Book modules ✓');

    // 7. POST /simulate dry-runs Counter (+27 -> 42) without mutating state or Winternitz key
    const beforeAcc = await client.entry(deployerAddr);
    const [a0, a1, a2, a3] = [0, 1, 2, 3].map((i) =>
      Buffer.from(ctrAddr, 'hex').readBigUInt64LE(i * 8).toString()
    );
    const simBody =
      `S = ⊤ | ⊤;\n` +
      `main : S & @0 & U64 & U64 & @1 → (S & @1) | (@2 & S) = λ! λ{\n` +
      `  -: λ$ λ-x. +(++-((${a0},${a1},${a2},${a3}), 0, +(1, +(27, -$))), +$);\n` +
      `  +: λ$ λ! λ-f. λ! λ-c. λ! λ-h. λans. -(-$, ans);\n` +
      `};\n`;
    const simRes = await client.simulate(simBody, { from: deployerAddr, work: 4194304 });
    assert.equal(simRes.ok, 1, `POST /simulate failed: ${simRes.why}`);
    assert.deepEqual(simRes.retr_u64s, ['42']);
    assert.ok(simRes.work_used > 0);
    assert.equal((await client.entry(ctrAddr)).stat, '15', 'POST /simulate must not mutate contract');
    assert.equal((await client.entry(deployerAddr)).key, beforeAcc.key, 'POST /simulate must not spend key');
    console.log(`[devkit] Test 7: POST /simulate dry-run (15+27=42, work=${simRes.work_used}) & zero state mutation ✓`);

    // 8. POST /dev/mine synchronous block minting
    const preH = (await client.info()).best.height;
    const mineRes = await client.devMine({ n: 2 });
    assert.equal(mineRes.ok, 1);
    assert.equal((await client.info()).best.height, preH + 2);
    console.log(`[devkit] Test 8: POST /dev/mine mined 2 blocks synchronously ✓`);

    console.log('\n[devkit] ALL STANDALONE DEVKIT TESTS PASSED!');
  } finally {
    if (devProc && !devProc.killed) devProc.kill('SIGTERM');
    await fs.rm(tmpDir, { recursive: true, force: true });
  }
}

main().catch((err) => {
  console.error('\n[devkit] FAILED:', err);
  process.exit(1);
});
