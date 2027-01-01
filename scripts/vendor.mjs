// Fetch the pinned libghostty-vt release for this platform into vendor/, checked against
// the SHA256 its authors publish. Prebuilt files: an XCFramework for Apple platforms, a zip
// for Windows. Linux has no prebuilt library: it is built here from the source tarball with Zig
// (ZIG=<path> to pick the binary).
import { createHash } from "node:crypto";
import { existsSync, mkdirSync, rmSync, writeFileSync, renameSync } from "node:fs";
import { join, dirname } from "node:path";
import { fileURLToPath } from "node:url";
import { spawnSync } from "node:child_process";

export const GVT_VERSION = "1.1.0";
const BASE = `https://release.files.ghostty.org/libghostty-vt/${GVT_VERSION}/`;
const root = join(dirname(fileURLToPath(import.meta.url)), "..");
const vendor = join(root, "vendor");

const get = async (u) => { const r = await fetch(u); if (!r.ok) throw new Error(`${u}: HTTP ${r.status}`); return Buffer.from(await r.arrayBuffer()); };

const zigArch = process.arch === "arm64" ? "aarch64" : "x86_64";
const file = { darwin: `ghostty-vt-${GVT_VERSION}.xcframework.zip`, win32: `ghostty-vt-${GVT_VERSION}-${zigArch}-windows-gnu.zip`, linux: `libghostty-vt-${GVT_VERSION}.tar.gz` }[process.platform];
if (!file) { console.error(`no libghostty-vt for ${process.platform}`); process.exit(1); }

const sums = String(await get(BASE + "SHA256SUMS"));
const want = (sums.split("\n").find((l) => l.trim().endsWith(file)) || "").split(/\s+/)[0];
if (!want) throw new Error(`${file} is not in SHA256SUMS`);
console.log(`downloading ${file}…`);
const data = await get(BASE + file);
const got = createHash("sha256").update(data).digest("hex");
if (got !== want) throw new Error(`checksum mismatch for ${file}`);
rmSync(vendor, { recursive: true, force: true });
mkdirSync(vendor, { recursive: true });
const zip = join(vendor, file);
writeFileSync(zip, data);
const r = spawnSync("tar", ["-xf", zip, "-C", vendor], { stdio: "inherit" });
if (r.status !== 0) throw new Error("unpack failed");
rmSync(zip);
if (process.platform === "win32") {
  // The Windows zip is an install tree under one folder: headers, the import library, the DLL.
  const tree = join(vendor, file.replace(/\.zip$/, ""));
  for (const d of ["include", "lib", "bin"]) renameSync(join(tree, d), join(vendor, d));
}
if (process.platform === "linux") {
  // No prebuilt Linux library: build the source tarball with Zig (the version build.zig.zon asks
  // for), offline, with the dependency tarball published next to it (same SHA256SUMS).
  const src = join(vendor, `libghostty-vt-${GVT_VERSION}`), depsFile = `libghostty-vt-${GVT_VERSION}-deps.tar.gz`;
  const dwant = (sums.split("\n").find((l) => l.trim().endsWith(depsFile)) || "").split(/\s+/)[0];
  const deps = await get(BASE + depsFile);
  if (!dwant || createHash("sha256").update(deps).digest("hex") !== dwant) throw new Error(`checksum mismatch for ${depsFile}`);
  writeFileSync(join(vendor, depsFile), deps);
  if (spawnSync("tar", ["-xf", join(vendor, depsFile), "-C", vendor], { stdio: "inherit" }).status !== 0) throw new Error("unpack deps failed");
  const cache = join(vendor, ".zig-cache-empty"); mkdirSync(cache, { recursive: true });
  // GIT_CEILING_DIRECTORIES: its build reads the git tag of the repository around it and stops when
  // that is not its own version. On a release tag of this add-on it found ours (v0.1.0).
  const z = spawnSync(process.env.ZIG || "zig", ["build", "--prefix", vendor, "--system", join(vendor, `libghostty-vt-${GVT_VERSION}-deps`), "-Doptimize=ReleaseFast", "-Dcpu=baseline"], { cwd: src, stdio: "inherit", env: { ...process.env, ZIG_GLOBAL_CACHE_DIR: cache, GIT_CEILING_DIRECTORIES: vendor } });
  if (z.status !== 0) throw new Error("zig build failed (needs the Zig version in build.zig.zon)");
}
console.log(`libghostty-vt ${GVT_VERSION} in ${vendor}`);
if (!existsSync(vendor)) process.exit(1);
