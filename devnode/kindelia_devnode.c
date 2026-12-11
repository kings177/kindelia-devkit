// Kindelia DevNode — Instant-Block Local Devnet & Dry-Run RPC Node
//
// Compiles directly against ../kindelia/clang/ WITHOUT modifying a single
// file inside kindelia/.
//
// Features over reference `kindelia node`:
//   - --instant (default ON, disable with --no-instant): immediately packs & mines
//     a block when POST /tx lands in the pool, reducing 15-module deploy from
//     ~30s to < 1s.
//   - --mine-init N: mines N initial coinbase blocks synchronously at startup if
//     chain height < N, funding --mine ADDR in < 1ms.
//   - --net defaults to <now-2>:1 (difficulty 2^1) when omitted on a fresh dir.
//   - POST /simulate[?from=<64-hex>&work=<u64>&size=<u64>]: dry-runs a NanoBend
//     Tx body against the current tip without signing or spending Winternitz keys,
//     returning { ok, retr, retr_u64s, work_used,
//     cells_delta, why }.
//   - POST /dev/mine[?n=<count>&to=<64-hex>]: mines N blocks synchronously.
//
// The chain's node has one door, its peer port (TCP), where its own wallet
// speaks ('w'); its explorer adds an HTTP door whose answers are the page's.
// The devnode keeps the HTTP API that wallets and dApps were written against,
// in JSON, as its own: GET /info, /entry/ADDR, /block/HASH, /tx/HASH, /txs,
// POST /tx and POST /check, beside the explorer's /blocks, /book and /pool.
// What became of each Tx (why it failed, or that it ran) the chain no longer
// keeps: the devnode runs the Txs of each new block of the best line once
// more, on the state before it, and keeps what each said. /info also says the
// peer port (`port`), where a wallet's commands go. The chain mines in its
// node's own loop, with no thread: --threads is taken and not used.

#define _GNU_SOURCE
#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <libgen.h>
#include <netdb.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include "nanobend.c"
#include "bytes.c"
#include "hash.c"
#include "sign.c"
#include "vm.c"
#include "state.c"
#include "tx.c"
#include "exec.c"
#include "block.c"
#include "chain.c"
#include "net.c"
#include "node.c"
#include "explorer.c"

#include "../sim/sim_exec.h"

// Options & Args
// --------------

typedef struct {
  const char* name;
  const char* value;
} DevOpt;

typedef struct {
  char**       word;
  u32          size;
  const char** peer;
  u32          peers;
} DevArgs;

static const char DEV_OFF[] = "";
static const char DEV_ON[]  = "1";

static DevOpt DEV_OPTS[] = {
  {"--dir",        ".devchain"},
  {"--net",        NULL},
  {"--port",       "42000"},
  {"--http",       "8420"},
  {"--open",       DEV_OFF},
  {"--peer",       NULL},
  {"--mine",       NULL},
  {"--threads",    "1"},
  {"--instant",    DEV_OFF},
  {"--no-instant", DEV_OFF},
  {"--bg-mine",    DEV_OFF},
  {"--mine-init",  "0"},
  {NULL,           NULL},
};

static DevOpt* dev_opt_find(const char* name) {
  DevOpt* o = DEV_OPTS;
  while (o->name && strcmp(o->name, name)) o++;
  return o;
}

static const char* dev_opt_text(const char* name) {
  return dev_opt_find(name)->value;
}

static u64 dev_opt_numb(const char* name) {
  return strtoull(dev_opt_text(name), NULL, 10);
}

static DevArgs dev_args_read(int argc, char** argv) {
  DevArgs a = {0};
  a.word = malloc((size_t)argc * sizeof *a.word);
  a.peer = malloc((size_t)argc * sizeof *a.peer);
  for (int i = 1; i < argc; i++) {
    DevOpt* o = dev_opt_find(argv[i]);
    if (strncmp(argv[i], "--", 2)) {
      a.word[a.size++] = argv[i];
    } else if (!o->name) {
      die("unknown option %s", argv[i]);
    } else if (o->value == DEV_OFF) {
      o->value = DEV_ON;
    } else {
      o->value = ++i < argc ? argv[i] : "";
    }
    if (o == dev_opt_find("--peer")) {
      a.peer[a.peers++] = o->value;
    }
  }
  return a;
}

// Network Init (defaults to difficulty level 1 for instant local dev)
// ---------------------------------------------------------------------

static u32 dev_network_read(const char* text, u64 size, const char* end,
                            u64* start, u32* level) {
  char  same[64];
  char* colon;
  *start = strtoull(text, &colon, 10);
  *level = *colon == ':' ? (u32)strtoull(colon + 1, NULL, 10) : 0;
  u64 length = (u64)snprintf(same, sizeof same, "%llu:%u%s",
                             (unsigned long long)*start, *level, end);
  return length == size && !memcmp(same, text, size);
}

static void dev_node_network(void) {
  const char* dir = dev_opt_text("--dir");
  const char* net = dev_opt_text("--net");
  char path[1024];
  char text[64] = "";
  u64  start    = time_now() > 2 ? time_now() - 2 : 0;
  u32  level    = 1;
  if (net && !dev_network_read(net, strlen(net), "", &start, &level)) {
    die("--net takes a network: START:LEVEL");
  }
  snprintf(path, sizeof path, "%s/net", dir);
  FILE* f = fopen(path, "r");
  if (f) {
    u64 size = fread(text, 1, sizeof text - 1, f);
    fclose(f);
    if (!dev_network_read(text, size, "\n", &START, &LEVEL)) {
      die("the directory's net file is not a network");
    }
    if (net && (START != start || LEVEL != level)) {
      die("the directory is of the network %llu:%u",
          (unsigned long long)START, LEVEL);
    }
  } else {
    START = start;
    LEVEL = level;
    f     = fopen(path, "w");
    if (!f) die("cannot write %s", path);
    fprintf(f, "%llu:%u\n", (unsigned long long)START, LEVEL);
    fclose(f);
  }
}

// What became of the Txs
// -----------------------

// A Tx of a block of the tree: its hash, the block's place, which of the
// block's Txs it is, and why it failed (empty: it ran).
typedef struct {
  Hash hash;
  u32  place;
  u32  index;
  char why[160];
} DevDone;

// The last DEV_DONE of them, in a ring (DEV_COUNT: all ever kept), and the
// best block up to which they are kept. A best block that comes of more than
// DEV_BACK new blocks (a start on a long chain, a long sync) keeps the last
// DEV_BACK alone.
#define DEV_DONE 4096
#define DEV_BACK 64
static DevDone DEV_RING[DEV_DONE];
static u64     DEV_COUNT;
static u32     DEV_SEEN = NOWHERE;

// Whether the block at `place` is on the best line.
static u32 dev_on_line(Chain* c, u32 place) {
  u64 height = c->links[place].height;
  return c->best != NOWHERE && height <= c->links[c->best].height
      && c->line[height] == place;
}

// What is kept of the Tx `index` of the block at `place`, the newest: NULL
// if nothing.
static const DevDone* dev_done_at(u32 place, u32 index) {
  for (u64 i = DEV_COUNT; i && DEV_COUNT - i < DEV_DONE; i--) {
    const DevDone* d = &DEV_RING[(i - 1) % DEV_DONE];
    if (d->place == place && d->index == index) {
      return d;
    }
  }
  return NULL;
}

// Runs the Txs of the block at `place` on the state before it, and keeps
// what each said. The state then stands after the block's parent.
static void dev_replay(Chain* c, u32 place) {
  Link* l = &c->links[place];
  Block b = chain_block(c, place);
  chain_stand(c, l->prev);
  Val  root = c->root;
  Mark mark = book_mark();
  for (u64 i = 0; i < b.count; i++) {
    DevDone* d = &DEV_RING[DEV_COUNT++ % DEV_DONE];
    Hash     key;
    *d = (DevDone){b.txns[i].hash, place, (u32)i, ""};
    if (!tx_open(&b.txns[i], &key)
        || !tx_apply(&root, &b.txns[i], key, l->height, d->why)) {
      break;
    }
  }
  vm_undo(mark);
  block_free(&b);
}

// After the best block changed: keeps what the Txs of its line's new blocks
// said, oldest first, and builds the block being built anew.
static void dev_record(Node* n) {
  Chain* c = &n->chain;
  u32    todo[DEV_BACK];
  u32    size = 0;
  u32    ran  = 0;
  if (c->best == DEV_SEEN) {
    return;
  }
  // A block with no Tx has nothing to say; one whose parent's state is not
  // held now (a block from before the last sealed state that this run
  // started on) would take the chain's replay from far back, and is left:
  // what its Txs said is not known.
  for (u32 at = c->best; at != NOWHERE && at != DEV_SEEN && size < DEV_BACK;
       at = c->links[at].prev) {
    u32    prev = c->links[at].prev;
    Reader r    = chain_bytes(c, c->links[at].lies);
    if (r.size > BLOCK_BYTES && (prev == NOWHERE || chain_step(c, prev))) {
      todo[size++] = at;
    }
  }
  while (size--) {
    dev_replay(c, todo[size]);
    ran = 1;
  }
  DEV_SEEN = c->best;
  if (ran) {
    chain_stand(c, c->best);
    node_fill(n, c->best);
  }
}

// Synchronous Instant Mining
// --------------------------

static u32 INSTANT_MODE = 1;

// Builds a block that pays `mine_addr`, with what the pool has, finds its
// nonce and takes it: the new height.
static u64 dev_mine_one(Node* n, Hash mine_addr) {
  Hash saved_mine   = n->mine;
  u32  saved_mining = n->mining;
  n->mine   = mine_addr;
  n->mining = 1;

  node_fill(n, n->chain.best);

  u64 nonc = 0;
  while (!diff_meets(n->diff, hash_with(n->core, nonc))) {
    nonc++;
  }
  memcpy(n->block.data + 40, &nonc, 8);
  Bytes copy = {0};
  bytes_push(&copy, n->block.data, n->block.size);
  node_block(n, copy.data, copy.size, NULL);
  bytes_free(&copy);

  u32 other = !hash_same(saved_mine, mine_addr) || !saved_mining;
  n->mine   = saved_mine;
  n->mining = saved_mining;
  if (other) {
    node_fill(n, n->chain.best);
  }
  return node_height(n);
}

static void dev_drain_pool(Node* n) {
  if (!INSTANT_MODE || !n->mining) return;
  for (u32 iter = 0; iter < 32 && n->pool_size > 0; iter++) {
    u64 prev_h = node_height(n);
    u64 new_h  = dev_mine_one(n, n->mine);
    if (new_h <= prev_h) break;
    Reader r = chain_bytes(&n->chain, n->chain.links[n->chain.best].lies);
    if (r.size <= BLOCK_BYTES) break;
  }
}

// JSON, as the node's HTTP API gave it
// ------------------------------------

// A Tx; `why` (NULL: it has not run, or what it said is not kept) and
// `height` (under 0: in no block) say what became of it.
static void dev_json_tx(Bytes* b, const Tx* tx, const char* why, int height) {
  bytes_print(b, "{\"hash\":\"%s\",\"from\":\"%s\",\"next\":\"%s\",",
              hash_text(tx->hash), hash_text(tx->from), hash_text(tx->next));
  bytes_print(b, "\"fees\":%llu,\"work\":%llu,\"size\":%llu,\"bytes\":%llu,",
              tx->fees, tx->work, tx->size, tx_bytes(tx));
  if (height >= 0) {
    bytes_print(b, "\"height\":%d,", height);
  }
  if (why) {
    json_text(b, "why", why, strlen(why));
  }
  json_text(b, "body", (const char*)tx->body, tx->body_size);
  json_close(b, '}');
}

// A block; `whole`: with its Txs, each with what it said if that is kept
// and the block is on the best line.
static void dev_json_block(Bytes* b, Chain* c, u32 place, u32 whole) {
  Link* l    = &c->links[place];
  Block full = chain_block(c, place);
  u64   time = l->prev == NOWHERE ? START : c->links[l->prev].time;
  Diff  diff = diff_at(l->height, time);
  u32   line = dev_on_line(c, place);
  bytes_print(b, "{\"height\":%llu,\"hash\":\"%s\",\"prev\":\"%s\",",
              l->height, hash_text(l->hash), hash_text(full.prev));
  bytes_print(b, "\"time\":%llu,\"nonc\":\"%llu\",", l->time, full.nonc);
  bytes_print(b, "\"mine\":\"%s\",\"count\":%llu,",
              hash_text(full.mine), full.count);
  bytes_print(b, "\"bytes\":%llu,\"difficulty\":%.0f,\"reward\":%llu,",
              full.size, (double)diff_work(diff), block_reward(l->height));
  bytes_print(b, "\"bad\":%u,\"line\":%u,", l->bad, line);
  if (whole) {
    bytes_print(b, "\"txns\":[");
    for (u64 i = 0; i < full.count; i++) {
      const DevDone* d = line ? dev_done_at(place, (u32)i) : NULL;
      dev_json_tx(b, &full.txns[i], d ? d->why : NULL, -1);
      bytes_print(b, ",");
    }
    json_close(b, ']');
  }
  json_close(b, '}');
  block_free(&full);
}

static u32 dev_http_info(Node* n, Bytes* b, const char* name) {
  Chain* c = &n->chain;
  bytes_print(b, "{\"start\":%llu,\"level\":%u,\"clock\":%llu,",
              START, LEVEL, time_now());
  bytes_print(b, "\"blocks\":%u,\"book\":%u,\"pool\":%u,\"peers\":%u,",
              c->size, BOOK_LEN, n->pool_size, n->net.size);
  bytes_print(b, "\"mining\":%u,\"mine\":\"%s\",\"port\":%llu,", n->mining,
              hash_text(n->mine), n->net.port);
  if (c->best != NOWHERE) {
    bytes_print(b, "\"best\":");
    dev_json_block(b, c, c->best, 0);
  }
  json_close(b, '}');
  return 1;
}

static u32 dev_http_block(Node* n, Bytes* b, const char* name) {
  Hash hash;
  u32  place = hash_read(name, &hash) ? chain_find(&n->chain, hash) : NOWHERE;
  if (place == NOWHERE) {
    return 0;
  }
  dev_json_block(b, &n->chain, place, 1);
  return 1;
}

// A Tx of the pool, or of a block of the best line whose Txs are kept.
static u32 dev_http_tx(Node* n, Bytes* b, const char* name) {
  Chain* c = &n->chain;
  Hash   hash;
  if (!hash_read(name, &hash)) {
    return 0;
  }
  for (u32 i = 0; i < n->pool_size; i++) {
    if (hash_same(n->pool[i].tx.hash, hash)) {
      dev_json_tx(b, &n->pool[i].tx, NULL, -1);
      return 1;
    }
  }
  for (u64 i = DEV_COUNT; i && DEV_COUNT - i < DEV_DONE; i--) {
    const DevDone* d = &DEV_RING[(i - 1) % DEV_DONE];
    if (hash_same(d->hash, hash) && dev_on_line(c, d->place)) {
      Block full = chain_block(c, d->place);
      dev_json_tx(b, &full.txns[d->index], d->why,
                  (int)c->links[d->place].height);
      block_free(&full);
      return 1;
    }
  }
  return 0;
}

// The best line's last Txs that are kept, newest first: HTTP_PAGE at most.
static u32 dev_http_txs(Node* n, Bytes* b, const char* name) {
  Chain* c    = &n->chain;
  u32    left = HTTP_PAGE;
  bytes_print(b, "[");
  for (u64 i = DEV_COUNT; left && i && DEV_COUNT - i < DEV_DONE; i--) {
    const DevDone* d = &DEV_RING[(i - 1) % DEV_DONE];
    if (dev_on_line(c, d->place) && dev_done_at(d->place, d->index) == d) {
      Block full = chain_block(c, d->place);
      dev_json_tx(b, &full.txns[d->index], d->why,
                  (int)c->links[d->place].height);
      bytes_print(b, ",");
      block_free(&full);
      left--;
    }
  }
  json_close(b, ']');
  return 1;
}

// An entry: a contract with its state, and the cells of it.
static u32 dev_http_entry(Node* n, Bytes* b, const char* name) {
  static char text[1 << 16];
  Hash addr;
  if (!hash_read(name, &addr)) {
    return 0;
  }
  Entry e = state_get(chain_root(&n->chain), addr);
  bytes_print(b, "{\"addr\":\"%s\",\"coin\":%llu,", hash_text(addr), e.coin);
  if (e.kind == USER) {
    bytes_print(b, "\"kind\":\"account\",\"key\":\"%s\"", hash_text(e.key));
  } else if (e.kind == CONT) {
    u32 stat = type_stat(e.main);
    sim_val_text(e.stat, stat, text, sizeof text);
    bytes_print(b, "\"kind\":\"contract\",\"main\":%llu,\"cells\":%llu,",
                e.main, sim_val_cells(e.stat, stat));
    json_text(b, "stat", text, strlen(text));
  } else {
    bytes_print(b, "\"kind\":\"none\"");
  }
  json_close(b, '}');
  return 1;
}

// A wallet's Tx: whether it joined the pool, and why not, or that it
// waits for the next block.
static u32 dev_http_post(Node* n, Bytes* b, const char* hex) {
  u64 size = strlen(hex);
  u8* data = malloc(size / 2 + 1);
  u32 ok   = size % 2 == 0 && hex_read(hex, data, size / 2);
  if (!ok) {
    snprintf(n->why, sizeof n->why, "not hex");
  }
  ok = ok && node_tx(n, data, size / 2, NULL);
  bytes_print(b, "{\"ok\":%u,", ok);
  if (ok) {
    bytes_print(b, "\"hash\":\"%s\",", hash_text(hash_of(data, size / 2)));
  }
  json_text(b, "why", n->why, strlen(n->why));
  json_close(b, '}');
  free(data);
  return 1;
}

// Loads a file as a Defn would after the best block, says the numbers that
// its definitions would take now and the cells of size that its Defn pays,
// and forgets it.
static u32 dev_http_check(Node* n, Bytes* b, const char* text) {
  chain_stand(&n->chain, n->chain.best);
  Mark mark = book_mark();
  u32  ok   = vm_keep(text);
  bytes_print(b, "{\"ok\":%u,\"from\":%u,\"size\":%u,\"cells\":%llu,", ok,
              mark.book, BOOK_LEN - mark.book,
              defn_cells((strlen(text) + 7) / 8, mark));
  json_names(b, mark.book, BOOK_LEN - mark.book);
  json_text(b, "why", ok ? "" : WHY, ok ? 0 : strlen(WHY));
  json_close(b, '}');
  vm_undo(mark);
  node_fill(n, n->chain.best);
  return 1;
}

// Dry-Run Execution (POST /simulate)
// ----------------------------------

static u32 query_param(const char* query, const char* key, char* out, u64 out_cap) {
  if (!query || *query != '?') return 0;
  u64 klen = strlen(key);
  const char* p = query + 1;
  while (*p) {
    const char* amp = strchr(p, '&');
    u64 seg = amp ? (u64)(amp - p) : strlen(p);
    if (seg > klen + 1 && !strncmp(p, key, klen) && p[klen] == '=') {
      u64 vlen = seg - (klen + 1);
      if (vlen >= out_cap) vlen = out_cap - 1;
      memcpy(out, p + klen + 1, vlen);
      out[vlen] = 0;
      return 1;
    }
    if (!amp) break;
    p = amp + 1;
  }
  return 0;
}

// Runs a body as a Tx of `from` would run after the best block (sim_exec.h,
// which follows the chain's tx_apply), and leaves nothing of it.
static u32 dev_http_simulate(Node* n, Bytes* b, const char* query, const char* body) {
  char param[128];
  Hash from = {{0}};
  u64  work = 33554432;
  u64  size = 0;

  if (query_param(query, "from", param, sizeof param) && !hash_read(param, &from)) {
    bytes_print(b, "{\"ok\":0,\"why\":\"bad from addr\"}");
    return 1;
  }
  if (query_param(query, "work", param, sizeof param)) {
    work = strtoull(param, NULL, 10);
  }
  if (query_param(query, "size", param, sizeof param)) {
    size = strtoull(param, NULL, 10);
  }

  // The state as it is after the best block, without the block being built.
  chain_stand(&n->chain, n->chain.best);
  Val       root = chain_root(&n->chain);
  SimResult res;
  sim_exec_body(&root, from, node_height(n), body, work, size, 0, &res);
  node_fill(n, n->chain.best);

  bytes_print(b, "{\"ok\":%u,\"work_used\":%llu,"
                 "\"cells_delta\":%lld,\"why\":\"",
              res.ok, (unsigned long long)res.work_used,
              (long long)res.cells_delta);
  sim_quote(b, res.why, strlen(res.why));
  bytes_push(b, "\"", 1);
  if (res.ok) {
    bytes_print(b, ",\"retr\":\"");
    sim_quote(b, res.retr_text, strlen(res.retr_text));
    bytes_print(b, "\",\"retr_u64s\":[");
    for (u64 i = 0; i < res.retr_count; i++) {
      if (i) bytes_print(b, ",");
      bytes_print(b, "\"%llu\"", (unsigned long long)res.retr_u64s[i]);
    }
    bytes_print(b, "]");
  }
  bytes_print(b, "}");
  sim_result_free(&res);
  return 1;
}

static u32 dev_http_mine(Node* n, Bytes* b, const char* query) {
  char param[128];
  u64  count = 1;
  Hash to    = n->mine;
  if (query_param(query, "n", param, sizeof param)) {
    count = strtoull(param, NULL, 10);
    if (count < 1) count = 1;
    if (count > 64) count = 64;
  }
  if (query_param(query, "to", param, sizeof param) && !hash_read(param, &to)) {
    bytes_print(b, "{\"ok\":0,\"why\":\"bad to addr\"}");
    return 1;
  }
  if (hash_zero(to)) {
    bytes_print(b, "{\"ok\":0,\"why\":\"no miner address configured\"}");
    return 1;
  }
  for (u64 i = 0; i < count; i++) {
    dev_mine_one(n, to);
  }
  bytes_print(b, "{\"ok\":1,\"mined\":%llu,\"height\":%llu}",
              (unsigned long long)count, (unsigned long long)node_height(n));
  return 1;
}

// Dev HTTP Dispatch (the devnode's own JSON routes, then the explorer's)
// ----------------------------------------------------------------------

static const Route DEV_ROUTES[] = {
  {"GET /info ",   dev_http_info},
  {"GET /block/",  dev_http_block},
  {"GET /tx/",     dev_http_tx},
  {"GET /txs ",    dev_http_txs},
  {"GET /entry/",  dev_http_entry},
  {"POST /check ", dev_http_check},
  {NULL,           NULL},
};

// The query of a request line after its first `skip` bytes ("?a=b"), or "".
static void dev_query(const char* text, u64 skip, char* query, u64 room) {
  query[0] = 0;
  if (text[skip] == '?') {
    const char* sp = strchr(text + skip, ' ');
    u64 qlen = sp ? (u64)(sp - (text + skip)) : 0;
    if (qlen >= room) qlen = room - 1;
    memcpy(query, text + skip, qlen);
    query[qlen] = 0;
  }
}

static void dev_http_answer(Node* n, Conn* c) {
  Bytes out   = {0};
  char* text  = (char*)c->in.data;
  char* name  = strstr(text, "\r\n\r\n") + 4;
  u32   ok    = 0;
  u32   is_page = 0;
  char  query[256];

  dev_record(n);
  if (!strncmp(text, "POST /simulate", 14) && (text[14] == ' ' || text[14] == '?')) {
    dev_query(text, 14, query, sizeof query);
    ok = dev_http_simulate(n, &out, query, name);
  } else if (!strncmp(text, "POST /dev/mine", 14) && (text[14] == ' ' || text[14] == '?')) {
    dev_query(text, 14, query, sizeof query);
    ok = dev_http_mine(n, &out, query);
  } else if (!strncmp(text, "POST /tx ", 9)) {
    ok = dev_http_post(n, &out, name);
    if (INSTANT_MODE && n->mining && n->stale) {
      dev_drain_pool(n);
    }
  } else {
    const Route* r = http_route(DEV_ROUTES, text);
    r = r->line ? r : http_route(EXPLORE, text);
    if (r->line && *text == 'G') {
      name = text + strlen(r->line);
      name[strcspn(name, " \r")] = 0;
    }
    is_page = r->line && r->serve == http_page;
    ok      = r->line && r->serve(n, &out, name);
  }
  dev_record(n);

  if (!ok) {
    bytes_print(&out, "{\"why\":\"not found\"}");
  }
  bytes_print(&c->out,
              "HTTP/1.1 %s\r\nContent-Type: %s; charset=utf-8\r\n"
              "Content-Length: %llu\r\nConnection: close\r\n\r\n",
              ok ? "200 OK" : "404 Not Found",
              is_page ? "text/html" : "application/json",
              (unsigned long long)out.size);
  bytes_push(&c->out, out.data, out.size);
  bytes_free(&out);
}

// The explorer's http_serve, with the devnode's answers: reads, answers and
// writes what is ready; closes a connection that is answered, ended or sent
// too much; takes a new one in a free place, else in that of the one
// accepted longest ago.
static void dev_http_serve(Node* n, fd_set* reads, fd_set* writes) {
  static u64 born;
  u32        at = 0;
  for (u32 i = 0; i < 16; i++) {
    Conn* c   = &CONNS[i];
    u32   end = 0;
    if (c->sock >= 0 && FD_ISSET(c->sock, writes)) {
      end = !conn_write(c) || !c->out.size;
    } else if (c->sock >= 0 && FD_ISSET(c->sock, reads)) {
      end = !conn_read(c, 1 << 16) || c->in.size == 1 << 16;
      bytes_push(&c->in, "", 1);
      c->in.size--;
      if (!end && http_whole((char*)c->in.data, c->in.size)) {
        dev_http_answer(n, c);
      }
    }
    if (end) {
      conn_shut(c);
    }
    at = CONNS[at].sock < 0 ? at
       : c->sock < 0 || BORN[i] < BORN[at] ? i : at;
  }
  int sock = FD_ISSET(n->http, reads) ? accept(n->http, NULL, NULL) : -1;
  if (sock >= 0) {
    conn_shut(&CONNS[at]);
    CONNS[at] = conn_make(sock);
    BORN[at]  = ++born;
  }
}

// Main Loop
// ---------

static int dev_main(int argc, char** argv) {
  static Node n;
  DevArgs a = dev_args_read(argc, argv);
  const char* dir  = dev_opt_text("--dir");
  const char* mine = dev_opt_text("--mine");
  u32  http      = port_read(dev_opt_text("--http"));
  u32  port      = port_read(dev_opt_text("--port"));
  u64  mine_init = dev_opt_numb("--mine-init");
  u32  bg_mine   = dev_opt_text("--bg-mine") == DEV_ON;
  INSTANT_MODE   = dev_opt_text("--no-instant") != DEV_ON;

  for (u32 i = 0; i < a.peers; i++) {
    if (i == DIALS) die("more than %u peers", DIALS);
    // An address is given in numbers (a.b.c.d:port): the chain looks no name up.
    if (!addr_read(a.peer[i], &n.fixed[i])) die("no such peer: %s", a.peer[i]);
    n.fixeds++;
  }
  if (mine && !hash_read(mine, &n.mine)) {
    die("--mine takes an address: 64 hex digits");
  }
  n.mining = mine != NULL;
  // The chain mines in its node's own loop (node_mine): no thread does, and
  // --threads is taken and not used.
  u32 mines = n.mining && (!INSTANT_MODE || bg_mine);

  mkdir(dir, 0755);
  dev_node_network();
  vm_init();
  chain_init(&n.chain, dir);
  net_init(&n.net, port);
  signal(SIGPIPE, SIG_IGN);

  if (mine && mine_init > 0) {
    while (node_height(&n) < mine_init) {
      dev_mine_one(&n, n.mine);
    }
  }

  printf("devnode network %llu:%u, %llu blocks, TCP %u, explorer http://%s:%u/ (instant=%u)\n",
         (unsigned long long)START, LEVEL, (unsigned long long)node_height(&n),
         port, "127.0.0.1", http, INSTANT_MODE);
  http_init(&n, http, dev_opt_text("--open") == DEV_ON);
  fflush(stdout);

  node_fill(&n, n.chain.best);
  dev_record(&n);
  for (u64 last = 0;;) {
    fd_set reads;
    fd_set writes;
    int    top = 0;
    // kindelia.c's loop does not wait while it mines, and keeps a core busy. A
    // test node that mines only when asked waits up to 10 ms instead, so an
    // idle one costs no CPU.
    struct timeval wait = {0, mines ? 0 : 10000};
    FD_ZERO(&reads);
    FD_ZERO(&writes);
    node_wait(&n, &reads, &writes, &top);
    http_wait(&n, &reads, &writes, &top);
    if (select(top + 1, &reads, &writes, NULL, &wait) < 0) {
      FD_ZERO(&reads);
      FD_ZERO(&writes);
    }
    node_talk(&n, &reads, &writes);
    if (INSTANT_MODE && n.mining && n.stale) {
      dev_drain_pool(&n);
    }
    dev_record(&n);
    dev_http_serve(&n, &reads, &writes);
    if (mines) {
      node_mine(&n);
    }
    if (time_now() != last) {
      last = time_now();
      node_tick(&n);
    }
  }
  return 0;
}

// The process runs on the stack of NanoBend's loads (stack_main), as the
// chain's own does.
typedef struct {
  int    argc;
  char** argv;
  int    rc;
} DevMain;

static void* dev_main_work(void* arg) {
  DevMain* m = arg;
  m->rc = dev_main(m->argc, m->argv);
  return NULL;
}

int main(int argc, char** argv) {
  DevMain m = {argc, argv, 1};
  stack_main(dev_main_work, &m);
  return m.rc;
}
