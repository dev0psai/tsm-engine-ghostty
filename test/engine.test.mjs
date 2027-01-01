// First-slice tests: what index.mjs claims to implement really works, matches what a
// terminal must show, and passes the same self-test tsm runs before it uses an engine.
import { test } from "node:test";
import assert from "node:assert/strict";
import { createVT, TSM_ENGINE_API } from "../index.mjs";

test("exports tsm's engine API version 1 and createVT", () => {
  assert.equal(TSM_ENGINE_API, 1);
  assert.equal(typeof createVT, "function");
});

test("tsm's loader self-test: write, read back, resize, dispose", () => {
  const vt = createVT({ cols: 20, rows: 4, scrollback: 10 });
  vt.write("tsm \x1b[1mok\x1b[0m\r\n");
  assert.match(vt.line(0).text(), /^tsm ok/);
  vt.resize(30, 5);
  assert.equal(vt.cols, 30); assert.equal(vt.rows, 5);
  vt.dispose();
});

test("text, cursor, wide characters, combining marks, wrapping to the next row", () => {
  const vt = createVT({ cols: 10, rows: 5 }); // 5 rows: the 5 lines below fit without scrolling
  vt.write("abc");
  assert.deepEqual(vt.cursor, { x: 3, y: 0 });
  vt.write("\r\n日本\r\ne\u0301x\r\n0123456789AB");
  assert.equal(vt.line(0).text(), "abc");
  assert.equal(vt.line(1).text(), "日本", "a wide character once, not twice");
  assert.equal(vt.line(2).text(), "e\u0301x", "combining mark kept with its base");
  assert.equal(vt.line(3).text(), "0123456789");
  assert.equal(vt.line(4).text(), "AB", "the 10-column row wrapped");
  assert.equal(vt.line(5), undefined);
  vt.write("\r\nnext");
  assert.equal(vt.line(0).text(), "日本", "a full screen scrolls up");
  vt.dispose();
});

test("onParsed and the write callback run after a write", async () => {
  const vt = createVT({ cols: 10, rows: 2 });
  let parsed = 0; const sub = vt.onParsed(() => parsed++);
  await new Promise((r) => vt.write("x", r));
  assert.equal(parsed, 1);
  sub.dispose(); vt.write("y"); assert.equal(parsed, 1);
  vt.dispose();
});

test("unfinished parts fail loudly instead of returning a wrong screen", () => {
  const vt = createVT({ cols: 10, rows: 2 });
  assert.throws(() => vt.line(0).cells(), /not implemented yet/);
  assert.throws(() => vt.modes, /not implemented yet/);
  assert.throws(() => vt.onScrolledOff(() => { }), /not implemented yet/);
  vt.dispose();
});

test("a 50 MB burst is parsed in well under a second", () => {
  const line = (i) => String(i).padStart(6, "0") + " lorem ipsum dolor sit amet consectetur adipiscing elit sed do eiusmod tempor\r\n";
  let chunk = ""; for (let k = 0; k < 160; k++) chunk += line(k);
  const buf = Buffer.from(chunk), n = Math.ceil((50 << 20) / buf.length);
  const vt = createVT({ cols: 160, rows: 45, scrollback: 10000 });
  const t0 = performance.now();
  for (let i = 0; i < n; i++) vt.write(buf);
  const ms = performance.now() - t0;
  vt.dispose();
  assert.ok(ms < 1000, `${ms.toFixed(0)} ms for 50 MB`);
});
