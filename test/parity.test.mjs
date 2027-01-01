// Parity with xterm.js (tsm's built-in engine): the same bytes through both, then compare
// every screen row's text and cells. xterm.js comes from a tsm checkout (TSM_DIR_SRC) or an
// installed tsm; the test is skipped without one.
import { test } from "node:test";
import assert from "node:assert/strict";
import { existsSync } from "node:fs";
import { join } from "node:path";
import { homedir } from "node:os";
import { pathToFileURL } from "node:url";
import { createVT } from "../index.mjs";

const candidates = [process.env.TSM_SRC, join(homedir(), "git/tsm"), "/opt/homebrew/opt/tsm/libexec/lib/node_modules/tsm"].filter(Boolean);
const tsmRoot = candidates.find((d) => existsSync(join(d, "src/vt-xterm.mjs")));
const xterm = tsmRoot ? await import(pathToFileURL(join(tsmRoot, "src/vt-xterm.mjs")).href) : null;
// CI sets this: a missing reference must fail, not quietly skip every parity test.
if (process.env.TSM_REQUIRE_PARITY === "1" && !xterm) throw new Error(`parity reference not found (TSM_SRC=${process.env.TSM_SRC})`);

/** Both engines fed the same input; resolves when xterm (async parser) is done. */
async function both(cols, rows, input) {
  const g = createVT({ cols, rows, scrollback: 100 });
  const x = xterm.createVT({ cols, rows, scrollback: 100 });
  g.write(input);
  await new Promise((r) => x.write(input, r));
  return { g, x };
}
const cellKey = (c) => JSON.stringify([c.ch, c.w, c.fg, c.bg, c.attrs]);
function diff(g, x, rows) {
  const out = [];
  // xterm's active-screen rows sit after its scrollback: baseTop is the first screen row.
  for (let y = 0; y < rows; y++) {
    const xl = x.line(x.baseTop + y), gl = g.line(g.baseTop + y);
    if (xl.text() !== gl.text()) { out.push(`row ${y} text: xterm ${JSON.stringify(xl.text())} ghostty ${JSON.stringify(gl.text())}`); continue; }
    const xc = xl.cells(), gc = gl.cells();
    for (let i = 0; i < xc.length; i++) if (cellKey(xc[i]) !== cellKey(gc[i])) { out.push(`row ${y} col ${i}: xterm ${cellKey(xc[i])} ghostty ${cellKey(gc[i])}`); break; }
  }
  return out;
}

const CASES = {
  "plain text and newlines": "hello\r\nworld\r\n",
  "16 colours, bright, bold, dim, italic": "\x1b[31mred\x1b[0m \x1b[1;32mbold green\x1b[0m \x1b[2mdim\x1b[22m \x1b[3mital\x1b[23m \x1b[91mbright\x1b[0m",
  "256 and 24-bit colours": "\x1b[38;5;200mp200\x1b[48;5;17m bg17\x1b[0m \x1b[38;2;10;20;30mrgb\x1b[48;2;200;100;50m bg\x1b[0m",
  "inverse, invisible, strike, blink, underline": "\x1b[7minv\x1b[27m \x1b[8mhid\x1b[28m \x1b[9mstr\x1b[29m \x1b[5mbl\x1b[25m \x1b[4mul\x1b[24m",
  "wide characters (CJK)": "日本語 ok\r\n漢字テスト\r\n",
  "combining marks": "e\u0301 a\u0308 n\u0303\r\n",
  "cursor moves and overwrite": "abcdef\x1b[3D\x1b[1mX\x1b[0m\x1b[10Cend",
  "erase line with a background": "\x1b[44mfilled\x1b[K\x1b[0m\r\nnext",
  "wrap at the right edge": "0123456789".repeat(5),
  "scrolling past the screen": Array.from({ length: 30 }, (_, i) => `line ${i}`).join("\r\n"),
  "tabs": "a\tb\tc\r\n",
  "clear screen and home": "junk\r\njunk\x1b[2J\x1b[Hclean",
};

// Known, deliberate difference: emoji width. xterm.js (no unicode11 addon) uses Unicode 6
// widths and puts most emoji in 1 column; libghostty-vt uses current Unicode widths (2), as the
// terminals tsm draws into do (Ghostty, iTerm2, WezTerm, Windows Terminal). The add-on keeps
// libghostty's answer. This test pins the difference so a change on either side is noticed.
test("emoji: 2 columns in libghostty-vt (current Unicode), 1 in xterm.js (Unicode 6)", { skip: !xterm && "no tsm checkout or install" }, async () => {
  const { g, x } = await both(20, 2, "👍a");
  assert.equal(g.line(g.baseTop).cells()[0].w, 2, "ghostty: wide");
  assert.equal(g.line(g.baseTop).cells()[2].ch, "a", "the next char after the emoji's second column");
  assert.equal(x.line(x.baseTop).cells()[0].w, 1, "xterm.js: narrow (if this fails, xterm changed and parity is back)");
  g.dispose(); x.dispose();
});

// Modes tsm reads (bracketed paste, cursor/keypad keys, mouse, focus, alt screen,
// synchronized output, cursor hidden): the same after the same sequences.
const MODE_CASES = {
  "bracketed paste on": "\x1b[?2004h",
  "bracketed paste on then off": "\x1b[?2004h\x1b[?2004l",
  "app cursor keys and keypad": "\x1b[?1h\x1b=",
  "mouse any-event + SGR": "\x1b[?1003h\x1b[?1006h",
  "mouse drag": "\x1b[?1002h",
  "mouse normal": "\x1b[?1000h",
  "focus events": "\x1b[?1004h",
  "alternate screen": "\x1b[?1049h",
  "alternate screen and back": "\x1b[?1049h\x1b[?1049l",
  "synchronized output": "\x1b[?2026h",
  "cursor hidden": "\x1b[?25l",
};
const KEYS = ["bracketedPaste", "appCursorKeys", "appKeypad", "mouse", "mouseSgr", "focusEvents", "altScreen", "synchronizedOutput", "cursorHidden"];
for (const [name, input] of Object.entries(MODE_CASES)) {
  test(`modes parity: ${name}`, { skip: !xterm && "no tsm checkout or install" }, async () => {
    const { g, x } = await both(40, 8, input);
    const pick = (m) => Object.fromEntries(KEYS.map((k) => [k, m[k]]));
    const gm = pick(g.modes), xm = pick(x.modes);
    g.dispose(); x.dispose();
    assert.deepEqual(gm, xm);
  });
}

test("title (OSC 0/2) reaches onTitle, like xterm", { skip: !xterm && "no tsm checkout or install" }, async () => {
  const gt = [], xt = [];
  const g = createVT({ cols: 20, rows: 2 }), x = xterm.createVT({ cols: 20, rows: 2 });
  g.onTitle((s) => gt.push(s)); x.onTitle((s) => xt.push(s));
  const input = "\x1b]2;first title\x07text\x1b]0;second\x1b\\";
  g.write(input); await new Promise((r) => x.write(input, r));
  g.dispose(); x.dispose();
  assert.deepEqual(gt, ["first title", "second"]); assert.deepEqual(gt, xt);
});

test("replies to the program (cursor position report, device attributes) reach onReply", { skip: !xterm && "no tsm checkout or install" }, async () => {
  const gr = [], xr = [];
  const g = createVT({ cols: 20, rows: 4 }), x = xterm.createVT({ cols: 20, rows: 4 });
  g.onReply((s) => gr.push(s)); x.onReply((s) => xr.push(s));
  const input = "ab\r\ncd\x1b[6n";
  g.write(input); await new Promise((r) => x.write(input, r));
  g.dispose(); x.dispose();
  assert.equal(gr.join(""), "\x1b[2;3R", "cursor position report");
  assert.equal(gr.join(""), xr.join(""));
  const da = []; const g2 = createVT({ cols: 20, rows: 2 }); g2.onReply((s) => da.push(s)); g2.write("\x1b[c"); g2.dispose();
  assert.match(da.join(""), /^\x1b\[\?[\d;]+c$/, "primary device attributes answered");
});

// History: rows leaving the live scrollback go to tsm's compact History (src/history.mjs).
// The same output through both engines must give the same history, row for row: text with
// colours (SGR) and the wrap flags, in order. This is what tsm keeps when you scroll back.
const hist = tsmRoot ? await import(pathToFileURL(join(tsmRoot, "src/history.mjs")).href) : null;
test("history parity: rows scrolled off reach tsm's History in order, with colours and wraps", { skip: !hist && "no tsm checkout or install" }, async () => {
  const run = async (engine) => {
    const vt = engine.createVT({ cols: 30, rows: 5, scrollback: 20 });
    const h = new hist.History(10000);
    hist.attachHistory(vt, h);
    let input = "";
    for (let i = 0; i < 400; i++) input += (i % 7 === 0 ? `\x1b[3${i % 8}m` : "") + `row ${i} ` + (i % 11 === 0 ? "w".repeat(45) : "") + "\x1b[0m\r\n";
    await new Promise((r) => vt.write(input, r));
    const rows = []; for (let i = 0; i < h.length; i++) rows.push(h.row(i));
    vt.dispose();
    return rows;
  };
  const x = await run(xterm), g = await run({ createVT });
  assert.ok(x.length > 300, `xterm moved ${x.length} rows into history`);
  assert.equal(g.length, x.length, "same number of rows in history");
  const bad = g.findIndex((r, i) => r.sgr !== x[i].sgr || r.wrapped !== x[i].wrapped);
  assert.equal(bad, -1, bad < 0 ? "" : `row ${bad}: xterm ${JSON.stringify(x[bad])} ghostty ${JSON.stringify(g[bad])}`);
});

// The bulk history path (render state + page-aligned trimming) under stress: random styles,
// wide characters, accents, long wrapped lines, several screen sizes and write sizes. Every
// row must reach tsm's History exactly once, in order, identical to xterm's.
test("history parity under stress: sizes, write chunks, styles, wide chars, wraps", { skip: !hist && "no tsm checkout or install" }, async () => {
  let seed = 11; const rnd = (n) => { seed = (seed * 1103515245 + 12345) & 0x7fffffff; return seed % n; };
  const words = ["lorem", "日本語", "e\u0301", "ok", "\x1b[1mB\x1b[22m", "\x1b[38;5;200mp\x1b[39m", "\x1b[48;2;1;2;3mrgb\x1b[49m", "\x1b[4mu\x1b[24m", "x".repeat(70)];
  let input = ""; for (let i = 0; i < 6000; i++) { input += `${i} `; const k = 1 + rnd(8); for (let j = 0; j < k; j++) input += words[rnd(words.length)] + " "; input += "\r\n"; }
  for (const [cols, rows, sb, chunk] of [[40, 8, 30, 512], [80, 24, 200, 4096], [133, 41, 57, 1777], [200, 60, 500, 65536]]) {
    const run = async (engine) => {
      const vt = engine.createVT({ cols, rows, scrollback: sb });
      const h = new hist.History(1e6); hist.attachHistory(vt, h);
      for (let o = 0; o < input.length; o += chunk) await new Promise((r) => vt.write(input.slice(o, o + chunk), r));
      const out = []; for (let i = 0; i < h.length; i++) out.push(h.row(i));
      vt.dispose(); return out;
    };
    const x = await run(xterm), g = await run({ createVT });
    assert.equal(g.length, x.length, `${cols}x${rows} sb ${sb} chunk ${chunk}: rows in history`);
    const bad = g.findIndex((r, i) => r.sgr !== x[i].sgr || r.wrapped !== x[i].wrapped);
    assert.equal(bad, -1, bad < 0 ? "" : `${cols}x${rows} sb ${sb} chunk ${chunk}, row ${bad}:\nxterm   ${JSON.stringify(x[bad])}\nghostty ${JSON.stringify(g[bad])}`);
  }
});

for (const [name, input] of Object.entries(CASES)) {
  test(`parity with xterm.js: ${name}`, { skip: !xterm && "no tsm checkout or install (set TSM_SRC)" }, async () => {
    const { g, x } = await both(40, 8, input);
    const d = diff(g, x, 8);
    g.dispose(); x.dispose();
    assert.deepEqual(d, [], d.join("\n"));
  });
}

// ---- the parts tsm's server and window use beyond the screen itself ----
const skipX = !xterm && "no tsm checkout or install";

// tsm's server registers these hooks for every pane (src/server.mjs): OSC 7, 9, 7501, 7577,
// 7578, APC (kitty graphics), CSI u (kitty keyboard) and CSI t (pixel sizes). Both engines
// must call them with the same data, in the same order, with the cursor at the sequence.
function hookLog(vt, out) {
  for (const code of [7, 9, 7501, 7577, 7578]) vt.onOsc(code, (d) => { out.push(["osc" + code, d, vt.cursor.x]); return code !== 9 && code !== 7; });
  vt.onApc((d) => out.push(["apc", d, vt.cursor.x]));
}
test("OSC and APC hooks: same data, order and cursor as xterm", { skip: skipX }, async () => {
  const input = "ab\x1b]7577;hello\x07cd\x1b]7578;k;QUJD\x07\x1b]7;file://host/tmp/x\x07e\x1b]9;4;1;50\x07f\x1b_Gf=100;AAAA\x1b\\gh";
  const gl = [], xl = [];
  const g = createVT({ cols: 40, rows: 4 }), x = xterm.createVT({ cols: 40, rows: 4 });
  hookLog(g, gl); hookLog(x, xl);
  g.write(input); await new Promise((r) => x.write(input, r));
  assert.deepEqual(gl, xl);
  assert.equal(g.line(g.baseTop).text(), x.line(x.baseTop).text(), "the text around the sequences");
  g.dispose(); x.dispose();
});
test("OSC 7501 (agent status) reaches the hook with state and message, like xterm", { skip: skipX }, async () => {
  const msg = Buffer.from("needs approval: rm -rf build").toString("base64");
  const input = `\x1b]7501;state=blocked:kind=permission:app=ta:msg=${msg}\x07`;
  const gl = [], xl = [];
  const g = createVT({ cols: 40, rows: 4 }), x = xterm.createVT({ cols: 40, rows: 4 });
  g.onOsc(7501, (d) => { gl.push(d); return true; }); x.onOsc(7501, (d) => { xl.push(d); return true; });
  g.write(input); await new Promise((r) => x.write(input, r));
  // The field order may differ (libghostty parses it and the add-on writes it back): compare as sets.
  const fields = (s) => Object.fromEntries(s.split(":").map((kv) => kv.split(/=(.*)/s).slice(0, 2)));
  assert.equal(gl.length, 1); assert.deepEqual(fields(gl[0]), fields(xl[0]));
  g.dispose(); x.dispose();
});
test("kitty keyboard: a push reaches tsm's CSI u hook; the query is answered once", { skip: skipX }, async () => {
  const g = createVT({ cols: 20, rows: 2 });
  const flags = [], replies = [];
  g.onCsi({ prefix: "=", final: "u" }, (ps) => { flags.push(ps[0]); return true; });
  g.onReply((s) => replies.push(s));
  g.write("\x1b[>1u"); g.write("\x1b[?u"); g.write("\x1b[<u");
  assert.deepEqual(flags, [1, 0], "flags 1 after the push, 0 after the pop");
  assert.equal(replies.join(""), "\x1b[?1u", "one answer, from the pushed flags");
  g.dispose();
});
test("CSI 16 t and 14 t go to tsm's hook (it knows the window's cell size), not answered twice", { skip: skipX }, async () => {
  const g = createVT({ cols: 20, rows: 4 });
  const ops = [], replies = [];
  g.onCsi({ final: "t" }, (ps) => { ops.push(ps[0]); return true; });
  g.onReply((s) => replies.push(s));
  g.write("\x1b[16t\x1b[14t");
  assert.deepEqual(ops, [16, 14]); assert.equal(replies.join(""), "", "the engine's own answer is dropped");
  g.dispose();
});

// serialize: what tsm replays into a window or a new server. Replaying it must rebuild the
// same screen and scrollback as replaying xterm's serialize.
const SER_CASES = {
  "lines and scrollback": Array.from({ length: 30 }, (_, i) => `line ${i}`).join("\r\n"),
  "colours and attributes": "\x1b[1;31mred\x1b[0m \x1b[4;38;2;1;2;3mrgb\x1b[0m\r\n\x1b[44mbg\x1b[K\x1b[0m\r\nend",
  "wrapped long line": "0123456789".repeat(14),
  "wide characters": "日本語 ok\r\n漢字",
  "alternate screen over scrollback": Array.from({ length: 12 }, (_, i) => `n${i}`).join("\r\n") + "\x1b[?1049h\x1b[2;3HALT",
  "cursor mid-screen": "a\r\nb\r\nc\x1b[2;5H",
};
const screenOf = (v) => { const o = []; for (let y = 0; y < v.length; y++) o.push(v.line(y).text()); return o.join("\n").replace(/\n+$/, ""); };
for (const [name, input] of Object.entries(SER_CASES)) {
  test(`serialize parity: ${name}`, { skip: skipX }, async () => {
    const { g, x } = await both(40, 8, input);
    const rg = xterm.createVT({ cols: 40, rows: 8, scrollback: 100 }), rx = xterm.createVT({ cols: 40, rows: 8, scrollback: 100 });
    await new Promise((r) => rg.write(g.serialize({ scrollback: 100 }), r));
    await new Promise((r) => rx.write(x.serialize({ scrollback: 100 }), r));
    assert.equal(screenOf(rg), screenOf(rx), "text, scrollback included");
    assert.deepEqual(rg.cursor, rx.cursor, "cursor");
    assert.equal(rg.modes.altScreen, rx.modes.altScreen, "screen");
    assert.deepEqual(diff(rg, rx, 8), [], "cells");
    for (const v of [g, x, rg, rx]) v.dispose();
  });
}

test("scrolling back: viewTop, scroll, scrollTop, scrollBottom follow xterm; output while scrolled keeps the view", { skip: skipX }, async () => {
  const input = Array.from({ length: 40 }, (_, i) => `row ${i}`).join("\r\n");
  const { g, x } = await both(20, 6, input);
  const same = (why) => { assert.equal(g.viewTop, x.viewTop, why + ": viewTop"); assert.equal(g.line(g.viewTop).text(), x.line(x.viewTop).text(), why + ": top row"); };
  same("start");
  g.scroll(-5); x.scroll(-5); same("up 5");
  g.scroll(-1000); x.scroll(-1000); same("past the top");
  g.scroll(3); x.scroll(3); same("down 3");
  g.write("\r\nmore"); await new Promise((r) => x.write("\r\nmore", r)); same("output while scrolled back");
  g.scrollBottom(); x.scrollBottom(); same("bottom");
  g.scrollTop(); x.scrollTop(); same("top");
  g.dispose(); x.dispose();
});

test("linkAt: the OSC 8 URI under a cell, null elsewhere", { skip: skipX }, async () => {
  const input = "see \x1b]8;;https://example.com/a\x07this link\x1b]8;;\x07 end";
  const { g, x } = await both(40, 2, input);
  for (const cx of [0, 4, 8, 12, 14]) assert.equal(g.linkAt(cx, g.baseTop), x.linkAt(cx, x.baseTop), `col ${cx}`);
  assert.equal(g.linkAt(6, g.baseTop), "https://example.com/a");
  g.dispose(); x.dispose();
});

test("pins follow their line like xterm's markers: scrolling, erase, alternate screen", { skip: skipX }, async () => {
  const { g, x } = await both(20, 5, "a\r\nb\r\nc");
  const pg = g.pin(1), px = x.pin(1);
  const same = (why) => assert.equal(pg.row, px.row, why);
  same("placed");
  const more = Array.from({ length: 7 }, (_, i) => `\r\nm${i}`).join("");
  g.write(more); await new Promise((r) => x.write(more, r)); same("after 7 lines scroll it up");
  assert.ok(pg.row < 0, "scrolled above the screen");
  g.write("\x1b[?1049h"); await new Promise((r) => x.write("\x1b[?1049h", r)); same("alternate screen: not shown");
  assert.equal(pg.row, null);
  g.write("\x1b[?1049l"); await new Promise((r) => x.write("\x1b[?1049l", r)); same("back on the normal screen");
  assert.equal(pg.alive, true);
  pg.dispose(); px.dispose(); g.dispose(); x.dispose();
});
