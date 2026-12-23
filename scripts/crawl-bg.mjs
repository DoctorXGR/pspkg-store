// Start the full crawl detached so it survives the shell that launched it:
//   node scripts/crawl-bg.mjs [--concurrency 6]
// Progress goes to data/crawl.log; poll it, or watch /api/store/status.
import { spawn } from "node:child_process";
import { openSync, mkdirSync } from "node:fs";
import { dirname, join } from "node:path";
import { fileURLToPath } from "node:url";

const ROOT = join(dirname(fileURLToPath(import.meta.url)), "..");
const logFile = join(ROOT, "data", "crawl.log");
mkdirSync(dirname(logFile), { recursive: true });
const out = openSync(logFile, "a");
const args = ["scripts/scrape.mjs", ...process.argv.slice(2)];
const child = spawn(process.execPath, args, { cwd: ROOT, detached: true, stdio: ["ignore", out, out] });
child.unref();
console.log(`crawl started (pid ${child.pid}), log: ${logFile}`);
