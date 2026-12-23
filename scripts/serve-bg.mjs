// Start the store server detached (log: data/server.log).
//   node scripts/serve-bg.mjs
import { spawn } from "node:child_process";
import { openSync, mkdirSync } from "node:fs";
import { dirname, join } from "node:path";
import { fileURLToPath } from "node:url";

const ROOT = join(dirname(fileURLToPath(import.meta.url)), "..");
mkdirSync(join(ROOT, "data"), { recursive: true });
const out = openSync(join(ROOT, "data", "server.log"), "a");
const child = spawn(process.execPath, ["server.mjs"], { cwd: ROOT, detached: true, stdio: ["ignore", out, out] });
child.unref();
console.log(`server started (pid ${child.pid}), log: data/server.log`);
