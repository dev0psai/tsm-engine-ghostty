# tsm-engine-ghostty

An **optional** terminal engine for [tsm](https://github.com/dev0psai/tsm), built on
[libghostty-vt](https://lib.ghostty.org/vt/) (MIT), the terminal emulation core of Ghostty.

tsm does not need this. It ships with xterm.js built in and runs fine without it. This add-on is
for machines where agents print a lot of output fast: libghostty-vt parses a terminal stream
far faster than xterm.js, so a big burst (a long log, a large file dumped to the terminal)
goes through at the pty's speed instead of the emulator's.

> **Status: first release (0.1.0), optional.** The whole engine interface is implemented and tsm's
> own test suite runs on it. xterm.js stays tsm's default.

## Use

```sh
tsm engine install ghostty        # the build for this OS/CPU, sha256-checked
# then in ~/.config/tsm/config.json:  "engine": "ghostty"
tsm restart                       # agents keep running
tsm doctor                        # "✓ engine ghostty"
```

If the add-on is missing, broken or does not match tsm's engine API, tsm says why in
`tsm doctor` and runs on xterm.js. Remove it with `tsm engine rm ghostty`.

## How it fits

tsm keeps each pane's screen in a terminal engine behind one interface (`src/vt.mjs` in tsm:
write, resize, modes, rows and cells, OSC/CSI hooks, scrolled-off rows, serialize). An add-on
is a folder in `~/.tsm/engines/<name>/` whose `package.json` `main` module exports
`TSM_ENGINE_API = 1` and `createVT({ cols, rows, scrollback })`.

This repository is that folder:

- `index.mjs`: the engine, implementing tsm's interface in JavaScript on top of
- `native/addon.c`: a small Node-API addon around libghostty-vt's C API
- `scripts/vendor.mjs`: fetches the pinned libghostty-vt release (checked against its
  published SHA256) into `vendor/`

## Build

```sh
npm run vendor      # libghostty-vt 1.1.0 for this platform into vendor/
npm run build       # the Node-API addon (node-gyp)
npm test            # parity tests against xterm.js
```

## Progress

| | |
|---|---|
| Node-API addon: create, write, resize, free | done |
| screen text, cursor, modes, title, pty replies | done, same as xterm.js (tests) |
| cells with colours and attributes (tsm's renderer and history) | done, same as xterm.js except emoji width (see below) |
| scrolled-off rows into tsm's compact history | done, same rows as xterm.js under stress; 71 MB/s vs 41 for xterm.js on a 50 MB burst |
| OSC, CSI and APC hooks (agent status, resume, folder, progress, kitty keyboard, kitty graphics) | done, same data, order and cursor as xterm.js (tests) |
| serialize, scrolling back, links (OSC 8), pins for pictures | done, same as xterm.js (tests) |
| prebuilt releases: macOS (arm64, x64), Linux (x64, arm64), Windows (x64) | done |

Measured on an M1 Max, tsm 0.5.92, against xterm.js: a 50 MB burst through a tsm pane runs at
35 MB/s instead of 28 (engine and history alone: 71 against 41). With 10 streaming panes the server
uses about 1.5% of a core instead of 2.6%; the window showing them uses slightly more (about 8.1%
against 7.2%), because reading rows out of the native library costs more than from xterm.js.

## Differences from xterm.js

- **Emoji width**: libghostty-vt uses current Unicode widths (most emoji 2 columns), like
  Ghostty, iTerm2, WezTerm and Windows Terminal; tsm's xterm.js (no unicode11 addon) uses
  Unicode 6 widths (1 column). A test pins this.

- **Hooks run after the write** that carried them, not in the middle of it (xterm.js). The cursor
  they see is the one at the sequence, so pictures land in the same cell.

## License

MIT. libghostty-vt is MIT licensed by its authors.
