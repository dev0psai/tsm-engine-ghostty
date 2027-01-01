// Fetch the pinned libghostty-vt release for this platform into vendor/, checked against
// the SHA256 its authors publish. Prebuilt files: an XCFramework for Apple platforms, a zip
// for Windows. Linux has no prebuilt library: CI builds it from the source tarball with Zig.
import { createHash } from "node:crypto";
import { existsSync, mkdirSync, rmSync, writeFileSync } from "node:fs";
import { join, dirname } from "node:path";
import { fileURLToPath } from "node:url";
import { spawnSync } from "node:child_process";

export const GVT_VERSION = "1.1.0";
const BASE = `https://release.files.ghostty.org/libghostty-vt/${GVT_VERSION}/`;
const root = join(dirname(fileURLToPath(import.meta.url)), "..");
const vendor = join(root, "vendor");

const get = async (u) => { const r = await fetch(u); if (!r.ok) throw new Error(`${u}: HTTP ${r.status}`); return Buffer.from(await r.arrayBuffer()); };

const file = { darwin: `ghostty-vt-${GVT_VERSION}.xcframework.zip`, win32: `ghostty-vt-${GVT_VERSION}-${process.arch === "arm64" ? "aarch64" : "x86_64"}-windows-gnu.zip` }[process.platform];
if (!file) { console.error(`no prebuilt libghostty-vt for ${process.platform}: build it from source (see README)`); process.exit(1); }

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
console.log(`libghostty-vt ${GVT_VERSION} in ${vendor}`);
if (!existsSync(vendor)) process.exit(1);
