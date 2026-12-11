// Kindelia Sim — Consensus-Exact Offline NanoBend Compiler, Checker & Stateful VM Runner
//
// Compiles directly against ../kindelia/clang/ WITHOUT modifying a single
// file inside kindelia/.
//
// Subcommands:
//   kindelia-sim check <file1.nb> [file2.nb ...]
//   kindelia-sim eval  <file1.nb> ... (--u64 EXPR | --data EXPR | --body FILE.nb) [--work N]
//   kindelia-sim session
//
// Session mode speaks line-delimited JSON (NDJSON) over stdin/stdout:
//   {"cmd":"fund","addr":"<64-hex>","coin":100000000}
//   {"cmd":"deploy","text":"..."} or {"cmd":"deploy","file":"..."}
//   {"cmd":"inst","from":"<64-hex>","main":N,"init":M,"salt":S,"args":[...],"work":W,"size":SZ}
//   {"cmd":"call","from":"<64-hex>","addr":"<64-hex>","coin":C,"args":[...],"work":W,"size":SZ}
//   {"cmd":"run","from":"<64-hex>","body":"...","work":W,"size":SZ,"commit":true}
//   {"cmd":"entry","addr":"<64-hex>"}
//   {"cmd":"height","set":H} or {"cmd":"height","add":N}
//   {"cmd":"snapshot"}
//   {"cmd":"revert","id":K}
//   {"cmd":"quit"}
//
// Follows the chain's tx_apply (exec.c): a run pays its account's walk and
// each first read of a kept page from its work, the account's own set is among
// the cells that it writes, and its work and size must be at least a Tx's
// (2^22 work; its bytes and 64 cells, when a size is given). `cells_delta` is
// the cells that the Tx writes, each 16 bytes of its size: the state is kept
// by appending, so a Tx pays what it writes, not what the state grew by.
// Where it departs from the chain: no signature and no fee, and a `from` that
// is no account still runs (a node refuses its Tx), so `eval` needs none.

#define _GNU_SOURCE
#include <ctype.h>
#include <errno.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "nanobend.c"
#include "bytes.c"
#include "hash.c"
#include "sign.c"
#include "vm.c"
#include "state.c"
#include "tx.c"
#include "exec.c"

#define SIM_BLOCK_SIZE ((u64)1 << 14)
#define SIM_BLOCK_WORK ((u64)1 << 25)
#define SIM_DEFAULT_WORK ((u64)33554432)
#define SIM_MAX_SNAPS 64

// Exact body wrapper used by `kindelia deploy` (for exact Tx byte accounting).
static const char* DEPLOY_BODY_HEAD =
  "S = ⊤ | ⊤;\n"
  "main : S & @0 & U64 & U64 & @1 → (S & @1) | (@2 & S) = λ! λ{\n"
  "  -: λ$ λ-x. +(";
static const char* DEPLOY_BODY_TAIL =
  ", +$);\n"
  "  +: λ$ λ-x. -(-$, -$);\n"
  "};\n";

// Sim wrapper that preserves `ans` returned by Send/Inst as Done(-$, ans).
static const char* SIM_BODY_HEAD =
  "S = ⊤ | ⊤;\n"
  "main : S & @0 & U64 & U64 & @1 → (S & @1) | (@2 & S) = λ! λ{\n"
  "  -: λ$ λ-x. +(";
static const char* SIM_BODY_TAIL =
  ", +$);\n"
  "  +: λ$ λ! λ-f. λ! λ-c. λ! λ-h. λans. -(-$, ans);\n"
  "};\n";

static double now_ms_f(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return (double)t.tv_sec * 1000.0 + (double)t.tv_nsec / 1e6;
}

// Values, read by hand and free of work (PAY is NULL outside a run)
// -----------------------------------------------------------------

// The text of v, of type t, in the `room` bytes at text: cut if longer. As the
// chain's explorer shows a value (explorer.c, val_show): FLOW holds what is
// left to print.
static void sim_val_text(Val v, u32 t, char* text, u64 room) {
  Val*  sp  = FLOW;
  Type* U   = TYPES;
  u64   len = 0;
  u64   max = room - 1;
#define SIM_PUT(c) do { if (len < max) text[len++] = (c); } while (0)
  for (;;) {
    if (len >= max) {
      break;
    }
    Type* T = &TYPES[t];
    if (T->tag == SUM) {
      do {
        v = val_boxed(v) ? val_at(v)[0] : v;
        t = v & 1 ? T->b : T->a;
        SIM_PUT("-+"[v & 1]);
        v = val_peel(v);
        v = TYPES[t].tag == U64 ? val_at(v)[0] : v;
        Type* S = T;
        T = U;
        U = S;
      } while (t == T - TYPES);
      continue;
    }
    if (T->tag == AND) {
      Val* cell = val_at(v);
      SIM_PUT('(');
      *sp++ = NIL;
      *sp++ = cell[1];
      *sp++ = T->b;
      v = cell[0];
      t = T->a;
      continue;
    }
    if (T->tag == U64) {
      char digits[24];
      snprintf(digits, sizeof digits, "%llu", v);
      for (char* d = digits; *d; d++) {
        SIM_PUT(*d);
      }
    } else {
      SIM_PUT('$');
    }
    u32 more = 0;
    while (sp != FLOW) {
      t = (u32)*--sp;
      if (t != NIL) {
        v = *--sp;
        SIM_PUT(',');
        more = 1;
        break;
      }
      SIM_PUT(')');
    }
    if (!more) {
      break;
    }
  }
#undef SIM_PUT
  text[len] = 0;
}

// The cells of v, of type t: each once for each path that reaches it, as a
// keep counts them (keep.c, val_keep).
static u64 sim_val_cells(Val v, u32 t) {
  u64  room  = 1024;
  u64  size  = 0;
  u64  cells = 0;
  u64* todo  = malloc(room * sizeof *todo);
  todo[size++] = v;
  todo[size++] = t;
  while (size) {
    u32 at = (u32)todo[--size];
    Val w  = todo[--size];
    u32 k  = NIL;
    u64 in = val_in(w, at, &k);
    if (!in) {
      continue;
    }
    Val* cell = HEAP + 2 * in;
    cells++;
    for (u32 i = 0; i < 2; i++) {
      u32 part = word_type(k, cell, i);
      if (part) {
        if (size + 2 > room) {
          room *= 2;
          todo  = realloc(todo, room * sizeof *todo);
        }
        todo[size++] = cell[i];
        todo[size++] = part;
      }
    }
  }
  free(todo);
  return cells;
}

// JSON Output Helpers
// -------------------

// Pushes text as the inside of a JSON string.
static void sim_quote(Bytes* b, const char* text, u64 size) {
  for (u64 i = 0; i < size; i++) {
    u8 c = (u8)text[i];
    if (c == '"' || c == '\\') {
      bytes_print(b, "\\%c", c);
    } else if (c < 32) {
      bytes_print(b, "\\u%04x", c);
    } else {
      bytes_push(b, &c, 1);
    }
  }
}

static void j_str(Bytes* b, const char* s, u64 len) {
  bytes_push(b, "\"", 1);
  sim_quote(b, s, len);
  bytes_push(b, "\"", 1);
}

static void j_cstr(Bytes* b, const char* s) {
  j_str(b, s ? s : "", s ? strlen(s) : 0);
}

static void j_names(Bytes* b, u32 from, u32 count) {
  bytes_print(b, "[");
  for (u32 i = 0; i < count; i++) {
    if (i) bytes_print(b, ",");
    j_str(b, BOOK[from + i].name, BOOK[from + i].size);
  }
  bytes_print(b, "]");
}

static void j_entry_fields(Bytes* b, Hash addr, Entry e) {
  static char text[1 << 18];
  bytes_print(b, "\"addr\":\"%s\",\"coin\":%llu,", hash_text(addr),
              (unsigned long long)e.coin);
  if (e.kind == USER) {
    bytes_print(b, "\"kind\":\"account\",\"key\":\"%s\"", hash_text(e.key));
  } else if (e.kind == CONT) {
    u32 stat = type_stat(e.main);
    sim_val_text(e.stat, stat, text, sizeof text);
    bytes_print(b, "\"kind\":\"contract\",\"main\":%llu,\"cells\":%llu,\"stat\":",
                (unsigned long long)e.main,
                (unsigned long long)sim_val_cells(e.stat, stat));
    j_cstr(b, text);
  } else {
    bytes_print(b, "\"kind\":\"none\"");
  }
}

// Exact Defn Tx Byte Accounting (the body that `kindelia deploy` signs: kindelia.c, kindelia_run)
// -------------------------------------------------------------------------

static void sim_defn_metrics(const char* text, u64 text_len, Mark was,
                             u64* out_cells, u64* out_tx_bytes, u64* out_total_size) {
  u64 numbers = (text_len + 7) / 8;
  u8* padded  = calloc(numbers * 8 + 8, 1);
  if (text_len) memcpy(padded, text, text_len);
  Reader r = {padded, numbers * 8, 0};
  Bytes actn = {0};
  bytes_print(&actn, "-");
  for (u64 i = 0; i < numbers; i++) {
    bytes_print(&actn, "+(0x%llx,", (unsigned long long)reader_u64(&r));
  }
  bytes_print(&actn, "-$");
  for (u64 i = 0; i < numbers; i++) {
    bytes_print(&actn, ")");
  }
  u64 body_len   = strlen(DEPLOY_BODY_HEAD) + actn.size + strlen(DEPLOY_BODY_TAIL);
  u64 tx_bytes   = TX_BYTES + body_len;
  u64 cells      = defn_cells(numbers, was);
  u64 total_size = tx_bytes + cells * 16;
  free(padded);
  bytes_free(&actn);
  if (out_cells)      *out_cells      = cells;
  if (out_tx_bytes)   *out_tx_bytes   = tx_bytes;
  if (out_total_size) *out_total_size = total_size;
}

// Execution Wrapper with Return Capture & Telemetry
// -------------------------------------------------

typedef struct {
  u32     ok;
  char    why[256];
  char*   retr_text;
  u64*    retr_u64s;
  u64     retr_count;
  u64     work_budget;
  u64     work_used;
  int64_t cells_delta;
  u64     tx_bytes;
  u64     code_cells;
} SimResult;

static void sim_result_free(SimResult* r) {
  free(r->retr_text);
  free(r->retr_u64s);
  memset(r, 0, sizeof *r);
}

// Identical to exec_loop in exec.c, but captures the body's Done answer.
static u32 sim_exec_loop(Exec* e, Val io, Val* retr_out) {
  for (;;) {
    Call* c = &e->calls[e->depth - 1];
    Val   actn;
    Val   stat;
    Val   answer;
    if (val_side(&io, c->retn)) {
      val_open(io, &actn, &c->stat);
      u32 way = exec_actn(e, actn, &answer);
      if (way == FAIL) {
        return 0;
      }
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
    if (!exec_call(e, c, c->stat, 0, answer, &io)) {
      return 0;
    }
  }
}

// Extract a Data value into a text buffer and u64 array BEFORE heap_back/val_keep.
// Read by hand with PAY NULL: the sim's own reads cost the run no work.
static void capture_data(Val v, char** out_text, u64** out_u64s, u64* out_count) {
  static char buf[1 << 18];
  sim_val_text(v, TYPE_DATA, buf, sizeof buf);
  *out_text = strdup(buf);

  u64 cap = 16;
  u64 len = 0;
  u64* arr = malloc(cap * sizeof(u64));
  Val cur = v;
  while (val_side(&cur, TYPE_DATA)) {
    u64 n = val_fst(cur);
    cur   = val_snd(cur);
    if (len == cap) {
      cap *= 2;
      arr = realloc(arr, cap * sizeof(u64));
    }
    arr[len++] = n;
  }
  *out_u64s  = arr;
  *out_count = len;
}

// The account's walk, paid from the run's work before a page of it is touched
// (tx_apply's first read): 0 if the work does not pay it.
static u32 sim_walk(Exec* e, Val root, Hash from, Entry* payer) {
  PAY = &e->work;
  if (setjmp(UNPAID)) {
    PAY = NULL;
    return 0;
  }
  *payer = state_get(root, from);
  PAY = NULL;
  return 1;
}

// The body's run, as tx_apply's: the account's set first (a Tx always writes
// its account: the fee and the next key), then the main and what it leads to,
// each read of the kept state paid from the work.
static u32 sim_run(Exec* e, Hash from, const Entry* payer, u32* entry, Def last,
                   u32 stat, Val* retr) {
  Val io;
  PAY = &e->work;
  if (setjmp(UNPAID)) {
    PAY = NULL;
    exec_fail(e, "out of work");
    return 0;
  }
  if (payer->kind == USER) {
    state_put(e->root, from, *payer);
  }
  e->entry    = entry;
  e->calls[0] = (Call){from, from, last.ret, 0, 0, 0};
  u32 ok = exec_call(e, e->calls, val_sign(UNIT, TYPES[stat].a, 0), 0,
                     data_val(NULL, 0), &io)
        && sim_exec_loop(e, io, retr);
  PAY = NULL;
  return ok;
}

// Runs a body as the Tx of `from` would run it (exec.c, tx_apply), less the
// signature and the fee. `size` 0 asks no room: any number of cells fits.
// *root is a kept value, and stays one: a run that is not committed, or that
// fails, leaves the state, the Book and the kept cells' end as they were.
static void sim_exec_body(Val* root, Hash from, u64 height, const char* body,
                          u64 work, u64 size, u32 commit, SimResult* out) {
  memset(out, 0, sizeof *out);
  out->work_budget = work;
  u64 body_len     = strlen(body);
  out->tx_bytes    = TX_BYTES + body_len;

  u64  room = size == 0 ? HEAP_RUN
            : size < out->tx_bytes ? 0 : (size - out->tx_bytes) / 16;
  Val  next = *root;
  Mark mark = book_mark();

  u32*  entry = NULL;
  Def   last  = {0};
  u32   stat  = 0;
  Val   retr  = 0;
  Entry payer = {0};

  char* copy = malloc(body_len + 1);
  memcpy(copy, body, body_len + 1);

  Exec e = {&next, height, work, 0, malloc(4 * sizeof(Call)), 1, 4, NULL, {0}};

  page_clear();
  u32 ok = 1;
  if (work < LEAST_WORK || room < LEAST_ROOM) {
    ok = 0;
    exec_fail(&e, "the work or the size is under a Tx's least");
  } else if (!sim_walk(&e, *root, from, &payer)) {
    ok = 0;
    exec_fail(&e, "the work does not pay its account's walk");
  }
  if (ok) {
    FUEL = e.work;
    ok = body_load(copy, &entry, &last);
    e.work = FUEL;
    if (!ok) {
      exec_fail(&e, "body: %s", WHY);
    } else if (!entry || !def_main(last, &stat) || TYPES[stat].tag != SUM
               || TYPES[TYPES[stat].a].tag != TOP) {
      ok = 0;
      exec_fail(&e, "body: its last definition is not a main");
    }
  }
  if (ok) {
    ok = sim_run(&e, from, &payer, entry, last, stat, &retr);
  }

  out->work_used = work >= e.work ? work - e.work : work;
  if (ok) {
    // CRITICAL: Capture `retr` BEFORE val_keep() because val_keep() calls heap_back()!
    capture_data(retr, &out->retr_text, &out->retr_u64s, &out->retr_count);
    out->code_cells = e.code;

    // Kept with no limit, so the cells written are known even when they do not
    // fit; the verdict is tx_apply's (code + kept cells > room).
    u64 kept = val_keep(&next, TYPE_MAP, HEAP_RUN);
    out->cells_delta = (int64_t)(kept + e.code);
    if (kept + e.code > room) {
      ok = 0;
      exec_fail(&e, "out of size");
      vm_undo(mark);
    } else if (commit) {
      *root = next;
    } else {
      vm_undo(mark);
    }
  } else {
    heap_back();
    vm_undo(mark);
  }

  out->ok = ok;
  snprintf(out->why, sizeof out->why, "%s", e.why);
  free(e.calls);
  free(copy);
}

static void j_sim_result(Bytes* b, const SimResult* r) {
  bytes_print(b, "\"ok\":%s,\"work_used\":%llu,"
                 "\"cells_delta\":%lld,\"tx_bytes\":%llu,\"why\":",
              r->ok ? "true" : "false",
              (unsigned long long)r->work_used,
              (long long)r->cells_delta,
              (unsigned long long)r->tx_bytes);
  j_cstr(b, r->why);
  if (r->ok && r->retr_text) {
    bytes_print(b, ",\"retr\":");
    j_cstr(b, r->retr_text);
    bytes_print(b, ",\"retr_u64s\":[");
    for (u64 i = 0; i < r->retr_count; i++) {
      if (i) bytes_print(b, ",");
      bytes_print(b, "\"%llu\"", (unsigned long long)r->retr_u64s[i]);
    }
    bytes_print(b, "]");
  }
}

// Body Builders for Inst / Call
// -----------------------------

static void push_addr_tuple(Bytes* b, Hash addr) {
  bytes_print(b, "(%llu, %llu, %llu, %llu)",
              (unsigned long long)hash_numb(addr, 0),
              (unsigned long long)hash_numb(addr, 1),
              (unsigned long long)hash_numb(addr, 2),
              (unsigned long long)hash_numb(addr, 3));
}

static void push_data_args(Bytes* b, char** args, u32 count) {
  u32 pushed = 0;
  for (u32 i = 0; i < count; i++) {
    Hash h;
    if (strlen(args[i]) == 64 && hash_read(args[i], &h)) {
      for (u32 k = 0; k < 4; k++, pushed++) {
        bytes_print(b, "+(%llu, ", (unsigned long long)hash_numb(h, k));
      }
    } else {
      u64 v = strtoull(args[i], NULL, 0);
      bytes_print(b, "+(%llu, ", (unsigned long long)v);
      pushed++;
    }
  }
  bytes_print(b, "-$");
  for (u32 i = 0; i < pushed; i++) {
    bytes_print(b, ")");
  }
}

static char* wrap_sim_body(const Bytes* actn) {
  Bytes body = {0};
  bytes_print(&body, "%s", SIM_BODY_HEAD);
  bytes_push(&body, actn->data, actn->size);
  bytes_print(&body, "%s", SIM_BODY_TAIL);
  bytes_push(&body, "", 1);
  return (char*)body.data;
}

// Minimal Flat JSON Object Parser (for NDJSON Session Mode)
// ---------------------------------------------------------

static const char* skip_ws(const char* p) {
  while (*p && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) p++;
  return p;
}

// Parse a JSON string starting at opening '"'; returns malloc'd UTF-8 string.
static char* parse_json_str(const char** pp) {
  const char* p = skip_ws(*pp);
  if (*p != '"') return NULL;
  p++;
  Bytes out = {0};
  while (*p && *p != '"') {
    if (*p == '\\') {
      p++;
      char c = *p;
      if (!c) break;
      if (c == 'n')      { u8 ch = '\n'; bytes_push(&out, &ch, 1); p++; }
      else if (c == 'r') { u8 ch = '\r'; bytes_push(&out, &ch, 1); p++; }
      else if (c == 't') { u8 ch = '\t'; bytes_push(&out, &ch, 1); p++; }
      else if (c == '"') { u8 ch = '"';  bytes_push(&out, &ch, 1); p++; }
      else if (c == '\\'){ u8 ch = '\\'; bytes_push(&out, &ch, 1); p++; }
      else if (c == '/') { u8 ch = '/';  bytes_push(&out, &ch, 1); p++; }
      else if (c == 'b') { u8 ch = '\b'; bytes_push(&out, &ch, 1); p++; }
      else if (c == 'f') { u8 ch = '\f'; bytes_push(&out, &ch, 1); p++; }
      else if (c == 'u') {
        unsigned code = 0;
        if (sscanf(p + 1, "%4x", &code) == 1) {
          p += 5;
          if (code < 0x80) {
            u8 ch = (u8)code;
            bytes_push(&out, &ch, 1);
          } else if (code < 0x800) {
            u8 u[2] = { (u8)(0xC0 | (code >> 6)), (u8)(0x80 | (code & 0x3F)) };
            bytes_push(&out, u, 2);
          } else {
            u8 u[3] = {
              (u8)(0xE0 | (code >> 12)),
              (u8)(0x80 | ((code >> 6) & 0x3F)),
              (u8)(0x80 | (code & 0x3F))
            };
            bytes_push(&out, u, 3);
          }
        } else {
          p++;
        }
      } else {
        bytes_push(&out, &c, 1);
        p++;
      }
    } else {
      bytes_push(&out, p, 1);
      p++;
    }
  }
  if (*p == '"') p++;
  bytes_push(&out, "", 1);
  *pp = p;
  return (char*)out.data;
}

// Skip any JSON value cleanly.
static const char* skip_json_val(const char* p) {
  p = skip_ws(p);
  if (*p == '"') {
    char* tmp = parse_json_str(&p);
    free(tmp);
    return p;
  }
  if (*p == '{' || *p == '[') {
    char open = *p, close = open == '{' ? '}' : ']';
    int depth = 1;
    p++;
    while (*p && depth > 0) {
      if (*p == '"') {
        char* tmp = parse_json_str(&p);
        free(tmp);
        continue;
      }
      if (*p == open) depth++;
      else if (*p == close) depth--;
      p++;
    }
    return p;
  }
  while (*p && *p != ',' && *p != '}' && *p != ']' && !isspace((u8)*p)) p++;
  return p;
}

typedef struct {
  char*  cmd;
  char*  addr;
  char*  from;
  char*  text;
  char*  file;
  char*  body;
  u64    coin;
  u64    main_idx;
  u64    init_idx;
  u64    salt;
  u64    work;
  u64    size;
  u64    set_val;
  u64    add_val;
  u32    has_set;
  u32    has_add;
  u32    commit;
  u32    id;
  char** args;
  u32    args_len;
} JsonReq;

static void json_req_free(JsonReq* r) {
  free(r->cmd);
  free(r->addr);
  free(r->from);
  free(r->text);
  free(r->file);
  free(r->body);
  for (u32 i = 0; i < r->args_len; i++) free(r->args[i]);
  free(r->args);
  memset(r, 0, sizeof *r);
}

static u64 parse_json_u64(const char** pp) {
  const char* p = skip_ws(*pp);
  if (*p == '"') {
    char* s = parse_json_str(&p);
    u64 v = s ? strtoull(s, NULL, 0) : 0;
    free(s);
    *pp = p;
    return v;
  }
  char* end = NULL;
  u64 v = strtoull(p, &end, 10);
  *pp = end ? end : p;
  return v;
}

static u32 parse_json_req(const char* line, JsonReq* r) {
  memset(r, 0, sizeof *r);
  r->work   = SIM_DEFAULT_WORK;
  r->commit = 1;
  const char* p = skip_ws(line);
  if (*p != '{') return 0;
  p++;
  for (;;) {
    p = skip_ws(p);
    if (!*p || *p == '}') break;
    char* key = parse_json_str(&p);
    if (!key) return 0;
    p = skip_ws(p);
    if (*p != ':') { free(key); return 0; }
    p = skip_ws(p + 1);

    if (!strcmp(key, "cmd"))        r->cmd      = parse_json_str(&p);
    else if (!strcmp(key, "addr"))  r->addr     = parse_json_str(&p);
    else if (!strcmp(key, "from"))  r->from     = parse_json_str(&p);
    else if (!strcmp(key, "text"))  r->text     = parse_json_str(&p);
    else if (!strcmp(key, "file"))  r->file     = parse_json_str(&p);
    else if (!strcmp(key, "body"))  r->body     = parse_json_str(&p);
    else if (!strcmp(key, "coin"))  r->coin     = parse_json_u64(&p);
    else if (!strcmp(key, "main"))  r->main_idx = parse_json_u64(&p);
    else if (!strcmp(key, "init"))  r->init_idx = parse_json_u64(&p);
    else if (!strcmp(key, "salt"))  r->salt     = parse_json_u64(&p);
    else if (!strcmp(key, "work"))  r->work     = parse_json_u64(&p);
    else if (!strcmp(key, "size"))  r->size     = parse_json_u64(&p);
    else if (!strcmp(key, "id"))    r->id       = (u32)parse_json_u64(&p);
    else if (!strcmp(key, "set")) { r->set_val  = parse_json_u64(&p); r->has_set = 1; }
    else if (!strcmp(key, "add")) { r->add_val  = parse_json_u64(&p); r->has_add = 1; }
    else if (!strcmp(key, "commit")) {
      if (!strncmp(p, "false", 5))     { r->commit = 0; p += 5; }
      else if (!strncmp(p, "true", 4)) { r->commit = 1; p += 4; }
      else                             { r->commit = (u32)parse_json_u64(&p); }
    } else if (!strcmp(key, "args") && *p == '[') {
      p++;
      u32 cap = 8;
      r->args = malloc(cap * sizeof(char*));
      for (;;) {
        p = skip_ws(p);
        if (!*p || *p == ']') { if (*p == ']') p++; break; }
        char* elem = NULL;
        if (*p == '"') {
          elem = parse_json_str(&p);
        } else {
          const char* st = p;
          while (*p && *p != ',' && *p != ']' && !isspace((u8)*p)) p++;
          u64 n = (u64)(p - st);
          elem = malloc(n + 1);
          memcpy(elem, st, n);
          elem[n] = 0;
        }
        if (r->args_len == cap) {
          cap *= 2;
          r->args = realloc(r->args, cap * sizeof(char*));
        }
        r->args[r->args_len++] = elem;
        p = skip_ws(p);
        if (*p == ',') p++;
      }
    } else {
      p = skip_json_val(p);
    }

    free(key);
    p = skip_ws(p);
    if (*p == ',') p++;
  }
  return r->cmd != NULL;
}

// Subcommand: check
// -----------------

static int cmd_check(int argc, char** argv) {
  double t0 = now_ms_f();
  vm_init();
  Bytes out = {0};
  bytes_print(&out, "{\"files\":[");
  u32 all_ok = 1;
  for (int i = 2; i < argc; i++) {
    if (i > 2) bytes_print(&out, ",");
    Bytes file = bytes_load(argv[i]);
    if (!file.data) {
      all_ok = 0;
      bytes_print(&out, "{\"file\":");
      j_cstr(&out, argv[i]);
      bytes_print(&out, ",\"ok\":false,\"why\":\"cannot read file\"}");
      break;
    }
    Mark was = book_mark();
    u32 ok = vm_keep((const char*)file.data);
    u64 cells = 0, tx_bytes = 0, total_size = 0;
    if (ok) {
      sim_defn_metrics((const char*)file.data, file.size, was, &cells, &tx_bytes, &total_size);
    }
    u32 count = BOOK_LEN - was.book;
    int64_t headroom = (int64_t)SIM_BLOCK_SIZE - (int64_t)total_size;
    u32 fits = ok && total_size <= SIM_BLOCK_SIZE;
    bytes_print(&out, "{\"file\":");
    j_cstr(&out, argv[i]);
    bytes_print(&out, ",\"ok\":%s,\"fits\":%s,\"from\":%u,\"count\":%u,\"names\":",
                ok ? "true" : "false", fits ? "true" : "false", was.book, count);
    j_names(&out, was.book, count);
    bytes_print(&out, ",\"file_bytes\":%llu,\"cells\":%llu,\"tx_bytes\":%llu,"
                      "\"total_size\":%llu,\"headroom\":%lld,\"why\":",
                (unsigned long long)file.size, (unsigned long long)cells,
                (unsigned long long)tx_bytes, (unsigned long long)total_size,
                (long long)headroom);
    j_cstr(&out, ok ? (fits ? "" : "exceeds 16384-byte block size limit") : WHY);
    bytes_print(&out, "}");
    bytes_free(&file);
    if (!ok || !fits) {
      all_ok = 0;
      break;
    }
  }
  double dt = now_ms_f() - t0;
  bytes_print(&out, "],\"ok\":%s,\"book_len\":%u,\"elapsed_ms\":%.3f}\n",
              all_ok ? "true" : "false", BOOK_LEN, dt);
  fwrite(out.data, 1, out.size, stdout);
  bytes_free(&out);
  return all_ok ? 0 : 1;
}

// Subcommand: eval
// ----------------

static int cmd_eval(int argc, char** argv) {
  double t0 = now_ms_f();
  vm_init();
  Val root = map_none();
  val_keep(&root, TYPE_MAP, HEAP_RUN);

  const char* u64_expr  = NULL;
  const char* data_expr = NULL;
  const char* body_file = NULL;
  u64 work = SIM_DEFAULT_WORK;

  for (int i = 2; i < argc; i++) {
    if (!strcmp(argv[i], "--u64") && i + 1 < argc) {
      u64_expr = argv[++i];
    } else if (!strcmp(argv[i], "--data") && i + 1 < argc) {
      data_expr = argv[++i];
    } else if (!strcmp(argv[i], "--body") && i + 1 < argc) {
      body_file = argv[++i];
    } else if (!strcmp(argv[i], "--work") && i + 1 < argc) {
      work = strtoull(argv[++i], NULL, 10);
    } else {
      Bytes f = bytes_load(argv[i]);
      if (!f.data) {
        fprintf(stdout, "{\"ok\":false,\"why\":\"cannot read %s\"}\n", argv[i]);
        return 1;
      }
      if (!vm_keep((const char*)f.data)) {
        Bytes err = {0};
        bytes_print(&err, "{\"ok\":false,\"file\":");
        j_cstr(&err, argv[i]);
        bytes_print(&err, ",\"why\":");
        j_cstr(&err, WHY);
        bytes_print(&err, "}\n");
        fwrite(err.data, 1, err.size, stdout);
        bytes_free(&err);
        bytes_free(&f);
        return 1;
      }
      bytes_free(&f);
    }
  }

  Bytes body = {0};
  if (body_file) {
    body = bytes_load(body_file);
    if (!body.data) {
      fprintf(stdout, "{\"ok\":false,\"why\":\"cannot read body %s\"}\n", body_file);
      return 1;
    }
  } else if (u64_expr) {
    bytes_print(&body,
      "S = ⊤ | ⊤;\n"
      "main : S & @0 & U64 & U64 & @1 → (S & @1) | (@2 & S) = λ! λ{\n"
      "  -: λ$ λ-x. -(-$, +(%s, -$));\n"
      "  +: λ$ λ-x. -(-$, -$);\n"
      "};\n", u64_expr);
    bytes_push(&body, "", 1);
  } else if (data_expr) {
    bytes_print(&body,
      "S = ⊤ | ⊤;\n"
      "main : S & @0 & U64 & U64 & @1 → (S & @1) | (@2 & S) = λ! λ{\n"
      "  -: λ$ λ-x. -(-$, %s);\n"
      "  +: λ$ λ-x. -(-$, -$);\n"
      "};\n", data_expr);
    bytes_push(&body, "", 1);
  } else {
    fprintf(stdout, "{\"ok\":false,\"why\":\"eval requires --u64, --data, or --body\"}\n");
    return 1;
  }

  Hash zero = {{0}};
  SimResult res;
  sim_exec_body(&root, zero, 0, (const char*)body.data, work, 0, 0, &res);

  double dt = now_ms_f() - t0;
  Bytes out = {0};
  bytes_print(&out, "{");
  j_sim_result(&out, &res);
  if (res.ok && u64_expr && res.retr_count >= 1) {
    bytes_print(&out, ",\"u64\":\"%llu\"", (unsigned long long)res.retr_u64s[0]);
  }
  bytes_print(&out, ",\"elapsed_ms\":%.3f}\n", dt);
  fwrite(out.data, 1, out.size, stdout);
  bytes_free(&out);
  bytes_free(&body);
  u32 ok = res.ok;
  sim_result_free(&res);
  return ok ? 0 : 1;
}

// Subcommand: session (NDJSON Stateful VM REPL)
// ---------------------------------------------

typedef struct {
  u32  used;
  Val  root;
  Mark mark;
  u64  height;
} Snap;

static int cmd_session(void) {
  vm_init();
  Val root = map_none();
  val_keep(&root, TYPE_MAP, HEAP_RUN);
  u64  height = 0;
  Snap snaps[SIM_MAX_SNAPS];
  memset(snaps, 0, sizeof snaps);

  char*  line = NULL;
  size_t cap  = 0;
  ssize_t nread;

  while ((nread = getline(&line, &cap, stdin)) >= 0) {
    // Strip trailing newline
    while (nread > 0 && (line[nread - 1] == '\n' || line[nread - 1] == '\r')) {
      line[--nread] = 0;
    }
    if (nread == 0) continue;

    JsonReq req;
    Bytes out = {0};
    if (!parse_json_req(line, &req)) {
      bytes_print(&out, "{\"ok\":false,\"why\":\"invalid json\"}\n");
      fwrite(out.data, 1, out.size, stdout);
      fflush(stdout);
      bytes_free(&out);
      continue;
    }

    if (!strcmp(req.cmd, "quit")) {
      bytes_print(&out, "{\"ok\":true}\n");
      fwrite(out.data, 1, out.size, stdout);
      fflush(stdout);
      bytes_free(&out);
      json_req_free(&req);
      break;
    } else if (!strcmp(req.cmd, "fund")) {
      Hash addr;
      if (!req.addr || !hash_read(req.addr, &addr)) {
        bytes_print(&out, "{\"ok\":false,\"why\":\"bad addr\"}\n");
      } else {
        Entry e = state_get(root, addr);
        if (e.kind == NONE) {
          e = (Entry){USER, addr, 0, 0, 0};
        }
        e.coin += req.coin;
        Val next = root;
        state_put(&next, addr, e);
        val_keep(&next, TYPE_MAP, HEAP_RUN);
        root = next;
        bytes_print(&out, "{\"ok\":true,");
        j_entry_fields(&out, addr, state_get(root, addr));
        bytes_print(&out, "}\n");
      }
    } else if (!strcmp(req.cmd, "deploy")) {
      Bytes file = {0};
      const char* src = req.text;
      u64 src_len = src ? strlen(src) : 0;
      if (!src && req.file) {
        file = bytes_load(req.file);
        src = (const char*)file.data;
        src_len = file.size;
      }
      if (!src) {
        bytes_print(&out, "{\"ok\":false,\"why\":\"missing text or file\"}\n");
      } else {
        Mark was = book_mark();
        u32 ok = vm_keep(src);
        u64 cells = 0, tx_bytes = 0, total_size = 0;
        if (ok) {
          sim_defn_metrics(src, src_len, was, &cells, &tx_bytes, &total_size);
        }
        u32 count = BOOK_LEN - was.book;
        int64_t headroom = (int64_t)SIM_BLOCK_SIZE - (int64_t)total_size;
        bytes_print(&out, "{\"ok\":%s,\"fits\":%s,\"from\":%u,\"count\":%u,\"names\":",
                    ok ? "true" : "false",
                    (ok && total_size <= SIM_BLOCK_SIZE) ? "true" : "false",
                    was.book, count);
        j_names(&out, was.book, count);
        bytes_print(&out, ",\"file_bytes\":%llu,\"cells\":%llu,\"tx_bytes\":%llu,"
                          "\"total_size\":%llu,\"headroom\":%lld,\"why\":",
                    (unsigned long long)src_len, (unsigned long long)cells,
                    (unsigned long long)tx_bytes, (unsigned long long)total_size,
                    (long long)headroom);
        j_cstr(&out, ok ? "" : WHY);
        bytes_print(&out, "}\n");
        bytes_free(&file);
      }
    } else if (!strcmp(req.cmd, "inst")) {
      Hash from;
      if (!req.from || !hash_read(req.from, &from)) {
        bytes_print(&out, "{\"ok\":false,\"why\":\"bad from addr\"}\n");
      } else {
        Bytes actn = {0};
        bytes_print(&actn, "+-(%llu, %llu, %llu, ",
                    (unsigned long long)req.main_idx,
                    (unsigned long long)req.init_idx,
                    (unsigned long long)req.salt);
        push_data_args(&actn, req.args, req.args_len);
        bytes_print(&actn, ")");
        char* body = wrap_sim_body(&actn);
        bytes_free(&actn);

        SimResult res;
        sim_exec_body(&root, from, height, body, req.work, req.size, req.commit, &res);
        free(body);

        Hash caddr = hash_with(from, req.salt);
        bytes_print(&out, "{");
        j_sim_result(&out, &res);
        bytes_print(&out, ",\"contract\":\"%s\"", hash_text(caddr));
        if (res.ok && req.commit) {
          Entry ce = state_get(root, caddr);
          if (ce.kind == CONT) {
            static char stbuf[1 << 18];
            sim_val_text(ce.stat, type_stat(ce.main), stbuf, sizeof stbuf);
            bytes_print(&out, ",\"stat\":");
            j_cstr(&out, stbuf);
          }
        }
        bytes_print(&out, "}\n");
        sim_result_free(&res);
      }
    } else if (!strcmp(req.cmd, "call")) {
      Hash from, addr;
      if (!req.from || !hash_read(req.from, &from) || !req.addr || !hash_read(req.addr, &addr)) {
        bytes_print(&out, "{\"ok\":false,\"why\":\"bad from or addr\"}\n");
      } else {
        Bytes actn = {0};
        bytes_print(&actn, "++-(");
        push_addr_tuple(&actn, addr);
        bytes_print(&actn, ", %llu, ", (unsigned long long)req.coin);
        push_data_args(&actn, req.args, req.args_len);
        bytes_print(&actn, ")");
        char* body = wrap_sim_body(&actn);
        bytes_free(&actn);

        SimResult res;
        sim_exec_body(&root, from, height, body, req.work, req.size, req.commit, &res);
        free(body);

        bytes_print(&out, "{");
        j_sim_result(&out, &res);
        bytes_print(&out, "}\n");
        sim_result_free(&res);
      }
    } else if (!strcmp(req.cmd, "run")) {
      Hash from = {{0}};
      if (req.from && !hash_read(req.from, &from)) {
        bytes_print(&out, "{\"ok\":false,\"why\":\"bad from addr\"}\n");
      } else if (!req.body) {
        bytes_print(&out, "{\"ok\":false,\"why\":\"missing body\"}\n");
      } else {
        SimResult res;
        sim_exec_body(&root, from, height, req.body, req.work, req.size, req.commit, &res);
        bytes_print(&out, "{");
        j_sim_result(&out, &res);
        bytes_print(&out, "}\n");
        sim_result_free(&res);
      }
    } else if (!strcmp(req.cmd, "entry")) {
      Hash addr;
      if (!req.addr || !hash_read(req.addr, &addr)) {
        bytes_print(&out, "{\"ok\":false,\"why\":\"bad addr\"}\n");
      } else {
        bytes_print(&out, "{\"ok\":true,");
        j_entry_fields(&out, addr, state_get(root, addr));
        bytes_print(&out, "}\n");
      }
    } else if (!strcmp(req.cmd, "height")) {
      if (req.has_set) height = req.set_val;
      if (req.has_add) height += req.add_val;
      bytes_print(&out, "{\"ok\":true,\"height\":%llu}\n", (unsigned long long)height);
    } else if (!strcmp(req.cmd, "snapshot")) {
      int slot = -1;
      for (int i = 0; i < SIM_MAX_SNAPS; i++) {
        if (!snaps[i].used) { slot = i; break; }
      }
      if (slot < 0) {
        bytes_print(&out, "{\"ok\":false,\"why\":\"snapshot limit reached\"}\n");
      } else {
        // A kept value never changes: a state held is its root and its mark.
        snaps[slot] = (Snap){1, root, book_mark(), height};
        bytes_print(&out, "{\"ok\":true,\"id\":%d,\"height\":%llu,\"book\":%u}\n",
                    slot, (unsigned long long)height, BOOK_LEN);
      }
    } else if (!strcmp(req.cmd, "revert")) {
      if (req.id >= SIM_MAX_SNAPS || !snaps[req.id].used) {
        bytes_print(&out, "{\"ok\":false,\"why\":\"unknown snapshot id\"}\n");
      } else {
        // Going back sets the kept cells' end and the Book back: a snapshot taken
        // after this one stands on cells and files that are then written over.
        Mark target_mark = snaps[req.id].mark;
        for (int i = 0; i < SIM_MAX_SNAPS; i++) {
          if (snaps[i].used && i != (int)req.id
              && (snaps[i].mark.end > target_mark.end
                  || snaps[i].mark.book > target_mark.book
                  || snaps[i].mark.text > target_mark.text)) {
            snaps[i].used = 0;
          }
        }
        root   = snaps[req.id].root;
        height = snaps[req.id].height;
        vm_undo(target_mark);
        bytes_print(&out, "{\"ok\":true,\"id\":%u,\"height\":%llu,\"book\":%u}\n",
                    req.id, (unsigned long long)height, BOOK_LEN);
      }
    } else {
      bytes_print(&out, "{\"ok\":false,\"why\":\"unknown cmd\"}\n");
    }

    fwrite(out.data, 1, out.size, stdout);
    fflush(stdout);
    bytes_free(&out);
    json_req_free(&req);
  }

  free(line);
  return 0;
}

static int sim_main(int argc, char** argv) {
  if (argc < 2) {
    fprintf(stderr,
      "usage:\n"
      "  kindelia-sim check <file1.nb> [file2.nb ...]\n"
      "  kindelia-sim eval  <file1.nb> ... (--u64 EXPR | --data EXPR | --body FILE.nb) [--work N]\n"
      "  kindelia-sim session\n");
    return 1;
  }
  if (!strcmp(argv[1], "check"))   return cmd_check(argc, argv);
  if (!strcmp(argv[1], "eval"))    return cmd_eval(argc, argv);
  if (!strcmp(argv[1], "session")) return cmd_session();
  fprintf(stderr, "kindelia-sim: unknown subcommand %s\n", argv[1]);
  return 1;
}

// The process runs on the stack of NanoBend's loads (stack_main), as the
// chain's own does: a file nests as deep there as it does on a node.
typedef struct {
  int    argc;
  char** argv;
  int    rc;
} SimMain;

static void* sim_main_work(void* arg) {
  SimMain* m = arg;
  m->rc = sim_main(m->argc, m->argv);
  return NULL;
}

int main(int argc, char** argv) {
  SimMain m = {argc, argv, 1};
  stack_main(sim_main_work, &m);
  return m.rc;
}
