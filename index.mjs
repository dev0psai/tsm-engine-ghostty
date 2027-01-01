// tsm terminal engine on libghostty-vt. Implements the interface in tsm's src/vt.mjs.
//
// The whole interface is implemented. Kitty pictures, OSC hooks and CSI hooks run right after
// the write that carried them (xterm runs them mid-parse), with the cursor as it was at the
// sequence. Remaining differences from xterm.js: README.

import { createRequire } from "node:module";
const require = createRequire(import.meta.url);
// Windows: ghostty-vt.dll sits next to the addon in build/Release; Windows looks for a DLL in the
// folder of the module that loads it only when that folder is on the search path, so add it.
if (process.platform === "win32") {
  const { dirname, join } = require("node:path");
  const dir = join(dirname(require.resolve("./build/Release/ghostty_vt.node")));
  process.env.PATH = `${dir};${process.env.PATH || ""}`;
}
const native = require("./build/Release/ghostty_vt.node");

/** The engine API version tsm checks (tsm src/vt.mjs ENGINE_API). */
export const TSM_ENGINE_API = 1;

const colour = (v) => (v < 0 ? null : v >= 0x1000000 ? { rgb: v & 0xffffff } : { p: v });
const none = { dispose() { } };

const ASCII = Array.from({ length: 128 }, (_, i) => (i ? String.fromCharCode(i) : ""));
/** Row y of the whole buffer: { text: [string per cell], meta: 4 numbers per cell, wrapped }. */
function readRow(t, y, cols) {
  const meta = new Int32Array(cols * 5), clusters = [], wrapped = t.rowFill(y, meta, clusters);
  const text = new Array(cols);
  for (let x = 0, o = cols * 4; x < cols; x++) { const c = meta[o + x]; text[x] = c < 0 ? clusters[x] : c < 128 ? ASCII[c] : String.fromCodePoint(c); }
  return { text, meta, wrapped };
}
const CODES = [1, 2, 3, 4, 5, 7, 8, 9]; // attribute bits 0..7 (tsm's A) as SGR codes
const sgrColour = (v, ext, base, bright) => v < 0 ? "" : v >= 0x1000000 ? `;${ext};2;${(v >> 16) & 255};${(v >> 8) & 255};${v & 255}`
  : v < 8 ? `;${base + v}` : v < 16 ? `;${bright + v - 8}` : `;${ext};5;${v}`;
/**
 * One row for serialize. Cells never written stay that way after a replay, as with xterm's
 * serializer: the cursor skips them (CUF), and cells holding only a background are erased with
 * it (ECH). A row that soft-wraps into the next (`continues`) is typed in full instead: only
 * printed cells make the replaying terminal wrap.
 */
function rowOut(t, y, continues) {
  const cols = t.info().cols, { text, meta } = readRow(t, y, cols);
  let s = "", prev = "", x = 0;
  while (x < cols) {
    const w = meta[x * 4], fg = meta[x * 4 + 1], bg = meta[x * 4 + 2], attrs = meta[x * 4 + 3];
    if (w === 0) { x++; continue; } // second half of a wide character
    let sgr = "";
    for (let b = 0; b < 8; b++) if (attrs & (1 << b)) sgr += ";" + CODES[b];
    sgr += sgrColour(fg, 38, 30, 90) + sgrColour(bg, 48, 40, 100);
    let n = 1;
    if (!text[x] && !continues) {
      while (x + n < cols && !text[x + n] && [0, 1, 2, 3].every((k) => meta[(x + n) * 4 + k] === meta[x * 4 + k])) n++;
      if (!sgr && x + n >= cols) break; // nothing but empty cells to the end
    }
    if (sgr !== prev) { s += `\x1b[0${sgr}m`; prev = sgr; }
    if (text[x] || continues) { s += text[x] || " "; x++; continue; }
    if (sgr) s += `\x1b[${n}X`;
    x += n;
    if (x < cols) s += `\x1b[${n}C`;
  }
  return prev ? s + "\x1b[0m" : s;
}
/** The screen of t with up to `scrollback` rows above it, then the cursor position. */
function screenSgr(t, scrollback, hidden) {
  const { rows, cursorX, cursorY } = t.info(), sb = t.scrollbackRows();
  const from = Math.max(hidden, sb - Math.max(0, scrollback | 0));
  let last = sb + rows - 1;
  while (last >= sb && !t.rowSgr(last)) last--;
  // With rows above the screen, every screen row is written, so the replay scrolls exactly them off.
  if (from < sb) last = sb + rows - 1;
  let s = "";
  for (let y = from; y <= last; y++) s += (y > from && !t.rowWrapped(y) ? "\r\n" : "") + rowOut(t, y, y < last && t.rowWrapped(y + 1));
  return s + `\x1b[${cursorY + 1};${cursorX + 1}H`;
}

export function createVT({ cols = 80, rows = 24, scrollback = 200 } = {}) {
  let t = native.terminal(cols, rows);
  let limit = scrollback;            // live scrollback rows kept (tsm moves older ones into its history)
  let trimmed = 0;                   // rows dropped from the front since creation
  let handed = 0;                    // rows at the front already given to onScrolledOff, not yet trimmed
  // libghostty trims whole pages only (hundreds of rows), so rows handed to tsm can stay in the
  // buffer for a while: `handed` keeps each row from being handed over twice.
  const parsed = new Set(), titles = new Set(), replies = new Set(), offs = new Set();
  const oscs = new Map(), csis = [], apcs = new Set();
  let hookCursor = null; // the cursor where the sequence being handled arrived (pictures go there)
  // Size and cursor, read once after each write or resize: the window asks for them per row.
  let inf = null; const size = () => (inf ??= t.info());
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
    let r = null; const get = () => (r ??= readRow(t, y, size().cols));
    return {
      text: (trimRight = true) => { const s = get().text.map((c, i) => (get().meta[i * 4] === 0 ? "" : c || " ")).join(""); return trimRight ? s.replace(/\s+$/, "") : s; },
      cells: () => cellsOf(get()),
      get wrapped() { return r ? r.wrapped : t.rowWrapped(y); }, // the flag alone, without loading the row
    };
  };
  /** Scrolling back stops at the first row tsm has not got in its History (the rows above are hidden). */
  const keepOffHanded = () => { const v = t.viewTop(); if (v < handed) t.scrollView(handed - v); };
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
  /**
   * Hook records queued by the native side during a write (in order): OSC (raw "num;data"),
   * APC, and kitty keyboard flag changes. xterm calls hooks mid-parse; here they run right
   * after the write that carried them, with the cursor as it was at the sequence.
   */
  let kittyFlags = 0;
  const runHooks = (buf) => {
    for (let o = 0; o + 9 <= buf.length;) {
      const kind = buf[o], x = buf.readUInt16LE(o + 1), y = buf.readUInt16LE(o + 3), len = buf.readUInt32LE(o + 5);
      const data = buf.subarray(o + 9, o + 9 + len); o += 9 + len;
      hookCursor = { x, y };
      try {
        if (kind === 0x4f) { // 'O' OSC
          const s = data.toString("utf8"), i = s.indexOf(";");
          const code = Number(i < 0 ? s : s.slice(0, i)), rest = i < 0 ? "" : s.slice(i + 1);
          const list = oscs.get(code) || [];
          for (let k = list.length - 1; k >= 0; k--) { try { if (list[k](rest)) break; } catch { } } // newest first, like xterm
        } else if (kind === 0x41) { // 'A' APC
          const s = data.toString("latin1");
          for (const fn of apcs) { try { fn(s); } catch { } }
        } else if (kind === 0x4b) { // 'K' kitty keyboard flags changed
          // libghostty keeps the real push/pop stack; tsm only needs the current flags, so the
          // change reaches its CSI u hooks as "set current flags" (CSI = f ; 1 u).
          const f = data[0];
          if (f !== kittyFlags) { csi("=", "u", [f, 1]); kittyFlags = f; }
        }
      } finally { hookCursor = null; }
    }
  };
  const csi = (prefix, final, params) => {
    for (let k = csis.length - 1; k >= 0; k--) {
      const { id, fn } = csis[k];
      if (id.final === final && (id.prefix || "") === prefix) { try { if (fn(params)) return true; } catch { } }
    }
    return false;
  };
  /**
   * Replies from libghostty. Where tsm answers a query itself through a CSI hook (window
   * size in pixels, CSI 14/16 t: tsm knows the attached terminal's cell size), libghostty's
   * answer is dropped and the hook runs instead, as with xterm where the hook consumes the
   * query. The kitty keyboard query (CSI ? u) keeps libghostty's answer: it has the stack.
   */
  const deliverReply = (s) => {
    s = s.replace(/\x1b\[(4|6);\d+;\d+t/g, (m, op) => (csi("", "t", [op === "4" ? 14 : 16]) ? "" : m));
    if (s) for (const fn of replies) { try { fn(s); } catch { } }
  };
  const vt = {
    engine: "ghostty",
    get cols() { return size().cols; },
    get rows() { return size().rows; },
    // libghostty-vt parses synchronously: the callback (and onParsed) run right after.
    write(data, cb) {
      inf = null;
      t.write(typeof data === "string" ? data : Buffer.from(data));
      // Replies (DSR, DA…) and title changes collected during the write, delivered after it.
      const d = t.drain();
      if (d.reply) deliverReply(d.reply.toString("latin1"));
      for (const title of d.titles) for (const fn of titles) { try { fn(title); } catch { } }
      if (d.seq) runHooks(d.seq);
      spill();
      for (const fn of parsed) { try { fn(); } catch { } }
      if (cb) queueMicrotask(cb);
    },
    resize(c, r) { inf = null; t.resize(c, r); spill(); },
    dispose() { if (t) { t.free(); t = null; } },
    setScrollback(n) { limit = Math.max(0, n | 0); spill(); },
    get scrollback() { return limit; },
    get cursor() { if (hookCursor) return hookCursor; const i = size(); return { x: i.cursorX, y: i.cursorY }; },
    // Buffer rows as tsm sees them: the live scrollback, then the screen. libghostty frees old
    // rows only a whole page at a time, so rows already handed to tsm's History can still be in
    // its buffer (`handed` of them, at the front). They are hidden here: tsm row y is libghostty
    // row y + handed. Without this, capture --all listed those rows twice (3386 rows for 3000).
    /** Buffer rows: scrollback, then the screen. Row baseTop is the screen's top. */
    get length() { return t.scrollbackRows() - handed + size().rows; },
    get baseTop() { return t.scrollbackRows() - handed; },
    /** First buffer row shown: baseTop when following the output, less when scrolled back. */
    get viewTop() { return Math.max(0, t.viewTop() - handed); },
    /** Absolute line of screen row 0: rows ever scrolled off the screen (trimmed ones included). */
    get screenLine() { return this.modes.altScreen ? 0 : trimmed + t.scrollbackRows(); },
    line(y) { return y >= 0 && y < this.length ? rowView(y + handed) : undefined; },
    onParsed(fn) { parsed.add(fn); return { dispose: () => parsed.delete(fn) }; },
    onTitle(fn) { titles.add(fn); return { dispose: () => titles.delete(fn) }; },
    /** Bytes the terminal answers the program with (as xterm's onData: a string, one char per byte). */
    onReply(fn) { replies.add(fn); return { dispose: () => replies.delete(fn) }; },
    /** Each row leaving the live scrollback (normal screen), oldest first: { wrapped, cells() }. */
    onScrolledOff(fn) { offs.add(fn); return { dispose: () => offs.delete(fn) }; },
    get modes() { const m = t.modes(); return { ...m, mouseEncoding: m.mouseSgr ? "SGR" : "DEFAULT" }; },
    /** fn(data) for OSC <code>: data is what follows "<code>;". Return true = handled. */
    onOsc(code, fn) { const l = oscs.get(code) || []; l.push(fn); oscs.set(code, l); return { dispose: () => oscs.set(code, (oscs.get(code) || []).filter((f) => f !== fn)) }; },
    /** fn(data) for every APC (ESC _ … ST): kitty graphics. */
    onApc(fn) { apcs.add(fn); return { dispose: () => apcs.delete(fn) }; },
    /** CSI hooks tsm registers: kitty keyboard (prefix > < = ? with final u) and window ops (final t). */
    onCsi(id, fn) { const h = { id, fn }; csis.push(h); return { dispose: () => { const i = csis.indexOf(h); if (i >= 0) csis.splice(i, 1); } }; },
    /**
     * Pin to screen row y (a picture's top line): follows scrolling, reflow and trimming, dies
     * when its line is erased or leaves the scrollback, and reads null while the other screen
     * (normal / alternate) is active. Same contract as xterm's markers in tsm's vt-xterm.mjs.
     */
    pin(y) {
      const h = t.pinNew(y);
      if (!h) return null;
      // A pin whose line went to tsm's History (above the live scrollback) is gone for tsm, as an
      // xterm marker is once its line is trimmed: it reads null / not alive, and is freed.
      const live = () => {
        const r = t ? t.pinRow(h) : null;
        if (r !== null && r < -(t.scrollbackRows() - handed)) { t.pinFree(h); return null; }
        return r;
      };
      return {
        get row() { return live(); },
        get alive() { return !!t && t.pinAlive(h) && live() !== null; },
        dispose() { if (t) t.pinFree(h); },
      };
    },
    scroll(n) { if (n) { t.scrollView(n); keepOffHanded(); } },
    scrollTop() { t.scrollView("top"); keepOffHanded(); },
    scrollBottom() { t.scrollView(null); },
    /**
     * The screen plus up to `scrollback` rows above it, as terminal output that recreates both
     * (tsm replays it into a window, a new server, or `tsm capture --ansi`). Every row is written
     * by the same per-row SGR writer tsm's History uses (16-colour SGR as 30-37/90-97, like
     * xterm's serializer); a soft-wrapped row runs on into the next one without a newline, so
     * the wrap survives the replay. Then the cursor position and the modes tsm's server does not
     * add itself (bracketed paste). On the alternate screen the normal screen's scrollback goes
     * first, then the switch, like xterm's serializer.
     */
    serialize({ scrollback = 0 } = {}) {
      const alt = t.modes().altScreen;
      if (!alt) return screenSgr(t, scrollback, handed) + (t.modes().bracketedPaste ? "\x1b[?2004h" : "");
      let under = "";
      const n = t.normalScreen();
      if (n) { try { under = screenSgr(n, scrollback, 0); } finally { n.free(); } }
      return under + "\x1b[?1049h\x1b[H" + screenSgr(t, 0, 0) + (t.modes().bracketedPaste ? "\x1b[?2004h" : "");
    },
    /** OSC 8 URI at a cell (x, buffer row y), or null. */
    linkAt(x, y) { try { return t.linkAt(x, y + handed); } catch { return null; } },
    get xterm() { return null; },
  };
  return vt;
}
