// Handing a resolved PKG link to the PS5.
//
// The store does not stream anything itself. On this setup the PS5 installs a
// package through the PS5Upload engine's loopback API (127.0.0.1:19113):
//   POST /api/pkg/install        { ps5_addr, source: { url } | { console_path }, options: { proxy_link } }
//   GET  /api/pkg/install/status?job=<id>
// With proxy_link the engine fetches the link itself and serves it to the
// console's installer daemon — which is what a signed S3/edge URL needs (the
// console HEADs links first and those hosts answer HEAD with 403).
//
// Engine not running? Everything reports that plainly instead of queueing.

export class Installer {
  constructor({ engine, ps5_addr, proxyLink = true }) {
    this.engine = String(engine || "http://127.0.0.1:19113").replace(/\/$/, "");
    this.ps5 = ps5_addr || "";
    this.proxyLink = !!proxyLink;
  }

  async engineAlive() {
    try {
      const r = await fetch(`${this.engine}/api/version`, { signal: AbortSignal.timeout(2500) });
      if (!r.ok) return { ok: false, status: r.status };
      const v = await r.json().catch(() => ({}));
      return { ok: true, version: v.version || v.tag || v.build || "" };
    } catch (e) {
      return { ok: false, error: String(e && e.message ? e.message : e) };
    }
  }

  async installUrl(url, { name = "", titleId = "", proxy } = {}) {
    if (!this.ps5) return { ok: false, error: "no ps5_addr in settings" };
    const body = {
      ps5_addr: this.ps5,
      source: { url },
      options: { proxy_link: proxy === undefined ? this.proxyLink : !!proxy },
    };
    if (name) body.options.rename = { name };
    if (titleId) body.title_id = titleId;
    try {
      const r = await fetch(`${this.engine}/api/pkg/install`, {
        method: "POST",
        headers: { "Content-Type": "application/json" },
        body: JSON.stringify(body),
        signal: AbortSignal.timeout(30000),
      });
      const j = await r.json().catch(() => ({}));
      if (!r.ok || j.ok === false) return { ok: false, status: r.status, error: j.error || j.message || `HTTP ${r.status}`, detail: j };
      return { ok: true, job: j.job, raw: j };
    } catch (e) {
      return { ok: false, error: `PS5Upload engine unreachable at ${this.engine} (${e.message})` };
    }
  }

  async installConsolePath(consolePath, { titleId = "" } = {}) {
    if (!this.ps5) return { ok: false, error: "no ps5_addr in settings" };
    const body = { ps5_addr: this.ps5, source: { console_path: consolePath } };
    if (titleId) body.title_id = titleId;
    try {
      const r = await fetch(`${this.engine}/api/pkg/install`, {
        method: "POST",
        headers: { "Content-Type": "application/json" },
        body: JSON.stringify(body),
        signal: AbortSignal.timeout(30000),
      });
      const j = await r.json().catch(() => ({}));
      if (!r.ok || j.ok === false) return { ok: false, status: r.status, error: j.error || j.message || `HTTP ${r.status}`, detail: j };
      return { ok: true, job: j.job, raw: j };
    } catch (e) {
      return { ok: false, error: `PS5Upload engine unreachable at ${this.engine} (${e.message})` };
    }
  }

  async jobStatus(job) {
    try {
      const r = await fetch(`${this.engine}/api/pkg/install/status?job=${encodeURIComponent(job)}`, { signal: AbortSignal.timeout(10000) });
      const j = await r.json().catch(() => ({}));
      if (!r.ok) return { ok: false, status: r.status, error: j.error || `HTTP ${r.status}` };
      return { ok: true, status: j };
    } catch (e) {
      return { ok: false, error: `engine unreachable (${e.message})` };
    }
  }

  async stop(job) {
    try {
      const r = await fetch(`${this.engine}/api/pkg/install/stop`, {
        method: "POST",
        headers: { "Content-Type": "application/json" },
        body: JSON.stringify({ job }),
        signal: AbortSignal.timeout(10000),
      });
      const j = await r.json().catch(() => ({}));
      return { ok: r.ok, ...j };
    } catch (e) {
      return { ok: false, error: e.message };
    }
  }
}
