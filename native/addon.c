// Node-API addon around libghostty-vt: one terminal per object.
// First slice: create, write, resize, free, size, cursor, and one row's text.
// The engine interface tsm uses is built on these in index.mjs.
#include <node_api.h>
#include <ghostty/vt.h>
#include <stdlib.h>
#include <string.h>

typedef struct { GhosttyTerminal t; } Term;

#define CHECK(call) do { if ((call) != napi_ok) { napi_throw_error(env, NULL, #call " failed"); return NULL; } } while (0)

static void term_free(napi_env env, void *data, void *hint) {
  (void)env; (void)hint;
  Term *x = data;
  if (x->t) ghostty_terminal_free(x->t);
  free(x);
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

// write(buffer | string)
static napi_value m_write(napi_env env, napi_callback_info info) {
  size_t argc = 1; napi_value argv[1];
  Term *x = this_term(env, info, &argc, argv); if (!x) return NULL;
  bool isbuf = false; napi_is_buffer(env, argv[0], &isbuf);
  if (isbuf) {
    void *data; size_t len; CHECK(napi_get_buffer_info(env, argv[0], &data, &len));
    ghostty_terminal_vt_write(x->t, (const uint8_t *)data, len);
  } else {
    size_t len; CHECK(napi_get_value_string_utf8(env, argv[0], NULL, 0, &len));
    char *s = malloc(len + 1); if (!s) { napi_throw_error(env, NULL, "out of memory"); return NULL; }
    napi_get_value_string_utf8(env, argv[0], s, len + 1, &len);
    ghostty_terminal_vt_write(x->t, (const uint8_t *)s, len);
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

// terminal(cols, rows, scrollbackLines) -> object
static napi_value m_terminal(napi_env env, napi_callback_info info) {
  size_t argc = 3; napi_value argv[3];
  CHECK(napi_get_cb_info(env, info, &argc, argv, NULL, NULL));
  uint32_t cols = argc > 0 ? arg_u32(env, argv[0], 80) : 80, rows = argc > 1 ? arg_u32(env, argv[1], 24) : 24;
  Term *x = calloc(1, sizeof(Term)); if (!x) { napi_throw_error(env, NULL, "out of memory"); return NULL; }
  if (ghostty_terminal_new(NULL, &x->t, (uint16_t)cols, (uint16_t)rows) != GHOSTTY_SUCCESS) { free(x); napi_throw_error(env, NULL, "ghostty_terminal_new failed"); return NULL; }
  if (argc > 2) { size_t sb = arg_u32(env, argv[2], 1000); ghostty_terminal_set(x->t, GHOSTTY_TERMINAL_OPT_SCROLLBACK_MAX_LINES, &sb); }
  napi_value o; napi_create_object(env, &o);
  CHECK(napi_wrap(env, o, x, term_free, NULL, NULL));
  napi_property_descriptor props[] = {
    { "write", NULL, m_write, NULL, NULL, NULL, napi_default, NULL },
    { "resize", NULL, m_resize, NULL, NULL, NULL, napi_default, NULL },
    { "free", NULL, m_free, NULL, NULL, NULL, napi_default, NULL },
    { "info", NULL, m_info, NULL, NULL, NULL, napi_default, NULL },
    { "rowText", NULL, m_row_text, NULL, NULL, NULL, napi_default, NULL },
  };
  napi_define_properties(env, o, sizeof props / sizeof props[0], props);
  return o;
}

NAPI_MODULE_INIT() {
  napi_value fn;
  napi_create_function(env, "terminal", NAPI_AUTO_LENGTH, m_terminal, NULL, &fn);
  napi_set_named_property(env, exports, "terminal", fn);
  return exports;
}
