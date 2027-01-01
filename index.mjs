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

const todo = (what) => () => { throw new Error(`tsm-engine-ghostty: ${what} is not implemented yet`); };
const none = { dispose() { } };

export function createVT({ cols = 80, rows = 24, scrollback = 200 } = {}) {
  let t = native.terminal(cols, rows, scrollback);
  const parsed = new Set();
  const vt = {
    engine: "ghostty",
    get cols() { return t.info().cols; },
    get rows() { return t.info().rows; },
    // libghostty-vt parses synchronously: the callback (and onParsed) run right after.
    write(data, cb) {
      t.write(typeof data === "string" ? data : Buffer.from(data));
      for (const fn of parsed) { try { fn(); } catch { } }
      if (cb) queueMicrotask(cb);
    },
    resize(c, r) { t.resize(c, r); },
    dispose() { if (t) { t.free(); t = null; } },
    get cursor() { const i = t.info(); return { x: i.cursorX, y: i.cursorY }; },
    /** Row y of the active screen. cells() comes with the colour slice. */
    line(y) {
      if (y < 0 || y >= t.info().rows) return undefined;
      return {
        text: (trimRight = true) => { const s = t.rowText(y); return trimRight ? s.replace(/\s+$/, "") : s; },
        cells: todo("line().cells()"),
        wrapped: false,
      };
    },
    onParsed(fn) { parsed.add(fn); return { dispose: () => parsed.delete(fn) }; },
    // Not implemented yet: scrollback, modes, title/replies/OSC/CSI/APC hooks, scrolled-off
    // rows, serialize, links, pins. Each throws until its slice lands.
    setScrollback: todo("setScrollback"),
    get scrollback() { return scrollback; },
    onTitle: todo("onTitle"),
    onReply: todo("onReply"),
    onOsc: todo("onOsc"),
    onApc: todo("onApc"),
    onCsi: todo("onCsi"),
    onScrolledOff: todo("onScrolledOff"),
    get modes() { throw new Error("tsm-engine-ghostty: modes is not implemented yet"); },
    get length() { return t.info().rows; },
    get viewTop() { return 0; },
    get baseTop() { return 0; },
    get screenLine() { return 0; },
    pin: todo("pin"),
    scroll: todo("scroll"),
    scrollTop: todo("scrollTop"),
    scrollBottom: todo("scrollBottom"),
    serialize: todo("serialize"),
    linkAt: () => null,
    get xterm() { return null; },
  };
  void none;
  return vt;
}
