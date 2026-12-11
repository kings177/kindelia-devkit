// Kindelia devkit: the dry run of a Tx's body, shared by kindelia-sim and
// kindelia-devnode (POST /simulate).
//
// Included after the chain's nanobend.c, bytes.c, hash.c, sign.c, vm.c, state.c,
// tx.c and exec.c. It follows the chain's tx_apply (exec.c): a run pays its
// account's walk and each first read of a kept page from its work, the account's
// own set is among the cells that it writes, and its work and size must be at
// least a Tx's (2^22 work; its bytes and 64 cells, when a size is given). The
// cells counted are those that the Tx writes, each 16 bytes of its size: the
// state is kept by appending, so a Tx pays what it writes, not what the state
// grew by. Where it departs from the chain: no signature and no fee, and a
// `from` that is no account still runs (a node refuses its Tx).

#pragma once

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
