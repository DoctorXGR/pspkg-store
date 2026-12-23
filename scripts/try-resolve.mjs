// Try the resolver on one game: node scripts/try-resolve.mjs <download-page-url> [linkIndex]
import { dirname, join } from "node:path";
import { fileURLToPath } from "node:url";
import { loadSettings, paths as makePaths } from "../lib/config.mjs";
import { Browser } from "../lib/browser.mjs";
import { Resolver } from "../lib/resolver.mjs";

const ROOT = join(dirname(fileURLToPath(import.meta.url)), "..");
const settings = await loadSettings(ROOT);
const paths = makePaths(ROOT);
const browser = new Browser({ port: settings.browserPort + 1, profileDir: join(paths.data, "resolver-profile") });
const resolver = new Resolver({ browser });
const url = process.argv[2] || "https://pspkg.com/ps5/download-gtavig6-14552.html";
const index = Number(process.argv[3] || 0);
try {
  const t0 = Date.now();
  const rev = await resolver.reveal(url);
  console.log(`reveal: ${rev.editions.length} edition(s) in ${Date.now() - t0}ms`);
  for (const e of rev.editions) {
    console.log(`  • ${e.label}`);
    console.log(`    tid=${e.titleId} fmt=${e.format} ver=${e.version} region=${e.region} size=${e.sizeText} pw=${e.password}`);
    for (const l of e.links) console.log(`    [${l.group}] ${l.host} -> ${l.href.slice(0, 100)}`);
  }
  const flat = rev.editions.flatMap((e) => e.links.map((l) => ({ ...l, edition: e.label })));
  const link = flat[index] || flat[0];
  if (!link) throw new Error("no links revealed");
  console.log(`\nresolving link ${index}: ${link.host} ${link.href}`);
  const t1 = Date.now();
  const res = await resolver.resolveMirrors(link.href);
  console.log(`mirrors in ${Date.now() - t1}ms, vault=${res.vaultUrl}`);
  console.log(`vault host: ${res.vaultHost || "?"}`);
  for (const g of res.groups || []) {
    for (const l of g.links) console.log(`  ${String(g.host).padEnd(12)} ${l.name} ${l.size || ""}  ${l.url}`);
  }
} catch (e) {
  console.error("FAILED:", e.message);
  process.exitCode = 1;
} finally {
  await resolver.close();
}
process.exit(process.exitCode || 0);
