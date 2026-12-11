# Kindelia DevKit

Zero-dependency local development toolkit and AI agent skill for **Kindelia** and **NanoBend**.

Compiles directly against `kindelia/clang/` (without modifying upstream consensus code), replacing 30–90 second PoW node test loops with **sub-100 ms offline simulation** and **< 2 second instant local devnet deploys**.

## What's Inside

| Tool / Module | Purpose | Typical Speed |
|---|---|---|
| `build/kindelia-sim` | Offline multi-file NanoBend checker (`check`), expression evaluator (`eval`), and stateful VM REPL (`session` with `snapshot`/`revert`) | **1–60 ms** |
| `build/kindelia-devnode` | Local Kindelia node with `--instant` (synchronous mining on `POST /tx`), `--mine-init N`, `POST /simulate` (dry-run), and `POST /dev/mine` | **< 2 s** full deploy |
| `build/kindelia` | Reference Kindelia CLI built from `kindelia/clang/kindelia.c` | — |
| `lib/sim.mjs` | Node.js client for `kindelia-sim` (`KindeliaSim`, `simCheckFiles`, `simEval`, `checkProjectModules`) | — |
| `lib/client.mjs` | Serialized HTTP + CLI wallet wrapper (`KindeliaClient`, `computeContractAddr`) | — |
| `lib/deploy.mjs` | Incremental Book deployer (`deployModules`) that reuses unchanged `@N` entries via `GET /book` | **~50 ms** on no-op |
| `lib/wallet_offline.mjs` | Pure `node:crypto` (`sha3-256`) Winternitz key & address derivation (no node boot needed) | **~2 ms** |
| `lib/nanobend.mjs` | `{{NS.sym}}` template resolver, minifier, 16 KiB `Defn` estimator, and `val_text` AST parser | — |
| `skills/kindelia-devkit/` | Portable `SKILL.md` you can drop into any AI coding agent | — |
| `AGENTS.md` | Concise agent handbook for working on Kindelia projects | — |

## Quickstart

### Prerequisites
- `gcc` or `clang` with POSIX pthreads (Linux / macOS / WSL2)
- Node.js `>= 20` (zero npm packages required)
- A checkout of `kindelia` next to this repo (`../kindelia`), or pass `KINDELIA_DIR=/path/to/kindelia`

### Build & Verify

```bash
git clone <this-repo> kindelia-devkit
cd kindelia-devkit

# Build kindelia-sim, kindelia-devnode, and kindelia
make

# Run the full standalone test suite + counter demo
npm test
npm run demo
```

To point at `kindelia` elsewhere on disk:

```bash
make CHAIN_DIR=/path/to/kindelia/clang
```

## CLI Reference

### 1. `kindelia-sim` (Offline Checker, Evaluator & Stateful VM)

```bash
# Check one or more already-resolved .nb files sequentially in-memory
./build/kindelia-sim check 01_math.nb 02_counter.nb

# Evaluate a pure expression against loaded Book files
./build/kindelia-sim eval 01_math.nb --u64 "@5(@3(30, 15), 3)"

# Start an interactive NDJSON stateful VM session
./build/kindelia-sim session
```

`session` commands (one JSON object per line on stdin, one JSON line back on stdout):
- `{"cmd":"fund","addr":"<64-hex>","coin":100000000}`
- `{"cmd":"deploy","text":"..."}` (or `{"cmd":"deploy","file":"path.nb"}`)
- `{"cmd":"inst","from":"<64-hex>","main":N,"init":M,"salt":1,"args":["10"],"work":33554432}`
- `{"cmd":"call","from":"<64-hex>","addr":"<64-hex>","coin":0,"args":["1","5"],"work":33554432}`
- `{"cmd":"run","from":"<64-hex>","body":"...","work":33554432,"commit":true}`
- `{"cmd":"entry","addr":"<64-hex>"}`
- `{"cmd":"height","set":10}` or `{"cmd":"height","add":1}`
- `{"cmd":"snapshot"}` → returns `{"ok":true,"id":0,...}`
- `{"cmd":"revert","id":0}`
- `{"cmd":"quit"}`

### 2. `kindelia-devnode` (Instant Local Devnet)

```bash
# Start an instant-block local node pre-funded with 30 Ki (3 blocks)
./build/kindelia-devnode \
  --dir .devchain \
  --net "$(($(date +%s) - 2)):1" \
  --port 42000 \
  --http 8420 \
  --mine "<64-hex-deployer-addr>" \
  --instant \
  --mine-init 3
```

`--port` is the node's peer port (TCP): peers dial it, and the chain's wallet commands (`kindelia key|send|deploy|run --node HOST:PORT`) speak it. `--http` is the devnode's JSON API, which says the peer port in `/info` (`port`), so `KindeliaClient` needs the HTTP URL alone.

The chain's own node no longer answers JSON on `/info`, `/entry/ADDR`, `/block/HASH`, `/tx/HASH`, `/txs`, `POST /tx` or `POST /check`. The devnode still does, with the same fields, beside the explorer's `/blocks`, `/book` and `/pool`. A Tx in a block says `height` and `why` (empty: it ran).

Extra HTTP endpoints:
- `POST /simulate?from=<64-hex>&work=<u64>&size=<u64>` — dry-runs a NanoBend Tx body against the current tip without signing or spending Winternitz keys, returning `{ ok, retr, retr_u64s, work_used, cells_delta, why }`.
- `POST /dev/mine?n=<1..64>&to=<64-hex>` — synchronously mines `n` blocks.

## Using with AI Coding Agents

Share this toolkit with other developers so their AI coding agents (Antigravity, Codex, Claude Code, Cursor, Gemini CLI, etc.) immediately use the fast offline/devnode workflow instead of spinning up slow PoW nodes:

1. **Install the skill globally or per-project:**
   Copy `skills/kindelia-devkit/` into `~/.agents/skills/kindelia-devkit/` (or `<your-project>/.agents/skills/kindelia-devkit/`).
2. **Or include `AGENTS.md`:**
   Reference or copy `AGENTS.md` into your Kindelia project root and set `KINDELIA_SIM_BIN` / `KINDELIA_DEVNODE_BIN` (or keep `kindelia-devkit` as a sibling directory).
