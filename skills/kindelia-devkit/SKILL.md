---
name: kindelia-devkit
description: Fast local development, offline typechecking/VM testing, instant devnet deployment, and dry-run simulation for Kindelia NanoBend smart contracts. Use whenever creating, editing, testing, or debugging Kindelia `.nb` contracts or Kindelia dApps.
---

# Kindelia DevKit Workflow

Use `kindelia-devkit` to keep the Kindelia edit → check → test → deploy cycle under a second instead of waiting on 1-second PoW blocks for every check.

## Locating the DevKit

Look for `kindelia-devkit` (or `devkit/`) in the workspace or sibling directory (`build/kindelia-sim`, `build/kindelia-devnode`, `build/kindelia`, `lib/index.mjs`). If binaries are not built yet, run `make` inside the devkit directory (requires `kindelia-chain/clang` at `../kindelia-chain/clang` or `CHAIN_DIR=...`).

## Decision Matrix

| Task | Tool to Use | Avoid |
|---|---|---|
| Syntax, type, linearity, `@N`, and 16 KiB size check | `kindelia-sim check` or `checkProjectModules()` | Booting a node just to call `POST /check` |
| Pure function evaluation (`@N(...)`) | `kindelia-sim eval <files...> --u64 "<expr>"` | Writing throwaway `probe.nb` Txs and mining blocks |
| Stateful contract tests (`Inst`, `Send`, multi-round flows) | `KindeliaSim` (`kindelia-sim session`) with `snapshot()` / `revert()` | Mining 15+ blocks per test run |
| Deriving a wallet address for `--mine` or funding | `ensureWalletOffline(path, start, level)` | Booting a node, running `kindelia key`, killing, and rebooting |
| Live HTTP / P2P / browser UI testing | `kindelia-devnode --instant --mine-init 3` + `deployModules()` | Waiting 25–40s for sequential 1s PoW blocks on every restart |
| Read-only dry-run against a live node | `POST /simulate` (`client.simulate(...)`) | Spending one-time Winternitz keys for queries or probes |

## Standard Playbook

### 1. Offline Contract Check & Unit Tests (`< 100 ms`)

```js
import { KindeliaSim, checkProjectModules, resolveTemplate, minifyNanoBend } from './lib/index.mjs';

// 1) Pre-flight all modules & verify <= 16,384 B block limit
const pf = await checkProjectModules({ modules, contractsDir, resolveTemplate, minifyNanoBend });

// 2) Open an in-memory VM session, deploy once, snapshot, and test
const sim = await KindeliaSim.open();
await sim.fund(aliceAddr, 100_000_000);
// ... deploy modules via sim.deploy(minified), then:
const snap = await sim.snapshot();
const res = await sim.call(aliceAddr, contractAddr, 0, [1, 5]);
// Inspect res.ok, res.retr_u64s, res.work_used, res.cells_delta, res.why
await sim.revert(snap);
await sim.close();
```

### 2. Instant Local DevNet (`< 2 s`)

```js
import { ensureWalletOffline, deployModules, KindeliaClient, DEFAULT_DEVNODE_BIN } from './lib/index.mjs';
import { spawn } from 'node:child_process';

const start = Math.floor(Date.now() / 1000) - 2;
const level = 1;
const deployerAddr = await ensureWalletOffline('./deployer.key', start, level);

const node = spawn(DEFAULT_DEVNODE_BIN, [
  '--dir', './.devchain',
  '--net', `${start}:${level}`,
  '--http', '8420',
  '--port', '42000',
  '--mine', deployerAddr,
  '--instant',
  '--mine-init', '3',
]);

// Deploys only modules not already in GET /book
const dep = await deployModules({
  nodeUrl: 'http://127.0.0.1:8420',
  walletPath: './deployer.key',
  modules,
  contractsDir,
});
```

### 3. Dry-Run Simulation Against Live Node

Use `POST /simulate?from=<addr>&work=<u64>` (or `client.simulate(body, { from, work })`) to verify a transaction body's `retr`, `work_used`, and `cells_delta` against live chain state without mutating state or consuming a Winternitz signature.

## NanoBend Pitfalls to Watch For

- **16 KiB `Defn` ceiling:** `kindelia-sim check` reports exact `total_size` and `headroom`. Keep `headroom >= 0`; split large modules cleanly.
- **Sum arm order:** `-:` MUST appear before `+:` in every `λ{ ... }`.
- **No inline match in expressions:** `λ{ ... }` is a `Fun`, not an `Exp`; extract a small top-level helper function to branch on `[a == b]` or `[a < b]`.
- **Reference-node parity:** Keep one smoke test against unmodified `kindelia node` before final release when testing P2P UDP sync or non-devnode mining behavior.
