// Fill the "Size" field (game page info grid) for every game that lacks it.
// Resumable: entries with sizeFetchedAt are skipped, so an interrupted run
// picks up where it stopped. Uses its own hidden browser + profile so it does
// not disturb the store server's crawler tab.
//   node scripts/fetch_sizes.mjs [--concurrency 6]
import { dirname, join } from "node:path";
import { fileURLToPath } from "node:url";
import { Browser } from "../lib/browser.mjs";
import { PspkgSource, parseGamePage } from "../lib/pspkg.mjs";
import { Catalog } from "../lib/store.mjs";
import { sleep } from "../lib/util.mjs";

const ROOT = join(dirname(fileURLToPath(import.meta.url)), "..");
const arg = (name, def) => {
  const i = process.argv.indexOf(name);
  return i >= 0 && process.argv[i + 1] ? Number(process.argv[i + 1]) : def;
};
const concurrency = Math.max(1, Math.min(8, arg("--concurrency", 6)));

const catalog = await new Catalog(join(ROOT, "data", "catalog.json")).load();
const browser = new Browser({ port: 9375, profileDir: join(ROOT, "data", "size-profile") });
const source = new PspkgSource(browser);

const log = (msg) => console.log(`${new Date().toISOString()} ${msg}`);
const all = catalog.all();
const work = all.filter((e) => !e.sizeFetchedAt);
log(`size pass: ${work.length} of ${all.length} games to fetch (concurrency ${concurrency})`);

let next = 0, done = 0, errors = 0, got = 0;
const t0 = Date.now();
const worker = async () => {
  while (true) {
    const i = next++;
    if (i >= work.length) return;
    const entry = work[i];
    try {
      const html = await source.get(entry.path);
      if (html) {
        const d = parseGamePage(html, { platform: entry.platform, id: entry.id, slug: entry.slug });
        catalog.upsert({ ...entry, size: d.size || "", sizeFetchedAt: new Date().toISOString() });
        if (d.size) got += 1;
      } else {
        catalog.upsert({ ...entry, sizeFetchedAt: new Date().toISOString() });
      }
    } catch (e) {
      errors += 1;
      log(`ERR ${entry.key} ${entry.path}: ${String(e && e.message ? e.message : e)}`);
    }
    done += 1;
    if (done % 100 === 0) {
      await catalog.flush();
      const secs = ((Date.now() - t0) / 1000).toFixed(0);
      const rate = (done / Math.max(1, Number(secs))).toFixed(1);
      log(`done ${done}/${work.length} · sizes ${got} · errors ${errors} · ${rate}/s`);
    }
    await sleep(0);
  }
};

try {
  const workers = [];
  for (let i = 0; i < concurrency; i += 1) workers.push(worker());
  await Promise.all(workers);
  await catalog.flush();
  const missing = catalog.all().filter((e) => e.sizeFetchedAt && !e.size).length;
  log(`size pass done: ${done} fetched · ${got} with size · ${missing} without size · ${errors} errors · ${((Date.now() - t0) / 1000).toFixed(0)}s`);
} catch (e) {
  await catalog.flush().catch(() => {});
  log(`FAILED: ${String(e && e.message ? e.message : e)}`);
  process.exitCode = 1;
} finally {
  await browser.kill().catch(() => {});
}
process.exit(process.exitCode || 0);
