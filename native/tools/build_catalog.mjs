// Build the console catalogue (catalog.jsonl) from the PC store's catalog.json.
// One JSON object per line, trimmed to what the PS5 app shows:
//   id p s t c d ts f tid dev pub g r dl desc e[{i,l,tid,f,v,r}]
// Run: node native/tools/build_catalog.mjs
import { readFileSync, writeFileSync, mkdirSync } from "node:fs";
import { dirname, join } from "node:path";
import { fileURLToPath } from "node:url";

const here = dirname(fileURLToPath(import.meta.url));
const nativeRoot = join(here, "..");
const src = process.argv[2] || join(nativeRoot, "..", "data", "catalog.json");
const catalog = JSON.parse(readFileSync(src, "utf8"));
const items = catalog.items || [];

const MONTHS = { jan: 1, feb: 2, mar: 3, apr: 4, may: 5, jun: 6, jul: 7, aug: 8, sep: 9, oct: 10, nov: 11, dec: 12 };
function isoDate(s) {
  s = String(s || "").trim();
  if (/^\d{4}-\d{2}-\d{2}/.test(s)) return s.slice(0, 10);
  const m = s.match(/^([A-Za-z]{3})[a-z]*\s+(\d{1,2}),?\s+(\d{4})$/);
  if (m) {
    const mm = MONTHS[m[1].toLowerCase()] || 1;
    return `${m[3]}-${String(mm).padStart(2, "0")}-${String(m[2]).padStart(2, "0")}`;
  }
  return "";
}
function tsOf(it) {
  for (const k of ["updated", "published", "releaseDate"]) {
    const iso = isoDate(it[k]);
    if (iso) { const t = Date.parse(iso + "T00:00:00Z"); if (Number.isFinite(t)) return Math.floor(t / 1000); }
  }
  return 0;
}
const cut = (s, n) => { s = String(s || "").replace(/\s+/g, " ").trim(); return s.length > n ? s.slice(0, n) : s; };

const lines = [];
const usedUid = new Set();
for (const it of items) {
  const id = Number(it.id) || 0;
  if (!id || !it.title) continue;
  const ps4 = it.platform === "ps4";
  const uid = ps4 ? 10000000 + id : id;
  if (usedUid.has(uid)) continue;
  usedUid.add(uid);
  const eds = (it.editions || []).slice(0, 12).map((e) => ({
    i: Number(e.editionId) || 0,
    l: cut(e.label, 170),
    tid: cut(e.titleId, 12),
    f: cut(e.format, 10),
    v: cut(e.version, 24),
    r: cut(e.region, 10),
  }));
  const first = eds.find((e) => e.f) || eds[0] || {};
  const tid = (eds.find((e) => e.tid) || {}).tid || "";
  const o = {
    id, p: ps4 ? 1 : 0, s: cut(it.slug, 90), t: cut(it.title, 180),
    c: cut(it.cover, 300), d: isoDate(it.updated || it.published || it.releaseDate), ts: tsOf(it),
    f: cut(first.f || "PKG", 10), tid,
    sz: cut(it.size, 16),
    dev: cut(it.developer, 70), pub: cut(it.publisher, 70), g: cut(it.genres, 110),
    r: Number(it.rating) || 0, dl: Number(it.downloads) || 0,
    h: cut(it.hosts || "", 40),
    desc: cut(it.description, 700), e: eds,
  };
  lines.push(JSON.stringify(o));
}

const outDirs = [
  join(nativeRoot, "data"),
  join(nativeRoot, "package", "PPSA99423"),
];
for (const d of outDirs) { mkdirSync(d, { recursive: true }); writeFileSync(join(d, "catalog.jsonl"), lines.join("\n") + "\n"); }
const bytes = lines.reduce((n, l) => n + l.length + 1, 0);
console.log(`catalog.jsonl: ${lines.length} games, ${(bytes / 1048576).toFixed(2)} MiB`);
console.log("platforms:", lines.filter((l) => l.includes('"p":0')).length, "ps5 /", lines.filter((l) => l.includes('"p":1')).length, "ps4");
