// Fills per-game kept-host badges ("akirabox,datanodes,vikingfile") into the PC
// catalogue by revealing each game's pspkg download page (Turnstile) and mapping
// the Viki / Akira / AKR / Data buttons. 1fichier (OneFile), Mocha, FileK and the
// rest are ignored.
//
//   node scripts/crawl-hosts.mjs [limit] [--new] [--az] [--force]
//
// Safe to rerun: results are saved to data/hosts.json after every game and the
// games that already have a hosts value are skipped unless --force.
import { dirname, join } from "node:path";
import { fileURLToPath } from "node:url";
import { promises as fs } from "node:fs";
import { loadSettings, paths as makePaths } from "../lib/config.mjs";
import { Browser } from "../lib/browser.mjs";
import { Resolver } from "../lib/resolver.mjs";

const ROOT = join(dirname(fileURLToPath(import.meta.url)), "..");
const settings = await loadSettings(ROOT);
const paths = makePaths(ROOT);
const args = process.argv.slice(2);
const limit = Number(args.find((a) => /^\d+$/.test(a)) || 150);
const sortNew = args.includes("--new");
const sortAz = args.includes("--az");
const force = args.includes("--force");

const catalog = JSON.parse(await fs.readFile(paths.catalog, "utf8"));
const items = (catalog.items || []).filter((it) => it && it.id && it.title);
const hostsFile = join(paths.data, "hosts.json");
let hosts = {};
try { hosts = JSON.parse(await fs.readFile(hostsFile, "utf8")) || {}; } catch {}

function keyOf(it) { return `${it.platform}:${it.id}`; }
const ordered = [...items];
if (sortNew) {
  const ts = (x) => Date.parse(x.updated || x.published || "") || 0;
  ordered.sort((a, b) => ts(b) - ts(a) || (b.id || 0) - (a.id || 0));
} else if (sortAz) {
  ordered.sort((a, b) => String(a.title).localeCompare(String(b.title)));
} else {
  ordered.sort((a, b) => (b.downloads || 0) - (a.downloads || 0));
}

const todo = ordered.filter((it) => force || typeof it.hosts !== "string").slice(0, limit);
console.log(`hosts crawl: ${todo.length} game(s) to check (limit ${limit}, ${sortNew ? "newest" : sortAz ? "A-Z" : "most downloaded"})`);

const KEPT = ["akirabox", "datanodes", "vikingfile"];
function siteOfLabel(label) {
  const t = String(label || "").trim().toLowerCase();
  if (t === "viki") return "vikingfile";
  if (t === "akira" || t === "akr") return "akirabox";
  if (t === "data") return "datanodes";
  return "";
}

const browser = new Browser({ port: settings.browserPort + 2, profileDir: join(paths.data, "hosts-profile") });
const resolver = new Resolver({ browser });
let done = 0, filled = 0, failed = 0;
const t0 = Date.now();

for (const it of todo) {
  const p = it.platform === "ps4" ? "ps4" : "ps5";
  const slug = it.slug || String(it.path || "").replace(/^\/ps[45]\//, "").replace(/-\d+\.html$/, "");
  const url = it.downloadPath ? `https://pspkg.com${it.downloadPath}` : `https://pspkg.com/${p}/download-${slug}-${it.id}.html`;
  try {
    const rev = await resolver.reveal(url);
    const set = new Set();
    for (const e of rev.editions || []) for (const l of e.links || []) {
      const s = l.site && KEPT.includes(l.site) ? l.site : siteOfLabel(l.host);
      if (s) set.add(s);
    }
    const csv = KEPT.filter((h) => set.has(h)).join(",");
    it.hosts = csv;
    hosts[keyOf(it)] = csv;
    filled++;
    done++;
    await fs.writeFile(hostsFile, JSON.stringify(hosts, null, 0));
  } catch (err) {
    failed++;
    console.log(`  FAIL ${keyOf(it)} ${String(it.title).slice(0, 38)} - ${err.message.slice(0, 70)}`);
    // do not store anything: it stays "unknown" and can be retried later
  }
  if ((done + failed) % 5 === 0 || done + failed === todo.length) {
    const el = (Date.now() - t0) / 1000;
    console.log(`  ${done + failed}/${todo.length}  hosts=${filled} failed=${failed}  ${(el / Math.max(1, done + failed)).toFixed(1)}s/game`);
  }
}

// merge into data/catalog.json (hosts field = source of truth for build_catalog + web UI)
for (const it of items) {
  const k = keyOf(it);
  if (typeof it.hosts === "string") hosts[k] = it.hosts;
  if (hosts[k] !== undefined && typeof it.hosts !== "string") it.hosts = hosts[k];
}
catalog.items = items;
await fs.writeFile(join(paths.data, "hosts.json"), JSON.stringify(hosts, null, 0));
await fs.writeFile(paths.catalog, JSON.stringify(catalog));
const known = items.filter((it) => typeof it.hosts === "string" && it.hosts).length;
console.log(`hosts crawl done: ${filled} filled, ${failed} failed; ${known}/${items.length} games have kept-host badges`);
await resolver.close();
process.exit(0);
