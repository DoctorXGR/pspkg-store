// Starts the server, exercises every local route, cleans up.
//   node scripts/selftest.mjs            (catalogue + storefront only)
//   node scripts/selftest.mjs --live     (also a real Turnstile reveal + mirror resolve)
import { spawn } from "node:child_process";
import { fileURLToPath } from "node:url";
import { readFileSync } from "node:fs";
import { join } from "node:path";

const ROOT = fileURLToPath(new URL("..", import.meta.url));
const port = 8802;
const BASE = `http://127.0.0.1:${port}`;
const wait = (ms) => new Promise((r) => setTimeout(r, ms));
const live = process.argv.includes("--live");

const child = spawn(process.execPath, ["server.mjs"], { cwd: ROOT, stdio: "ignore" });

async function up() {
  for (let i = 0; i < 60; i += 1) {
    try {
      const r = await fetch(`${BASE}/api/store/status`);
      if (r.ok) return await r.json();
    } catch {}
    await wait(250);
  }
  throw new Error("server did not come up");
}

let failed = 0;
function check(name, cond, extra = "") {
  console.log(`${cond ? "ok  " : "FAIL"} ${name}${extra ? "  " + extra : ""}`);
  if (!cond) failed += 1;
}

try {
  const status = await up();
  check("status", typeof status.count === "number" && !!status.name, `${status.count} games · ps5 ${status.byPlatform.ps5} / ps4 ${status.byPlatform.ps4}`);

  const catalog = await (await fetch(`${BASE}/api/store/catalog?limit=5`)).json();
  check("catalog list", catalog.total > 0 && Array.isArray(catalog.items) && catalog.items.length <= 5, `total ${catalog.total}, got ${catalog.items.length}`);

  const ps5 = await (await fetch(`${BASE}/api/store/catalog?platform=ps5&limit=2`)).json();
  check("platform filter ps5", ps5.items.every((x) => x.platform === "ps5"), `total ${ps5.total}`);
  const ps4 = await (await fetch(`${BASE}/api/store/catalog?platform=ps4&limit=2`)).json();
  check("platform filter ps4", ps4.items.every((x) => x.platform === "ps4"), `total ${ps4.total}`);

  const ages = await (await fetch(`${BASE}/api/store/catalog?q=CODENAMEVI&limit=3`)).json();
  check("search", ages.total >= 1, ages.items[0]?.title || "nothing");

  if (catalog.items[0]) {
    const key = catalog.items[0].key;
    const game = await (await fetch(`${BASE}/api/store/game/${encodeURIComponent(key)}`)).json();
    check("game detail", game.key === key && !!game.title, `"${game.title}" editions=${(game.editions || []).length}`);
  }

  const missing = await fetch(`${BASE}/api/store/game/ps9%3A1`);
  check("unknown game → 404", missing.status === 404);

  const badResolve = await fetch(`${BASE}/api/resolve`, { method: "POST", headers: { "Content-Type": "application/json" }, body: JSON.stringify({ href: "https://example.com/nope" }) });
  check("resolve rejects non-pspkg link → 400", badResolve.status === 400);

  const page = await fetch(`${BASE}/`);
  check("storefront /", page.status === 200 && (page.headers.get("content-type") || "").includes("text/html"));
  const js = await fetch(`${BASE}/app.js`);
  check("app.js", js.status === 200 && (js.headers.get("content-type") || "").includes("javascript"));
  const css = await fetch(`${BASE}/style.css`);
  check("style.css", css.status === 200 && (css.headers.get("content-type") || "").includes("css"));

  // parse sanity on the saved catalogue
  try {
    const saved = JSON.parse(readFileSync(join(ROOT, "data", "catalog.json"), "utf8"));
    const withTid = saved.items.filter((x) => (x.editions || []).some((e) => e.titleId)).length;
    check("catalogue: entries with a title id", withTid > 0, `${withTid}/${saved.count}`);
  } catch (e) {
    check("catalogue readable", false, e.message);
  }

  if (live) {
    const key = (await (await fetch(`${BASE}/api/store/catalog?q=CODENAMEVI&limit=1`)).json()).items[0].key;
    console.log("\nlive: reveal", key, "…");
    const rev = await (await fetch(`${BASE}/api/reveal`, { method: "POST", headers: { "Content-Type": "application/json" }, body: JSON.stringify({ key }) })).json();
    check("live reveal", rev.ok && (rev.editions || []).length > 0, rev.ok ? `${rev.editions.length} edition(s)` : rev.error);
    if (rev.ok) {
      const link = rev.editions.flatMap((e) => e.links || [])[0];
      console.log("live: resolve", link?.href);
      const res = await (await fetch(`${BASE}/api/resolve`, { method: "POST", headers: { "Content-Type": "application/json" }, body: JSON.stringify({ href: link.href }) })).json();
      check("live mirror resolve", res.ok && (res.mirrors || []).length > 0, res.ok ? `${res.mirrors.length} mirror(s): ${res.mirrors.map((m) => m.host).join(", ")}` : res.error);
    }
  }
} catch (e) {
  console.log("selftest crashed:", e.message);
  failed += 1;
} finally {
  child.kill();
  await wait(300);
  console.log(failed ? `\n${failed} check(s) failed` : "\nall checks passed");
  process.exit(failed ? 1 : 0);
}
