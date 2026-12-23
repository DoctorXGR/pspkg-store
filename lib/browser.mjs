// A hidden Chromium (Edge or Chrome) driven over CDP with zero dependencies.
//
// pspkg.com puts Cloudflare in front of everything and a Turnstile in front of
// every download link — plain HTTP cannot pass either. This is the one piece
// that needs a real browser: it launches one off-screen, passes the challenge,
// and hands out its cookies for plain fetches; and on download pages it waits
// for the Turnstile token to render the links.
//
// Same pattern as the Switch store's datanodes resolver: spawn msedge.exe with
// a dedicated profile, talk to the DevTools endpoint with the built-in
// WebSocket (Node 22+), never touch the owner's own browser.

import { spawn } from "node:child_process";
import { existsSync, mkdirSync, readdirSync } from "node:fs";
import { join } from "node:path";
import os from "node:os";
import { sleep } from "./util.mjs";

export function findBrowser() {
  const pf = process.env["ProgramFiles"] || "C:\\Program Files";
  const pf86 = process.env["ProgramFiles(x86)"] || "C:\\Program Files (x86)";
  const local = process.env["LOCALAPPDATA"] || join(os.homedir(), "AppData", "Local");
  const candidates = [];
  if (process.env.PSPKG_BROWSER) candidates.push(process.env.PSPKG_BROWSER);
  for (const base of [join(pf86, "Microsoft", "Edge", "Application", "msedge.exe"), join(pf, "Microsoft", "Edge", "Application", "msedge.exe")]) candidates.push(base);
  for (const root of [join(pf86, "Microsoft", "EdgeCore"), join(pf, "Microsoft", "EdgeCore")]) {
    try { for (const v of readdirSync(root)) candidates.push(join(root, v, "msedge.exe")); } catch {}
  }
  for (const p of [join(local, "Google", "Chrome", "Application", "chrome.exe"), join(pf, "Google", "Chrome", "Application", "chrome.exe"), join(pf86, "Google", "Chrome", "Application", "chrome.exe")]) candidates.push(p);
  for (const c of candidates) if (c && existsSync(c)) return c;
  return null;
}

export class Browser {
  constructor(opts = {}) {
    this.port = opts.port || 9360;
    this.profileDir = opts.profileDir || join(os.tmpdir(), "pspkg-store-browser");
    this.exe = opts.executable || findBrowser();
    this.child = null;
    this.ws = null;
    this.seq = 0;
    this.pend = new Map();
    this.sessionId = null;
    this.targetId = null;
    this.listeners = new Set();
    this.queue = Promise.resolve();
  }

  async version() {
    try {
      const r = await fetch(`http://127.0.0.1:${this.port}/json/version`, { signal: AbortSignal.timeout(1500) });
      if (!r.ok) return null;
      return await r.json();
    } catch { return null; }
  }

  async ensure() {
    let ver = await this.version();
    if (!ver) {
      if (!this.exe) throw new Error("no Edge/Chrome found on this PC");
      mkdirSync(this.profileDir, { recursive: true });
      const args = [
        `--remote-debugging-port=${this.port}`,
        `--user-data-dir=${this.profileDir}`,
        "--no-first-run", "--no-default-browser-check",
        "--window-size=1400,900",
        "--window-position=-32000,-32000",
        "--hide-crash-restore-bubble",
        "--disable-blink-features=AutomationControlled",
        "--disable-features=Translate,OptimizationHints",
        "about:blank",
      ];
      this.child = spawn(this.exe, args, { stdio: "ignore", windowsHide: true });
      for (let i = 0; i < 60; i++) {
        await sleep(250);
        ver = await this.version();
        if (ver) break;
      }
      if (!ver) throw new Error("hidden browser did not open a debugging port");
    }
    if (!this.ws || this.ws.readyState !== 1) await this.connect(ver);
    if (!this.sessionId) await this.attach();
    return ver;
  }

  async connect(ver) {
    this.ws = new WebSocket(ver.webSocketDebuggerUrl);
    await new Promise((res, rej) => {
      this.ws.onopen = res;
      this.ws.onerror = () => rej(new Error("CDP connect failed"));
    });
    this.ws.onmessage = (m) => {
      let d;
      try { d = JSON.parse(m.data); } catch { return; }
      if (d.id && this.pend.has(d.id)) {
        const p = this.pend.get(d.id);
        this.pend.delete(d.id);
        if (d.error) p.rej(new Error(d.error.message || "CDP error"));
        else p.res(d.result);
      } else if (d.method) {
        for (const l of this.listeners) { try { l(d); } catch {} }
      }
    };
    this.ws.onclose = () => { this.ws = null; this.sessionId = null; };
  }

  raw(method, params = {}, sessionId) {
    return new Promise((res, rej) => {
      if (!this.ws || this.ws.readyState !== 1) return rej(new Error("CDP socket closed"));
      const id = ++this.seq;
      this.pend.set(id, { res, rej });
      this.ws.send(JSON.stringify({ id, method, params, sessionId }));
    });
  }

  send(method, params = {}) {
    return this.raw(method, params, this.sessionId);
  }

  async attach() {
    const created = await this.raw("Target.createTarget", { url: "about:blank", background: true });
    this.targetId = created.targetId;
    const att = await this.raw("Target.attachToTarget", { targetId: this.targetId, flatten: true });
    this.sessionId = att.sessionId;
    await this.send("Page.enable");
    await this.send("Runtime.enable");
    await this.send("Network.enable");
  }

  async closeTarget() {
    if (this.targetId) {
      try { await this.raw("Target.closeTarget", { targetId: this.targetId }); } catch {}
    }
    this.targetId = null;
    this.sessionId = null;
  }

  // Evaluate in the page. Returns undefined when the context is mid-navigation.
  async eval(expression) {
    try {
      const r = await this.send("Runtime.evaluate", { expression, returnByValue: true, awaitPromise: true });
      if (r?.exceptionDetails) return undefined;
      return r?.result?.value;
    } catch {
      return undefined;
    }
  }

  async navigate(url) {
    try { await this.send("Page.navigate", { url }); } catch {}
  }

  // Synthetic left click at viewport coordinates (for an interactive Turnstile
  // checkbox when the auto-pass does not happen).
  async click(x, y) {
    const base = { x: Math.round(x), y: Math.round(y), button: "left", clickCount: 1 };
    try {
      await this.send("Input.dispatchMouseEvent", { type: "mouseMoved", x: base.x, y: base.y });
      await this.send("Input.dispatchMouseEvent", { type: "mousePressed", ...base });
      await this.send("Input.dispatchMouseEvent", { type: "mouseReleased", ...base });
    } catch {}
  }

  // Poll an expression until it returns truthy (or the deadline passes).
  async waitFor(expression, timeoutMs = 60000, pollMs = 700) {
    const deadline = Date.now() + timeoutMs;
    let last;
    while (Date.now() < deadline) {
      await sleep(pollMs);
      last = await this.eval(expression);
      if (last) return last;
    }
    return last;
  }

  // Like waitFor, but also clicks a visible Cloudflare Turnstile checkbox
  // (the challenge iframe) every few seconds — an interactive widget never
  // clears on its own.
  async waitTurnstile(expression, timeoutMs = 60000, pollMs = 800) {
    const deadline = Date.now() + timeoutMs;
    let lastClick = Date.now(); // give the auto-pass its first seconds before poking at it
    while (Date.now() < deadline) {
      await sleep(pollMs);
      const v = await this.eval(expression);
      if (v) return v;
      if (Date.now() - lastClick > 5000) {
        const rect = await this.eval("(()=>{ const f=[...document.querySelectorAll('iframe')].find(f=>/challenges\\.cloudflare\\.com/.test(f.src||'')); if(!f) return ''; const r=f.getBoundingClientRect(); if(r.width < 60 || r.height < 20) return ''; return JSON.stringify({x: r.x + Math.min(30, r.width / 2), y: r.y + r.height / 2}); })()");
        if (rect) {
          try { const p = JSON.parse(rect); await this.click(p.x, p.y); } catch {}
          lastClick = Date.now();
        }
      }
    }
    return "";
  }

  async cookies() {
    try {
      const r = await this.raw("Storage.getCookies");
      return r?.cookies || [];
    } catch {
      return [];
    }
  }

  async userAgent() {
    return (await this.eval("navigator.userAgent")) || "";
  }

  // Close ad popups / extra tabs our dedicated profile may have spawned.
  async closeExtraTargets() {
    try {
      const tl = await this.raw("Target.getTargets");
      for (const ti of (tl && tl.targetInfos) || []) {
        if (ti.type === "page" && ti.targetId !== this.targetId) {
          await this.raw("Target.closeTarget", { targetId: ti.targetId }).catch(() => {});
        }
      }
    } catch {}
  }

  // Serialise browser work: one page, one job at a time.
  run(fn) {
    const next = this.queue.then(fn, fn);
    this.queue = next.catch(() => {});
    return next;
  }

  async kill() {
    try { if (this.ws) this.ws.close(); } catch {}
    try { if (this.child) this.child.kill(); } catch {}
    this.ws = null; this.child = null; this.sessionId = null; this.targetId = null;
  }
}
