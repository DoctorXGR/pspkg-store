// The catalogue: one JSON collection keyed by "<platform>:<id>", an in-memory
// index and an atomic flush. ~6.9k games, so a Map is plenty.

import { readJson, writeJson } from "./util.mjs";

export function entryKey(e) {
  return `${e.platform || "ps5"}:${e.id}`;
}

export class Catalog {
  constructor(file) {
    this.file = file;
    this.map = new Map();
    this.dirty = false;
    this.builtAt = null;
  }

  async load() {
    const saved = await readJson(this.file, { items: [] });
    for (const item of saved?.items || []) this.map.set(entryKey(item), item);
    this.builtAt = saved?.builtAt || null;
    return this;
  }

  size() {
    return this.map.size;
  }

  get(key) {
    return this.map.get(key) || null;
  }

  upsert(entry) {
    const key = entryKey(entry);
    const prev = this.map.get(key) || { key };
    this.map.set(key, { ...prev, ...entry, key });
    this.dirty = true;
  }

  all() {
    return [...this.map.values()];
  }

  async flush() {
    if (!this.dirty) return;
    this.dirty = false;
    this.builtAt = new Date().toISOString();
    const items = this.all();
    await writeJson(this.file, { builtAt: this.builtAt, count: items.length, items });
  }
}

// Search + filter + sort for the storefront.
export function query(items, { q = "", platform = "", genre = "", sort = "new", offset = 0, limit = 60 } = {}) {
  let out = items;
  const needle = String(q || "").trim().toLowerCase();
  if (needle) {
    const words = needle.split(/\s+/);
    out = out.filter((item) => {
      const hay = `${item.title || ""} ${item.slug || ""} ${item.developer || ""} ${item.publisher || ""} ${(item.editions || []).map((e) => e.titleId).join(" ")}`.toLowerCase();
      return words.every((w) => hay.includes(w));
    });
  }
  if (platform) out = out.filter((item) => item.platform === platform);
  if (genre) {
    const g = genre.toLowerCase();
    out = out.filter((item) => String(item.genres || "").toLowerCase().includes(g));
  }
  const copy = [...out];
  if (sort === "az") copy.sort((a, b) => String(a.title).localeCompare(String(b.title)));
  else if (sort === "za") copy.sort((a, b) => String(b.title).localeCompare(String(a.title)));
  else if (sort === "downloads") copy.sort((a, b) => (b.downloads || 0) - (a.downloads || 0));
  else if (sort === "rating") copy.sort((a, b) => (b.rating || 0) - (a.rating || 0) || (b.ratingCount || 0) - (a.ratingCount || 0));
  else {
    // new: newest "updated/published" first; entries without a date sink to the back, newest id first
    const ts = (x) => {
      const t = Date.parse(x.updated || x.published || x.releaseDate || "");
      return Number.isFinite(t) ? t : 0;
    };
    copy.sort((a, b) => ts(b) - ts(a) || (b.id || 0) - (a.id || 0));
  }
  const total = copy.length;
  return { total, items: copy.slice(offset, offset + limit) };
}

// Compact shape for grid cards.
export function cardOf(item) {
  return {
    key: item.key,
    id: item.id,
    platform: item.platform,
    slug: item.slug,
    title: item.title,
    cover: item.cover || "",
    downloads: item.downloads || 0,
    rating: item.rating || 0,
    ratingCount: item.ratingCount || 0,
    published: item.published || "",
    updated: item.updated || "",
    genres: item.genres || "",
    size: item.size || "",
    hosts: item.hosts || "",
    editions: (item.editions || []).length,
    titleIds: [...new Set((item.editions || []).map((e) => e.titleId).filter(Boolean))],
    hasDetail: !!item.detailFetchedAt,
    hasEditions: !!item.editionsFetchedAt,
  };
}
