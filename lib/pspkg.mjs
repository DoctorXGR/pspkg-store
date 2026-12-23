// pspkg.com: the catalogue the store is built from, and its parsers.
//
// pspkg is not a WordPress/REST site like romslab. What it gives us:
//   /ps5/ps5-games-list   one page, every game link (1266 PS5, 5638 PS4)
//   /ps5/<slug>-<id>.html the game page: JSON-LD VideoGame + info grid
//   /ps5/download-<slug>-<id>.html   editions (title id, format, version) —
//                         the LINKS are withheld until a Turnstile passes, so
//                         the crawler only reads the edition headers here.
// Cloudflare also fronts the whole site, so plain requests carry the
// cf_clearance cookie harvested from the hidden browser (lib/browser.mjs).

import { request, decodeEntities, stripTags, sleep } from "./util.mjs";

export const BASE = "https://pspkg.com";
export const PLATFORMS = ["ps5", "ps4"];

const CHALLENGE_RE = /just a moment|περιμένετε|cf-challenge|challenge-platform|cdn-cgi\/challenge/i;

export function looksChallenged(status, text) {
  if (status !== 403 && status !== 503 && status !== 429) return false;
  return CHALLENGE_RE.test(String(text || "").slice(0, 6000));
}

// ---------------------------------------------------------------------------
// Parsing

// Every game link on the "PSx Games List" page, unique by id, in page order.
// A list row is:
//   <a href="/ps5/slug-123.html"><span class="gl-n">1</span>
//      <span class="gl-t">Real Game Name</span><span class="gl-m">2026/12/22</span></a>
// The .gl-t span is the only place the site gives the real display name for
// most games (their game page <h1> is the slug-ish name), so keep it.
export function parseGameLinks(html, platform) {
  const re = new RegExp(
    `<a\\b[^>]*href="(/${platform}/([a-z0-9-]+)-(\\d+)\\.html)"[^>]*>([\\s\\S]*?)</a>`, "gi");
  const seen = new Set();
  const out = [];
  for (const m of String(html).matchAll(re)) {
    const id = Number(m[3]);
    if (seen.has(id)) continue;
    seen.add(id);
    const inner = m[4] || "";
    const tn = inner.match(/class="gl-t"[^>]*>([\s\S]*?)<\/span>/i);
    const listName = tn ? decodeEntities(stripTags(tn[1])).replace(/\s+/g, " ").trim() : "";
    out.push({
      id,
      platform,
      slug: m[2],
      path: m[1],
      url: BASE + m[1],
      downloadPath: `/${platform}/download-${m[2]}-${m[3]}.html`,
      listName,
    });
  }
  // Fallback for pages without the list-row markup: the JSON-LD ItemList.
  if (out.every((g) => !g.listName)) {
    const ld = String(html).match(/"@type"\s*:\s*"ItemList"[\s\S]*?"itemListElement"\s*:\s*\[([\s\S]*?)\]\s*\}/);
    if (ld) {
      for (const m of ld[1].matchAll(/"url"\s*:\s*"([^"]+)"\s*,\s*"name"\s*:\s*"((?:[^"\\]|\\.)*)"/g)) {
        let name = m[2];
        try { name = JSON.parse(`"${name}"`); } catch {}
        const g = out.find((x) => m[1].endsWith(x.path));
        if (g) g.listName = name;
      }
    }
  }
  return out;
}

function metaContent(html, prop) {
  const re = new RegExp(`<meta[^>]+(?:property|name)=["']${prop}["'][^>]+content=["']([^"']*)["']`, "i");
  const m = String(html).match(re) || String(html).match(new RegExp(`<meta[^>]+content=["']([^"']*)["'][^>]+(?:property|name)=["']${prop}["']`, "i"));
  return m ? decodeEntities(m[1]) : "";
}

function ldGames(html) {
  for (const m of String(html).matchAll(/<script type="application\/ld\+json"[^>]*>([\s\S]*?)<\/script>/gi)) {
    try {
      const j = JSON.parse(m[1]);
      const nodes = Array.isArray(j) ? j : [j];
      for (const n of nodes) if (n && /VideoGame/i.test(String(n["@type"] || ""))) return n;
    } catch {}
  }
  return null;
}

// The game page: JSON-LD + the info grid + stats + gallery.
export function parseGamePage(html, { platform = "", id = 0, slug = "" } = {}) {
  const ld = ldGames(html) || {};
  const info = {};
  for (const m of String(html).matchAll(/<div class="info-row">([\s\S]*?)<\/div>/g)) {
    const block = m[1];
    const lab = block.match(/class="info-label"[^>]*>([\s\S]*?)<\/span>/);
    const val = block.match(/class="info-value[^"]*"[^>]*title="([^"]*)"/) || block.match(/class="info-value[^"]*"[^>]*>([\s\S]*?)<\/span>/);
    if (!lab || !val) continue;
    const label = stripTags(lab[1]).replace(/\s+/g, " ").trim();
    const value = decodeEntities(val[1]).replace(/\s+/g, " ").trim();
    if (label) info[label] = value;
  }
  const h1 = String(html).match(/<h1 class="gp-title"[^>]*>([\s\S]*?)<\/h1>/);
  const title = (h1 && stripTags(h1[1])) || ld.name || "";
  const coverMatch = String(html).match(/class="gp-cover-img"[^>]*src="([^"]+)"/) || String(html).match(/src="([^"]+)"[^>]*class="gp-cover-img"/);
  const cover = decodeEntities((coverMatch && coverMatch[1]) || ld.image || metaContent(html, "og:image") || "");
  // The game page carries the full text in .description-content; the JSON-LD
  // description is truncated to a teaser (~150 chars).
  const descM = String(html).match(/<div class="description-content"[^>]*>([\s\S]*?)<\/div>/i);
  const description = stripTags(descM ? descM[1] : ld.description || "");
  const downloadsM = String(html).match(/id="giDownloadsValue"[^>]*data-val="(\d+)"/);
  const viewsM = String(html).match(/id="giViewsValue"[^>]*data-val="(\d+)"/);
  const ratingM = String(html).match(/id="giRatingAvg"[^>]*>\s*([0-9.]+)/);
  const ratingCountM = String(html).match(/id="giRatingCount"[^>]*data-val="(\d+)"/);
  const publishedM = String(html).match(/Published:\s*([^<]+?)\s*<\/span>/);
  const updatedM = String(html).match(/Updated:\s*([^<]+?)\s*<\/span>/);
  const releaseM = description.match(/(?:Release date|Release Date|Release)\s*:\s*([0-9]{1,2}[\/.\-][0-9]{1,2}[\/.\-][0-9]{2,4})/);
  const screenshots = [];
  for (const m of String(html).matchAll(/class="ps-gallery-slide"[^>]*>\s*<a[^>]*data-full="([^"]+)"/g)) {
    const u = decodeEntities(m[1]);
    if (u && !screenshots.includes(u)) screenshots.push(u);
  }
  const yt = String(html).match(/class="yt"[^>]*data-yt="([\w-]{6,})"/);
  const tags = [...String(html).matchAll(/class="gp-tag"[^>]*>([^<]+)</g)].map((m) => decodeEntities(m[1]).trim()).filter(Boolean);
  const dlPathM = String(html).match(/href="(\/(?:ps5|ps4)\/download-[a-z0-9-]+-\d+\.html)"/i);
  return {
    platform: (info.Platform || platform || "").toLowerCase(),
    gameId: id || Number((String(html).match(/data-game-id="(\d+)"/) || [])[1] || 0) || undefined,
    slug: slug || undefined,
    title,
    cover,
    description,
    developer: info.Developer || "",
    publisher: info.Publisher || (ld.publisher && ld.publisher.name) || "",
    genres: info.Genre || ld.genre || "",
    perspective: info.Perspective || "",
    visualStyle: info["Visual Style"] || "",
    offlinePlayers: info["Offline Players"] || "",
    multiplayer: info.Multiplayer || "",
    onlinePlayers: info["Online Players"] || "",
    mode: info.Mode || "",
    screenLanguage: info["Screen Language"] || "",
    size: String(info.Size || "").replace(/\s+/g, " ").trim().replace(/([0-9])\s*(TB|GB|MB|KB)\b/i, "$1 $2"),
    releaseDate: releaseM ? releaseM[1].trim() : "",
    published: publishedM ? publishedM[1].trim() : "",
    updated: updatedM ? updatedM[1].trim() : "",
    downloads: downloadsM ? Number(downloadsM[1]) : 0,
    views: viewsM ? Number(viewsM[1]) : 0,
    rating: ratingM ? Number(ratingM[1]) : Number((ld.aggregateRating && ld.aggregateRating.ratingValue) || 0) || 0,
    ratingCount: ratingCountM ? Number(ratingCountM[1]) : Number((ld.aggregateRating && ld.aggregateRating.ratingCount) || 0) || 0,
    screenshots,
    videoId: yt ? yt[1] : "",
    tags,
    downloadPath: dlPathM ? dlPathM[1] : undefined,
  };
}

// An edition label is the only pre-Turnstile source of the title id.
//   PS5: "BP 4.xx+ - PPSA38500 FPKG - (v01.003.001) (Ultimate) - Pippo"
//   PS4: "CUSA00411 — EUR (v1.57)"
export function parseEditionLabel(label) {
  const text = decodeEntities(String(label || "")).replace(/\s+/g, " ").trim();
  const out = {
    label: text,
    titleId: "",
    format: "",
    version: "",
    region: "",
    uploader: "",
    backport: /\bBP\b|backport/i.test(text),
  };
  const tid = text.match(/\b(PPSA\d{5}|CUSA\d{5})(?!\d)/i);
  if (tid) out.titleId = tid[1].toUpperCase();
  const fmt = text.match(/\b(FPKG|PKG|EXFAT|FFPFSC)\b/i);
  if (fmt) out.format = fmt[1].toUpperCase();
  else if (/\bdump\b/i.test(text)) out.format = "DUMP";
  const ver = text.match(/\(v([0-9][0-9A-Za-z._-]*)\)/i) || text.match(/\bv([0-9][0-9A-Za-z._-]*)/i);
  if (ver) out.version = ver[1];
  const reg = text.match(/\b(EUR|USA|JPN|JAP|ASIA|KOR|CHN|TWN|HKG|RUS|EUP|AUS|UK)\b/);
  if (reg) out.region = reg[1].toUpperCase();
  const parts = text.split(/\s+[-—–]\s+|\s+—\s+/).map((s) => s.trim()).filter(Boolean);
  const tail = parts[parts.length - 1] || "";
  if (parts.length > 1 && tail && tail !== text && !/^(EUR|USA|JPN|JAP|ASIA|KOR|CHN|TWN|HKG|RUS|EUP|AUS|UK)\b/i.test(tail) && !/\(v[0-9]/i.test(tail) && !/^(FPKG|PKG)$/i.test(tail)) {
    out.uploader = tail;
  }
  return out;
}

// The download page before Turnstile: the edition cards with their labels and
// edition ids (data-field-id on the gate div), plus the news line.
export function parseDownloadPage(html) {
  const newsM = String(html).match(/<p class="dpx-news-text"[^>]*>([\s\S]*?)<\/p>/i);
  const countM = String(html).match(/class="dpx-count[^"]*">\s*(\d+)\s*</);
  const editions = [];
  for (const m of String(html).matchAll(/<article class="dpx-card dpx-edition">([\s\S]*?)<\/article>/g)) {
    const block = m[1];
    const labelM = block.match(/<h3 class="dpx-edition-title[^"]*">([\s\S]*?)<\/h3>/);
    if (!labelM) continue;
    const label = stripTags(labelM[1]).replace(/\s+/g, " ").trim();
    const gateM = block.match(/data-field-id="(\d+)"/);
    const ed = { editionId: gateM ? Number(gateM[1]) : 0, ...parseEditionLabel(label) };
    editions.push(ed);
  }
  return {
    news: newsM ? stripTags(newsM[1]).replace(/\n+/g, " ").trim() : "",
    count: countM ? Number(countM[1]) : editions.length,
    editions,
  };
}

// ---------------------------------------------------------------------------
// Source: Cloudflare clearance + plain fetches, self-healing.

export class PspkgSource {
  constructor(browser) {
    this.browser = browser;
    this.clearedAt = 0;
    this.clearing = null;
  }

  // Pass Cloudflare's check in the browser tab once. Every page is then fetched
  // from inside that tab (fetch with credentials) so requests carry the same
  // cookies AND the same TLS fingerprint as the cleared session. Plain Node
  // fetch with the cf_clearance cookie alone gets challenged within a few calls.
  async ensureCleared(timeoutMs = 90000) {
    if (this.clearedAt && Date.now() - this.clearedAt < 25 * 60 * 1000) {
      const alive = await this.browser.eval("document.readyState === 'complete' && /pspkg/i.test(document.title)");
      if (alive) return;
    }
    if (this.clearing) return this.clearing;
    this.clearing = (async () => {
      await this.browser.ensure();
      await this.browser.navigate(BASE + "/ps5/ps5-games-list");
      const ok = await this.browser.waitFor(
        `(/pspkg/i.test(document.title) && document.querySelectorAll('a[href*="/ps5/"]').length > 20)`,
        timeoutMs,
        800,
      );
      if (!ok) throw new Error("pspkg: could not get past Cloudflare (challenge did not clear)");
      this.clearedAt = Date.now();
    })().finally(() => { this.clearing = null; });
    return this.clearing;
  }

  async get(path) {
    const url = /^https?:\/\//i.test(path) ? path : BASE + path;
    let last = "";
    for (let attempt = 0; attempt < 4; attempt += 1) {
      await this.ensureCleared();
      const raw = await this.browser.eval(
        `(async()=>{ try { const r = await fetch(${JSON.stringify(url)}, { credentials: 'include' }); const t = await r.text(); return JSON.stringify({ s: r.status, t }); } catch (e) { return JSON.stringify({ s: 0, t: String((e && e.message) || e) }); } })()`,
      );
      if (!raw) { last = "no answer from page fetch"; await sleep(400 * (attempt + 1)); continue; }
      let s = 0, t = "";
      try { const j = JSON.parse(raw); s = j.s; t = j.t || ""; } catch { last = "bad page fetch answer"; await sleep(300); continue; }
      if (s === 404 || s === 410) return "";
      if (s === 200 && t.length > 500 && !looksChallenged(200, t)) return t;
      last = `HTTP ${s}${looksChallenged(s, t) ? " (challenge)" : ""}`;
      this.clearedAt = 0; // re-clear the tab on the next attempt
      await sleep(400 * (attempt + 1));
    }
    throw new Error(`pspkg fetch failed for ${url}: ${last}`);
  }
}

export function gameKey(platform, id) {
  return `${platform}:${id}`;
}
