// examples/counter/demo.mjs — Sub-10ms offline deploy, call, snapshot & revert demo
import assert from 'node:assert/strict';
import fs from 'node:fs/promises';
import path from 'node:path';
import { fileURLToPath } from 'node:url';
import { KindeliaSim, resolveTemplate, minifyNanoBend } from '../../lib/index.mjs';

const __dirname = path.dirname(fileURLToPath(import.meta.url));

async function main() {
  const t0 = performance.now();
  const sim = await KindeliaSim.open();
  const alice = 'aa'.repeat(32);

  try {
    await sim.fund(alice, 10_000_000);

    const mathSrc = minifyNanoBend(await fs.readFile(path.join(__dirname, '01_math.nb'), 'utf8'));
    const mathDep = await sim.deploy(mathSrc);
    const bookMap = { MATH: mathDep.entries };

    const ctrRaw = await fs.readFile(path.join(__dirname, '02_counter.nb'), 'utf8');
    const ctrSrc = minifyNanoBend(resolveTemplate(ctrRaw, bookMap));
    const ctrDep = await sim.deploy(ctrSrc);
    bookMap.CTR = ctrDep.entries;

    const inst = await sim.inst(alice, bookMap.CTR.counter_main, bookMap.CTR.counter_init, 1, [10]);
    console.log(`[demo] Counter @ ${inst.contract} initialized to ${inst.stat} (work=${inst.work_used})`);

    const inc = await sim.call(alice, inst.contract, 0, [1, 5]);
    assert.deepEqual(inc.retr_u64s, ['15']);
    console.log(`[demo] +5 -> ${inc.retr_u64s[0]} (work=${inc.work_used})`);

    const snap = await sim.snapshot();
    const dec = await sim.call(alice, inst.contract, 0, [2, 20]);
    assert.deepEqual(dec.retr_u64s, ['0']);
    console.log(`[demo] -20 (saturated) -> ${dec.retr_u64s[0]} (work=${dec.work_used})`);

    await sim.revert(snap);
    const read = await sim.call(alice, inst.contract, 0, [0]);
    assert.deepEqual(read.retr_u64s, ['15']);
    console.log(`[demo] After revert -> ${read.retr_u64s[0]}`);

    console.log(`[demo] Completed in ${(performance.now() - t0).toFixed(1)} ms`);
  } finally {
    await sim.close();
  }
}

main().catch((err) => {
  console.error(err);
  process.exit(1);
});
