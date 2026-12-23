// Repair gibberish catalogue titles.
//
// pspkg's game pages carry a slug-ish <h1> for most games (e.g. "kxtbp",
// "tss"), so the crawl stored those as titles. The games-list pages, however,
// show every game's real display name in the list rows
// ("<rank><name> <date>"). This script reads both list pages in the hidden
// browser and replaces any title that is just the slug with the list name.
// Anything still missing falls back to the description prefix ("Title - PS5 - …")
// or the cover file name.
//
//   node scripts/fix_names.mjs            # repair data/catalog.json
//   node scripts/fix_names.mjs --dry      # report only
import { readFileSync, writeFileSync, existsSync } from "node:fs";
import { dirname, join } from "node:path";
import { fileURLToPath } from "node:url";
import { loadSettings, paths as makePaths } from "../lib/config.mjs";
import { Browser } from "../lib/browser.mjs";
import { sleep } from "../lib/util.mjs";

const ROOT = join(dirname(fileURLToPath(import.meta.url)), "..");
const DRY = process.argv.includes("--dry");
const settings = await loadSettings(ROOT);
const paths = makePaths(ROOT);
const catalogFile = join(paths.data, "catalog.json");
const namesCache = join(paths.data, "listnames.json");

function isGibberish(title, slug) {
  const t = String(title || "").trim();
  const s = String(slug || "").trim();
  if (!t) return true;
  if (s && t.toLowerCase() === s.toLowerCase()) return true;
  return false;
}

function nameFromDesc(desc) {
  const m = /^(.*?)\s+-\s+(PS5|PS4)(?:\s+\(Unofficial Port\))?\s+-\s+/.exec(desc || "");
  if (m) return m[1].trim();
  const d = /^Download\s+(.+?)\s+(?:\(\d{4}\)\s+)?(?:PS5|PS4)\s+(?:PKG|FPKG)/i.exec(desc || "");
  if (d) return d[1].trim();
  return "";
}

function nameFromCover(cover) {
  const m = /\/image\/([^/]+)\.(?:webp|jpg|jpeg|png)(?:\?|$)/i.exec(cover || "");
  if (!m) return "";
  let n;
  try { n = decodeURIComponent(m[1]); } catch { n = m[1]; }
  if (/^[0-9a-f]{10,}$/i.test(n) || /^(PPSA|CUSA)\d+$/i.test(n)) return "";
  return n.replace(/_\d+$/, "").replace(/-1$/, "").replace(/\s+PS[45]$/i, "").replace(/\s*\d{4,6}$/, "")
    .replace(/[_]/g, " ").replace(/-/g, " ").replace(/\s+/g, " ").trim();
}

async function fetchListNames() {
  if (process.argv.includes("--cached") && existsSync(namesCache)) {
    return JSON.parse(readFileSync(namesCache, "utf8"));
  }
  const browser = new Browser({ port: settings.browserPort + 2, profileDir: join(paths.data, "resolver-profile") });
  const out = {};
  try {
    await browser.ensure();
    for (const plat of ["ps5", "ps4"]) {
      const url = `https://pspkg.com/${plat}/${plat}-games-list`;
      let ok = false;
      for (let attempt = 0; attempt < 4 && !ok; attempt += 1) {
        await browser.navigate(url);
        ok = await browser.waitTurnstile(
          `document.querySelectorAll('a[href*="/${plat}/"][href$=".html"]').length > 100`, 60000, 800);
        if (!ok) await sleep(1500);
      }
      if (!ok) throw new Error(`pspkg ${plat} games-list did not load`);
      const raw = await browser.eval(`JSON.stringify([...document.querySelectorAll('a[href]')]
        .map(a => ({ href: a.getAttribute('href') || '', text: (a.textContent || '').replace(/\\s+/g, ' ').trim() }))
        .filter(x => new RegExp('^/${plat}/[a-z0-9-]+-\\\\d+\\\\.html$').test(x.href)))`);
      const rows = JSON.parse(raw || "[]");
      let got = 0;
      rows.forEach((r, i) => {
        const m = new RegExp(`^/${plat}/([a-z0-9-]+)-(\\d+)\\.html$`).exec(r.href);
        if (!m) return;
        let name = r.text;
        const rank = String(i + 1);
        if (name.startsWith(rank)) name = name.slice(rank.length);
        name = name.replace(/\s+\d{4}\/\d{2}\/\d{2}$/, "").trim();
        if (!name || /^\d+$/.test(name)) return;
        const uid = plat === "ps4" ? 10000000 + Number(m[2]) : Number(m[2]);
        out[uid] = name;
        got += 1;
      });
      console.log(`${plat}: ${rows.length} rows, ${got} names`);
      await sleep(1200);
    }
  } finally {
    await browser.kill();
  }
  writeFileSync(namesCache, JSON.stringify(out));
  return out;
}

const catalog = JSON.parse(readFileSync(catalogFile, "utf8"));
const items = catalog.items || [];
const names = await fetchListNames();

let fixedList = 0, fixedDesc = 0, fixedCover = 0, left = 0, notGib = 0;
const leftovers = [];
for (const it of items) {
  if (!isGibberish(it.title, it.slug)) { notGib += 1; continue; }
  const uid = it.platform === "ps4" ? 10000000 + Number(it.id) : Number(it.id);
  let name = names[uid] || "";
  if (name) fixedList += 1;
  else if ((name = nameFromDesc(it.description))) fixedDesc += 1;
  else if ((name = nameFromCover(it.cover))) fixedCover += 1;
  if (name) { it.title = name; }
  else { left += 1; if (leftovers.length < 30) leftovers.push(`${it.key || it.id} slug=${it.slug}`); }
}
console.log({ items: items.length, notGibberish: notGib, fixedFromList: fixedList, fixedFromDesc: fixedDesc, fixedFromCover: fixedCover, left });
if (leftovers.length) console.log("unresolved:", leftovers.join(", "));
if (!DRY) {
  catalog.builtAt = catalog.builtAt || "";
  writeFileSync(catalogFile, JSON.stringify(catalog));
  console.log("catalog.json written");
}
