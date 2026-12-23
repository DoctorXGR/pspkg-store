// File hosts behind the link-vault mirrors. Mirrors come out as host pages
// (filekeeper.net/..., vikingfile.com/f/..., datanodes.to/...); a store needs a
// direct URL to hand to the installer.
//
//   filekeeper  — server-side (countdown page → op=download2 → signed edge URL)
//   vikingfile  — browser (Turnstile); #download-link → /d/… → S3 presigned
//   datanodes   — browser (Turnstile + free-click flow)
//   akirabox    — browser; the page's own API call renders a download link
//                 (a[href*="akirabox.com/download/"]) once Turnstile passes
//   gofile      — API: POST /accounts → GET /contents/<code> (X-Website-Token)
//                 → each file's direct `link` (browser fallback captures it)
//   buzzheavier — browser; page has hx-get="/<id>/download?t=…" which answers
//                 204 + HX-Redirect: the signed CDN URL

import { sleep } from "./util.mjs";

export function hostOf(url) {
  const h = String(url || "").toLowerCase();
  if (/datanodes\.to/.test(h)) return "datanodes";
  if (/filekeeper\.net/.test(h)) return "filekeeper";
  if (/vikingfile\.(com|online)|vik1ngf1le\.online/.test(h)) return "vikingfile";
  if (/akirabox\.(com|to)/.test(h)) return "akirabox";
  if (/gofile\.io/.test(h)) return "gofile";
  if (/buzzheavier\.com|ffdl\.cybar\.to/.test(h)) return "buzzheavier";
  if (/fetchio\.cc|\/f\/[A-Za-z0-9_-]{20,}/.test(h)) return "direct";
  return "";
}

export function hostLabel(name) {
  return ({ datanodes: "DataNodes", filekeeper: "FileKeeper", vikingfile: "Vikingfile", akirabox: "Akirabox", gofile: "Gofile", buzzheavier: "Buzzheavier", direct: "direct" }[name] || name || "host");
}

// A URL that ends in a file name (usable as-is by a download client).
export function looksDirect(url) {
  return /\.(pkg|7z|rar|zip|part\d+)(\?|$|#)/i.test(String(url || ""));
}

const UA = "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/131.0.0.0 Safari/537.36";

// ---------------------------------------------------------------------------
// FileKeeper — share link → 302 /download (+ file_code cookie) → countdown
// page → wait → GET/POST op=download2&down_direct=1 → 302 signed edge URL.

export async function resolveFileKeeper(shareUrl, { timeoutMs = 60000 } = {}) {
  let cookie = "";
  let cur = shareUrl;
  let page = "";
  let ok = false;
  for (let attempt = 0; attempt < 2 && !ok; attempt += 1) {
    cur = shareUrl;
    cookie = "";
    for (let hop = 0; hop < 6; hop += 1) {
      const r = await fetch(cur, { headers: { "User-Agent": UA, Accept: "text/html,application/xhtml+xml", Referer: "https://pspkg.com/", ...(cookie ? { Cookie: cookie } : {}) }, redirect: "manual", signal: AbortSignal.timeout(25000) });
      const sc = typeof r.headers.getSetCookie === "function" ? r.headers.getSetCookie() : [];
      for (const c of sc) {
        const kv = String(c).split(";")[0];
        if (/^(file_code|session|cf_clearance|__cf_bm)=/i.test(kv)) cookie = cookie ? `${cookie}; ${kv}` : kv;
      }
      const loc = r.headers.get("location");
      if ([301, 302, 303, 307, 308].includes(r.status) && loc) { cur = new URL(loc, cur).toString(); continue; }
      page = await r.text().catch(() => "");
      break;
    }
    if (page.includes("download-countdown")) { ok = true; break; }
    if (attempt === 0) await sleep(1200);
  }
  if (!ok) return { error: "filekeeper: countdown page not served" };
  const tag = (page.match(/<[^>]*id=["']download-countdown["'][^>]*>/i) || [])[0];
  if (!tag) return { error: "filekeeper: page has no countdown tag" };
  const attr = (n) => { const m = tag.match(new RegExp(`\\b${n}\\s*=\\s*["']([^"']*)["']`, "i")); return m ? m[1] : ""; };
  if (/^true$/i.test(attr("has-captcha"))) return { error: "filekeeper: link wants a captcha" };
  const code = attr("code");
  if (!code) return { error: "filekeeper: no file code" };
  let waitS = parseInt(attr("countdown") || "5", 10);
  if (!Number.isFinite(waitS) || waitS < 0) waitS = 0;
  if (waitS > 30) waitS = 30;
  if (waitS) await sleep(waitS * 1000 + 400);
  const form = new URLSearchParams({ op: "download2", id: code, rand: attr("rand"), referer: attr("referer") || shareUrl, method_free: attr("method") || "Free download", down_direct: "1" }).toString();
  const effective = cur || "https://filekeeper.net/download";
  for (let mode = 0; mode < 2; mode += 1) {
    const u = mode === 0 ? `${effective}${effective.includes("?") ? "&" : "?"}${form}` : effective;
    const headers = { "User-Agent": UA, Accept: "text/html,application/xhtml+xml", Referer: effective, Origin: "https://filekeeper.net", ...(cookie ? { Cookie: cookie } : {}) };
    const init = mode === 0 ? { headers, redirect: "manual" } : { method: "POST", headers: { ...headers, "Content-Type": "application/x-www-form-urlencoded" }, body: form, redirect: "manual" };
    const rr = await fetch(u, { ...init, signal: AbortSignal.timeout(30000) });
    const l = rr.headers.get("location");
    if ([301, 302, 303, 307, 308].includes(rr.status) && l) return { url: new URL(l, u).toString(), how: "filekeeper" };
    if (rr.status === 200) {
      const text = await rr.text().catch(() => "");
      const m = text.match(/https?:\/\/[^"'\s<>]+\.(?:rar|zip|7z|pkg|part\d+)[^"'\s<>]*/i);
      if (m) return { url: m[0], how: "filekeeper" };
    }
  }
  return { error: "filekeeper refused the download" };
}

// ---------------------------------------------------------------------------
// Browser-resolved hosts. `browser` is a lib/browser.mjs Browser.

// Vikingfile (now vik1ngf1le.online): the page sets #download-link.href once
// its Turnstile passes. That URL is /d/<hash>/<name> which 302s to a presigned
// S3 URL; GET/Range works, HEAD gets 403 (so the console's own installer HEAD
// fails — the PS5Upload engine's proxy_link is the way in).
export async function resolveVikingfile(browser, pageUrl, timeoutMs = 90000) {
  await browser.ensure();
  const deadline = Date.now() + timeoutMs;
  let attempts = 0;
  // The "Generating download link" Turnstile is flaky on fresh profiles — a
  // reload usually shakes it loose, so try a few short rounds.
  while (Date.now() < deadline && attempts < 4) {
    attempts += 1;
    await browser.navigate(pageUrl);
    const href = await browser.waitTurnstile("(document.getElementById('download-link') || {}).href || ''", Math.min(25000, Math.max(5000, deadline - Date.now())), 700);
    if (href && /^https?:\/\//.test(href)) return { url: href, how: "vikingfile", attempts };
    await sleep(700);
  }
  return { error: "vikingfile: download link did not appear" };
}

// Datanodes: step-1 Continue form → Turnstile token → Free-download click →
// POST /download (X-Dn-Dl) answers {url: "<signed>"}. Hook fetch before the
// page loads to catch the JSON answer (ported from switch-store's resolver).
const DN_HOOK =
  "(function(){try{var of=window.fetch;if(!of||of.__dnHooked)return;var wf=function(input,init){return of.apply(this,arguments).then(function(resp){try{var h=init&&init.headers;var flag=h&&(h['X-Dn-Dl']||h['x-dn-dl']||(typeof h.get==='function'&&(h.get('X-Dn-Dl')||h.get('x-dn-dl'))));if(flag){resp.clone().text().then(function(t){window.__dnLast=t;}).catch(function(){});}}catch(e){}return resp;});};wf.__dnHooked=true;window.fetch=wf;}catch(e){}})();";

export async function resolveDatanodes(browser, shareUrl, { timeoutMs = 120000 } = {}) {
  await browser.ensure();
  await browser.send("Page.addScriptToEvaluateOnNewDocument", { source: DN_HOOK }).catch(() => {});
  const deadline = Date.now() + timeoutMs;
  let formReady = false;
  for (let round = 0; round < 3 && !formReady && Date.now() < deadline; round += 1) {
    await browser.navigate(shareUrl);
    const until = Math.min(deadline, Date.now() + 25000);
    while (Date.now() < until) {
      await sleep(500);
      if (await browser.eval("!!document.getElementById('downloadForm')")) { formReady = true; break; }
      if (await browser.eval("/step\\s*2\\s*of\\s*2/i.test(document.body ? document.body.innerText : '')")) { formReady = true; break; }
    }
  }
  if (!formReady) return { error: "datanodes: page did not show the download form" };
  await browser.eval(`(()=>{ const f=document.getElementById('downloadForm'); const w=document.getElementById('downloadReveal'); if(w){w.style.maxHeight='none';w.style.opacity='1';w.style.pointerEvents='auto';} const b=document.getElementById('method_free'); if(b) b.disabled=false; if(f){ if(!f.querySelector('input[type=hidden][name=method_free]')){const i=document.createElement('input');i.type='hidden';i.name='method_free';i.value='Free Download >>';f.appendChild(i);} try { f.submit(); } catch(e) {} } return 1; })()`);
  let jsonUrl = null;
  let clicked = false;
  let lastProblem = "";
  let lastClick = 0;
  while (Date.now() < deadline && !jsonUrl) {
    await sleep(500);
    const st = await browser.eval(`(()=>{const t=document.querySelector('[name="cf-turnstile-response"]'); const b=document.querySelector('[data-dl-free]'); return JSON.stringify({tok:t?t.value.length:0, btn:!!b, txt:(document.body.innerText||'').slice(0,200)});})()`);
    const last = await browser.eval("window.__dnLast || ''");
    if (typeof last === "string" && last.trim().startsWith("{")) {
      try {
        const p = JSON.parse(last);
        if (p && p.reload) lastProblem = "reload";
        else if (p && p.error) lastProblem = String(p.error);
        else if (p && p.url) { try { jsonUrl = decodeURIComponent(p.url); } catch { jsonUrl = p.url; } }
      } catch {}
    }
    if (jsonUrl) break;
    if (!st) continue;
    let s; try { s = JSON.parse(st); } catch { continue; }
    if (s.tok > 100 && (!clicked || Date.now() - lastClick > 3000)) {
      clicked = true; lastClick = Date.now();
      await browser.eval("(()=>{const b=document.querySelector('[data-dl-free]'); if(b){ b.click(); return true; } return false;})()");
    } else if (!clicked && /stuck|troubleshoot|failed/i.test(s.txt || "")) {
      await browser.navigate(shareUrl);
      await sleep(3000);
    }
  }
  if (!jsonUrl) return { error: "datanodes: timed out" + (lastProblem ? ` (${lastProblem})` : "") };
  if (!/^https?:\/\//.test(jsonUrl)) return { error: "datanodes: resolved URL is not http(s)" };
  return { url: jsonUrl, how: "datanodes" };
}

// ---------------------------------------------------------------------------
// Akirabox: akirabox.to/<id>/file (or /folder). After its Turnstile passes the
// page POSTs /api/files/<id>/download itself and fills the Download button
// with https://akirabox.com/download/<token>/<name>.7z. Just wait for it.

export async function resolveAkirabox(browser, pageUrl, { timeoutMs = 90000 } = {}) {
  await browser.ensure();
  const deadline = Date.now() + timeoutMs;
  let attempts = 0;
  while (Date.now() < deadline && attempts < 4) {
    attempts += 1;
    await browser.navigate(pageUrl);
    const href = await browser.waitTurnstile(
      "(() => { const a = document.querySelector('a[href*=\"akirabox.com/download/\"], a[href*=\"akirabox.to/download/\"]'); return a ? a.href : ''; })()",
      Math.min(28000, Math.max(6000, deadline - Date.now())), 800);
    if (href && /^https?:\/\//.test(href)) return { url: href, how: "akirabox", attempts };
    await sleep(800);
  }
  return { error: "akirabox: the download link did not appear" };
}

// ---------------------------------------------------------------------------
// Buzzheavier: the page carries hx-get="/<id>/download?t=…" on its Download
// button. That request (with HX-Request: true) answers 204 + HX-Redirect.

export async function resolveBuzzheavier(browser, pageUrl, { timeoutMs = 90000 } = {}) {
  await browser.ensure();
  const deadline = Date.now() + timeoutMs;
  let attempts = 0;
  while (Date.now() < deadline && attempts < 4) {
    attempts += 1;
    await browser.navigate(pageUrl);
    const ready = await browser.waitTurnstile(
      "!!document.querySelector('[hx-get*=\"/download\"]') || !!document.querySelector('.download-btn')", 28000, 700);
    if (!ready) { await sleep(800); continue; }
    const raw = await browser.eval(
      `(async () => { try { const a = document.querySelector('[hx-get*="/download"]'); if (!a) return JSON.stringify({e:'no-button'}); const u = a.getAttribute('hx-get'); const r = await fetch(u, { headers: { 'HX-Request': 'true' } }); return JSON.stringify({ s: r.status, loc: r.headers.get('hx-redirect') || r.headers.get('HX-Redirect') || r.headers.get('location') || '' }); } catch (e) { return JSON.stringify({e:String(e && e.message || e)}); } })()`);
    let j; try { j = JSON.parse(raw || "{}"); } catch { j = {}; }
    if (j.loc && /^https?:\/\//.test(j.loc)) return { url: j.loc, how: "buzzheavier", attempts };
    await sleep(800);
  }
  return { error: "buzzheavier: no download location (the page challenge may still be pending)" };
}

// ---------------------------------------------------------------------------
// Gofile: gofile.io/d/<code> is a folder. The site's web client creates a
// guest account and GETs api.gofile.io/contents/<code> with X-Website-Token +
// Authorization; each child carries its direct `link`.

const GOFILE_WEB_TOKEN = "8ae53bfd1b4c4812d7448a658027828cbde74bce298288504b26b06d262582e7";

export async function resolveGofile(browser, pageUrl, { timeoutMs = 45000 } = {}) {
  const m = /gofile\.io\/d\/([A-Za-z0-9_-]+)/.exec(String(pageUrl || ""));
  const code = m ? m[1] : "";
  if (!code) return { error: "gofile: no folder code in the link" };
  const headers = { "X-Website-Token": GOFILE_WEB_TOKEN, "X-BL": "en-US", Origin: "https://gofile.io", Referer: "https://gofile.io/" };
  // 1) the API directly (a fresh guest account)
  try {
    const a = await fetch("https://api.gofile.io/accounts", { method: "POST", headers: { ...headers, "User-Agent": UA }, signal: AbortSignal.timeout(15000) });
    const aj = await a.json().catch(() => ({}));
    const tok = aj && aj.data && aj.data.token;
    if (tok) {
      const r = await fetch(`https://api.gofile.io/contents/${code}?page=1&pageSize=100&sortField=name&sortDirection=1`, {
        headers: { ...headers, Authorization: `Bearer ${tok}`, Cookie: `accountToken=${tok}`, "User-Agent": UA },
        signal: AbortSignal.timeout(20000),
      });
      const j = await r.json().catch(() => ({}));
      const children = j && j.data && j.data.children ? Object.values(j.data.children) : [];
      const file = children.find((c) => c && c.type === "file" && c.link);
      if (file && file.link) return { url: file.link, how: "gofile" };
    }
  } catch {}
  // 2) the browser page (it creates its own account and fetches the same JSON)
  if (!browser) return { error: "gofile: API refused and no browser resolver" };
  await browser.ensure();
  const deadline = Date.now() + timeoutMs;
  let attempts = 0;
  let raw = "";
  while (Date.now() < deadline && attempts < 3) {
    attempts += 1;
    raw = await browser.run(async () => {
      await browser.send("Page.addScriptToEvaluateOnNewDocument", {
        source: `(function(){try{var of=window.fetch;if(of&&!of.__gfH){var w=function(){return of.apply(this,arguments).then(function(r){try{var ct=r.headers.get('content-type')||'';if(/json/.test(ct))r.clone().text().then(function(t){if(t.indexOf('gofile.io/download')>=0)window.__gfLink=t;});}catch(e){}return r;});};w.__gfH=1;window.fetch=w;}}catch(e){}})();`,
      }).catch(() => {});
      await browser.navigate(pageUrl);
      await sleep(10000);
      // the raw captured JSON body (or the link element, or the whole page text)
      const blob = await browser.eval("(window.__gfLink || '') + '\\n' + (document.querySelector('a[href*=\"gofile.io/download\"]')?.href || '') + '\\n' + (document.body ? document.body.innerText : '')");
      return String(blob || "");
    });
    const flat = raw.replace(/\\\//g, "/");
    const mm = /https?:\/\/[A-Za-z0-9.-]*gofile\.io\/download\/[^\s"'\\<>]+/i.exec(flat);
    if (mm) return { url: mm[0], how: "gofile", attempts };
    await sleep(1500);
  }
  return { error: "gofile: no file link (the API may be rate-limiting this IP)" };
}

// Resolve a mirror host page URL to a direct download URL, when we know how.
export async function resolveHost(hostUrl, { browser } = {}) {
  const host = hostOf(hostUrl);
  if (host === "direct") return { url: hostUrl, how: "direct" };
  if (host === "filekeeper") return resolveFileKeeper(hostUrl);
  if (host === "vikingfile") {
    if (!browser) return { error: "vikingfile needs the browser resolver" };
    return browser.run(() => resolveVikingfile(browser, hostUrl));
  }
  if (host === "datanodes") {
    if (!browser) return { error: "datanodes needs the browser resolver" };
    return browser.run(() => resolveDatanodes(browser, hostUrl));
  }
  if (host === "akirabox") {
    if (!browser) return { error: "akirabox needs the browser resolver" };
    return browser.run(() => resolveAkirabox(browser, hostUrl));
  }
  if (host === "buzzheavier") {
    if (!browser) return { error: "buzzheavier needs the browser resolver" };
    return browser.run(() => resolveBuzzheavier(browser, hostUrl));
  }
  if (host === "gofile") return resolveGofile(browser, hostUrl);
  return { error: `host "${hostLabel(host)}" is not automated yet — open the mirror link in a browser` };
}
