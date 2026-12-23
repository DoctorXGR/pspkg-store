// Storefront. Thin on purpose: fetch, render, open a game, reveal links,
// resolve mirrors, hand a URL to the PS5.

const $ = (id) => document.getElementById(id);
const PAGE = 60;

const state = { offset: 0, total: 0, q: "", platform: "", sort: "new", loading: false };
let status = null;
let detail = null;
let pollTimer = null;

const esc = (s) =>
  String(s ?? "").replace(/[&<>"']/g, (c) => ({ "&": "&amp;", "<": "&lt;", ">": "&gt;", '"': "&quot;", "'": "&#39;" })[c]);
const fmtNum = (n) => (Number(n) || 0).toLocaleString("en-US");
const errText = (e) => String((e && e.message) || e || "error");

function card(item) {
  const img = item.cover
    ? `<img loading="lazy" src="${esc(item.cover)}" alt="${esc(item.title)}" onerror="this.replaceWith(Object.assign(document.createElement('div'),{className:'fallback',textContent:this.alt}))" />`
    : `<div class="fallback">${esc(item.title)}</div>`;
  const tid = (item.titleIds || [])[0];
  return `
    <article class="card" data-key="${esc(item.key)}">
      <div class="cover">
        <span class="badge plat ${esc(item.platform)}">${esc(String(item.platform).toUpperCase())}</span>
        ${tid ? `<span class="badge tid">${esc(tid)}</span>` : ""}
        ${img}
      </div>
      <div class="meta">
        <div class="t">${esc(item.title)}</div>
        <div class="s"><span>${fmtNum(item.downloads)} ↓</span><span>${item.rating ? "★ " + Number(item.rating).toFixed(1) : "—"}</span></div>
      </div>
    </article>`;
}

async function loadStatus() {
  status = await (await fetch("/api/store/status")).json();
  $("storeName").textContent = status.name || "Pspkg Store";
  const bp = status.byPlatform || {};
  $("count").textContent = `${fmtNum(status.count)} games · PS5 ${fmtNum(bp.ps5 || 0)} / PS4 ${fmtNum(bp.ps4 || 0)}`;
  const c = status.crawl || {};
  $("crawlHint").textContent = c.running
    ? `crawling… ${c.phase} ${c.done || 0}/${c.total || 0}${c.errors ? ` · ${c.errors} errors` : ""}`
    : c.phase === "done"
      ? `catalogue indexed ${status.builtAt ? new Date(status.builtAt).toLocaleString() : ""}`
      : "";
  const eng = status.engine || {};
  $("engDot").className = "dot" + (eng.ok ? "" : " off");
  $("engineHint").textContent = eng.ok ? `engine ✓ ${eng.version || ""}`.trim() : `engine: ${eng.error ? "not running" : "unreachable"}`;
  $("ps5Hint").textContent = `PS5: ${status.ps5_addr || "not set"}`;
  return c.running;
}

async function load(reset = false) {
  if (state.loading) return;
  state.loading = true;
  if (reset) { state.offset = 0; $("grid").innerHTML = ""; }
  const p = new URLSearchParams({
    q: state.q, platform: state.platform, sort: state.sort,
    offset: String(state.offset), limit: String(PAGE),
  });
  const data = await (await fetch(`/api/store/catalog?${p}`)).json();
  state.total = data.total;
  $("grid").insertAdjacentHTML("beforeend", (data.items || []).map(card).join(""));
  state.offset += (data.items || []).length;
  $("more").style.display = state.offset < state.total ? "flex" : "none";
  if (!state.total) {
    $("grid").innerHTML = `<div class="empty">Nothing indexed yet. Hit <b>Refresh catalogue</b> — it walks pspkg.com's PS5 and PS4 game lists (≈6,900 games).</div>`;
  }
  state.loading = false;
}

// ---------------------------------------------------------------------------
// Game modal

async function openGame(key) {
  const g = await (await fetch(`/api/store/game/${encodeURIComponent(key)}`)).json();
  if (g.error) return;
  detail = { game: g, reveal: g.revealed || null, tab: "links", mirrors: {}, direct: {}, errors: {}, busy: "", install: null };
  if (detail.reveal) detail.tab = "links";
  renderModal();
  $("modal").showModal();
}

function editionChips(e) {
  return [
    e.titleId ? `<span class="chip tid">${esc(e.titleId)}</span>` : "",
    e.format ? `<span class="chip">${esc(e.format)}</span>` : "",
    e.version ? `<span class="chip">v${esc(e.version)}</span>` : "",
    e.region ? `<span class="chip">${esc(e.region)}</span>` : "",
    e.sizeText ? `<span class="chip">${esc(e.sizeText)}</span>` : "",
    e.password ? `<span class="chip pw">pw: ${esc(e.password)}</span>` : "",
  ].join("");
}

function linkIdFor(href) {
  try { return new URL(href).searchParams.get("link_id") || href; } catch { return href; }
}

function renderMirrors(href) {
  const m = detail.mirrors[href];
  if (detail.errors[href]) return `<div class="merr">${esc(detail.errors[href])}</div>`;
  if (!m) return "";
  const rows = [];
  for (const g of m.groups || []) {
    for (const l of g.links || []) {
      const dir = detail.direct[l.url];
      const direct = dir
        ? dir.error
          ? `<div class="merr">${esc(dir.error)}</div>`
          : `<div class="direct"><code>${esc(dir.url)}</code>
              <button type="button" data-act="copy" data-url="${esc(dir.url)}" class="ghost">copy</button>
              <button type="button" data-act="install" data-url="${esc(dir.url)}" data-name="${esc(l.name || detail.game.title)}" data-tid="${esc((detail.game.editions || [])[0]?.titleId || "")}">Send to PS5</button></div>`
        : "";
      rows.push(`
        <div class="mirror">
          <div class="mrow">
            <span class="mhost">${esc(g.host)}</span>
            <span class="mname">${esc(l.name || "")}</span>
            <span class="msize">${esc(l.size || "")}</span>
            <span class="macts">
              <a href="${esc(l.url)}" target="_blank" rel="noreferrer">open</a>
              <button type="button" data-act="host" data-url="${esc(l.url)}" class="ghost">resolve direct</button>
            </span>
          </div>
          ${direct}
        </div>`);
    }
  }
  return `<div class="mirrors">${rows.join("") || '<div class="note">no mirrors in the answer</div>'}</div>`;
}

function renderEditions() {
  const g = detail.game;
  const rev = detail.reveal;
  if (!rev) {
    const eds = g.editions || [];
    return `
      <div class="revealbox">
        <button type="button" id="revealBtn" data-act="reveal" ${detail.busy === "reveal" ? "disabled" : ""}>
          ${detail.busy === "reveal" ? "Passing Turnstile…" : "Reveal download links"}
        </button>
        <span class="note">pspkg hides the links behind Cloudflare Turnstile — a hidden browser passes it, then this lists every edition's mirrors.</span>
      </div>
      ${detail.errors.reveal ? `<div class="merr">${esc(detail.errors.reveal)}</div>` : ""}
      <div class="eds">${eds.map((e) => `
        <div class="ed">
          <div class="edl">${esc(e.label)}</div>
          <div class="edc">${editionChips(e)}</div>
        </div>`).join("") || '<div class="note">no editions found in the catalogue yet</div>'}</div>`;
  }
  const eds = rev.editions || [];
  const out = [];
  for (const e of eds) {
    const links = (e.links || []).map((l) => {
      const busy = detail.busy === l.href;
      return `
        <div class="linkrow">
          <button type="button" data-act="resolve" data-href="${esc(l.href)}" ${busy ? "disabled" : ""}>
            ${busy ? "Resolving…" : "Get mirrors"} <small>${esc(l.host)}</small>
          </button>
          <span class="grp">${esc(l.group || "")}</span>
        </div>
        ${renderMirrors(l.href)}`;
    }).join("");
    out.push(`
      <div class="ed">
        <div class="edl">${esc(e.label)}</div>
        <div class="edc">${editionChips(e)}</div>
        ${e.note ? `<div class="edn">${esc(e.note)}</div>` : ""}
        <div class="links">${links || '<div class="note">no links revealed for this edition</div>'}</div>
      </div>`);
  }
  return `<div class="eds">${out.join("")}</div>`;
}

function renderInstall() {
  const inst = detail.install;
  if (!inst) return "";
  const s = inst.status || {};
  const stateText = inst.error ? `error: ${inst.error}` : s.state || s.status || s.message || (inst.job ? `job ${inst.job}` : "started");
  return `<div class="installbox">
    <b>PS5 install</b> · job ${esc(String(inst.job ?? ""))} · ${esc(String(stateText))}
    ${s.bytes !== undefined && s.total ? ` · ${fmtNum(s.bytes)} / ${fmtNum(s.total)}` : ""}
    ${s.percent !== undefined ? ` · ${s.percent}%` : ""}
  </div>`;
}

function renderModal() {
  const g = detail.game;
  const dialog = $("modal");
  const prevScroll = dialog.scrollTop;
  const cover = g.cover ? `<img src="${esc(g.cover)}" alt="" />` : "";
  const kv = [
    ["Platform", String(g.platform || "").toUpperCase()],
    ["Developer", g.developer],
    ["Publisher", g.publisher],
    ["Genre", g.genres],
    ["Size", g.size],
    ["Release", g.releaseDate],
    ["Updated", g.updated || g.published],
    ["Downloads", fmtNum(g.downloads)],
    ["Rating", g.rating ? `${Number(g.rating).toFixed(1)} (${fmtNum(g.ratingCount)})` : "—"],
  ].filter(([, v]) => v).map(([k, v]) => `<span>${esc(k)}</span><span>${esc(v)}</span>`).join("");
  const titleIds = [...new Set((g.editions || []).map((e) => e.titleId).filter(Boolean))];
  $("modalBody").innerHTML = `
    <h2>${esc(g.title)}</h2>
    <div class="tid">${esc(String(g.platform || "").toUpperCase())}${titleIds.length ? " · " + esc(titleIds.join(", ")) : ""} · <a href="https://pspkg.com${esc(g.path || "")}" target="_blank" rel="noreferrer">open on pspkg</a></div>
    <div class="row">
      <div class="art">${cover}</div>
      <div class="info">
        <div class="kv">${kv}</div>
        ${g.description ? `<details class="descwrap"><summary>Description</summary><div class="desc">${esc(g.description)}</div></details>` : ""}
      </div>
    </div>
    <h3>Download</h3>
    ${renderEditions()}
    ${renderInstall()}`;
  dialog.scrollTop = prevScroll;
}

function saveScroll() { /* re-render preserves it via renderModal */ }

async function api(path, body) {
  const r = await fetch(path, { method: "POST", headers: { "Content-Type": "application/json" }, body: JSON.stringify(body || {}) });
  const j = await r.json().catch(() => ({ ok: false, error: `HTTP ${r.status}` }));
  return j;
}

async function actReveal() {
  detail.busy = "reveal"; detail.errors.reveal = "";
  renderModal();
  const j = await api("/api/reveal", { key: detail.game.key });
  detail.busy = "";
  if (j.ok) { detail.reveal = j; delete detail.errors.reveal; detail.game.revealed = j; detail.game.editions = detail.game.editions; }
  else detail.errors.reveal = j.error || "reveal failed";
  renderModal();
}

async function actResolve(href) {
  detail.busy = href; delete detail.errors[href];
  renderModal();
  const j = await api("/api/resolve", { href });
  detail.busy = "";
  if (j.ok) detail.mirrors[href] = j; else detail.errors[href] = j.error || "resolve failed";
  renderModal();
}

async function actHost(url) {
  detail.busy = url;
  renderModal();
  const j = await api("/api/hosts/resolve", { url });
  detail.busy = "";
  detail.direct[url] = j.ok ? { url: j.url, how: j.how } : { error: j.error || "host resolve failed" };
  renderModal();
}

async function actInstall(url, name, titleId) {
  detail.install = { job: "", status: {}, error: "" };
  detail.busy = "install";
  renderModal();
  const j = await api("/api/install", { url, name, titleId });
  detail.busy = "";
  if (!j.ok) { detail.install = { error: j.error || "install failed" }; renderModal(); return; }
  detail.install = { job: j.job, status: { state: "queued" } };
  renderModal();
  pollJob(j.job, url);
}

async function pollJob(job, url) {
  if (pollTimer) clearInterval(pollTimer);
  const tick = async () => {
    const r = await fetch(`/api/install/status?job=${encodeURIComponent(job)}`);
    const j = await r.json().catch(() => ({}));
    if (!detail || !detail.install || String(detail.install.job) !== String(job)) { clearInterval(pollTimer); return; }
    detail.install.status = j.ok ? (j.status || {}) : {};
    if (!j.ok) detail.install.error = j.error || "status failed";
    renderModal();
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
  debounce = setTimeout(() => { state.q = e.target.value; load(true); }, 220);
});
$("sort").addEventListener("change", (e) => { state.sort = e.target.value; load(true); });
$("platformSeg").addEventListener("click", (e) => {
  const b = e.target.closest("button[data-platform]");
  if (!b) return;
  for (const x of $("platformSeg").querySelectorAll("button")) x.classList.toggle("on", x === b);
  state.platform = b.dataset.platform;
  load(true);
});
$("moreBtn").addEventListener("click", () => load(false));
$("closeModal").addEventListener("click", () => $("modal").close());
$("modal").addEventListener("close", () => { if (pollTimer) { clearInterval(pollTimer); pollTimer = null; } detail = null; });
$("grid").addEventListener("click", (e) => {
  const el = e.target.closest(".card");
  if (el) openGame(el.dataset.key);
});

$("modalBody").addEventListener("click", async (e) => {
  const b = e.target.closest("[data-act]");
  if (!b || !detail) return;
  const act = b.dataset.act;
  if (act === "reveal") return actReveal();
  if (act === "resolve") return actResolve(b.dataset.href);
  if (act === "host") return actHost(b.dataset.url);
  if (act === "install") return actInstall(b.dataset.url, b.dataset.name || "", b.dataset.tid || "");
  if (act === "copy") {
    try { await navigator.clipboard.writeText(b.dataset.url); b.textContent = "copied"; setTimeout(() => (b.textContent = "copy"), 1200); } catch {}
  }
});

$("refresh").addEventListener("click", async () => {
  $("refresh").disabled = true;
  $("refresh").textContent = "crawling…";
  await fetch("/api/store/refresh", { method: "POST", headers: { "Content-Type": "application/json" }, body: "{}" });
  const tick = async () => {
    const running = await loadStatus();
    if (running) { setTimeout(tick, 2000); return; }
    $("refresh").disabled = false;
    $("refresh").textContent = "Refresh catalogue";
    await load(true);
  };
  tick();
});

// ---------------------------------------------------------------------------
// Boot

await loadStatus();
await load(true);
setInterval(() => loadStatus().catch(() => {}), 15000);
