// Node-API addon around libghostty-vt: one terminal per object.
// First slice: create, write, resize, free, size, cursor, and one row's text.
// The engine interface tsm uses is built on these in index.mjs.
#include <node_api.h>
#include <ghostty/vt.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

// Replies to the program (DSR, DA, …) and title changes happen inside vt_write: they are
// collected here during the write and handed to JS after it returns (no JS re-entry from
// the parser). `events` bit 1 = the title changed.
typedef struct { char *p; size_t n, cap; } Str;
static void put(Str *s, const char *d, size_t n) {
  if (s->n + n + 1 > s->cap) { size_t c = (s->n + n + 1) * 2 + 64; char *q = realloc(s->p, c); if (!q) return; s->p = q; s->cap = c; }
  memcpy(s->p + s->n, d, n); s->n += n;
}

typedef struct {
  GhosttyTerminal t;
  uint8_t *reply; size_t reply_len, reply_cap;
  // Titles set during the write, each NUL-terminated, in order (a chunk may set several).
  char *titles; size_t titles_len, titles_cap;
  // Sequences for tsm's hooks, in the order they came: records of
  // [kind u8][cursor x u16][cursor y u16][len u32][bytes]. kind: 'O' OSC (raw "num;data"), 'A' APC,
  // 'K' kitty keyboard flags changed (bytes = the new flags). tsm's handlers see the cursor where
  // the sequence was (pictures are placed at it).
  uint8_t *seq; size_t seq_len, seq_cap;
  uint8_t kitty_flags;
  // An APC being read (it can span writes): its content so far. libghostty handles kitty
  // graphics APCs itself and does not report them as unknown, so the add-on finds every APC's
  // bytes with vt_write_until and hands them to tsm raw, as xterm.js does.
  bool in_apc; uint8_t *apc; size_t apc_len, apc_cap; bool apc_over;
  // Cell size in pixels for CSI 14/16 t (set by the host).
  uint32_t cell_w, cell_h;
  // Reading old rows in bulk (the frame-drawing path): a render state with the viewport at the
  // top of the scrollback and overscan below it captures the oldest rows in one pass.
  GhosttyRenderState rs; GhosttyRenderStateRowIterator it; GhosttyRenderStateRowCells cells;
} Term;

static void append(uint8_t **buf, size_t *len, size_t *cap, const void *data, size_t n) {
  if (*len + n > *cap) { size_t c = (*len + n) * 2 + 64; uint8_t *p = realloc(*buf, c); if (!p) return; *buf = p; *cap = c; }
  memcpy(*buf + *len, data, n); *len += n;
}

static void on_write_pty(GhosttyTerminal t, void *ud, const uint8_t *data, size_t len) {
  (void)t; Term *x = ud;
  append(&x->reply, &x->reply_len, &x->reply_cap, data, len);
}
static void push_seq(Term *x, uint8_t kind, const void *data, size_t len) {
  uint16_t cx = 0, cy = 0;
  ghostty_terminal_get(x->t, GHOSTTY_TERMINAL_DATA_CURSOR_X, &cx);
  ghostty_terminal_get(x->t, GHOSTTY_TERMINAL_DATA_CURSOR_Y, &cy);
  uint8_t head[9] = { kind, (uint8_t)(cx & 255), (uint8_t)(cx >> 8), (uint8_t)(cy & 255), (uint8_t)(cy >> 8),
    (uint8_t)(len & 255), (uint8_t)((len >> 8) & 255), (uint8_t)((len >> 16) & 255), (uint8_t)((len >> 24) & 255) };
  append(&x->seq, &x->seq_len, &x->seq_cap, head, sizeof head);
  append(&x->seq, &x->seq_len, &x->seq_cap, data, len);
}
// OSCs libghostty does not implement (7577, 7578, anything else), raw. APCs: see write_all.
static void on_unknown(GhosttyTerminal t, void *ud, const GhosttyTerminalUnknownSequence *s) {
  (void)t; Term *x = ud;
  if (s->tag == GHOSTTY_TERMINAL_UNKNOWN_SEQUENCE_OSC && !s->value.osc.truncated) push_seq(x, 'O', s->value.osc.content.ptr, s->value.osc.content.len);
}
// OSC 7501 (program status): libghostty parses it; tsm's handler takes the raw form, so the
// report is written back as "7501;state=..:kind=..:app=..:msg=<base64>".
static void on_status(GhosttyTerminal t, void *ud, const GhosttyTerminalProgramStatus *r) {
  (void)t; Term *x = ud;
  static const char *states[] = { "idle", "working", "done", "blocked", "error", "clear" };
  static const char *kinds[] = { "", "permission", "question", "auth" };
  static const char b64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  Str o = { 0 };
  put(&o, "7501;state=", 11);
  const char *st = (unsigned)r->state < 6 ? states[r->state] : "idle"; put(&o, st, strlen(st));
  if ((unsigned)r->kind < 4 && r->kind) { put(&o, ":kind=", 6); put(&o, kinds[r->kind], strlen(kinds[r->kind])); }
  if (r->id.len) { put(&o, ":id=", 4); put(&o, (const char *)r->id.ptr, r->id.len); }
  if (r->app.len) { put(&o, ":app=", 5); put(&o, (const char *)r->app.ptr, r->app.len); }
  if (r->progress >= 0) { char b[16]; int n = snprintf(b, sizeof b, ":progress=%d", r->progress); put(&o, b, (size_t)n); }
  if (r->message.len) {
    put(&o, ":msg=", 5);
    const uint8_t *m = r->message.ptr; size_t n = r->message.len;
    for (size_t i = 0; i < n; i += 3) {
      uint32_t v = (uint32_t)m[i] << 16 | (i + 1 < n ? (uint32_t)m[i + 1] << 8 : 0) | (i + 2 < n ? m[i + 2] : 0);
      char q[4] = { b64[(v >> 18) & 63], b64[(v >> 12) & 63], i + 1 < n ? b64[(v >> 6) & 63] : '=', i + 2 < n ? b64[v & 63] : '=' };
      put(&o, q, 4);
    }
  }
  push_seq(x, 'O', o.p, o.n); free(o.p);
}
// OSC 7 (pwd): tsm's handler takes the URL.
static void on_pwd(GhosttyTerminal t, void *ud) {
  Term *x = ud; GhosttyString s = { 0 };
  if (ghostty_terminal_get(t, GHOSTTY_TERMINAL_DATA_PWD, &s) != GHOSTTY_SUCCESS) return;
  Str o = { 0 }; put(&o, "7;", 2); if (s.len) put(&o, (const char *)s.ptr, s.len);
  push_seq(x, 'O', o.p, o.n); free(o.p);
}
// OSC 9;4 (progress): back to "9;4;<state>[;<pct>]".
static void on_progress(GhosttyTerminal t, void *ud, const GhosttyTerminalProgressReport *r) {
  (void)t; Term *x = ud; char b[32];
  int n = r->progress >= 0 ? snprintf(b, sizeof b, "9;4;%d;%d", (int)r->state, r->progress) : snprintf(b, sizeof b, "9;4;%d", (int)r->state);
  push_seq(x, 'O', b, (size_t)n);
}
// CSI 14/16/18/19 t: the host's cell size.
static bool on_size(GhosttyTerminal t, void *ud, GhosttySizeReportSize *o) {
  Term *x = ud; uint16_t c = 0, r = 0;
  ghostty_terminal_get(t, GHOSTTY_TERMINAL_DATA_COLS, &c); ghostty_terminal_get(t, GHOSTTY_TERMINAL_DATA_ROWS, &r);
  o->columns = c; o->rows = r; o->cell_width = x->cell_w ? x->cell_w : 9; o->cell_height = x->cell_h ? x->cell_h : 18;
  return true;
}

static void on_title(GhosttyTerminal t, void *ud) {
  Term *x = ud; GhosttyString str = { 0 };
  if (ghostty_terminal_get(t, GHOSTTY_TERMINAL_DATA_TITLE, &str) != GHOSTTY_SUCCESS) str.len = 0;
  append((uint8_t **)&x->titles, &x->titles_len, &x->titles_cap, str.ptr ? str.ptr : (const uint8_t *)"", str.len);
  append((uint8_t **)&x->titles, &x->titles_len, &x->titles_cap, "", 1);
}

#define CHECK(call) do { if ((call) != napi_ok) { napi_throw_error(env, NULL, #call " failed"); return NULL; } } while (0)

static void term_free(napi_env env, void *data, void *hint) {
  (void)env; (void)hint;
  Term *x = data;
  if (x->cells) ghostty_render_state_row_cells_free(x->cells);
  if (x->it) ghostty_render_state_row_iterator_free(x->it);
  if (x->rs) ghostty_render_state_free(x->rs);
  if (x->t) ghostty_terminal_free(x->t);
  free(x->reply); free(x->titles); free(x->seq); free(x->apc); free(x);
}

static Term *this_term(napi_env env, napi_callback_info info, size_t *argc, napi_value *argv) {
  napi_value self; Term *x = NULL;
  if (napi_get_cb_info(env, info, argc, argv, &self, NULL) != napi_ok) return NULL;
  if (napi_unwrap(env, self, (void **)&x) != napi_ok || !x || !x->t) { napi_throw_error(env, NULL, "terminal is closed"); return NULL; }
  return x;
}

static uint32_t arg_u32(napi_env env, napi_value v, uint32_t dflt) {
  uint32_t n; return napi_get_value_uint32(env, v, &n) == napi_ok ? n : dflt;
}

#define APC_MAX (64u << 20)
// Write all of data, stopping at each APC's start and end to copy its content for tsm's APC
// hook (kitty graphics). The terminal ends up exactly as after one vt_write of all of it.
static void write_all(Term *x, const uint8_t *d, size_t n) {
  const uint32_t want = GHOSTTY_TERMINAL_BOUNDARY_APC_START | GHOSTTY_TERMINAL_BOUNDARY_APC_END;
  GhosttyTerminalWriteStop st = GHOSTTY_INIT_SIZED(GhosttyTerminalWriteStop);
  while (n) {
    GhosttyResult r = ghostty_terminal_vt_write_until(x->t, d, n, want, &st);
    size_t used = st.consumed ? st.consumed : n;
    if (r != GHOSTTY_SUCCESS && r != GHOSTTY_NO_VALUE) { ghostty_terminal_vt_write(x->t, d, n); return; }
    bool ended = r == GHOSTTY_SUCCESS && (st.reached & GHOSTTY_TERMINAL_BOUNDARY_APC_END);
    bool started = r == GHOSTTY_SUCCESS && (st.reached & GHOSTTY_TERMINAL_BOUNDARY_APC_START);
    if (x->in_apc) {
      // Content up to (not including) the byte that ended it: ESC of ST, 0x9C, CAN, …
      size_t take = ended ? used - 1 : used;
      if (!x->apc_over && x->apc_len + take <= APC_MAX) append(&x->apc, &x->apc_len, &x->apc_cap, d, take);
      else x->apc_over = true;
      if (ended) {
        // Only a properly terminated APC (ST) counts: CAN/SUB/aborted ones are discarded by the
        // terminal too. Strings over APC_MAX are dropped (tsm drops pictures over ~9 MB anyway).
        bool ok = st.end == GHOSTTY_TERMINAL_STRING_END_ST_ESC || st.end == GHOSTTY_TERMINAL_STRING_END_ST_C1;
        if (ok && !x->apc_over) push_seq(x, 'A', x->apc, x->apc_len);
        x->in_apc = false; x->apc_len = 0; x->apc_over = false;
      }
    }
    // SOS ('X') and PM ('^') report APC boundaries too: only APC ('_' or 0x9F) is collected.
    if (started && (st.byte == '_' || st.byte == 0x9F)) { x->in_apc = true; x->apc_len = 0; x->apc_over = false; }
    d += used; n -= used;
  }
}

// write(buffer | string)
static napi_value m_write(napi_env env, napi_callback_info info) {
  size_t argc = 1; napi_value argv[1];
  Term *x = this_term(env, info, &argc, argv); if (!x) return NULL;
  bool isbuf = false; napi_is_buffer(env, argv[0], &isbuf);
  if (isbuf) {
    void *data; size_t len; CHECK(napi_get_buffer_info(env, argv[0], &data, &len));
    write_all(x, (const uint8_t *)data, len);
  } else {
    size_t len; CHECK(napi_get_value_string_utf8(env, argv[0], NULL, 0, &len));
    char *s = malloc(len + 1); if (!s) { napi_throw_error(env, NULL, "out of memory"); return NULL; }
    napi_get_value_string_utf8(env, argv[0], s, len + 1, &len);
    write_all(x, (const uint8_t *)s, len);
    free(s);
  }
  return NULL;
}

// resize(cols, rows)
static napi_value m_resize(napi_env env, napi_callback_info info) {
  size_t argc = 2; napi_value argv[2];
  Term *x = this_term(env, info, &argc, argv); if (!x) return NULL;
  uint32_t c = arg_u32(env, argv[0], 80), r = arg_u32(env, argv[1], 24);
  if (ghostty_terminal_resize(x->t, (uint16_t)c, (uint16_t)r, 0, 0) != GHOSTTY_SUCCESS) napi_throw_error(env, NULL, "resize failed");
  return NULL;
}

// free(): release the terminal now (dispose), instead of waiting for GC.
static napi_value m_free(napi_env env, napi_callback_info info) {
  napi_value self; Term *x = NULL;
  napi_get_cb_info(env, info, NULL, NULL, &self, NULL);
  if (napi_unwrap(env, self, (void **)&x) == napi_ok && x && x->t) { ghostty_terminal_free(x->t); x->t = NULL; }
  return NULL;
}

static napi_value u16(napi_env env, GhosttyTerminal t, GhosttyTerminalData d) {
  uint16_t v = 0; napi_value out;
  ghostty_terminal_get(t, d, &v);
  napi_create_uint32(env, v, &out); return out;
}
// info(): { cols, rows, cursorX, cursorY }
static napi_value m_info(napi_env env, napi_callback_info info) {
  size_t argc = 0; Term *x = this_term(env, info, &argc, NULL); if (!x) return NULL;
  napi_value o; napi_create_object(env, &o);
  napi_set_named_property(env, o, "cols", u16(env, x->t, GHOSTTY_TERMINAL_DATA_COLS));
  napi_set_named_property(env, o, "rows", u16(env, x->t, GHOSTTY_TERMINAL_DATA_ROWS));
  napi_set_named_property(env, o, "cursorX", u16(env, x->t, GHOSTTY_TERMINAL_DATA_CURSOR_X));
  napi_set_named_property(env, o, "cursorY", u16(env, x->t, GHOSTTY_TERMINAL_DATA_CURSOR_Y));
  size_t sb = 0; ghostty_terminal_get(x->t, GHOSTTY_TERMINAL_DATA_SCROLLBACK_ROWS, &sb);
  napi_value v; napi_create_double(env, (double)sb, &v); napi_set_named_property(env, o, "scrollbackRows", v);
  return o;
}

// rowText(y): text of active-screen row y (wide chars once, graphemes joined), no trim.
static napi_value m_row_text(napi_env env, napi_callback_info info) {
  size_t argc = 1; napi_value argv[1];
  Term *x = this_term(env, info, &argc, argv); if (!x) return NULL;
  uint32_t y = arg_u32(env, argv[0], 0);
  uint16_t cols = 0; ghostty_terminal_get(x->t, GHOSTTY_TERMINAL_DATA_COLS, &cols);
  // UTF-8 out: at most a few graphemes of 4 bytes per cell.
  size_t cap = (size_t)cols * 16 + 16, n = 0;
  char *buf = malloc(cap); if (!buf) { napi_throw_error(env, NULL, "out of memory"); return NULL; }
  uint32_t cps[16];
  for (uint16_t cx = 0; cx < cols; cx++) {
    GhosttyPoint pt = { .tag = GHOSTTY_POINT_TAG_ACTIVE, .value = { .coordinate = { .x = cx, .y = y } } };
    GhosttyGridRef ref;
    if (ghostty_terminal_grid_ref(x->t, pt, &ref) != GHOSTTY_SUCCESS) break;
    GhosttyCell cell; if (ghostty_grid_ref_cell(&ref, &cell) != GHOSTTY_SUCCESS) break;
    GhosttyCellWide wide = GHOSTTY_CELL_WIDE_NARROW; ghostty_cell_get(cell, GHOSTTY_CELL_DATA_WIDE, &wide);
    if (wide == GHOSTTY_CELL_WIDE_SPACER_TAIL || wide == GHOSTTY_CELL_WIDE_SPACER_HEAD) continue;
    size_t k = 0;
    if (ghostty_grid_ref_graphemes(&ref, cps, 16, &k) != GHOSTTY_SUCCESS || k == 0) { cps[0] = ' '; k = 1; }
    for (size_t i = 0; i < k && n + 4 < cap; i++) {
      uint32_t c = cps[i];
      if (c == 0) c = ' ';
      if (c < 0x80) buf[n++] = (char)c;
      else if (c < 0x800) { buf[n++] = 0xC0 | (c >> 6); buf[n++] = 0x80 | (c & 0x3F); }
      else if (c < 0x10000) { buf[n++] = 0xE0 | (c >> 12); buf[n++] = 0x80 | ((c >> 6) & 0x3F); buf[n++] = 0x80 | (c & 0x3F); }
      else { buf[n++] = 0xF0 | (c >> 18); buf[n++] = 0x80 | ((c >> 12) & 0x3F); buf[n++] = 0x80 | ((c >> 6) & 0x3F); buf[n++] = 0x80 | (c & 0x3F); }
    }
  }
  napi_value out; napi_create_string_utf8(env, buf, n, &out);
  free(buf); return out;
}

// Colours as tsm encodes them in one int32: -1 = default, 0..255 = palette index,
// 0x1000000 | rgb = 24-bit (so palette and rgb never collide).
static int32_t colour_of(const GhosttyStyleColor *c) {
  if (c->tag == GHOSTTY_STYLE_COLOR_PALETTE) return c->value.palette;
  if (c->tag == GHOSTTY_STYLE_COLOR_RGB) return 0x1000000 | (c->value.rgb.r << 16) | (c->value.rgb.g << 8) | c->value.rgb.b;
  return -1;
}
// tsm's attribute bits (src/vt.mjs A): bold 1, dim 2, italic 4, underline 8, blink 16,
// inverse 32, invisible 64, strike 128.
static uint32_t attrs_of(GhosttyStyleFlags f) {
  uint32_t a = 0;
  if (f & GHOSTTY_STYLE_FLAG_BOLD) a |= 1;
  if (f & GHOSTTY_STYLE_FLAG_FAINT) a |= 2;
  if (f & GHOSTTY_STYLE_FLAG_ITALIC) a |= 4;
  if ((f >> GHOSTTY_STYLE_UNDERLINE_SHIFT) & 7) a |= 8;
  if (f & GHOSTTY_STYLE_FLAG_BLINK) a |= 16;
  if (f & GHOSTTY_STYLE_FLAG_INVERSE) a |= 32;
  if (f & GHOSTTY_STYLE_FLAG_INVISIBLE) a |= 64;
  if (f & GHOSTTY_STYLE_FLAG_STRIKETHROUGH) a |= 128;
  return a;
}

// rowCells(y, screen?) -> { text: [string per column], meta: Int32Array(cols * 4), wrapped }
// y: active-screen row, or (screen = true) an absolute row of the whole buffer (scrollback
// first, then the screen): tsm reads scrollback rows too (history, scrolling back).
// meta per column: width (0 = second half of a wide char, 1, 2), fg, bg, attrs. One call per
// row: crossing from JS to C per cell would cost more than the parsing.
// rowFill(y, Int32Array(cols * 5), clusters[]) -> wrapped. Fills, for whole-buffer row y, four
// numbers a cell (width, fg, bg, attributes), then one code point a cell (0 = empty). A cell with
// more than one code point gets -1 there and its text in clusters[x]. One call and no string per
// cell: the window reads every visible row this way while it draws.
static napi_value m_row_fill(napi_env env, napi_callback_info info) {
  size_t argc = 3; napi_value argv[3];
  Term *x = this_term(env, info, &argc, argv); if (!x) return NULL;
  uint32_t y = arg_u32(env, argv[0], 0);
  int32_t *m = NULL; size_t mlen = 0; napi_typedarray_type ty;
  if (argc < 3 || napi_get_typedarray_info(env, argv[1], &ty, &mlen, (void **)&m, NULL, NULL) != napi_ok || ty != napi_int32_array) { napi_throw_error(env, NULL, "rowFill(y, Int32Array, array)"); return NULL; }
  size_t cols = mlen / 5; int32_t *cp = m + cols * 4;
  bool wrapped = false; uint32_t cps[16]; char u8[16 * 4];
  for (size_t cx = 0; cx < cols; cx++) {
    int32_t *c = m + cx * 4;
    c[0] = 1; c[1] = -1; c[2] = -1; c[3] = 0; cp[cx] = 0;
    GhosttyPoint pt = { .tag = GHOSTTY_POINT_TAG_SCREEN, .value = { .coordinate = { .x = (uint16_t)cx, .y = y } } };
    GhosttyGridRef ref; GhosttyCell cell;
    if (ghostty_terminal_grid_ref(x->t, pt, &ref) != GHOSTTY_SUCCESS || ghostty_grid_ref_cell(&ref, &cell) != GHOSTTY_SUCCESS) continue;
    if (cx == 0) { GhosttyRow row; if (ghostty_grid_ref_row(&ref, &row) == GHOSTTY_SUCCESS) ghostty_row_get(row, GHOSTTY_ROW_DATA_WRAP_CONTINUATION, &wrapped); }
    GhosttyCellWide wide = GHOSTTY_CELL_WIDE_NARROW; ghostty_cell_get(cell, GHOSTTY_CELL_DATA_WIDE, &wide);
    c[0] = wide == GHOSTTY_CELL_WIDE_WIDE ? 2 : (wide == GHOSTTY_CELL_WIDE_SPACER_TAIL || wide == GHOSTTY_CELL_WIDE_SPACER_HEAD) ? 0 : 1;
    bool styled = false; ghostty_cell_get(cell, GHOSTTY_CELL_DATA_HAS_STYLING, &styled);
    if (styled) {
      GhosttyStyle st; memset(&st, 0, sizeof st);
      if (ghostty_grid_ref_style(&ref, &st) == GHOSTTY_SUCCESS) { c[1] = colour_of(&st.fg_color); c[2] = colour_of(&st.bg_color); c[3] = (int32_t)attrs_of(st.flags); }
    }
    // A cell with no text but a background (erase with a colour set) keeps that colour here.
    GhosttyCellContentTag tag = GHOSTTY_CELL_CONTENT_CODEPOINT; ghostty_cell_get(cell, GHOSTTY_CELL_DATA_CONTENT_TAG, &tag);
    if (tag == GHOSTTY_CELL_CONTENT_BG_COLOR_PALETTE) { GhosttyColorPaletteIndex pi = 0; ghostty_cell_get(cell, GHOSTTY_CELL_DATA_COLOR_PALETTE, &pi); c[2] = pi; }
    else if (tag == GHOSTTY_CELL_CONTENT_BG_COLOR_RGB) { GhosttyColorRgb rgb = { 0 }; ghostty_cell_get(cell, GHOSTTY_CELL_DATA_COLOR_RGB, &rgb); c[2] = 0x1000000 | (rgb.r << 16) | (rgb.g << 8) | rgb.b; }
    if (c[0] == 0) continue;
    bool has = false; ghostty_cell_get(cell, GHOSTTY_CELL_DATA_HAS_TEXT, &has);
    if (!has) continue;
    size_t k = 0;
    if (ghostty_grid_ref_graphemes(&ref, cps, 16, &k) != GHOSTTY_SUCCESS || !k) continue;
    if (k == 1) { cp[cx] = (int32_t)cps[0]; continue; }
    size_t n = 0;
    for (size_t i = 0; i < k; i++) {
      uint32_t v = cps[i]; if (!v) continue;
      if (v < 0x80) u8[n++] = (char)v;
      else if (v < 0x800) { u8[n++] = 0xC0 | (v >> 6); u8[n++] = 0x80 | (v & 0x3F); }
      else if (v < 0x10000) { u8[n++] = 0xE0 | (v >> 12); u8[n++] = 0x80 | ((v >> 6) & 0x3F); u8[n++] = 0x80 | (v & 0x3F); }
      else { u8[n++] = 0xF0 | (v >> 18); u8[n++] = 0x80 | ((v >> 12) & 0x3F); u8[n++] = 0x80 | ((v >> 6) & 0x3F); u8[n++] = 0x80 | (v & 0x3F); }
    }
    napi_value sv; napi_create_string_utf8(env, u8, n, &sv); napi_set_element(env, argv[2], (uint32_t)cx, sv);
    cp[cx] = -1;
  }
  napi_value v; napi_get_boolean(env, wrapped, &v); return v;
}

// scrollbackRows() -> rows above the screen (the oldest is row 0 of the whole buffer).
static napi_value m_sb_rows(napi_env env, napi_callback_info info) {
  size_t argc = 0; Term *x = this_term(env, info, &argc, NULL); if (!x) return NULL;
  size_t sb = 0; ghostty_terminal_get(x->t, GHOSTTY_TERMINAL_DATA_SCROLLBACK_ROWS, &sb);
  napi_value v; napi_create_double(env, (double)sb, &v); return v;
}

// pageStart(y) -> first row of the storage page that holds whole-buffer row y. libghostty keeps
// rows in pages and prunes whole pages, so only pages that end before row y can go safely.
static const void *row_node(GhosttyTerminal t, uint32_t y) {
  GhosttyPoint pt = { .tag = GHOSTTY_POINT_TAG_SCREEN, .value = { .coordinate = { .x = 0, .y = y } } };
  GhosttyGridRef ref = { 0 };
  return ghostty_terminal_grid_ref(t, pt, &ref) == GHOSTTY_SUCCESS ? ref.node : NULL;
}
static uint32_t page_start(GhosttyTerminal t, uint32_t y) {
  const void *node = row_node(t, y);
  uint32_t lo = 0, hi = y; // smallest row in [0, y] on the same page (a page's rows are contiguous)
  while (lo < hi) { uint32_t mid = lo + (hi - lo) / 2; if (row_node(t, mid) == node) hi = mid; else lo = mid + 1; }
  return lo;
}

// trimHanded(handed) -> rows removed from the front, never more than `handed` (the rows
// already given to tsm's history). libghostty prunes whole pages and may remove more rows than
// asked; a tracked reference on row `handed` (the first one not handed over) tells whether a
// prune reached it: then the limit is put back before anything is lost? No: pruning happens
// inside ghostty_terminal_set, so check first with the page layout instead: try the prune on
// the limit that keeps row `handed`, and only keep the result if that row survived; otherwise
// nothing is pruned this time (the rows stay in the buffer until a whole page is handed over).
static napi_value m_trim_handed(napi_env env, napi_callback_info info) {
  size_t argc = 1; napi_value argv[1];
  Term *x = this_term(env, info, &argc, argv); if (!x) return NULL;
  size_t handed = arg_u32(env, argv[0], 0), before = 0, after = 0, unlimited = SIZE_MAX;
  napi_value v;
  ghostty_terminal_get(x->t, GHOSTTY_TERMINAL_DATA_SCROLLBACK_ROWS, &before);
  if (!handed || handed > before) { napi_create_double(env, 0, &v); return v; }
  // Follow the first row that was not handed over.
  GhosttyTrackedGridRef ref = NULL;
  GhosttyPoint pt = { .tag = GHOSTTY_POINT_TAG_SCREEN, .value = { .coordinate = { .x = 0, .y = (uint32_t)handed } } };
  if (ghostty_terminal_grid_ref_track(x->t, pt, &ref) != GHOSTTY_SUCCESS || !ref) { napi_create_double(env, 0, &v); return v; }
  // Prune only the pages that end before row `handed`: libghostty drops whole first pages while
  // the line count is over the limit, so a limit of "rows from that page on" stops right there.
  uint32_t first = page_start(x->t, (uint32_t)handed);
  if (first == 0) { ghostty_tracked_grid_ref_free(ref); napi_create_double(env, 0, &v); return v; }
  uint16_t rows = 0; ghostty_terminal_get(x->t, GHOSTTY_TERMINAL_DATA_ROWS, &rows);
  size_t keep = before - first + rows; // enough whether the limit counts the screen's rows or not
  ghostty_terminal_set(x->t, GHOSTTY_TERMINAL_OPT_SCROLLBACK_MAX_LINES, &keep);
  ghostty_terminal_set(x->t, GHOSTTY_TERMINAL_OPT_SCROLLBACK_MAX_LINES, &unlimited);
  ghostty_terminal_get(x->t, GHOSTTY_TERMINAL_DATA_SCROLLBACK_ROWS, &after);
  bool alive = ghostty_tracked_grid_ref_has_value(ref);
  GhosttyPointCoordinate at = { 0 };
  bool where = alive && ghostty_tracked_grid_ref_point(ref, GHOSTTY_POINT_TAG_SCREEN, &at) == GHOSTTY_SUCCESS;
  ghostty_tracked_grid_ref_free(ref);
  size_t gone = before > after ? before - after : 0;
  // The first unhanded row must still exist and now sit at row handed - gone.
  if (!where || gone > handed || at.y != handed - gone) { napi_throw_error(env, NULL, "tsm-engine-ghostty: libghostty pruned rows that were not handed to history"); return NULL; }
  napi_create_double(env, (double)gone, &v); return v;
}

// Kitty keyboard flags after a write: libghostty implements the protocol (it answers CSI ? u);
// a change is queued as a 'K' record so tsm's CSI u handlers can track the flags as before.
static void check_kitty(Term *x) {
  uint8_t f = 0; ghostty_terminal_get(x->t, GHOSTTY_TERMINAL_DATA_KITTY_KEYBOARD_FLAGS, &f);
  if (f != x->kitty_flags) { x->kitty_flags = f; push_seq(x, 'K', &f, 1); }
}

// drain() -> { reply: Buffer | null, titles: [string] }: what the last writes produced.
static napi_value m_drain(napi_env env, napi_callback_info info) {
  size_t argc = 0; Term *x = this_term(env, info, &argc, NULL); if (!x) return NULL;
  check_kitty(x);
  napi_value o, v; napi_create_object(env, &o);
  if (x->reply_len) { void *d; napi_create_buffer_copy(env, x->reply_len, x->reply, &d, &v); x->reply_len = 0; }
  else napi_get_null(env, &v);
  napi_set_named_property(env, o, "reply", v);
  napi_value arr; napi_create_array(env, &arr);
  uint32_t i = 0;
  for (size_t p = 0; p < x->titles_len; ) { size_t n = strlen(x->titles + p); napi_create_string_utf8(env, x->titles + p, n, &v); napi_set_element(env, arr, i++, v); p += n + 1; }
  x->titles_len = 0;
  napi_set_named_property(env, o, "titles", arr);
  // seq: the queued hook records as one Buffer (parsed in JS), or null.
  if (x->seq_len) { void *d; napi_create_buffer_copy(env, x->seq_len, x->seq, &d, &v); x->seq_len = 0; } else napi_get_null(env, &v);
  napi_set_named_property(env, o, "seq", v);
  return o;
}

// modes() -> the flags tsm reads, in one call.
static bool mode_on(GhosttyTerminal t, GhosttyMode m) {
  GhosttyTerminalModeConfig c = { .mode = m, .value = false };
  return ghostty_terminal_get(t, GHOSTTY_TERMINAL_DATA_MODE, &c) == GHOSTTY_SUCCESS && c.value;
}
static void set_bool(napi_env env, napi_value o, const char *k, bool b) { napi_value v; napi_get_boolean(env, b, &v); napi_set_named_property(env, o, k, v); }
static napi_value m_modes(napi_env env, napi_callback_info info) {
  size_t argc = 0; Term *x = this_term(env, info, &argc, NULL); if (!x) return NULL;
  GhosttyTerminal t = x->t;
  napi_value o, v; napi_create_object(env, &o);
  set_bool(env, o, "bracketedPaste", mode_on(t, GHOSTTY_MODE_BRACKETED_PASTE));
  set_bool(env, o, "appCursorKeys", mode_on(t, GHOSTTY_MODE_CURSOR_KEYS));
  set_bool(env, o, "appKeypad", mode_on(t, GHOSTTY_MODE_KEYPAD_KEYS));
  set_bool(env, o, "focusEvents", mode_on(t, GHOSTTY_MODE_FOCUS_EVENT));
  set_bool(env, o, "synchronizedOutput", mode_on(t, GHOSTTY_MODE_SYNCHRONIZED_OUTPUT));
  set_bool(env, o, "mouseSgr", mode_on(t, GHOSTTY_MODE_MOUSE_FORMAT_SGR));
  bool vis = true; ghostty_terminal_get(t, GHOSTTY_TERMINAL_DATA_CURSOR_VISIBLE, &vis);
  set_bool(env, o, "cursorHidden", !vis);
  GhosttyTerminalScreen scr = GHOSTTY_TERMINAL_SCREEN_PRIMARY; ghostty_terminal_get(t, GHOSTTY_TERMINAL_DATA_ACTIVE_SCREEN, &scr);
  set_bool(env, o, "altScreen", scr == GHOSTTY_TERMINAL_SCREEN_ALTERNATE);
  // Mouse tracking as tsm names it (the highest mode that is on wins, like xterm).
  const char *mouse = mode_on(t, GHOSTTY_MODE_MOUSE_EVENT_ANY) ? "any" : mode_on(t, GHOSTTY_MODE_MOUSE_EVENT_BUTTON) ? "drag"
    : mode_on(t, GHOSTTY_MODE_MOUSE_EVENT_NORMAL) ? "vt200" : mode_on(t, GHOSTTY_MODE_MOUSE_EVENT_X10) ? "x10" : "none";
  napi_create_string_utf8(env, mouse, NAPI_AUTO_LENGTH, &v); napi_set_named_property(env, o, "mouse", v);
  return o;
}

// rowSgr(y) -> string: whole-buffer row y as tsm's History stores it (src/vt.mjs rowToSgr):
// trailing never-written cells dropped, "\x1b[0<sgr>m" when the style changes, "\x1b[0m" at the
// end if any style was open. Built in C in one pass (no cell objects in JS).


// Fast cell decoding. A GhosttyCell is a packed u64 whose layout libghostty publishes in
// ghostty_type_json() but does not freeze. At load, the layout below is checked against the
// linked library by decoding probe cells both ways (ghostty_cell_get vs bits); only if every
// field agrees is the fast path used. Otherwise cell_get is used for every cell.
#define F_TAG(c) ((unsigned)((c) & 0x3))
#define F_CP(c) ((uint32_t)(((c) >> 2) & 0x1FFFFF))
#define F_STYLE(c) ((unsigned)(((c) >> 26) & 0xFFFF))
#define F_WIDE(c) ((unsigned)(((c) >> 42) & 0x3))
static int fast_cells = -1; // -1 unchecked, 0 no, 1 yes
static void check_layout(GhosttyTerminal t) {
  if (fast_cells != -1) return;
  fast_cells = 0;
  // Probe: plain, styled, wide, combining, coloured erase.
  // String pieces split where a hex escape would swallow the next letter.
  const char *probe = "a\x1b[1;31mB\x1b[0m" "\xe6\x97\xa5" "e" "\xcc\x81" "\x1b[44m\x1b[K\x1b[0m";
  GhosttyTerminal p; if (ghostty_terminal_new(NULL, &p, 20, 2) != GHOSTTY_SUCCESS) return;
  ghostty_terminal_vt_write(p, (const uint8_t *)probe, strlen(probe));
  int ok = 1;
  for (uint16_t x = 0; x < 20 && ok; x++) {
    GhosttyPoint pt = { .tag = GHOSTTY_POINT_TAG_ACTIVE, .value = { .coordinate = { .x = x, .y = 0 } } };
    GhosttyGridRef ref; GhosttyCell c;
    if (ghostty_terminal_grid_ref(p, pt, &ref) != GHOSTTY_SUCCESS || ghostty_grid_ref_cell(&ref, &c) != GHOSTTY_SUCCESS) { ok = 0; break; }
    GhosttyCellContentTag tag = 0; GhosttyCellWide w = 0; bool styled = false; uint16_t sid = 0; uint32_t cp = 0;
    ghostty_cell_get(c, GHOSTTY_CELL_DATA_CONTENT_TAG, &tag); ghostty_cell_get(c, GHOSTTY_CELL_DATA_WIDE, &w);
    ghostty_cell_get(c, GHOSTTY_CELL_DATA_HAS_STYLING, &styled); ghostty_cell_get(c, GHOSTTY_CELL_DATA_STYLE_ID, &sid);
    ghostty_cell_get(c, GHOSTTY_CELL_DATA_CODEPOINT, &cp);
    if (F_TAG(c) != (unsigned)tag || F_WIDE(c) != (unsigned)w || (F_STYLE(c) != 0) != styled || F_STYLE(c) != sid) ok = 0;
    if ((tag == GHOSTTY_CELL_CONTENT_CODEPOINT || tag == GHOSTTY_CELL_CONTENT_CODEPOINT_GRAPHEME) && F_CP(c) != cp) ok = 0;
  }
  ghostty_terminal_free(p);
  (void)t;
  fast_cells = ok;
}
static void put_colour(Str *s, int32_t c, int ext, int base, int bright) {
  char b[32]; int k = 0;
  if (c < 0) return;
  if (c >= 0x1000000) k = snprintf(b, sizeof b, ";%d;2;%d;%d;%d", ext, (c >> 16) & 255, (c >> 8) & 255, c & 255);
  else if (c < 8) k = snprintf(b, sizeof b, ";%d", base + c);
  else if (c < 16) k = snprintf(b, sizeof b, ";%d", bright + c - 8);
  else k = snprintf(b, sizeof b, ";%d;5;%d", ext, c);
  put(s, b, (size_t)k);
}
static void put_sgr(Str *s, uint32_t a, int32_t fg, int32_t bg) {
  static const char *codes[8] = { ";1", ";2", ";3", ";4", ";5", ";7", ";8", ";9" };
  for (int i = 0; i < 8; i++) if (a & (1u << i)) put(s, codes[i], 2);
  put_colour(s, fg, 38, 30, 90); put_colour(s, bg, 48, 40, 100);
}
static napi_value m_row_sgr(napi_env env, napi_callback_info info) {
  size_t argc = 1; napi_value argv[1];
  Term *x = this_term(env, info, &argc, argv); if (!x) return NULL;
  uint32_t y = arg_u32(env, argv[0], 0);
  uint16_t cols = 0; ghostty_terminal_get(x->t, GHOSTTY_TERMINAL_DATA_COLS, &cols);
  // Pass 1: per cell width, style and text; find the last written cell.
  typedef struct { int32_t w, fg, bg; uint32_t a; size_t off, len; } C;
  C *cs = calloc(cols ? cols : 1, sizeof(C)); Str txt = { 0 }, out = { 0 };
  if (!cs) { napi_throw_error(env, NULL, "out of memory"); return NULL; }
  int end = 0; uint32_t cps[16]; char u8[16 * 4];
  for (uint16_t cx = 0; cx < cols; cx++) {
    C *c = cs + cx; c->w = 1; c->fg = -1; c->bg = -1; c->a = 0; c->off = txt.n; c->len = 0;
    GhosttyPoint pt = { .tag = GHOSTTY_POINT_TAG_SCREEN, .value = { .coordinate = { .x = cx, .y = y } } };
    GhosttyGridRef ref; GhosttyCell cell;
    if (ghostty_terminal_grid_ref(x->t, pt, &ref) != GHOSTTY_SUCCESS || ghostty_grid_ref_cell(&ref, &cell) != GHOSTTY_SUCCESS) continue;
    GhosttyCellWide wide = GHOSTTY_CELL_WIDE_NARROW; ghostty_cell_get(cell, GHOSTTY_CELL_DATA_WIDE, &wide);
    c->w = wide == GHOSTTY_CELL_WIDE_WIDE ? 2 : (wide == GHOSTTY_CELL_WIDE_SPACER_TAIL || wide == GHOSTTY_CELL_WIDE_SPACER_HEAD) ? 0 : 1;
    bool styled = false; ghostty_cell_get(cell, GHOSTTY_CELL_DATA_HAS_STYLING, &styled);
    if (styled) { GhosttyStyle st; memset(&st, 0, sizeof st); if (ghostty_grid_ref_style(&ref, &st) == GHOSTTY_SUCCESS) { c->fg = colour_of(&st.fg_color); c->bg = colour_of(&st.bg_color); c->a = attrs_of(st.flags); } }
    GhosttyCellContentTag tag = GHOSTTY_CELL_CONTENT_CODEPOINT; ghostty_cell_get(cell, GHOSTTY_CELL_DATA_CONTENT_TAG, &tag);
    if (tag == GHOSTTY_CELL_CONTENT_BG_COLOR_PALETTE) { GhosttyColorPaletteIndex pi = 0; ghostty_cell_get(cell, GHOSTTY_CELL_DATA_COLOR_PALETTE, &pi); c->bg = pi; }
    else if (tag == GHOSTTY_CELL_CONTENT_BG_COLOR_RGB) { GhosttyColorRgb rgb = { 0 }; ghostty_cell_get(cell, GHOSTTY_CELL_DATA_COLOR_RGB, &rgb); c->bg = 0x1000000 | (rgb.r << 16) | (rgb.g << 8) | rgb.b; }
    bool has = false; ghostty_cell_get(cell, GHOSTTY_CELL_DATA_HAS_TEXT, &has);
    if (has && c->w != 0) {
      size_t k = 0, n = 0;
      if (ghostty_grid_ref_graphemes(&ref, cps, 16, &k) == GHOSTTY_SUCCESS)
        for (size_t i = 0; i < k; i++) {
          uint32_t cp = cps[i]; if (!cp) continue;
          if (cp < 0x80) u8[n++] = (char)cp;
          else if (cp < 0x800) { u8[n++] = 0xC0 | (cp >> 6); u8[n++] = 0x80 | (cp & 0x3F); }
          else if (cp < 0x10000) { u8[n++] = 0xE0 | (cp >> 12); u8[n++] = 0x80 | ((cp >> 6) & 0x3F); u8[n++] = 0x80 | (cp & 0x3F); }
          else { u8[n++] = 0xF0 | (cp >> 18); u8[n++] = 0x80 | ((cp >> 12) & 0x3F); u8[n++] = 0x80 | ((cp >> 6) & 0x3F); u8[n++] = 0x80 | (cp & 0x3F); }
        }
      put(&txt, u8, n); c->len = n;
    }
    // "never written" = no text, width 1, no style, default colours (rowToSgr's trailing test)
    if (c->len || c->w != 1 || c->a || c->fg >= 0 || c->bg >= 0) end = cx + 1;
  }
  // Pass 2: the SGR string.
  char prev[160]; size_t prevn = 0; bool open = false;
  Str cur = { 0 };
  for (int cx = 0; cx < end; cx++) {
    C *c = cs + cx; if (c->w == 0) continue;
    cur.n = 0; put_sgr(&cur, c->a, c->fg, c->bg);
    if (cur.n != prevn || (cur.n && memcmp(cur.p, prev, cur.n))) {
      put(&out, "\x1b[0", 3); if (cur.n) put(&out, cur.p, cur.n); put(&out, "m", 1);
      prevn = cur.n < sizeof prev ? cur.n : sizeof prev; if (cur.n) memcpy(prev, cur.p, prevn);
      open = cur.n > 0;
    }
    if (c->len) put(&out, txt.p + c->off, c->len); else put(&out, " ", 1);
  }
  if (open) put(&out, "\x1b[0m", 4);
  napi_value v; napi_create_string_utf8(env, out.p ? out.p : "", out.n, &v);
  free(cs); free(txt.p); free(out.p); free(cur.p);
  return v;
}

// rowWrapped(y) -> whether whole-buffer row y continues the row above (a soft wrap).
static napi_value m_row_wrapped(napi_env env, napi_callback_info info) {
  size_t argc = 1; napi_value argv[1];
  Term *x = this_term(env, info, &argc, argv); if (!x) return NULL;
  uint32_t y = arg_u32(env, argv[0], 0);
  bool w = false;
  GhosttyPoint pt = { .tag = GHOSTTY_POINT_TAG_SCREEN, .value = { .coordinate = { .x = 0, .y = y } } };
  GhosttyGridRef ref; GhosttyRow row;
  if (ghostty_terminal_grid_ref(x->t, pt, &ref) == GHOSTTY_SUCCESS && ghostty_grid_ref_row(&ref, &row) == GHOSTTY_SUCCESS) ghostty_row_get(row, GHOSTTY_ROW_DATA_WRAP_CONTINUATION, &w);
  napi_value v; napi_get_boolean(env, w, &v); return v;
}

// Viewport row 0 as a whole-buffer row, and whether the viewport follows the output.
static size_t view_row(Term *x) {
  GhosttyPoint pt = { .tag = GHOSTTY_POINT_TAG_VIEWPORT, .value = { .coordinate = { .x = 0, .y = 0 } } };
  GhosttyGridRef ref; GhosttyPointCoordinate at = { 0 };
  if (ghostty_terminal_grid_ref(x->t, pt, &ref) == GHOSTTY_SUCCESS && ghostty_terminal_point_from_grid_ref(x->t, &ref, GHOSTTY_POINT_TAG_SCREEN, &at) == GHOSTTY_SUCCESS) return at.y;
  return 0;
}
static bool view_at_bottom(Term *x) {
  size_t sb = 0; ghostty_terminal_get(x->t, GHOSTTY_TERMINAL_DATA_SCROLLBACK_ROWS, &sb);
  return view_row(x) >= sb;
}

// spill(count, from) -> [{ sgr, wrapped }] for whole-buffer rows from .. count - 1, as tsm's
// History stores them (same format as rowSgr). One render-state update per call reads them all.
static napi_value m_spill(napi_env env, napi_callback_info info) {
  size_t argc = 2; napi_value argv[2];
  Term *x = this_term(env, info, &argc, argv); if (!x) return NULL;
  uint32_t want = arg_u32(env, argv[0], 0);
  // from: the first row wanted (rows before it were handed over by an earlier call): the
  // viewport starts there instead of at the top, so each row is read once, not again per write.
  uint32_t from = argc > 1 ? arg_u32(env, argv[1], 0) : 0;
  if (from > want) from = want;
  want -= from;
  // Result: { sgr: [string per row], wrapped: Uint8Array } (two flat values, no object per row).
  napi_value res, arr, wab, wta; uint8_t *wraps = NULL;
  napi_create_object(env, &res);
  napi_create_array_with_length(env, want, &arr);
  napi_create_arraybuffer(env, want ? want : 1, (void **)&wraps, &wab);
  napi_create_typedarray(env, napi_uint8_array, want, wab, 0, &wta);
  napi_set_named_property(env, res, "sgr", arr);
  napi_set_named_property(env, res, "wrapped", wta);
  if (!want) return res;
  if (!x->rs) { ghostty_render_state_new(NULL, &x->rs); ghostty_render_state_row_iterator_new(NULL, &x->it); ghostty_render_state_row_cells_new(NULL, &x->cells); }
  uint16_t rows = 0; ghostty_terminal_get(x->t, GHOSTTY_TERMINAL_DATA_ROWS, &rows);
  // The reader moves the viewport; remember where it was (a user may be scrolled back).
  size_t saved_row = view_row(x); bool saved_bottom = view_at_bottom(x);
  // Viewport at the top of the scrollback, overscan below it: rows 0 .. rows + below.
  GhosttyTerminalScrollViewport top = { .tag = GHOSTTY_TERMINAL_SCROLL_VIEWPORT_ROW, .value = { .row = from } };
  ghostty_terminal_scroll_viewport(x->t, top);
  uint32_t below = want > rows ? want - rows : 0; if (below > 65535) below = 65535;
  GhosttyRenderStateOverscan os = { .above = 0, .below = (uint16_t)below };
  ghostty_render_state_set(x->rs, GHOSTTY_RENDER_STATE_OPT_OVERSCAN, &os);
  ghostty_render_state_update(x->rs, x->t);
  ghostty_render_state_get(x->rs, GHOSTTY_RENDER_STATE_DATA_ROW_ITERATOR, &x->it);
  Str out = { 0 }, cur = { 0 }; uint32_t cps[16];
  typedef struct { int32_t w, fg, bg; uint32_t a; size_t off, len; } C;
  uint16_t cols = 0; ghostty_terminal_get(x->t, GHOSTTY_TERMINAL_DATA_COLS, &cols);
  C *cs = calloc(cols ? cols : 1, sizeof(C)); Str txt = { 0 };
  uint32_t done = 0;
  while (done < want && ghostty_render_state_row_iterator_next(x->it)) {
    GhosttyRow raw = 0; bool wrapped = false;
    if (ghostty_render_state_row_get(x->it, GHOSTTY_RENDER_STATE_ROW_DATA_RAW, &raw) == GHOSTTY_SUCCESS) ghostty_row_get(raw, GHOSTTY_ROW_DATA_WRAP_CONTINUATION, &wrapped);
    ghostty_render_state_row_get(x->it, GHOSTTY_RENDER_STATE_ROW_DATA_CELLS, &x->cells);
    txt.n = 0; int end = 0, cx = 0;
    // Room for the whole row in ASCII, so the common case writes bytes directly.
    if (txt.cap < (size_t)cols + 1) { char *q = realloc(txt.p, (size_t)cols * 2 + 64); if (!q) break; txt.p = q; txt.cap = (size_t)cols * 2 + 64; }
    // Bulk raw cells of the row (one call); cells that need more than their packed value (a
    // style, a grapheme cluster, non-ASCII text) are read through the row-cells cursor, which
    // is moved to them with row_cells_select.
    GhosttyCellsView view = { 0 };
    bool bulk = fast_cells == 1 && ghostty_render_state_row_get(x->it, GHOSTTY_RENDER_STATE_ROW_DATA_CELLS_RAW, &view) == GHOSTTY_SUCCESS && view.len;
    for (; cx < cols && (bulk ? (size_t)cx < view.len : ghostty_render_state_row_cells_next(x->cells)); cx++) {
      C *c = cs + cx; c->w = 1; c->fg = -1; c->bg = -1; c->a = 0; c->off = txt.n; c->len = 0;
      GhosttyCell cell = 0;
      if (bulk) cell = view.ptr[cx];
      else ghostty_render_state_row_cells_get(x->cells, GHOSTTY_RENDER_STATE_ROW_CELLS_DATA_RAW, &cell);
      GhosttyCellWide wide; bool styled; GhosttyCellContentTag tag; bool has; uint32_t cp1 = 0;
      if (fast_cells == 1) {
        wide = (GhosttyCellWide)F_WIDE(cell); styled = F_STYLE(cell) != 0; tag = (GhosttyCellContentTag)F_TAG(cell);
        cp1 = F_CP(cell); has = (tag == GHOSTTY_CELL_CONTENT_CODEPOINT || tag == GHOSTTY_CELL_CONTENT_CODEPOINT_GRAPHEME) && cp1 != 0;
      } else {
        wide = GHOSTTY_CELL_WIDE_NARROW; ghostty_cell_get(cell, GHOSTTY_CELL_DATA_WIDE, &wide);
        styled = false; ghostty_cell_get(cell, GHOSTTY_CELL_DATA_HAS_STYLING, &styled);
        tag = GHOSTTY_CELL_CONTENT_CODEPOINT; ghostty_cell_get(cell, GHOSTTY_CELL_DATA_CONTENT_TAG, &tag);
        has = false; ghostty_cell_get(cell, GHOSTTY_CELL_DATA_HAS_TEXT, &has);
      }
      c->w = wide == GHOSTTY_CELL_WIDE_WIDE ? 2 : (wide == GHOSTTY_CELL_WIDE_SPACER_TAIL || wide == GHOSTTY_CELL_WIDE_SPACER_HEAD) ? 0 : 1;
      bool plain_ascii = has && c->w != 0 && fast_cells == 1 && tag == GHOSTTY_CELL_CONTENT_CODEPOINT && cp1 < 0x80;
      bool need_cursor = styled || (has && c->w != 0 && !plain_ascii);
      if (bulk && need_cursor) ghostty_render_state_row_cells_select(x->cells, (uint16_t)cx);
      if (styled) { GhosttyStyle st; memset(&st, 0, sizeof st); if (ghostty_render_state_row_cells_get(x->cells, GHOSTTY_RENDER_STATE_ROW_CELLS_DATA_STYLE, &st) == GHOSTTY_SUCCESS) { c->fg = colour_of(&st.fg_color); c->bg = colour_of(&st.bg_color); c->a = attrs_of(st.flags); } }
      if (tag == GHOSTTY_CELL_CONTENT_BG_COLOR_PALETTE) { GhosttyColorPaletteIndex pi = 0; ghostty_cell_get(cell, GHOSTTY_CELL_DATA_COLOR_PALETTE, &pi); c->bg = pi; }
      else if (tag == GHOSTTY_CELL_CONTENT_BG_COLOR_RGB) { GhosttyColorRgb rgb = { 0 }; ghostty_cell_get(cell, GHOSTTY_CELL_DATA_COLOR_RGB, &rgb); c->bg = 0x1000000 | (rgb.r << 16) | (rgb.g << 8) | rgb.b; }
      if (plain_ascii) {
        // Plain ASCII (most output): no grapheme lookup; the buffer was reserved for the row.
        txt.p[txt.n++] = (char)cp1; c->len = 1;
      } else if (has && c->w != 0) {
        char u8[16 * 4]; size_t n = 0;
        GhosttyCodepointBuffer gb = { .ptr = cps, .cap = 16 };
        ghostty_render_state_row_cells_get(x->cells, GHOSTTY_RENDER_STATE_ROW_CELLS_DATA_GRAPHEMES_BUF, &gb);
        size_t k = gb.len < 16 ? gb.len : 16;
        for (size_t i = 0; i < k; i++) {
          uint32_t cp = cps[i]; if (!cp) continue;
          if (cp < 0x80) u8[n++] = (char)cp;
          else if (cp < 0x800) { u8[n++] = 0xC0 | (cp >> 6); u8[n++] = 0x80 | (cp & 0x3F); }
          else if (cp < 0x10000) { u8[n++] = 0xE0 | (cp >> 12); u8[n++] = 0x80 | ((cp >> 6) & 0x3F); u8[n++] = 0x80 | (cp & 0x3F); }
          else { u8[n++] = 0xF0 | (cp >> 18); u8[n++] = 0x80 | ((cp >> 12) & 0x3F); u8[n++] = 0x80 | ((cp >> 6) & 0x3F); u8[n++] = 0x80 | (cp & 0x3F); }
        }
        put(&txt, u8, n); c->len = n;
      }
      if (c->len || c->w != 1 || c->a || c->fg >= 0 || c->bg >= 0) end = cx + 1;
    }
    // the row's SGR string (as rowToSgr)
    out.n = 0; char prev[160]; size_t prevn = 0; bool open = false;
    int32_t pa = 0, pfg = -1, pbg = -1; // the style in force (start: default)
    for (int i = 0; i < end; i++) {
      C *c = cs + i; if (c->w == 0) continue;
      // Build the SGR only when the style changes (compare the numbers, not strings).
      if ((int32_t)c->a != pa || c->fg != pfg || c->bg != pbg) {
        cur.n = 0; put_sgr(&cur, c->a, c->fg, c->bg);
        put(&out, "\x1b[0", 3); if (cur.n) put(&out, cur.p, cur.n); put(&out, "m", 1);
        pa = (int32_t)c->a; pfg = c->fg; pbg = c->bg;
        open = cur.n > 0;
      }
      // Runs of plain text copied at once.
      int j = i; size_t from = c->off, len = 0;
      while (j < end) { C *d = cs + j; if (d->w == 0) { j++; continue; } if ((int32_t)d->a != pa || d->fg != pfg || d->bg != pbg || !d->len || d->off != from + len) break; len += d->len; j++; }
      if (len) { put(&out, txt.p + from, len); i = j - 1; continue; }
      if (c->len) put(&out, txt.p + c->off, c->len); else put(&out, " ", 1);
    }
    (void)prev; (void)prevn;
    if (open) put(&out, "\x1b[0m", 4);
    napi_value sv; napi_create_string_utf8(env, out.p ? out.p : "", out.n, &sv);
    napi_set_element(env, arr, done, sv);
    wraps[done++] = wrapped ? 1 : 0;
  }
  free(cs); free(txt.p); free(out.p); free(cur.p);
  // Back where the view was: following the output, or the row a scrolled-back user was on.
  GhosttyTerminalScrollViewport back = { .tag = saved_bottom ? GHOSTTY_TERMINAL_SCROLL_VIEWPORT_BOTTOM : GHOSTTY_TERMINAL_SCROLL_VIEWPORT_ROW, .value = { .row = saved_row } };
  ghostty_terminal_scroll_viewport(x->t, back);
  return res;
}

// normalScreen() -> a second terminal object holding a copy of this one, switched to the normal
// screen, or null. libghostty only reads the active screen; while a full-screen program is on the
// alternate one, serialize needs the normal screen under it. The copy goes through the snapshot
// format, so this terminal is not touched. null when the copy fails (e.g. mid-sequence).
static napi_value wrap_terminal(napi_env env, Term *x);
static napi_value m_normal_screen(napi_env env, napi_callback_info info) {
  size_t argc = 0; Term *x = this_term(env, info, &argc, NULL); if (!x) return NULL;
  napi_value nul; napi_get_null(env, &nul);
  uint8_t *buf = NULL; size_t len = 0;
  if (ghostty_snapshot_encode_alloc(x->t, NULL, &buf, &len) != GHOSTTY_SUCCESS) return nul;
  GhosttySnapshotDecoder d = NULL; GhosttyTerminal copy = NULL;
  if (ghostty_snapshot_decoder_new_buf(NULL, &d, buf, len) == GHOSTTY_SUCCESS) {
    if (ghostty_snapshot_decoder_decode(d, &copy) != GHOSTTY_SUCCESS) copy = NULL;
    ghostty_snapshot_decoder_free(d);
  }
  ghostty_free(NULL, buf, len);
  if (!copy) return nul;
  ghostty_terminal_vt_write(copy, (const uint8_t *)"\x1b[?1049l", 8);
  Term *y = calloc(1, sizeof(Term)); if (!y) { ghostty_terminal_free(copy); return nul; }
  y->t = copy;
  return wrap_terminal(env, y);
}

// scrollView(delta | null to bottom) and viewTop: libghostty's viewport, for scrolling back.
static napi_value m_scroll_view(napi_env env, napi_callback_info info) {
  size_t argc = 1; napi_value argv[1];
  Term *x = this_term(env, info, &argc, argv); if (!x) return NULL;
  napi_valuetype ty = napi_undefined; if (argc) napi_typeof(env, argv[0], &ty);
  GhosttyTerminalScrollViewport b;
  if (ty == napi_number) { double d = 0; napi_get_value_double(env, argv[0], &d); b.tag = GHOSTTY_TERMINAL_SCROLL_VIEWPORT_DELTA; b.value.delta = (intptr_t)d; }
  else if (ty == napi_string) { char k[8] = { 0 }; size_t n; napi_get_value_string_utf8(env, argv[0], k, sizeof k, &n); b.tag = k[0] == 't' ? GHOSTTY_TERMINAL_SCROLL_VIEWPORT_TOP : GHOSTTY_TERMINAL_SCROLL_VIEWPORT_BOTTOM; }
  else b.tag = GHOSTTY_TERMINAL_SCROLL_VIEWPORT_BOTTOM;
  ghostty_terminal_scroll_viewport(x->t, b);
  return NULL;
}
static napi_value m_view_top(napi_env env, napi_callback_info info) {
  size_t argc = 0; Term *x = this_term(env, info, &argc, NULL); if (!x) return NULL;
  // Row 0 of the viewport, as a whole-buffer row.
  GhosttyPoint pt = { .tag = GHOSTTY_POINT_TAG_VIEWPORT, .value = { .coordinate = { .x = 0, .y = 0 } } };
  GhosttyGridRef ref; GhosttyPointCoordinate at = { 0 }; double y = 0;
  if (ghostty_terminal_grid_ref(x->t, pt, &ref) == GHOSTTY_SUCCESS && ghostty_terminal_point_from_grid_ref(x->t, &ref, GHOSTTY_POINT_TAG_SCREEN, &at) == GHOSTTY_SUCCESS) y = at.y;
  napi_value v; napi_create_double(env, y, &v); return v;
}

// linkAt(x, y) -> OSC 8 URI at whole-buffer cell (x, y), or null.
static napi_value m_link_at(napi_env env, napi_callback_info info) {
  size_t argc = 2; napi_value argv[2];
  Term *x = this_term(env, info, &argc, argv); if (!x) return NULL;
  uint32_t cx = arg_u32(env, argv[0], 0), cy = arg_u32(env, argv[1], 0);
  GhosttyPoint pt = { .tag = GHOSTTY_POINT_TAG_SCREEN, .value = { .coordinate = { .x = (uint16_t)cx, .y = cy } } };
  GhosttyGridRef ref; napi_value v;
  if (ghostty_terminal_grid_ref(x->t, pt, &ref) != GHOSTTY_SUCCESS) { napi_get_null(env, &v); return v; }
  char buf[4096]; size_t n = 0;
  if (ghostty_grid_ref_hyperlink_uri(&ref, (uint8_t *)buf, sizeof buf, &n) != GHOSTTY_SUCCESS || !n) { napi_get_null(env, &v); return v; }
  napi_create_string_utf8(env, buf, n < sizeof buf ? n : sizeof buf, &v); return v;
}

// Pins: a tracked reference on a screen row that follows scrolling, reflow and pruning
// (libghostty's tracked grid refs). tsm pins pictures to the text line they were drawn on.
typedef struct { GhosttyTrackedGridRef ref; bool alt; Term *x; } Pin;
static void pin_finalize(napi_env env, void *data, void *hint) { (void)env; (void)hint; Pin *p = data; if (p->ref) ghostty_tracked_grid_ref_free(p->ref); free(p); }
// pinNew(y) -> handle for active-screen row y, or null.
static napi_value m_pin_new(napi_env env, napi_callback_info info) {
  size_t argc = 1; napi_value argv[1];
  Term *x = this_term(env, info, &argc, argv); if (!x) return NULL;
  uint32_t y = arg_u32(env, argv[0], 0);
  Pin *p = calloc(1, sizeof(Pin)); napi_value v;
  GhosttyPoint pt = { .tag = GHOSTTY_POINT_TAG_ACTIVE, .value = { .coordinate = { .x = 0, .y = y } } };
  if (!p || ghostty_terminal_grid_ref_track(x->t, pt, &p->ref) != GHOSTTY_SUCCESS) { free(p); napi_get_null(env, &v); return v; }
  GhosttyTerminalScreen scr = GHOSTTY_TERMINAL_SCREEN_PRIMARY; ghostty_terminal_get(x->t, GHOSTTY_TERMINAL_DATA_ACTIVE_SCREEN, &scr);
  p->alt = scr == GHOSTTY_TERMINAL_SCREEN_ALTERNATE; p->x = x;
  napi_create_external(env, p, pin_finalize, NULL, &v);
  return v;
}
// pinRow(handle) -> screen row now (negative = scrolled up into history), or null once its line
// is gone or the other screen is active.
static napi_value m_pin_row(napi_env env, napi_callback_info info) {
  size_t argc = 1; napi_value argv[1], v;
  Term *x = this_term(env, info, &argc, argv); if (!x) return NULL;
  Pin *p = NULL; napi_get_value_external(env, argv[0], (void **)&p);
  GhosttyTerminalScreen scr = GHOSTTY_TERMINAL_SCREEN_PRIMARY; ghostty_terminal_get(x->t, GHOSTTY_TERMINAL_DATA_ACTIVE_SCREEN, &scr);
  GhosttyPointCoordinate at = { 0 };
  if (!p || !p->ref || (scr == GHOSTTY_TERMINAL_SCREEN_ALTERNATE) != p->alt || !ghostty_tracked_grid_ref_has_value(p->ref)
      || ghostty_tracked_grid_ref_point(p->ref, GHOSTTY_POINT_TAG_SCREEN, &at) != GHOSTTY_SUCCESS) { napi_get_null(env, &v); return v; }
  size_t sb = 0; ghostty_terminal_get(x->t, GHOSTTY_TERMINAL_DATA_SCROLLBACK_ROWS, &sb);
  napi_create_double(env, (double)at.y - (double)sb, &v); return v;
}
static napi_value m_pin_alive(napi_env env, napi_callback_info info) {
  size_t argc = 1; napi_value argv[1], v; napi_get_cb_info(env, info, &argc, argv, NULL, NULL);
  Pin *p = NULL; napi_get_value_external(env, argv[0], (void **)&p);
  napi_get_boolean(env, p && p->ref && ghostty_tracked_grid_ref_has_value(p->ref), &v); return v;
}
static napi_value m_pin_free(napi_env env, napi_callback_info info) {
  size_t argc = 1; napi_value argv[1]; napi_get_cb_info(env, info, &argc, argv, NULL, NULL);
  Pin *p = NULL; napi_get_value_external(env, argv[0], (void **)&p);
  if (p && p->ref) { ghostty_tracked_grid_ref_free(p->ref); p->ref = NULL; }
  return NULL;
}

// setCellSize(w, h): pixels per cell, for CSI 14/16 t answers.
static napi_value m_cell_size(napi_env env, napi_callback_info info) {
  size_t argc = 2; napi_value argv[2];
  Term *x = this_term(env, info, &argc, argv); if (!x) return NULL;
  x->cell_w = arg_u32(env, argv[0], 9); x->cell_h = arg_u32(env, argv[1], 18);
  return NULL;
}

// terminal(cols, rows, scrollbackLines) -> object
static napi_value m_terminal(napi_env env, napi_callback_info info) {
  size_t argc = 3; napi_value argv[3];
  CHECK(napi_get_cb_info(env, info, &argc, argv, NULL, NULL));
  uint32_t cols = argc > 0 ? arg_u32(env, argv[0], 80) : 80, rows = argc > 1 ? arg_u32(env, argv[1], 24) : 24;
  Term *x = calloc(1, sizeof(Term)); if (!x) { napi_throw_error(env, NULL, "out of memory"); return NULL; }
  if (ghostty_terminal_new(NULL, &x->t, (uint16_t)cols, (uint16_t)rows) != GHOSTTY_SUCCESS) { free(x); napi_throw_error(env, NULL, "ghostty_terminal_new failed"); return NULL; }
  // No pruning by libghostty itself: index.mjs hands old rows to tsm's history first, then trims.
  { size_t unlimited = SIZE_MAX; ghostty_terminal_set(x->t, GHOSTTY_TERMINAL_OPT_SCROLLBACK_MAX_LINES, &unlimited); ghostty_terminal_set(x->t, GHOSTTY_TERMINAL_OPT_SCROLLBACK_MAX_BYTES, &unlimited); }
  check_layout(x->t);
  ghostty_terminal_set(x->t, GHOSTTY_TERMINAL_OPT_USERDATA, x);
  ghostty_terminal_set(x->t, GHOSTTY_TERMINAL_OPT_WRITE_PTY, (const void *)on_write_pty);
  ghostty_terminal_set(x->t, GHOSTTY_TERMINAL_OPT_TITLE_CHANGED, (const void *)on_title);
  { size_t maxb = 64 << 20; ghostty_terminal_set(x->t, GHOSTTY_TERMINAL_OPT_UNKNOWN_MAX_BYTES, &maxb); }
  ghostty_terminal_set(x->t, GHOSTTY_TERMINAL_OPT_UNKNOWN_SEQUENCE, (const void *)on_unknown);
  ghostty_terminal_set(x->t, GHOSTTY_TERMINAL_OPT_PROGRAM_STATUS, (const void *)on_status);
  ghostty_terminal_set(x->t, GHOSTTY_TERMINAL_OPT_PWD_CHANGED, (const void *)on_pwd);
  ghostty_terminal_set(x->t, GHOSTTY_TERMINAL_OPT_PROGRESS_REPORT, (const void *)on_progress);
  // CSI 14/16/18/19 t: libghostty asks on_size. tsm answers 14 and 16 itself (from the attached
  // terminal's cell size, through its CSI t hook); index.mjs drops libghostty's answer for those
  // and keeps 18/19 (size in cells), which tsm leaves to the engine, as with xterm.
  ghostty_terminal_set(x->t, GHOSTTY_TERMINAL_OPT_SIZE, (const void *)on_size);
  // Kitty graphics: tsm handles pictures itself (its own placements, sent to the window):
  // storage 0 turns libghostty's off, so every kitty APC reaches on_unknown untouched.
  { uint64_t zero = 0; ghostty_terminal_set(x->t, GHOSTTY_TERMINAL_OPT_KITTY_IMAGE_STORAGE_LIMIT, &zero); }
  return wrap_terminal(env, x);
}
// The JS object around a terminal, with all its methods.
static napi_value wrap_terminal(napi_env env, Term *x) {
  napi_value o; napi_create_object(env, &o);
  CHECK(napi_wrap(env, o, x, term_free, NULL, NULL));
  napi_property_descriptor props[] = {
    { "write", NULL, m_write, NULL, NULL, NULL, napi_default, NULL },
    { "resize", NULL, m_resize, NULL, NULL, NULL, napi_default, NULL },
    { "free", NULL, m_free, NULL, NULL, NULL, napi_default, NULL },
    { "info", NULL, m_info, NULL, NULL, NULL, napi_default, NULL },
    { "rowText", NULL, m_row_text, NULL, NULL, NULL, napi_default, NULL },
    { "rowFill", NULL, m_row_fill, NULL, NULL, NULL, napi_default, NULL },
    { "drain", NULL, m_drain, NULL, NULL, NULL, napi_default, NULL },
    { "scrollbackRows", NULL, m_sb_rows, NULL, NULL, NULL, napi_default, NULL },
    { "trimHanded", NULL, m_trim_handed, NULL, NULL, NULL, napi_default, NULL },
    { "rowSgr", NULL, m_row_sgr, NULL, NULL, NULL, napi_default, NULL },
    { "rowWrapped", NULL, m_row_wrapped, NULL, NULL, NULL, napi_default, NULL },
    { "spill", NULL, m_spill, NULL, NULL, NULL, napi_default, NULL },
    { "normalScreen", NULL, m_normal_screen, NULL, NULL, NULL, napi_default, NULL },
    { "scrollView", NULL, m_scroll_view, NULL, NULL, NULL, napi_default, NULL },
    { "viewTop", NULL, m_view_top, NULL, NULL, NULL, napi_default, NULL },
    { "linkAt", NULL, m_link_at, NULL, NULL, NULL, napi_default, NULL },
    { "setCellSize", NULL, m_cell_size, NULL, NULL, NULL, napi_default, NULL },
    { "pinNew", NULL, m_pin_new, NULL, NULL, NULL, napi_default, NULL },
    { "pinRow", NULL, m_pin_row, NULL, NULL, NULL, napi_default, NULL },
    { "pinAlive", NULL, m_pin_alive, NULL, NULL, NULL, napi_default, NULL },
    { "pinFree", NULL, m_pin_free, NULL, NULL, NULL, napi_default, NULL },
    { "modes", NULL, m_modes, NULL, NULL, NULL, napi_default, NULL },
  };
  napi_define_properties(env, o, sizeof props / sizeof props[0], props);
  return o;
}

static napi_value m_fast(napi_env env, napi_callback_info info) { (void)info; napi_value v; napi_get_boolean(env, fast_cells == 1, &v); return v; }

NAPI_MODULE_INIT() {
  napi_value fn;
  napi_create_function(env, "fastCells", NAPI_AUTO_LENGTH, m_fast, NULL, &fn);
  napi_set_named_property(env, exports, "fastCells", fn);
  napi_create_function(env, "terminal", NAPI_AUTO_LENGTH, m_terminal, NULL, &fn);
  napi_set_named_property(env, exports, "terminal", fn);
  return exports;
}
