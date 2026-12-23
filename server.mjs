// Pspkg Store — pspkg.com store: a LAN service + storefront for PS4 & PS5 games.
//
//   /              the storefront (browser, phone, anything on the LAN)
//   /api/*         catalogue, Turnstile reveal, mirror resolution, install handoff
//
// Zero dependencies. Node 22+. The only outbound traffic is pspkg.com (through
// the hidden browser), the link-vault / file hosts you resolve, and the loopback
// PS5Upload engine when you send something to the console.

import { createServer } from "node:http";
import { promises as fs } from "node:fs";
import { join, extname } from "node:path";
import { loadSettings, saveSettings, paths as makePaths, lanAddresses } from "./lib/config.mjs";
import { Catalog, query, cardOf } from "./lib/store.mjs";
import { Browser } from "./lib/browser.mjs";
import { PspkgSource, BASE, PLATFORMS } from "./lib/pspkg.mjs";
import { Crawl } from "./lib/crawl.mjs";
import { Resolver } from "./lib/resolver.mjs";
import { resolveHost, hostOf, hostLabel } from "./lib/hosts.mjs";
import { Installer } from "./lib/install.mjs";

const ROOT = import.meta.dirname;
const WEB = join(ROOT, "web");

const settings = await loadSettings(ROOT);
const paths = makePaths(ROOT);
const catalog = new Catalog(paths.catalog);
await catalog.load();
const crawl = { state: { running: false, phase: "idle", done: 0, total: 0, errors: 0, lastError: "" } };

// Two browsers: one keeps the cleared pspkg tab for crawler fetches (never
// navigated away), one does the download-page / link-vault / host navigation.
const crawlBrowser = new Browser({ port: settings.browserPort, profileDir: join(paths.data, "browser-profile") });
const source = new PspkgSource(crawlBrowser);
const crawler = new Crawl({ source, catalog, settings });
const resolverBrowser = new Browser({ port: settings.browserPort + 1, profileDir: join(paths.data, "resolver-profile") });
const resolver = new Resolver({ browser: resolverBrowser });

const revealCache = new Map();
const mirrorCache = new Map(); // downloadPhpUrl → { at, value }
const MIRROR_TTL = 15 * 60 * 1000;
let revealRunning = false;

const MIME = {
  ".html": "text/html; charset=utf-8",
  ".js": "text/javascript; charset=utf-8",
  ".css": "text/css; charset=utf-8",
  ".json": "application/json; charset=utf-8",
  ".svg": "image/svg+xml",
  ".png": "image/png",
  ".ico": "image/x-icon",
};

function send(res, status, value) {
  const body = Buffer.from(JSON.stringify(value));
  res.writeHead(status, { "Content-Type": "application/json; charset=utf-8", "Content-Length": body.length, "Cache-Control": "no-store" });
  res.end(body);
}

async function readBody(req, limit = 1024 * 1024) {
  const chunks = [];
  let size = 0;
  for await (const chunk of req) {
    size += chunk.length;
    if (size > limit) throw new Error("body too large");
    chunks.push(chunk);
  }
  if (!chunks.length) return {};
  try { return JSON.parse(Buffer.concat(chunks).toString("utf8")); } catch { throw new Error("body is not JSON"); }
}

function revealFile(key) {
  return join(paths.cache, `reveal-${key.replace(/[^a-z0-9]/gi, "_")}.json`);
}

async function loadCachedReveal(key) {
  if (revealCache.has(key)) return revealCache.get(key);
  try {
    const v = JSON.parse(await fs.readFile(revealFile(key), "utf8"));
    revealCache.set(key, v);
    return v;
  } catch { return null; }
}

function platformCounts() {
  const out = { ps5: 0, ps4: 0 };
  for (const e of catalog.all()) out[e.platform] = (out[e.platform] || 0) + 1;
  return out;
}

function statusPayload() {
  return {
    name: settings.storeName || "Pspkg Store",
    source: { site: BASE, note: "PS4 & PS5 catalogue from pspkg.com" },
    count: catalog.size(),
    byPlatform: platformCounts(),
    builtAt: catalog.builtAt,
    crawl: crawler.snapshot(),
    port: settings.port,
    lan: lanAddresses(settings),
    ps5_addr: settings.ps5_addr,
    engine: { url: settings.engine, proxyLink: !!settings.proxyLink },
    resolverBusy: revealRunning,
    platforms: PLATFORMS,
  };
}

// ---------------------------------------------------------------------------
// API

async function handleApi(req, res, url) {
  const path = url.pathname;

  if (req.method === "GET" && path === "/api/store/status") {
    const eng = await new Installer(settings).engineAlive();
    return send(res, 200, { ...statusPayload(), engine: { ...statusPayload().engine, ...eng } });
  }

  if (req.method === "GET" && path === "/api/store/catalog") {
    const p = url.searchParams;
    const result = query(catalog.all(), {
      q: p.get("q") || "",
      platform: p.get("platform") || "",
      genre: p.get("genre") || "",
      sort: p.get("sort") || "new",
      offset: Number(p.get("offset") || 0) || 0,
      limit: Math.min(120, Number(p.get("limit") || 60) || 60),
    });
    return send(res, 200, { total: result.total, items: result.items.map(cardOf) });
  }

  if (req.method === "GET" && path.startsWith("/api/store/game/")) {
    const key = decodeURIComponent(path.slice("/api/store/game/".length));
    const entry = catalog.get(key);
    if (!entry) return send(res, 404, { error: "not in catalogue" });
    const revealed = await loadCachedReveal(key);
    return send(res, 200, { ...entry, revealed });
  }

  if (req.method === "POST" && path === "/api/store/refresh") {
    if (crawler.state.running) return send(res, 409, { ok: false, error: "crawl already running", crawl: crawler.snapshot() });
    const body = await readBody(req);
    // run in the background; the UI polls /api/store/status
    crawler.run({
      onlyPlatform: body.platform || "",
      limit: Number(body.limit || 0) || 0,
      concurrency: Number(body.concurrency || 4) || 4,
    }).catch(() => {}).finally(() => { crawl.state = crawler.snapshot(); });
    crawl.state = crawler.snapshot();
    return send(res, 202, { ok: true, started: true });
  }

  // Reveal one game's download page: Turnstile → editions with links.
  if (req.method === "POST" && path === "/api/reveal") {
    const body = await readBody(req);
    const key = String(body.key || "");
    const entry = catalog.get(key);
    if (!entry) return send(res, 404, { ok: false, error: "not in catalogue" });
    if (revealRunning) return send(res, 429, { ok: false, error: "resolver is busy — try again in a few seconds" });
    revealRunning = true;
    try {
      const dlUrl = new URL(entry.downloadPath || `/${entry.platform}/download-${entry.slug}-${entry.id}.html`, BASE).href;
      const r = await resolver.reveal(dlUrl);
      const cached = { ...r, key, gameTitle: entry.title, revealedAt: new Date().toISOString() };
      // persist the reveal for this game + fold the revealed facts back into the catalogue
      await fs.mkdir(paths.cache, { recursive: true });
      await fs.writeFile(revealFile(key), JSON.stringify(cached, null, 2), "utf8");
      revealCache.set(key, cached);
      const byId = new Map((entry.editions || []).map((e) => [e.editionId, e]));
      for (const ed of r.editions) {
        const prev = byId.get(ed.editionId) || {};
        byId.set(ed.editionId, { ...prev, ...ed });
      }
      catalog.upsert({ ...entry, editions: [...byId.values()], revealedAt: cached.revealedAt });
      await catalog.flush();
      return send(res, 200, { ok: true, ...cached });
    } catch (e) {
      return send(res, 502, { ok: false, error: String(e && e.message ? e.message : e) });
    } finally {
      revealRunning = false;
    }
  }

  // Resolve one revealed download.php link → link-vault → mirror list.
  if (req.method === "POST" && path === "/api/resolve") {
    const body = await readBody(req);
    const href = String(body.href || "");
    if (!/^https:\/\/pspkg\.com\/(ps5|ps4)\/download\.php\?/i.test(href)) return send(res, 400, { ok: false, error: "not a pspkg download.php link" });
    const hit = mirrorCache.get(href);
    if (hit && Date.now() - hit.at < MIRROR_TTL) return send(res, 200, { ok: true, cached: true, ...hit.value });
    try {
      const r = await resolver.resolveMirrors(href);
      mirrorCache.set(href, { at: Date.now(), value: r });
      return send(res, 200, { ok: true, ...r });
    } catch (e) {
      return send(res, 502, { ok: false, error: String(e && e.message ? e.message : e) });
    }
  }

  // Resolve a mirror host page to a direct URL (filekeeper / vikingfile / datanodes).
  if (req.method === "POST" && path === "/api/hosts/resolve") {
    const body = await readBody(req);
    const target = String(body.url || "");
    if (!/^https?:\/\//i.test(target)) return send(res, 400, { ok: false, error: "not a URL" });
    try {
      const r = await resolveHost(target, { browser: resolverBrowser });
      if (r.error) return send(res, 502, { ok: false, error: r.error, host: hostOf(target) });
      return send(res, 200, { ok: true, url: r.url, how: r.how || hostOf(target), host: hostOf(target), label: hostLabel(hostOf(target)) });
    } catch (e) {
      return send(res, 502, { ok: false, error: String(e && e.message ? e.message : e) });
    }
  }

  // Hand a URL to the PS5 (PS5Upload engine).
  if (req.method === "POST" && path === "/api/install") {
    const body = await readBody(req);
    const inst = new Installer(settings);
    if (body.url) {
      const r = await inst.installUrl(String(body.url), { name: body.name || "", titleId: body.titleId || "", proxy: body.proxy });
      return send(res, r.ok ? 200 : 502, r);
    }
    if (body.consolePath) {
      const r = await inst.installConsolePath(String(body.consolePath), { titleId: body.titleId || "" });
      return send(res, r.ok ? 200 : 502, r);
    }
    return send(res, 400, { ok: false, error: "need url or consolePath" });
  }

  if (req.method === "GET" && path === "/api/install/status") {
    const job = url.searchParams.get("job") || "";
    if (!job) return send(res, 400, { ok: false, error: "need job" });
    const r = await new Installer(settings).jobStatus(job);
    return send(res, r.ok ? 200 : 502, r);
  }

  if (req.method === "POST" && path === "/api/install/stop") {
    const body = await readBody(req);
    const r = await new Installer(settings).stop(String(body.job || ""));
    return send(res, r.ok ? 200 : 502, r);
  }

  if (req.method === "POST" && path === "/api/settings") {
    const body = await readBody(req);
    for (const k of ["storeName", "ps5_addr", "engine", "proxyLink"]) {
      if (body[k] !== undefined) settings[k] = body[k];
    }
    const saved = await saveSettings(ROOT, settings);
    for (const k of Object.keys(saved)) settings[k] = saved[k];
    return send(res, 200, { ok: true, settings: { storeName: settings.storeName, ps5_addr: settings.ps5_addr, engine: settings.engine, proxyLink: settings.proxyLink } });
  }

  return send(res, 404, { error: "no such route" });
}

// ---------------------------------------------------------------------------
// Static + router

async function serveStatic(req, res, url) {
  let rel = decodeURIComponent(url.pathname);
  if (rel === "/") rel = "/index.html";
  const file = join(WEB, rel.replace(/^\/+/, ""));
  if (!file.startsWith(WEB)) { res.writeHead(403); return res.end(); }
  try {
    const data = await fs.readFile(file);
    res.writeHead(200, { "Content-Type": MIME[extname(file)] || "application/octet-stream", "Cache-Control": extname(file) === ".html" ? "no-cache" : "no-cache" });
    res.end(data);
  } catch {
    res.writeHead(404, { "Content-Type": "text/plain" });
    res.end("not found");
  }
}

const server = createServer(async (req, res) => {
  try {
    const url = new URL(req.url || "/", `http://${req.headers.host || "127.0.0.1"}`);
    if (url.pathname.startsWith("/api/")) return await handleApi(req, res, url);
    return await serveStatic(req, res, url);
  } catch (e) {
    try { send(res, 500, { error: String(e && e.message ? e.message : e) }); } catch {}
  }
});

server.listen(settings.port, settings.host, () => {
  console.log(`\n  Pspkg Store — pspkg.com store`);
  console.log(`  storefront   http://127.0.0.1:${settings.port}`);
  for (const a of lanAddresses(settings)) console.log(`  on the LAN   ${a}`);
  console.log(`  catalogue    ${catalog.size()} games (PS5 ${platformCounts().ps5} / PS4 ${platformCounts().ps4})`);
  console.log(`  PS5          ${settings.ps5_addr || "(not set)"}  engine ${settings.engine}`);
  console.log("");
});

// Clean shutdown: drop the hidden browsers we spawned.
for (const sig of ["SIGINT", "SIGTERM"]) {
  process.on(sig, async () => {
    try { await crawlBrowser.kill(); } catch {}
    try { await resolverBrowser.kill(); } catch {}
    server.close(() => process.exit(0));
    setTimeout(() => process.exit(0), 1500).unref();
  });
}
