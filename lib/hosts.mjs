// File hosts behind the link-vault mirrors. Only three hosts are kept:
//
//   vikingfile  — browser (Turnstile); #download-link or AJAX JSON -> signed S3 URL
//   datanodes   — browser (Turnstile + free-click flow) -> signed tunnel URL
//   akirabox    — browser; the page's own API call fills the Download button
//                 with akirabox.com/download/<token>/<name> (needs its Referer)
//
// 1fichier / OneFile, Mocha, FileKeeper, Gofile, Buzzheavier and every other
// host were removed from the store on purpose.

import { sleep } from "./util.mjs";

export const KEPT_HOSTS = ["akirabox", "datanodes", "vikingfile"];

export function hostOf(url) {
  const h = String(url || "").toLowerCase();
  if (/datanodes\.to/.test(h)) return "datanodes";
  if (/vikingfile\.(com|online)|vik1ngf1le\.online/.test(h)) return "vikingfile";
  if (/akirabox\.(com|to)/.test(h)) return "akirabox";
  return "";
}

export function hostLabel(name) {
  return ({ datanodes: "DataNodes", vikingfile: "Vikingfile", akirabox: "AkiraBox" }[name] || "");
}

export function isKeptHostUrl(url) {
  return !!hostOf(url);
}

// The pspkg download-page button label -> kept host id, or "" when the button
// is a host this store removed ("OneFile" = 1fichier, Mocha, FileK, ...).
// "Download" / "MultiHost" are resolved first (they can land on any host).
export function hostOfButton(label) {
  const t = String(label || "").trim().toLowerCase();
  if (t === "viki") return "vikingfile";
  if (t === "akira" || t === "akr") return "akirabox";
  if (t === "data") return "datanodes";
  return "";
}

// A URL that ends in a file name (usable as-is by a download client).
export function looksDirect(url) {
  return /\.(pkg|7z|rar|zip|part\d+)(\?|$|#)/i.test(String(url || ""));
}

// ---------------------------------------------------------------------------
// Browser-resolved hosts. `browser` is a lib/browser.mjs Browser.

// Vikingfile (now vik1ngf1le.online): the page sets #download-link.href once
// its Turnstile passes. That URL is /d/<hash>/<name> which 302s to a presigned
// S3 URL; GET/Range works, HEAD gets 403.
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

// Datanodes: step-1 Continue form -> Turnstile token -> Free-download click ->
// POST /download (X-Dn-Dl) answers {url: "<signed>"}. Hook fetch before the
// page loads to catch the JSON answer.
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
// with https://akirabox.com/download/<token>/<name>. Just wait for it.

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

// Resolve a mirror host page URL to a direct download URL, when we know how.
export async function resolveHost(hostUrl, { browser } = {}) {
  const host = hostOf(hostUrl);
  if (!host) {
    let h = "";
    try { h = new URL(hostUrl).hostname; } catch {}
    return { error: `host ${h || hostUrl} is not kept — only AkiraBox, DataNodes and Vikingfile are supported` };
  }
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
  return { error: "unsupported host" };
}
