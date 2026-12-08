# AGENTS.md — Kindelia Development Playbook

When building, debugging, or testing Kindelia / NanoBend contracts, **always use `kindelia-devkit` instead of booting slow PoW nodes for every edit**.

## Fast Development Loop

1. **Pre-flight & Multi-File Typecheck (< 10 ms):**
   Use `kindelia-sim check` (or `checkProjectModules()` from `lib/sim.mjs`) before signing or mining anything.
   - Verifies syntax, linearity (`λ` / `λ-` / `λ+`), types, `@N` Book references, and exact `Defn` Tx size against the **16,384-byte** block/Tx cap.
2. **Unit & Integration Testing (< 100 ms):**
   Use `KindeliaSim` (`kindelia-sim session` or `kindelia-sim eval`) for all contract logic, work metering, and state-transition tests.
   - Deploy modules once, call `await sim.snapshot()`, run isolated test cases, and `await sim.revert(snap)` in microseconds.
   - Read exact `work_used`, `cold_work`, `effective_work`, `cells_delta`, `retr`, and `retr_u64s` on every call.
3. **Live HTTP / UI Testing (< 2 s):**
   Boot `build/kindelia-devnode --instant --mine-init 3` instead of `kindelia node`.
   - Derive wallet addresses offline with `ensureWalletOffline(walletPath, start, level)` (`lib/wallet_offline.mjs`) — **never** boot-and-kill a temporary node just to run `kindelia key`.
   - Deploy with `deployModules()` (`lib/deploy.mjs`), which runs offline pre-flight checks and reuses unchanged modules already in `GET /book`.
   - Use `POST /simulate` (`client.simulate(...)`) to dry-run contract calls against live chain state without spending one-time Winternitz keys.

## Key Protocol Guardrails

- **Never modify `kindelia-chain/`** unless explicitly asked to change the protocol itself.
- **16,384-byte `Defn` limit:** A module's text is wrapped in `+(0x...,)` (`~22–30 B` per 8 bytes of text + `16 B` per Book cell). Keep minified `.nb` modules under ~3.3–3.6 KB, or check exact `total_size` via `kindelia-sim check`.
- **Cross-file names:** Only `@N` crosses file boundaries; local names are scoped to their file. Use `{{NS.symbol}}` templates with `resolveTemplate(src, bookMap)`.
- **Sum arms order:** In `λ{ -: ...; +: ...; }`, `-:` MUST always come before `+:`.
- **One-time Winternitz signatures:** Never sign two different Txs with the same key index (`KindeliaClient` serializes per-wallet calls via `_enqueue`).
