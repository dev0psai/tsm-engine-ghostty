// tsm terminal engine on libghostty-vt. Implements the interface in tsm's src/vt.mjs.
//
// EARLY: only part of the interface is real (see README, Progress). The rest throws
// "not implemented", so a tsm that uses an unfinished part fails loudly in tests instead
// of showing a wrong screen. Do not set "engine": "ghostty" on a machine you work on yet.

import { createRequire } from "node:module";
const require = createRequire(import.meta.url);
const native = require("./build/Release/ghostty_vt.node");

/** The engine API version tsm checks (tsm src/vt.mjs ENGINE_API). */
export const TSM_ENGINE_API = 1;

const colour = (v) => (v < 0 ? null : v >= 0x1000000 ? { rgb: v & 0xffffff } : { p: v });
const todo = (what) => () => { throw new Error(`tsm-engine-ghostty: ${what} is not implemented yet`); };
const none = { dispose() { } };

export function createVT({ cols = 80, rows = 24, scrollback = 200 } = {}) {
  let t = native.terminal(cols, rows);
  let limit = scrollback;            // live scrollback rows kept (tsm moves older ones into its history)
  let trimmed = 0;                   // rows dropped from the front since creation
  let handed = 0;                    // rows at the front already given to onScrolledOff, not yet trimmed
  // libghostty trims whole pages only (hundreds of rows), so rows handed to tsm can stay in the
  // buffer for a while: `handed` keeps each row from being handed over twice.
  const parsed = new Set(), titles = new Set(), replies = new Set(), offs = new Set();
  const cellsOf = (r) => {
    const { text, meta } = r, out = new Array(text.length);
    for (let x = 0; x < text.length; x++) {
      const w = meta[x * 4];
      out[x] = { ch: w === 0 ? "" : text[x], w, fg: colour(meta[x * 4 + 1]), bg: colour(meta[x * 4 + 2]), attrs: meta[x * 4 + 3] };
    }
    return out;
  };
  /** Row y of the whole buffer (scrollback first, then the screen), as tsm reads rows. */
  const rowView = (y) => {
    let r = null; const get = () => (r ??= t.rowCells(y, true));
    return {
      text: (trimRight = true) => { const s = get().text.map((c, i) => (get().meta[i * 4] === 0 ? "" : c || " ")).join(""); return trimRight ? s.replace(/\s+$/, "") : s; },
      cells: () => cellsOf(get()),
      get wrapped() { return r ? r.wrapped : t.rowWrapped(y); }, // the flag alone, without loading the row
    };
  };
  /** Rows beyond `limit` leave the live scrollback: tsm's history gets them first, then they go. */
  const spill = () => {
    const sb = t.scrollbackRows(), extra = sb - limit;
    if (extra <= handed) return;
    // Hand over every row above the live limit first (read in one pass in C, as tsm's History
    // stores them). Then the native side frees only whole storage pages that lie entirely in the
    // handed-over rows: libghostty prunes by page, so anything finer would lose unhanded rows
    // (it checks, and throws rather than lose one).
    if (offs.size) {
      const got = t.spill(extra, handed);
      for (let i = 0; i < got.sgr.length; i++) {
        const y = handed + i, sgr = got.sgr[i];
        const off = { wrapped: got.wrapped[i] === 1, sgr: () => sgr, cells: () => rowView(y).cells() };
        for (const fn of offs) { try { fn(off); } catch { } }
      }
    }
    handed = extra;
    const gone = t.trimHanded(handed);
    trimmed += gone; handed -= gone;
  };
  const vt = {
    engine: "ghostty",
    get cols() { return t.info().cols; },
    get rows() { return t.info().rows; },
    // libghostty-vt parses synchronously: the callback (and onParsed) run right after.
    write(data, cb) {
      t.write(typeof data === "string" ? data : Buffer.from(data));
      // Replies (DSR, DA…) and title changes collected during the write, delivered after it.
      const d = t.drain();
      if (d.reply) { const s = d.reply.toString("latin1"); for (const fn of replies) { try { fn(s); } catch { } } }
      for (const title of d.titles) for (const fn of titles) { try { fn(title); } catch { } }
      spill();
      for (const fn of parsed) { try { fn(); } catch { } }
      if (cb) queueMicrotask(cb);
    },
    resize(c, r) { t.resize(c, r); spill(); },
    dispose() { if (t) { t.free(); t = null; } },
    setScrollback(n) { limit = Math.max(0, n | 0); spill(); },
    get scrollback() { return limit; },
    get cursor() { const i = t.info(); return { x: i.cursorX, y: i.cursorY }; },
    /** Buffer rows: scrollback, then the screen. Row baseTop is the screen's top. */
    get length() { return t.scrollbackRows() + t.info().rows; },
    get baseTop() { return t.scrollbackRows(); },
    get viewTop() { return t.scrollbackRows(); }, // scrolling back comes with the scroll slice
    /** Absolute line of screen row 0: rows ever scrolled off the screen (trimmed ones included). */
    get screenLine() { return this.modes.altScreen ? 0 : trimmed + t.scrollbackRows(); },
    line(y) { return y >= 0 && y < this.length ? rowView(y) : undefined; },
    onParsed(fn) { parsed.add(fn); return { dispose: () => parsed.delete(fn) }; },
    onTitle(fn) { titles.add(fn); return { dispose: () => titles.delete(fn) }; },
    /** Bytes the terminal answers the program with (as xterm's onData: a string, one char per byte). */
    onReply(fn) { replies.add(fn); return { dispose: () => replies.delete(fn) }; },
    /** Each row leaving the live scrollback (normal screen), oldest first: { wrapped, cells() }. */
    onScrolledOff(fn) { offs.add(fn); return { dispose: () => offs.delete(fn) }; },
    get modes() { const m = t.modes(); return { ...m, mouseEncoding: m.mouseSgr ? "SGR" : "DEFAULT" }; },
    // Not implemented yet: OSC/CSI/APC hooks, scrolling back, serialize, links, pins.
    onOsc: todo("onOsc"),
    onApc: todo("onApc"),
    onCsi: todo("onCsi"),
    pin: todo("pin"),
    scroll: todo("scroll"),
    scrollTop: todo("scrollTop"),
    scrollBottom: todo("scrollBottom"),
    serialize: todo("serialize"),
    linkAt: () => null,
    get xterm() { return null; },
  };
  return vt;
}
