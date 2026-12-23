// The link resolver: pspkg wraps every download in three gates.
//
//   1. /psx/download-<slug>-<id>.html   Cloudflare Turnstile → reveals per-edition
//                                       download links (download.php?...&link_id=N)
//   2. /psx/download.php?...            POST dl_action=resolve → a link-vault URL
//   3. link-vault.org/c/<slug>#<Host>   its own Turnstile → POST /api/container/<slug>/links
//                                       → the mirror list (datanodes / filekeeper /
//                                       vikingfile / akirabox / gofile / buzzheavier)
//
// All three are driven by one hidden browser (the same one that got through
// Cloudflare for the crawler is not reused here — navigation would kill the
// crawl tab's fetch context, so the resolver owns its own Browser instance).

import { Browser } from "./browser.mjs";
import { BASE, looksChallenged } from "./pspkg.mjs";
import { sleep, decodeEntities } from "./util.mjs";
import { hostOf, hostLabel } from "./hosts.mjs";

// pspkg download-page button label -> kept host id. Only AkiraBox, DataNodes
// and Vikingfile are kept; 1fichier (OneFile), Mocha, FileK and the rest are removed.
export function classifyButton(label) {
  const t = String(label || "").trim().toLowerCase();
  if (t === "viki") return { site: "vikingfile", keep: true };
  if (t === "akira" || t === "akr") return { site: "akirabox", keep: true };
  if (t === "data") return { site: "datanodes", keep: true };
  if (t === "multihost") return { site: "multihost", keep: true };
  if (t === "download" || !t) return { site: "unknown", keep: true };
  return { site: "", keep: false };
}

// NB: the links live inside a collapsed <details>, where innerText is "" — use
// textContent (and strip the icon/whitespace ourselves).
const REVEAL_JS = `JSON.stringify([...document.querySelectorAll('article.dpx-edition')].map(a => {
  const clean = (s) => String(s || '').replace(/\\s+/g, ' ').trim();
  const label = clean(a.querySelector('.dpx-edition-title')?.textContent);
  const meta = {};
  for (const r of a.querySelectorAll('.dpx-meta-row')) {
    const lab = r.querySelector('.dpx-label');
    const key = lab ? lab.textContent.replace(/:$/, '').trim().toLowerCase() : (r.classList.contains('dpx-meta-note') ? 'note' : 'thanks');
    let val = '';
    if (r.classList.contains('dpx-meta-note')) val = r.querySelector('.dpx-note')?.textContent || r.textContent || '';
    else if (r.classList.contains('dpx-meta-password')) val = r.querySelector('.dpx-password')?.textContent || '';
    else if (r.classList.contains('dpx-meta-size')) val = r.querySelector('strong')?.textContent || '';
    else if (r.querySelector('.dpx-val')) val = r.querySelector('.dpx-val').textContent;
    else {
      val = clean(r.textContent);
      if (lab) { const i = val.indexOf(':'); if (i >= 0) val = val.slice(i + 1).trim(); }
    }
    meta[key] = String(val || '').trim();
  }
  const groups = [...a.querySelectorAll('.dpx-group')].map(g => ({
    group: clean(g.querySelector('.dpx-group-label')?.textContent),
    links: [...g.querySelectorAll('a.dpx-dl-btn')].map(l => ({ host: clean(l.textContent), href: l.href })),
  }));
  return { label, meta, groups };
}))`;

export function parseSizeBytes(text) {
  const m = String(text || "").match(/([0-9]+(?:[.,][0-9]+)?)\s*(TB|GB|MB|KB)/i);
  if (!m) return 0;
  const n = Number(m[1].replace(",", "."));
  const unit = m[2].toUpperCase();
  const mul = { KB: 1024, MB: 1024 ** 2, GB: 1024 ** 3, TB: 1024 ** 4 }[unit] || 1;
  return Math.round(n * mul);
}

export class Resolver {
  constructor(opts = {}) {
    this.browser = opts.browser || new Browser({ port: opts.port || 9361, profileDir: opts.profileDir });
  }

  async close() {
    await this.browser.kill();
  }

  // 1. Open the download page, wait for Turnstile to replace the gates, read
  //    the editions: labels + revealed meta (region, password, size, note) +
  //    the download.php links grouped by kind (Game / DLCs ...).
  async reveal(downloadPageUrl, timeoutMs = 70000) {
    return this.browser.run(() => this._reveal(downloadPageUrl, timeoutMs));
  }

  async _reveal(url, timeoutMs) {
    const b = this.browser;
    await b.ensure();
    const overallDeadline = Date.now() + timeoutMs;
    let ok = false;
    for (let attempt = 0; attempt < 3 && !ok && Date.now() < overallDeadline; attempt += 1) {
      if (attempt > 0) await sleep(1200);
      await b.navigate(url);
      const deadline = Math.min(overallDeadline, Date.now() + Math.max(20000, Math.floor(timeoutMs / 2)));
      let lastClick = Date.now();
      while (Date.now() < deadline) {
        await sleep(900);
        const st = await b.eval("JSON.stringify({g:document.querySelectorAll('.dpx-gate').length, l:document.querySelectorAll('a.dpx-dl-btn').length, m:(document.getElementById('dpTurnstileTopMsg')||{}).textContent||''})");
        if (!st) continue;
        let s; try { s = JSON.parse(st); } catch { continue; }
        if (s.l > 0) { ok = true; break; }
        if (/too many attempts|verification failed|session expired/i.test(s.m || "")) break;
        // Interactive Turnstile: click its checkbox when an iframe is showing.
        if (Date.now() - lastClick > 6000) {
          const rect = await b.eval("(()=>{ const f=[...document.querySelectorAll('iframe')].find(f=>/challenges\\.cloudflare\\.com/.test(f.src||'')); if(!f) return ''; const r=f.getBoundingClientRect(); if(r.width < 60 || r.height < 20) return ''; return JSON.stringify({x: r.x + Math.min(30, r.width / 2), y: r.y + r.height / 2}); })()");
          if (rect) { try { const p = JSON.parse(rect); await b.click(p.x, p.y); } catch {} lastClick = Date.now(); }
        }
      }
    }
    if (!ok) throw new Error("pspkg download page: Turnstile did not clear (or the page has no editions)");
    const raw = await b.eval(REVEAL_JS);
    let editions = [];
    try { editions = JSON.parse(raw || "[]"); } catch {}
    const news = await b.eval("(document.querySelector('.dpx-news-text')?.innerText || '').trim()");
    const out = editions.map((e) => {
      const label = decodeEntities(e.label || "");
      const tid = (label.match(/\b(PPSA\d{5}|CUSA\d{5})(?!\d)/i) || [])[1] || "";
      const meta = e.meta || {};
      const links = [];
      for (const g of e.groups || []) for (const l of g.links || []) {
        let u; try { u = new URL(l.href, url); } catch { continue; }
        const cls = classifyButton(l.host);
        links.push({
          host: l.host,
          site: cls.site,
          siteName: hostLabel(cls.site) || (cls.site === "multihost" ? "MultiHost" : ""),
          keep: cls.keep,
          group: g.group || "",
          href: u.href,
          linkId: Number(u.searchParams.get("link_id") || 0) || undefined,
          editionId: Number(u.searchParams.get("edition_id") || 0) || undefined,
        });
      }
      const first = links[0] || {};
      const sizeText = (meta.size || "").replace(/\s+/g, " ");
      return {
        editionId: first.editionId || 0,
        label,
        titleId: tid.toUpperCase(),
        format: (label.match(/\b(FPKG|PKG|EXFAT|FFPFSC)\b/i) || [])[1]?.toUpperCase() || (/dump/i.test(label) ? "DUMP" : ""),
        version: (label.match(/\(v([0-9][0-9A-Za-z._-]*)\)/i) || label.match(/\bv([0-9][0-9A-Za-z._-]*)/i) || [])[1] || "",
        region: meta.region || "",
        password: meta.password || "",
        sizeText,
        sizeBytes: parseSizeBytes(sizeText),
        note: meta.note || "",
        thanks: meta.thanks || "",
        voice: meta.voice || "",
        lang: meta.lang || "",
        links,
      };
    });
    return { url, editions: out, news: news || "", resolvedAt: new Date().toISOString() };
  }

  // 2+3. Take one revealed link (download.php?game_id=..&edition_id=..&link_id=..)
  //      through the resolve POST to the link-vault page, pass its Turnstile,
  //      and return the mirror list.
  async resolveMirrors(downloadPhpUrl, timeoutMs = 90000) {
    return this.browser.run(() => this._resolveMirrors(downloadPhpUrl, timeoutMs));
  }

  async _resolveMirrors(dlUrl, timeoutMs) {
    const b = this.browser;
    await b.ensure();
    // wait for the download.php page (Continue / Download button); a stale
    // Cloudflare clearance can put a challenge in front of it — reload + click.
    let ready = false;
    for (let attempt = 0; attempt < 3 && !ready; attempt += 1) {
      await b.navigate(dlUrl);
      ready = await b.waitTurnstile(
        "(document.readyState === 'complete' && !!document.getElementById('btnDownload') && !!document.getElementById('btnContinue'))",
        30000, 800,
      );
    }
    if (!ready) throw new Error("download.php page did not load");
    // The page's own flow is what the server accepts: Continue → countdown →
    // Download (its click runs POST dl_action=resolve and navigates to the
    // link-vault URL). A hand-rolled fetch of the same POST gets pspkg's 403.
    await b.eval("(()=>{ const c=document.getElementById('btnContinue'); if(c) c.click(); return 1; })()");
    const visible = await b.waitFor(
      "(()=>{ const d=document.getElementById('btnDownload'); if(!d) return false; const s=getComputedStyle(d); return s.display !== 'none' && !d.disabled; })()",
      20000, 600,
    );
    if (!visible) throw new Error("download.php: the Download button never appeared");
    await b.eval("(()=>{ const d=document.getElementById('btnDownload'); if(d) d.click(); return 1; })()");
    // It navigates to link-vault.org (or, if the token went stale, back to the
    // download page — then location stays on pspkg.com).
    const moved = await b.waitFor("location.hostname !== 'pspkg.com' && location.href", 45000, 700);
    if (!moved) throw new Error("download.php: resolve did not lead to the link-vault page");
    const hop = moved;
    let hopHost = "";
    try { hopHost = new URL(hop).hostname.toLowerCase(); } catch {}
    if (/1fichier\.|mocha\.|filekeeper\.|gofile\.|buzzheavier\.|ffdl\.cybar|fuckingfast\.|yandex\.|mediafire\.|mega\.nz|datavaults\./.test(hopHost)) {
      throw new Error(`${hopHost} is removed — only AkiraBox, DataNodes and Vikingfile are kept`);
    }
    if (/filecrypt\.(cc|to|co)$/.test(hopHost)) {
      // Some PS4 links resolve to a Filecrypt container (a captcha-protected
      // mirror list) instead of link-vault.org.
      const fc = await this._filecryptMirrors(hop, timeoutMs);
      return { downloadPhpUrl: dlUrl, vaultUrl: hop, vaultHost: hopHost, groups: fc.groups, mirrors: fc.mirrors, resolvedAt: fc.resolvedAt };
    }
    const directHost = hostOf(hop);
    if (directHost) {
      // PS4 links often resolve straight to a kept file-host page (no link-vault).
      const link = { name: "", url: hop, displayUrl: hopHost, hostId: "", rawHostname: hopHost, size: "", status: "" };
      const groups = [{ host: hostLabel(directHost), links: [link] }];
      return { downloadPhpUrl: dlUrl, vaultUrl: hop, vaultHost: hopHost, groups, mirrors: [{ host: hostLabel(directHost), ...link }], resolvedAt: new Date().toISOString() };
    }
    const vault = await this._vaultMirrors(null, timeoutMs);
    return { downloadPhpUrl: dlUrl, vaultUrl: hop, vaultHost: vault.vaultHost, groups: vault.groups, mirrors: vault.mirrors, resolvedAt: vault.resolvedAt };
  }

  // Filecrypt container: the page locks its mirror table behind a Cutcaptcha
  // "I am human" proof-of-work widget. The widget only starts its workers on a
  // trusted pointer click in an on-screen window, so the hidden browser window
  // is moved on-screen for the click and put back off-screen afterwards.
  async _filecryptMirrors(url, timeoutMs) {
    const b = this.browser;
    await b.waitFor("document.readyState === 'complete' && document.body && document.body.innerText.length > 50", 30000, 600);
    const dismissAd = `(()=>{function find(root){ for(const e of root.querySelectorAll('*')){ if(e.shadowRoot){ const x=find(e.shadowRoot); if(x) return x; } if(/^(Later|Close|Skip)$/i.test((e.textContent||'').trim()) && e.children.length===0) return e; } return null;} for(let k=0;k<3;k++){ const el=find(document); if(!el) break; (el.closest('button,a')||el).click(); } return 1;})()`;
    // the Filecrypt page loads its Cutcaptcha widget + a Duckier ad overlay
    // asynchronously; the ad swallows clicks until dismissed, so wait a bit and
    // dismiss it in a few rounds before touching the widget.
    for (let round = 0; round < 5; round += 1) {
      await sleep(1500);
      await b.eval(dismissAd);
      const ready = await b.eval("!!document.querySelector('.cutcaptcha') || !!document.querySelector('table tbody tr')");
      if (ready && round >= 2) break;
    }
    await sleep(500);
    const locked = await b.eval("/Security Check|Έλεγχος ασφαλείας/i.test(document.body.innerText)");
    if (locked) {
      let winId = 0;
      try { const w = await b.send("Browser.getWindowForTarget", { targetId: b.targetId }); winId = w.windowId; } catch {}
      if (winId) { try { await b.send("Browser.setWindowBounds", { windowId: winId, bounds: { left: 40, top: 40, width: 1200, height: 800 } }); } catch {} }
      try { await b.raw("Target.activateTarget", { targetId: b.targetId }); } catch {}
      try { await b.send("Page.bringToFront"); } catch {}
      await b.send("DOM.enable").catch(() => {});
      await sleep(600);
      const unlockedJs = "!/Security Check|Έλεγχος ασφαλείας/i.test(document.body.innerText)";
      await b.eval(dismissAd);
      await sleep(500);
      try {
        const doc = await b.send("DOM.getDocument", { depth: -1, pierce: true });
        let boxId = 0;
        (function walk(n) {
          if (!n) return;
          if (n.nodeType === 1 && n.shadowRoots) for (const s of n.shadowRoots) walk(s);
          if (n.nodeType === 1 && n.attributes) {
            const m = {};
            for (let i = 0; i < n.attributes.length; i += 2) m[n.attributes[i]] = n.attributes[i + 1];
            if (m.role === "checkbox" && /cc__box/.test(m.class || "")) boxId = n.nodeId;
          }
          if (n.children) for (const c of n.children) walk(c);
        })(doc.root);
        if (boxId) {
          const bm = await b.send("DOM.getBoxModel", { nodeId: boxId });
          const q = bm.model.border;
          const x = q[0] + 22, y = (q[1] + q[5]) / 2;
          await b.send("Input.dispatchMouseEvent", { type: "mouseMoved", x, y });
          await sleep(150);
          await b.send("Input.dispatchMouseEvent", { type: "mousePressed", x, y, button: "left", buttons: 1, clickCount: 1 });
          await sleep(70);
          await b.send("Input.dispatchMouseEvent", { type: "mouseReleased", x, y, button: "left", buttons: 0, clickCount: 1 });
        }
      } catch {}
      await sleep(3000);
      await b.waitFor(unlockedJs, Math.min(35000, Math.max(15000, timeoutMs)), 1000);
      await sleep(1500);
      if (winId) { try { await b.send("Browser.setWindowBounds", { windowId: winId, bounds: { left: -32000, top: -32000 } }); } catch {} }
    }
    await sleep(600);
    const stillLocked = await b.eval("/Security Check|Έλεγχος ασφαλείας/i.test(document.body.innerText)");
    if (stillLocked) throw new Error("Filecrypt locked the container behind a captcha puzzle that needs a manual solve (open the link in a browser)");
    const raw = await b.eval(`JSON.stringify([...document.querySelectorAll('table tbody tr')].map(tr => {
      const tds = tr.querySelectorAll('td');
      const a = tr.querySelector('a.button.download, a[href*="/Link/"]');
      const ext = tr.querySelector('a.external_link');
      return {
        filename: (tds[1] && (tds[1].getAttribute('title') || tds[1].textContent || '')).toString().trim(),
        host: ext ? ext.textContent.trim() : '',
        size: (tds[2] ? tds[2].textContent : '').toString().trim(),
        url: a ? new URL(a.getAttribute('href'), location.href).href : '',
      };
    }).filter(r => r.url))`);
    let rows = [];
    try { rows = JSON.parse(raw || "[]"); } catch {}
    if (!rows.length) throw new Error("Filecrypt container did not unlock (the captcha was not solved)");
    // keep only rows whose destination is one of the three kept hosts
    rows = rows.filter((r) => hostOf(r.url) || /akirabox|datanodes|vikingfile/i.test(r.host || ""));
    if (!rows.length) throw new Error("this container only lists removed hosts (1fichier etc.) - only AkiraBox, DataNodes and Vikingfile are kept");
    const links = rows.map((r) => ({
      name: r.filename,
      url: r.url,
      displayUrl: r.host,
      hostId: "",
      rawHostname: r.host,
      size: r.size,
      status: "online",
    }));
    const groups = [{ host: hostLabel(hostOf(links[0].url)) || "kept", links }];
    const flat = links.map((l) => ({ host: groups[0].host, ...l }));
    return { groups, mirrors: flat, resolvedAt: new Date().toISOString() };
  }

  // vaultUrl: navigate there first; pass null when the browser is already on it.
  async _vaultMirrors(vaultUrl, timeoutMs) {
    const b = this.browser;
    if (vaultUrl) await b.navigate(vaultUrl);
    // Cloudflare "checking your browser" on link-vault.org first, then a vaultN.* page.
    const onVault = await b.waitTurnstile(
      "(location.hostname.indexOf('vault') === 0 && !!document.querySelector('script[src*=\"/_next/static/chunks/\"]'))",
      60000, 800,
    );
    if (!onVault) {
      const title = await b.eval("document.title");
      throw new Error(`link-vault did not load (title: ${String(title).slice(0, 60)})`);
    }
    await sleep(1200);
    const html = (await b.eval("document.documentElement.innerHTML")) || "";
    const pick = (re) => { const m = html.match(re); return m ? m[1] : ""; };
    let sk = pick(/turnstileSiteKey\\*":\\*"([^"\\]+)/);
    let at = pick(/accessToken\\*":\\*"([^"\\]+)/);
    const slug = (await b.eval("location.pathname.split('/').filter(Boolean).pop()")) || "";
    if (!sk || !at) throw new Error("link-vault: could not read the turnstile key / access token");
    // Turnstile's api.js is sometimes never executed by the page's own React;
    // render the widget ourselves in that case (or always — it's idempotent enough).
    const have = await b.eval("typeof window.turnstile");
    if (have !== "object") {
      await b.eval(`new Promise(res=>{ const s=document.createElement('script'); s.src='https://challenges.cloudflare.com/turnstile/v0/api.js?render=explicit'; s.onload=()=>res(1); s.onerror=()=>res(0); document.head.appendChild(s); setTimeout(()=>res(0), 9000); })`);
    }
    await b.eval(
      `(()=>{ window.__psTok=''; let d=document.getElementById('__psTs'); if(!d){ d=document.createElement('div'); d.id='__psTs'; d.style.cssText='position:fixed;left:8px;top:8px;z-index:2147483647;background:#111;'; document.body.appendChild(d); } try{ window.turnstile.render('#__psTs', { sitekey: ${JSON.stringify(sk)}, theme: 'dark', callback: (t)=>{ window.__psTok = t; } }); }catch(e){ window.__psErr = String(e); } return 1; })()`,
    );
    const tok = await b.waitFor("window.__psTok || ''", timeoutMs, 800);
    if (!tok) throw new Error("link-vault: Turnstile gave no token");
    const resRaw = await b.eval(
      `(async()=>{ try { const r=await fetch('/api/container/' + ${JSON.stringify(slug)} + '/links', { method:'POST', headers:{'Content-Type':'application/json'}, body: JSON.stringify({ token: ${JSON.stringify(tok)}, access: ${JSON.stringify(at)} }) }); const t=await r.text(); return JSON.stringify({s:r.status,t}); } catch(e){ return JSON.stringify({s:0,t:String(e&&e.message||e)}); } })()`,
    );
    let j; try { j = JSON.parse(resRaw || "{}"); } catch { throw new Error("link-vault: bad API answer"); }
    if (j.s !== 200) throw new Error(`link-vault API HTTP ${j.s}: ${String(j.t || "").slice(0, 120)}`);
    let body; try { body = JSON.parse(j.t); } catch { throw new Error("link-vault: API answer is not JSON"); }
    const rawGroups = (body.groups || []).map((g) => ({
      host: g.host || "",
      links: (g.links || []).map((l) => ({
        name: l.name || "",
        url: l.url || "",
        displayUrl: l.displayUrl || "",
        hostId: l.hostId || "",
        rawHostname: l.rawHostname || "",
        size: (l.metadata && l.metadata.size) || "",
        status: (l.metadata && l.metadata.statusText) || "",
      })),
    }));
    // only the three kept hosts survive; 1Fichier / FileKeeper / Gofile / etc. are dropped
    const groups = [];
    for (const g of rawGroups) {
      const links = g.links.filter((l) => !!hostOf(l.url));
      if (!links.length) continue;
      groups.push({ host: hostLabel(hostOf(links[0].url)) || g.host, links });
    }
    const flat = [];
    for (const g of groups) for (const l of g.links) flat.push({ host: g.host, ...l });
    if (!groups.length) throw new Error("this mirror list has no AkiraBox / DataNodes / Vikingfile host (removed hosts only)");
    return { hostPage: vaultUrl, vaultHost: await b.eval("location.hostname"), groups, mirrors: flat, resolvedAt: new Date().toISOString() };
  }
}
