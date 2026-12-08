// Kindelia DevNode — Instant-Block Local Devnet & Dry-Run RPC Node
//
// Compiles directly against ../kindelia-chain/clang/ WITHOUT modifying a single
// file inside kindelia-chain/.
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
//     returning { ok, retr, retr_u64s, work_used, cold_work, effective_work,
//     cells_delta, why }.
//   - POST /dev/mine[?n=<count>&to=<64-hex>]: mines N blocks synchronously.

#define _GNU_SOURCE
#include <arpa/inet.h>
#include <ctype.h>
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
#include "http.c"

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

// Synchronous Instant Mining
// --------------------------

static u32 INSTANT_MODE = 1;

static u64 dev_mine_one(Node* n, Hash mine_addr) {
  Hash saved_mine   = n->mine;
  u32  saved_mining = n->mining;
  n->mine   = mine_addr;
  n->mining = 1;

  node_fill(n, n->chain.best);

  u64 nonc = 0;
  while (!diff_meets(n->job.diff, core_hash(n->job.core, nonc))) {
    nonc++;
  }
  memcpy(n->block.data + 40, &nonc, 8);
  Bytes copy = {0};
  bytes_push(&copy, n->block.data, n->block.size);
  node_block(n, copy.data, copy.size, NULL);
  bytes_free(&copy);

  n->mine   = saved_mine;
  n->mining = saved_mining;
  return node_height(n);
}

static void dev_drain_pool(Node* n) {
  if (!INSTANT_MODE || !n->mining) return;
  for (u32 iter = 0; iter < 32 && n->pool_size > 0; iter++) {
    u64 prev_h = node_height(n);
    u64 new_h  = dev_mine_one(n, n->mine);
    if (new_h <= prev_h) break;
    Near* near = &n->chain.near[(new_h - 1) % KEEP];
    if (near->block.count == 0) break;
  }
}

// Dry-Run Execution (POST /simulate)
// ----------------------------------

static u32 dev_exec_loop(Exec* e, Val io, Val* retr_out) {
  for (;;) {
    Call* c = &e->calls[e->depth - 1];
    Val   actn;
    Val   stat;
    Val   answer;
    if (val_side(&io, c->retn)) {
      val_open(io, &actn, &c->stat);
      u32 way = exec_actn(e, actn, &answer);
      if (way == FAIL) return 0;
      if (way == CALLED) {
        io = answer;
        continue;
      }
    } else {
      val_open(io, &stat, &answer);
      if (e->depth == 1) {
        if (retr_out) *retr_out = answer;
        return 1;
      }
      state_put(e->root, c->self, (Entry){CONT, {{0}}, c->coin, c->main, stat});
      e->depth--;
    }
    c = &e->calls[e->depth - 1];
    if (!exec_call(e, c, c->stat, 0, answer, &io)) return 0;
  }
}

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

  // Ensure chain state stands cleanly at best tip.
  chain_stand(&n->chain, n->chain.best);
  Val  base_root    = val_hold(chain_root(&n->chain));
  u64  cells_before = val_size(base_root);
  Val  next         = base_root;
  Mark mark         = book_mark();

  u64   body_len = strlen(body);
  u64   tx_bytes = TX_BYTES + body_len;
  char* copy     = malloc(body_len + 1);
  memcpy(copy, body, body_len + 1);

  u8* entry = NULL;
  Def last  = {0};
  u32 stat  = 0;
  Val io    = 0;
  Val retr  = 0;
  Exec e = {&next, node_height(n), work, 0, malloc(4 * sizeof(Call)), 1, 4, NULL, {0}};

  FUEL = LEFT = work;
  u32 ok = body_load(copy, &entry, &last);
  e.work = FUEL;
  if (!ok) {
    exec_fail(&e, "body: %s", WHY);
  } else if (!entry || !def_main(last, &stat) || TYPES[stat].tag != SUM
             || TYPES[TYPES[stat].a].tag != TOP) {
    ok = 0;
    exec_fail(&e, "body: its last definition is not a main");
  }
  if (ok) {
    MET        = 0;
    e.entry    = entry;
    e.calls[0] = (Call){from, from, last.ret, 0, 0, 0};
    ok = exec_call(&e, e.calls, val_sign(UNIT, TYPES[stat].a, 0), 0,
                   data_val(NULL, 0), &io)
      && dev_exec_loop(&e, io, &retr);
  }

  static char retr_text[1 << 16];
  u64  u64_cap = 16, u64_len = 0;
  u64* u64s = malloc(u64_cap * sizeof(u64));
  u64  work_used = 0, cold_work = 0, effective_work = 0;
  int64_t cells_delta = 0;

  if (ok) {
    // Capture retr BEFORE val_keep() because val_keep() runs heap_back().
    val_text(retr, TYPE_DATA, retr_text, sizeof retr_text);
    Val cur = retr;
    while (val_side(&cur, TYPE_DATA)) {
      u64 num = val_fst(cur);
      cur     = val_snd(cur);
      if (u64_len == u64_cap) {
        u64_cap *= 2;
        u64s = realloc(u64s, u64_cap * sizeof(u64));
      }
      u64s[u64_len++] = num;
    }

    FUEL = e.work;
    if (!val_pay(next, TYPE_MAP)) {
      ok = 0;
      e.work = FUEL;
      heap_back();
      exec_fail(&e, "%s", WHY);
      vm_undo(mark);
    } else {
      e.work         = FUEL;
      work_used      = work >= e.work ? work - e.work : work;
      cold_work      = work >= LEFT   ? work - LEFT   : work;
      effective_work = work_used > cold_work ? work_used : cold_work;
      u64 kept_cells = val_keep(&next, TYPE_MAP); // Also calls heap_back().
      u64 cells_after = kept_cells + e.code;
      cells_delta = (int64_t)cells_after - (int64_t)cells_before;
      if (size > 0 && (size < tx_bytes
                       || cells_after > cells_before + (size - tx_bytes) / 16)) {
        ok = 0;
        exec_fail(&e, "out of size");
      }
      val_lose(next);
      vm_undo(mark);
    }
  } else {
    work_used      = work >= e.work ? work - e.work : work;
    cold_work      = work >= LEFT   ? work - LEFT   : work;
    effective_work = work_used > cold_work ? work_used : cold_work;
    heap_back();
    vm_undo(mark);
  }
  val_lose(base_root);

  if (n->mining && !INSTANT_MODE) {
    node_fill(n, n->chain.best);
  }

  bytes_print(b, "{\"ok\":%u,\"work_used\":%llu,\"cold_work\":%llu,"
                 "\"effective_work\":%llu,\"cells_delta\":%lld,\"why\":",
              ok, (unsigned long long)work_used,
              (unsigned long long)cold_work,
              (unsigned long long)effective_work,
              (long long)cells_delta);
  bytes_push(b, "\"", 1);
  bytes_quote(b, e.why, strlen(e.why));
  bytes_push(b, "\"", 1);
  if (ok) {
    bytes_print(b, ",\"retr\":\"");
    bytes_quote(b, retr_text, strlen(retr_text));
    bytes_print(b, "\",\"retr_u64s\":[");
    for (u64 i = 0; i < u64_len; i++) {
      if (i) bytes_print(b, ",");
      bytes_print(b, "\"%llu\"", (unsigned long long)u64s[i]);
    }
    bytes_print(b, "]");
  }
  bytes_print(b, "}");

  free(u64s);
  free(e.calls);
  free(copy);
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

// Dev HTTP Dispatch (wraps http.c routes + adds /simulate, /dev/mine, instant POST /tx)
// ------------------------------------------------------------------------------------

static void dev_http_answer(Node* n, Conn* c) {
  Bytes out   = {0};
  char* text  = c->text;
  char* body  = strstr(text, "\r\n\r\n");
  char* name  = body ? body + 4 : text + strlen(text);
  u32   ok    = 0;
  u32   is_page = 0;

  if (!strncmp(text, "POST /simulate", 14) && (text[14] == ' ' || text[14] == '?')) {
    char query[256] = "";
    if (text[14] == '?') {
      const char* sp = strchr(text + 14, ' ');
      u64 qlen = sp ? (u64)(sp - (text + 14)) : 0;
      if (qlen >= sizeof query) qlen = sizeof query - 1;
      memcpy(query, text + 14, qlen);
      query[qlen] = 0;
    }
    ok = dev_http_simulate(n, &out, query, name);
  } else if (!strncmp(text, "POST /dev/mine", 14) && (text[14] == ' ' || text[14] == '?')) {
    char query[256] = "";
    if (text[14] == '?') {
      const char* sp = strchr(text + 14, ' ');
      u64 qlen = sp ? (u64)(sp - (text + 14)) : 0;
      if (qlen >= sizeof query) qlen = sizeof query - 1;
      memcpy(query, text + 14, qlen);
      query[qlen] = 0;
    }
    ok = dev_http_mine(n, &out, query);
  } else if (!strncmp(text, "POST /tx ", 9)) {
    ok = http_post(n, &out, name);
    if (INSTANT_MODE && n->mining && n->stale) {
      dev_drain_pool(n);
    }
  } else {
    const Route* r = ROUTES;
    while (r->line && strncmp(text, r->line, strlen(r->line))) {
      r++;
    }
    if (r->line && *text == 'G') {
      name = text + strlen(r->line);
      name[strcspn(name, " \r")] = 0;
    }
    is_page = r->line && r->serve == http_page;
    ok      = r->line && r->serve(n, &out, name);
  }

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

static void dev_http_serve(Node* n, fd_set* reads, fd_set* writes) {
  u64   now  = time_ms();
  Conn* spot = &CONNS[0];
  for (u32 i = 0; i < 16; i++) {
    Conn* c    = &CONNS[i];
    u64   room = sizeof c->text - 1 - c->size;
    if (c->open && FD_ISSET(c->sock, reads)) {
      ssize_t more = read(c->sock, c->text + c->size, room);
      c->size += more > 0 ? (u64)more : 0;
      c->text[c->size] = 0;
      if (more > 0 && http_whole(c->text, c->size)) {
        dev_http_answer(n, c);
      } else if (more <= 0 || (u64)more == room) {
        http_shut(c);
      }
    } else if (c->open && FD_ISSET(c->sock, writes)) {
      ssize_t more = write(c->sock, c->out.data + c->sent,
                           c->out.size - c->sent);
      c->sent += more > 0 ? (u64)more : 0;
      if (more <= 0 || c->sent == c->out.size) {
        http_shut(c);
      }
    } else if (c->open && now - c->since > HTTP_WAIT) {
      http_shut(c);
    }
    c->since = c->open ? c->since : 0;
    spot     = c->since < spot->since ? c : spot;
  }
  if (FD_ISSET(n->http, reads)) {
    int sock = accept(n->http, NULL, NULL);
    if (sock < 0) return;
    if (spot->open) http_shut(spot);
    fcntl(sock, F_SETFL, O_NONBLOCK);
    *spot = (Conn){.sock = sock, .open = 1, .since = now};
  }
}

// Main Loop
// ---------

int main(int argc, char** argv) {
  static Node n;
  DevArgs a = dev_args_read(argc, argv);
  const char* dir  = dev_opt_text("--dir");
  const char* mine = dev_opt_text("--mine");
  u64  http      = port_read(dev_opt_text("--http"));
  u32  port      = port_read(dev_opt_text("--port"));
  u64  mine_init = dev_opt_numb("--mine-init");
  u32  bg_mine   = dev_opt_text("--bg-mine") == DEV_ON;
  INSTANT_MODE   = dev_opt_text("--no-instant") != DEV_ON;

  Addr addr = {0};
  int  yes  = 1;
  mkdir(dir, 0755);
  dev_node_network();
  vm_init();
  chain_init(&n.chain, dir);
  net_init(&n.net, port);
  for (u32 i = 0; i < a.peers; i++) {
    if (!addr_read(a.peer[i], &addr)) die("no such peer: %s", a.peer[i]);
    if (!net_peer(&n.net, addr, 1))  die("no place for the peer %s", a.peer[i]);
    node_hello(&n, addr, 0, 1);
  }
  n.http = socket(AF_INET, SOCK_STREAM, 0);
  memset(&addr, 0, sizeof addr);
  addr.sin_family      = AF_INET;
  addr.sin_port        = htons((uint16_t)http);
  addr.sin_addr.s_addr = dev_opt_text("--open") == DEV_ON ? htonl(INADDR_ANY)
                                                          : htonl(INADDR_LOOPBACK);
  setsockopt(n.http, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof yes);
  if (bind(n.http, (struct sockaddr*)&addr, sizeof addr) || listen(n.http, 64)) {
    die("cannot listen on TCP port %llu", (unsigned long long)http);
  }
  pthread_mutex_init(&n.job.lock, NULL);
  if (pipe(n.job.wake)) die("no pipe");
  if (mine) {
    if (!hash_read(mine, &n.mine)) {
      die("--mine takes an address: 64 hex digits");
    }
    n.mining = 1;
    if (!INSTANT_MODE || bg_mine) {
      for (u64 i = 0; i < dev_opt_numb("--threads"); i++) {
        pthread_t miner;
        pthread_create(&miner, NULL, job_mine, &n.job);
      }
    }
  }
  signal(SIGPIPE, SIG_IGN);

  if (mine && mine_init > 0) {
    while (node_height(&n) < mine_init) {
      dev_mine_one(&n, n.mine);
    }
  }

  printf("devnode network %llu:%u, %llu blocks, UDP %u, explorer http://%s:%llu/ (instant=%u)\n",
         (unsigned long long)START, LEVEL, (unsigned long long)node_height(&n),
         port, "127.0.0.1", (unsigned long long)http, INSTANT_MODE);
  fflush(stdout);

  node_fill(&n, n.chain.best);
  for (u64 last = 0, left = 0;;) {
    fd_set fds;
    fd_set out;
    struct timeval wait = {0, left ? 0 : 100000};
    int top = n.net.sock > n.job.wake[0] ? n.net.sock : n.job.wake[0];
    FD_ZERO(&fds);
    FD_ZERO(&out);
    FD_SET(n.net.sock, &fds);
    FD_SET(n.job.wake[0], &fds);
    http_wait(&n, &fds, &out, &top);
    int woke = select(top + 1, &fds, &out, NULL, &wait);
    if (woke > 0) {
      if (FD_ISSET(n.job.wake[0], &fds)) {
        node_mined(&n);
      }
      for (u32 i = 0; FD_ISSET(n.net.sock, &fds) && i < 256; i++) {
        u8     kind;
        Addr   from;
        Reader r;
        if (!net_recv(&n.net, &kind, &from, &r)) break;
        node_hear(&n, kind, from, r);
      }
    }
    left = node_turn(&n);
    if (INSTANT_MODE && n.mining && n.stale) {
      dev_drain_pool(&n);
    }
    if (woke >= 0) {
      dev_http_serve(&n, &fds, &out);
    }
    if (time_now() != last) {
      last = time_now();
      node_tick(&n);
    }
  }
}
