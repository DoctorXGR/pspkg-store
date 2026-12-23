// Headless crawl: node scripts/scrape.mjs [--platform ps5|ps4] [--limit N] [--concurrency 4]
//
// Enumerates pspkg's games lists, then pulls each game page and download page.
// Resumable — rerun and it only fetches what is still missing.

import { dirname, join } from "node:path";
import { fileURLToPath } from "node:url";
import { loadSettings, paths as makePaths } from "../lib/config.mjs";
import { Catalog } from "../lib/store.mjs";
import { Browser } from "../lib/browser.mjs";
import { PspkgSource } from "../lib/pspkg.mjs";
import { Crawl } from "../lib/crawl.mjs";

const ROOT = join(dirname(fileURLToPath(import.meta.url)), "..");
const args = process.argv.slice(2);
const arg = (name, fallback) => {
  const i = args.indexOf(`--${name}`);
  return i >= 0 && args[i + 1] ? args[i + 1] : fallback;
};

const settings = await loadSettings(ROOT);
const paths = makePaths(ROOT);
const catalog = new Catalog(paths.catalog);
await catalog.load();

const browser = new Browser({ port: settings.browserPort, profileDir: join(paths.data, "browser-profile") });
const source = new PspkgSource(browser);
const crawl = new Crawl({ source, catalog, settings });

const platform = arg("platform", "");
const limit = Number(arg("limit", "0")) || 0;
const concurrency = Number(arg("concurrency", "4")) || 4;

console.log(`catalogue: ${catalog.size()} games before crawl`);
const t0 = Date.now();
let lastPrint = 0;
const timer = setInterval(() => {
  const s = crawl.snapshot();
  if (s.running && Date.now() - lastPrint > 1500) {
    lastPrint = Date.now();
    const rate = s.done ? s.done / ((Date.now() - t0) / 1000) : 0;
    console.log(`  ${s.phase}: ${s.done}/${s.total} done, ${s.errors} errors, ${rate.toFixed(1)}/s${s.lastError ? " — " + s.lastError.slice(0, 80) : ""}`);
  }
}, 1000);
timer.unref?.();

try {
  const result = await crawl.run({ limit, concurrency, onlyPlatform: platform });
  console.log(`\nfinished in ${((Date.now() - t0) / 1000).toFixed(1)}s`, result);
  console.log(`catalogue: ${catalog.size()} games after crawl`);
} catch (e) {
  console.error("crawl failed:", e.message);
  process.exitCode = 1;
} finally {
  clearInterval(timer);
  await browser.kill();
}
process.exit(process.exitCode || 0);
