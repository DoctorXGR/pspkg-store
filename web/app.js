// Storefront: fetch, render, open a game sheet, reveal links, resolve mirrors, send to PS5.
// Only the three kept hosts are shown: AkiraBox, DataNodes, Vikingfile.

const $ = (id) => document.getElementById(id);
const PAGE = 60;
const KEPT = { vikingfile: "Vikingfile", datanodes: "DataNodes", akirabox: "AkiraBox" };

const state = { offset: 0, total: 0, q: "", platform: "", sort: "new", loading: false };
let status = null;
let detail = null;
let pollTimer = null;

const esc = (s) =>
  String(s ?? "").replace(/[&<>"']/g, (c) => ({ "&": "&amp;", "<": "&lt;", ">": "&gt;", '"': "&quot;", "'": "&#39;" })[c]);
const fmtNum = (n) => (Number(n) || 0).toLocaleString("en-US");

// pspkg's download-page button label -> kept host. 1fichier (OneFile), Mocha,
// FileKeeper and the rest are removed from the storefront.
function classifyLink(l) {
  if (l && l.site && l.siteName) return { site: l.site, name: l.siteName, keep: l.keep !== false };
  const t = String((l && l.host) || "").trim().toLowerCase();
  if (t === "viki") return { site: "vikingfile", name: "Vikingfile", keep: true };
  if (t === "akira" || t === "akr") return { site: "akirabox", name: "AkiraBox", keep: true };
  if (t === "data") return { site: "datanodes", name: "DataNodes", keep: true };
  if (t === "multihost") return { site: "multihost", name: "MultiHost", keep: true };
  if (t === "download" || !t) return { site: "unknown", name: "Check host", keep: true };
  return { site: "", name: "", keep: false };
}

function siteClass(site) {
  const s = String(site || "").toLowerCase();
  if (s.includes("viking") || s === "viki") return "s-viki";
  if (s.includes("data")) return "s-data";
  if (s.includes("akira") || s === "akr") return "s-akira";
  if (s.includes("multi")) return "s-multi";
  return "s-check";
}

function hostChips(csv, compact) {
  if (!csv) return "";
  const short = { akirabox: "AKIRA", datanodes: "DATA", vikingfile: "VIKI" };
  const full = { akirabox: "AkiraBox", datanodes: "DataNodes", vikingfile: "Vikingfile" };
  return String(csv)
    .split(",")
    .map((t) => t.trim())
    .filter((t) => short[t])
    .map((t) => `<span class="site ${siteClass(t)} ${compact ? "mini" : ""}">${esc(compact ? short[t] : full[t])}</span>`)
    .join("");
}

function card(item) {
  const ps4 = String(item.platform) === "ps4";
  const fmt = String(item.fmt || (ps4 ? "PKG" : "FPKG")).split(/[ /]/)[0];
  const img = item.cover
    ? `<img loading="lazy" src="${esc(item.cover)}" alt="" onerror="this.classList.add('broken')" />`
    : `<div class="noart">${esc(item.title)}</div>`;
  return `
    <article class="card" data-key="${esc(item.key)}" tabindex="0">
      <div class="poster">
        ${img}
        <span class="chip plat ${ps4 ? "ps4" : "ps5"}">${ps4 ? "PS4" : "PS5"}</span>
        <span class="chip fmt">${esc(fmt)}</span>
        <div class="scrim">
          ${item.hosts ? `<div class="hchips">${hostChips(item.hosts, true)}</div>` : ""}
          <div class="t">${esc(item.title)}</div>
          <div class="s">${item.date ? esc(item.date) : ""}${item.downloads ? ` · ${fmtNum(item.downloads)} dl` : ""}</div>
        </div>
      </div>
    </article>`;
}

async function loadStatus() {
  status = await (await fetch("/api/store/status")).json();
  $("storeName").textContent = status.name || "Pspkg Store";
  const bp = status.byPlatform || {};
  $("cntAll").textContent = fmtNum(status.count || 0);
  $("cntPs5").textContent = fmtNum(bp.ps5 || 0);
  $("cntPs4").textContent = fmtNum(bp.ps4 || 0);
  $("count").textContent = `${fmtNum(status.count || 0)} games · PS5 ${fmtNum(bp.ps5 || 0)} · PS4 ${fmtNum(bp.ps4 || 0)}`;
  const c = status.crawl || {};
  $("crawlHint").textContent = c.running
    ? `crawling… ${c.phase || ""} ${c.done || 0}/${c.total || 0}${c.errors ? ` · ${c.errors} errors` : ""}`
    : c.phase === "done"
      ? `catalogue indexed ${status.builtAt ? new Date(status.builtAt).toLocaleString() : ""}`
      : "";
  const eng = status.engine || {};
  $("engDot").className = "dot" + (eng.ok ? "" : " off");
  $("engineHint").textContent = eng.ok ? `PS5Upload engine ${eng.version || "online"}`.trim() : "engine offline";
  $("ps5Hint").textContent = `PS5: ${status.ps5_addr || "not set"}`;
  $("footNote").textContent = `pspkg.com catalogue · ${fmtNum(status.count || 0)} games · ${fmtNum(bp.ps5 || 0)} PS5 / ${fmtNum(bp.ps4 || 0)} PS4 · only Vikingfile, DataNodes and AkiraBox links are kept`;
  return c.running;
}

async function load(reset = false) {
  if (state.loading) return;
  state.loading = true;
  if (reset) {
    state.offset = 0;
    $("grid").innerHTML = "";
  }
  const p = new URLSearchParams({
    q: state.q,
    platform: state.platform,
    sort: state.sort,
    offset: String(state.offset),
    limit: String(PAGE),
  });
  const data = await (await fetch(`/api/store/catalog?${p}`)).json();
  state.total = data.total;
  $("grid").insertAdjacentHTML("beforeend", (data.items || []).map(card).join(""));
  state.offset += (data.items || []).length;
  $("more").style.display = state.offset < state.total ? "flex" : "none";
  if (!state.total) {
    $("grid").innerHTML = `<div class="empty"><b>Nothing here.</b><span>Try another search, or hit <i>Refresh catalogue</i> in the sidebar.</span></div>`;
  }
  state.loading = false;
}

// ---------------------------------------------------------------------------
// Game sheet

function openSheet(open) {
  $("sheet").classList.toggle("open", open);
  $("scrim").classList.toggle("open", open);
  $("sheet").setAttribute("aria-hidden", open ? "false" : "true");
  document.body.classList.toggle("sheet-open", open);
}

async function openGame(key) {
  const g = await (await fetch(`/api/store/game/${encodeURIComponent(key)}`)).json();
  if (g.error) return;
  detail = { game: g, reveal: g.revealed || null, mirrors: {}, direct: {}, errors: {}, busy: "", install: null };
  renderSheet();
  openSheet(true);
  $("sheet").scrollTop = 0;
}

function editionChips(e) {
  return [
    e.titleId ? `<span class="tchip tid">${esc(e.titleId)}</span>` : "",
    e.format ? `<span class="tchip">${esc(e.format)}</span>` : "",
    e.version ? `<span class="tchip">v${esc(e.version)}</span>` : "",
    e.region ? `<span class="tchip">${esc(e.region)}</span>` : "",
    e.sizeText ? `<span class="tchip">${esc(e.sizeText)}</span>` : "",
    e.password ? `<span class="tchip pw">pw: ${esc(e.password)}</span>` : "",
  ].join("");
}

function renderMirrors(href) {
  const m = detail.mirrors[href];
  if (detail.errors[href]) return `<div class="errbox">${esc(detail.errors[href])}</div>`;
  if (!m) return "";
  const rows = [];
  for (const g of m.groups || []) {
    for (const l of g.links || []) {
      const dir = detail.direct[l.url];
      const direct = dir
        ? dir.error
          ? `<div class="errbox">${esc(dir.error)}</div>`
          : `<div class="direct"><code>${esc(dir.url)}</code>
              <button type="button" data-act="copy" data-url="${esc(dir.url)}" class="btn small ghost">copy</button>
              <button type="button" data-act="install" data-url="${esc(dir.url)}" data-name="${esc(l.name || detail.game.title)}" data-tid="${esc((detail.game.editions || [])[0]?.titleId || "")}" class="btn small">Send to PS5</button></div>`
        : "";
      rows.push(`
        <div class="mirror">
          <div class="mrow">
            <span class="site ${siteClass(g.host)}">${esc(g.host || "host")}</span>
            <span class="mname">${esc(l.name || "")}</span>
            <span class="msize">${esc(l.size || "")}</span>
            <span class="macts">
              <a href="${esc(l.url)}" target="_blank" rel="noreferrer">open</a>
              <button type="button" data-act="host" data-url="${esc(l.url)}" class="btn small ghost">resolve direct</button>
            </span>
          </div>
          ${direct}
        </div>`);
    }
  }
  return `<div class="mirrors">${rows.join("") || '<div class="note">no kept mirrors in the answer</div>'}</div>`;
}

function renderEditions() {
  const g = detail.game;
  const rev = detail.reveal;
  if (!rev) {
    const eds = g.editions || [];
    return `
      <div class="revealbox">
        <button type="button" id="revealBtn" class="btn" data-act="reveal" ${detail.busy === "reveal" ? "disabled" : ""}>
          ${detail.busy === "reveal" ? "Passing Turnstile…" : "Reveal download links"}
        </button>
        <span class="note">pspkg hides the links behind Cloudflare Turnstile — the hidden browser passes it, then this lists every edition and its kept hosts.</span>
      </div>
      ${detail.errors.reveal ? `<div class="errbox">${esc(detail.errors.reveal)}</div>` : ""}
      <div class="eds">${
        eds.map((e) => `<div class="ed"><div class="edl">${esc(e.label)}</div><div class="edc">${editionChips(e)}</div></div>`).join("") ||
        '<div class="note">no editions found in the catalogue yet</div>'
      }</div>`;
  }
  const out = [];
  for (const e of rev.editions || []) {
    const all = (e.links || []).map((l) => ({ l, c: classifyLink(l) }));
    const kept = all.filter((x) => x.c.keep);
    const removed = all.length - kept.length;
    const links = kept
      .map(({ l, c }) => {
        const busy = detail.busy === l.href;
        return `
        <div class="linkrow">
          <button type="button" class="btn small ${busy ? "" : "lime"}" data-act="resolve" data-href="${esc(l.href)}" ${busy ? "disabled" : ""}>
            ${busy ? "Resolving…" : "Get mirrors"}
          </button>
          <span class="site ${siteClass(c.site)}">${esc(c.name || "host")}</span>
          <span class="grp">${esc(l.group || "")}</span>
        </div>
        ${renderMirrors(l.href)}`;
      })
      .join("");
    out.push(`
      <div class="ed">
        <div class="edhead"><div class="edl">${esc(e.label)}</div><div class="edc">${editionChips(e)}</div></div>
        ${e.note ? `<div class="edn">${esc(e.note)}</div>` : ""}
        <div class="links">${links || '<div class="note">no kept links for this edition (only removed hosts)</div>'}</div>
        ${removed ? `<div class="muted small">${removed} link${removed === 1 ? "" : "s"} on removed hosts hidden</div>` : ""}
      </div>`);
  }
  return `<div class="eds">${out.join("")}</div>`;
}

function renderInstall() {
  const inst = detail.install;
  if (!inst) return "";
  const s = inst.status || {};
  const stateText = inst.error ? `error: ${inst.error}` : s.state || s.status || s.message || (inst.job ? `job ${inst.job}` : "started");
  return `<div class="installbox"><b>PS5 install</b> · job ${esc(String(inst.job ?? ""))} · ${esc(String(stateText))}
    ${s.bytes !== undefined && s.total ? ` · ${fmtNum(s.bytes)} / ${fmtNum(s.total)}` : ""}
    ${s.percent !== undefined ? ` · ${s.percent}%` : ""}</div>`;
}

function renderSheet() {
  const g = detail.game;
  const body = $("sheetBody");
  const prevScroll = $("sheet").scrollTop;
  const ps4 = String(g.platform || "") === "ps4";
  const cover = g.cover ? `<img class="sheet-cover" src="${esc(g.cover)}" alt="" />` : `<div class="sheet-cover noart">${esc(g.title)}</div>`;
  const kv = [
    ["Developer", g.developer],
    ["Publisher", g.publisher],
    ["Genre", g.genres],
    ["Released", g.releaseDate],
    ["Updated", g.updated || g.published],
    ["Downloads", fmtNum(g.downloads)],
    ["Rating", g.rating ? `${Number(g.rating).toFixed(1)} (${fmtNum(g.ratingCount)})` : ""],
    ["Size", g.size],
  ]
    .filter(([, v]) => v)
    .map(([k, v]) => `<div><span>${esc(k)}</span><b>${esc(String(v))}</b></div>`)
    .join("");
  const tids = [...new Set((g.editions || []).map((e) => e.titleId).filter(Boolean))];
  body.innerHTML = `
    <div class="sheet-hero">
      <div class="coverwrap">${cover}<span class="chip plat ${ps4 ? "ps4" : "ps5"}">${ps4 ? "PS4" : "PS5"}</span></div>
      <div class="sheet-head">
        <span class="kicker">PSPKG GAME DETAILS</span>
        <h3>${esc(g.title)}</h3>
        <div class="tid">${tids.length ? esc(tids.join(" · ")) : ""}${g.slug ? ` · ${esc(g.slug)}` : ""}
          ${g.path ? ` · <a href="https://pspkg.com${esc(g.path)}" target="_blank" rel="noreferrer">open on pspkg</a>` : ""}</div>
        <div class="hostrow">${g.hosts ? hostChips(g.hosts, false) : '<span class="muted small">hosts are detected when links are revealed</span>'}</div>
        <div class="kv">${kv}</div>
        <div class="keptnote">Kept hosts: <b>Vikingfile</b> · <b>DataNodes</b> · <b>AkiraBox</b></div>
      </div>
    </div>
    ${g.description ? `<details class="descwrap"><summary>Description</summary><div class="desc">${esc(g.description)}</div></details>` : ""}
    <h4>Editions &amp; download links</h4>
    ${renderEditions()}
    ${renderInstall()}`;
  $("sheet").scrollTop = prevScroll;
}

async function api(path, body) {
  const r = await fetch(path, { method: "POST", headers: { "Content-Type": "application/json" }, body: JSON.stringify(body || {}) });
  const j = await r.json().catch(() => ({ ok: false, error: `HTTP ${r.status}` }));
  return j;
}

async function actReveal() {
  detail.busy = "reveal";
  detail.errors.reveal = "";
  renderSheet();
  const j = await api("/api/reveal", { key: detail.game.key });
  detail.busy = "";
  if (j.ok) {
    detail.reveal = j;
    delete detail.errors.reveal;
    detail.game.revealed = j;
  } else detail.errors.reveal = j.error || "reveal failed";
  renderSheet();
}

async function actResolve(href) {
  detail.busy = href;
  delete detail.errors[href];
  renderSheet();
  const j = await api("/api/resolve", { href });
  detail.busy = "";
  if (j.ok) detail.mirrors[href] = j;
  else detail.errors[href] = j.error || "resolve failed";
  renderSheet();
}

async function actHost(url) {
  detail.busy = url;
  renderSheet();
  const j = await api("/api/hosts/resolve", { url });
  detail.busy = "";
  detail.direct[url] = j.ok ? { url: j.url, how: j.how } : { error: j.error || "host resolve failed" };
  renderSheet();
}

async function actInstall(url, name, titleId) {
  detail.install = { job: "", status: {}, error: "" };
  detail.busy = "install";
  renderSheet();
  const j = await api("/api/install", { url, name, titleId });
  detail.busy = "";
  if (!j.ok) {
    detail.install = { error: j.error || "install failed" };
    renderSheet();
    return;
  }
  detail.install = { job: j.job, status: { state: "queued" } };
  renderSheet();
  pollJob(j.job, url);
}

async function pollJob(job, url) {
  if (pollTimer) clearInterval(pollTimer);
  const tick = async () => {
    const r = await fetch(`/api/install/status?job=${encodeURIComponent(job)}`);
    const j = await r.json().catch(() => ({}));
    if (!detail || !detail.install || String(detail.install.job) !== String(job)) {
      clearInterval(pollTimer);
      return;
    }
    detail.install.status = j.ok ? j.status || {} : {};
    if (!j.ok) detail.install.error = j.error || "status failed";
    renderSheet();
    const st = detail.install.status || {};
    if (st.state && /done|error|failed|installed|cancelled|complete/i.test(String(st.state))) clearInterval(pollTimer);
  };
  tick();
  pollTimer = setInterval(tick, 2000);
}

// ---------------------------------------------------------------------------
// Events

let debounce;
$("q").addEventListener("input", (e) => {
  clearTimeout(debounce);
  debounce = setTimeout(() => {
    state.q = e.target.value;
    load(true);
  }, 220);
});
$("sort").addEventListener("change", (e) => {
  state.sort = e.target.value;
  load(true);
});
$("platformSeg").addEventListener("click", (e) => {
  const b = e.target.closest("button[data-platform]");
  if (!b) return;
  for (const x of $("platformSeg").querySelectorAll("button")) x.classList.toggle("on", x === b);
  state.platform = b.dataset.platform;
  load(true);
});
$("moreBtn").addEventListener("click", () => load(false));
$("grid").addEventListener("click", (e) => {
  const el = e.target.closest(".card");
  if (el) openGame(el.dataset.key);
});
$("grid").addEventListener("keydown", (e) => {
  const el = e.target.closest(".card");
  if (el && (e.key === "Enter" || e.key === " ")) {
    e.preventDefault();
    openGame(el.dataset.key);
  }
});
$("closeSheet").addEventListener("click", () => openSheet(false));
$("scrim").addEventListener("click", () => openSheet(false));
window.addEventListener("keydown", (e) => {
  if (e.key === "Escape") openSheet(false);
});

$("sheetBody").addEventListener("click", async (e) => {
  const b = e.target.closest("[data-act]");
  if (!b || !detail) return;
  const act = b.dataset.act;
  if (act === "reveal") return actReveal();
  if (act === "resolve") return actResolve(b.dataset.href);
  if (act === "host") return actHost(b.dataset.url);
  if (act === "install") return actInstall(b.dataset.url, b.dataset.name || "", b.dataset.tid || "");
  if (act === "copy") {
    try {
      await navigator.clipboard.writeText(b.dataset.url);
      b.textContent = "copied";
      setTimeout(() => (b.textContent = "copy"), 1200);
    } catch {}
  }
});

$("refresh").addEventListener("click", async () => {
  $("refresh").disabled = true;
  $("refresh").textContent = "crawling…";
  await fetch("/api/store/refresh", { method: "POST", headers: { "Content-Type": "application/json" }, body: "{}" });
  const tick = async () => {
    const running = await loadStatus();
    if (running) {
      setTimeout(tick, 2000);
      return;
    }
    $("refresh").disabled = false;
    $("refresh").textContent = "Refresh catalogue";
    await load(true);
  };
  tick();
});

// Boot
await loadStatus();
await load(true);
setInterval(() => loadStatus().catch(() => {}), 15000);
