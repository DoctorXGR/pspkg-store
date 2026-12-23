// The crawler. It enumerates both pspkg games-lists, then for each game pulls
// its game page (metadata) and its download page (editions / title ids).
// Resumable: entries already carrying detailFetchedAt / editionsFetchedAt are
// skipped, so an interrupted run picks up where it stopped.

import { PLATFORMS, parseGameLinks, parseGamePage, parseDownloadPage } from "./pspkg.mjs";
import { entryKey } from "./store.mjs";
import { sleep } from "./util.mjs";

export class Crawl {
  constructor({ source, catalog, settings }) {
    this.source = source;
    this.catalog = catalog;
    this.settings = settings;
    this.state = { running: false, phase: "idle", done: 0, total: 0, added: 0, errors: 0, lastError: "", startedAt: null, finishedAt: null };
  }

  snapshot() {
    return { ...this.state };
  }

  async run({ platforms = PLATFORMS, limit = 0, concurrency = 4, onlyPlatform = "" } = {}) {
    if (this.state.running) throw new Error("crawl already running");
    Object.assign(this.state, { running: true, phase: "listing", done: 0, total: 0, added: 0, errors: 0, lastError: "", startedAt: new Date().toISOString(), finishedAt: null });
    try {
      const wanted = onlyPlatform ? [onlyPlatform] : platforms;
      // 1. enumerate
      for (const platform of wanted) {
        const html = await this.source.get(`/${platform}/${platform}-games-list`);
        const links = parseGameLinks(html, platform);
        for (const link of links) {
          const key = entryKey(link);
          const prev = this.catalog.get(key);
          // The game page's own <h1> is the slug for most games — prefer the
          // list's display name when the stored title is just the slug.
          const prevTitle = String(prev?.title || "");
          const gib = !prevTitle || prevTitle.toLowerCase() === String(prev?.slug || link.slug || "").toLowerCase();
          const title = (gib && link.listName) ? link.listName : (prevTitle || link.listName || link.slug);
          this.catalog.upsert({ ...prev, key, ...link, title, listedAt: prev?.listedAt || new Date().toISOString() });
        }
        await this.catalog.flush();
      }
      // 2. work list: everything still missing one of the two pages
      let work = this.catalog.all().filter((e) => !e.detailFetchedAt || !e.editionsFetchedAt);
      if (limit > 0) work = work.slice(0, limit);
      this.state.phase = "fetching";
      this.state.total = work.length;
      let next = 0;
      const worker = async () => {
        while (true) {
          const i = next++;
          if (i >= work.length) return;
          const entry = work[i];
          try {
            if (!entry.detailFetchedAt) {
              const html = await this.source.get(entry.path);
              if (html) {
                const d = parseGamePage(html, { platform: entry.platform, id: entry.id, slug: entry.slug });
                // A page title equal to the slug is pspkg's placeholder, not a name.
                const pageTitle = (d.title && d.title.toLowerCase() !== String(entry.slug || "").toLowerCase()) ? d.title : "";
                this.catalog.upsert({
                  ...entry,
                  title: entry.listName || entry.title || pageTitle || d.title,
                  cover: d.cover || entry.cover || "",
                  description: d.description || "",
                  developer: d.developer || "",
                  publisher: d.publisher || "",
                  genres: d.genres || "",
                  perspective: d.perspective || "",
                  visualStyle: d.visualStyle || "",
                  offlinePlayers: d.offlinePlayers || "",
                  multiplayer: d.multiplayer || "",
                  onlinePlayers: d.onlinePlayers || "",
                  mode: d.mode || "",
                  screenLanguage: d.screenLanguage || "",
                  size: d.size || entry.size || "",
                  releaseDate: d.releaseDate || "",
                  published: d.published || "",
                  updated: d.updated || "",
                  downloads: d.downloads || entry.downloads || 0,
                  views: d.views || 0,
                  rating: d.rating || entry.rating || 0,
                  ratingCount: d.ratingCount || entry.ratingCount || 0,
                  screenshots: d.screenshots || [],
                  videoId: d.videoId || "",
                  tags: d.tags || [],
                  downloadPath: d.downloadPath || entry.downloadPath,
                  detailFetchedAt: new Date().toISOString(),
                });
              }
            }
            if (!entry.editionsFetchedAt && entry.downloadPath) {
              const html = await this.source.get(entry.downloadPath);
              if (html) {
                const dl = parseDownloadPage(html);
                this.catalog.upsert({
                  ...entry,
                  editions: dl.editions,
                  editionsCount: dl.count,
                  whatsNew: dl.news || "",
                  editionsFetchedAt: new Date().toISOString(),
                });
              }
            }
            this.state.added += 1;
          } catch (e) {
            this.state.errors += 1;
            this.state.lastError = String(e && e.message ? e.message : e);
          }
          this.state.done += 1;
          if (this.state.done % 25 === 0) await this.catalog.flush();
          await sleep(0);
        }
      };
      const workers = [];
      for (let i = 0; i < Math.max(1, Math.min(8, concurrency)); i += 1) workers.push(worker());
      await Promise.all(workers);
      await this.catalog.flush();
      this.state.phase = "done";
    } catch (e) {
      this.state.phase = "error";
      this.state.lastError = String(e && e.message ? e.message : e);
    } finally {
      this.state.running = false;
      this.state.finishedAt = new Date().toISOString();
    }
    return this.snapshot();
  }
}
