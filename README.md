# pspkg — store (PS4 + PS5)

> **v0.5.0 (2026-12-23):** only **AkiraBox, DataNodes and Vikingfile** are kept — 1fichier/OneFile,
> Mocha, FileKeeper, Gofile, Buzzheavier, Yandex and Filecrypt links are removed everywhere
> (console service, PC resolver and storefront). Downloads fall through to the next kept host when
> one fails (503 SlowDown), stale pspkg verification refreshes itself, and games now show which
> kept hosts they are available on. The console app and the web storefront both have a new look.
> See `release-notes-0.5.0.md`. The older sections below describe the earlier six-host build.


A store for PS4 and PS5 games sourced from **pspkg.com**: a catalogue of the
whole site (PS5 + PS4), a storefront on the LAN, and the download chain worked
end to end — including the parts pspkg hides behind Cloudflare Turnstile.

It is the sibling of `switch-store` (Action Man, PPSA99422) and `ps5-store`
(romslab → BlackBox catalogue). Same house style: zero-dependency Node 22+,
couple of plain files, no build step.

```
 pspkg.com /ps5|ps4 games-list ──► catalogue (6,906 games) ──► storefront (:8802)
                                            │
                    reveal  ──► download page (Turnstile)  ──► editions + download.php links
                    resolve ──► download.php (Continue → Download) ──► link-vault.org (Turnstile)
                            ──► mirrors: AkiraBox · DataNodes · Vikingfile  (only these three are kept)
                    host    ──► direct URL (filekeeper server-side · vikingfile/datanodes in the browser)
                    install ──► PS5Upload engine (127.0.0.1:19113) ──► console installer
```

## What is verified (live, this machine)

- **Catalogue: 6,906 games — PS5 1,268, PS4 5,638 — 0 errors.**
  Source: the two `psx-games-list` pages (one request each, every game link),
  then each game's page (JSON-LD + info grid + stats + gallery, full
  description from `.description-content`) and its download page (edition
  headers → title id / format / version / region / uploader).
  Full crawl: 6,839 games × 2 pages in 884 s (~7.7 games/s, concurrency 6),
  resumable — rerun skips anything already fetched.
- **Title ids:** 3,785 of 6,906 games have one, read from the edition labels
  (`PPSA#####` / `CUSA#####`, e.g. `BP 4.4+ - PPSA38500 FPKG - (v01.003.001) - Pippo`,
  `CUSA07843 – USA (v1.02)`). Format from the label: FPKG 465, PKG 294,
  EXFAT 32, DUMP 168; PS4 labels usually carry only the id + region + version.
- **Reveal (Turnstile) — live**: hidden browser opens the download page, the
  widget passes in ~6 s, the editions come back with region / size / password /
  notes and every `download.php?game_id=&edition_id=&link_id=` link, grouped
  (`Game`, `DLCs`, `Pro Fix`, `original files` …).
- **Link-vault — live**: `Continue → waiting 5 s → Download` on the download.php
  page is what the server accepts; it navigates to `link-vault.org/c/<slug>#<Host>`,
  Cloudflare passes, the vault Turnstile is rendered by us, `POST
  /api/container/<slug>/links` returns the mirror groups (6 hosts for
  CODENAMEVI: DataNodes, FileKeeper, Vikingfile, Akirabox, Gofile,
  FuckingFast/Buzzheavier, with size + status).
- **Host resolution — all six mirror hosts**:
  - `filekeeper.net` — server-side, no browser (countdown page → `op=download2
    &down_direct=1` → signed `edge01.fetchio.cc` URL), ~6 s
  - `vikingfile.com/f/<id>` — hidden browser, `#download-link` appears after
    its "Generating download link" check → `vikingfile.com/d/<h>/<name>` which
    302s to a signed S3 URL (HEAD answers 403 — use the engine's `proxy_link`)
  - `datanodes.to/<id>/<name>` — hidden browser (step-1 form → Turnstile →
    free-download click → `X-Dn-Dl` JSON answer), ~15 s
  - `akirabox.to/<id>/file` — hidden browser; the page's own API call fills the
    Download button with `https://akirabox.com/download/e1.…/<name>.7z` (the
    direct link answers 206 only with a Referer of the akirabox page)
  - `gofile.io/d/<code>` — API: `POST /accounts` → `GET /contents/<code>` with
    `X-Website-Token` + `Authorization: Bearer <token>` → each child's `link`
    (browser page capture as fallback)
  - `buzzheavier.com/<id>` — hidden browser; the page has
    `hx-get="/<id>/download?t=…"` which answers 204 + `HX-Redirect` = signed
    `ts.buzzheavier.com/d/…` URL
- **Names fixed**: pspkg's game pages carry a slug-ish `<h1>` for most games
  ("tss", "kxtbp", "gt7"…); the games-list rows have the real display names
  (`<span class="gl-t">`). `scripts/fix_names.mjs` repaired 6,703 titles in
  `data/catalog.json` (0 conflicts, 1 dead stub removed) and the crawler now
  keeps the list names. `data/listnames.json` caches the list names.
- **Storefront** (`/`): 6,906 cards (covers hotlinked from `img.pspkg.com`,
  platform badge, title id, downloads, rating), search, All/PS5/PS4, five
  sorts, game modal (info grid, description, editions, reveal button, per-link
  "Get mirrors", per-mirror "resolve direct", copy, "Send to PS5").
- **Selftest:** `node scripts/selftest.mjs --live` → all checks pass
  (status, filters, search, game detail, 404, bad-link 400, static, live reveal
  + live mirror resolve).

## Native PS5 app

The on-console app lives in `native/` (title PPSA99423, **pspkg**): it bundles
`pspkgd.elf` (the same download chain, driven with the in-app WebBrowserDialog
+ memory capture), downloads on the console, unpacks `.7z/.rar/.zip` archives
with libarchive and installs through PS5Upload's on-console installer daemon
(`ps5upload-installer.elf`, bundled, sent via the console ELF loader when
`:9115` is not running). It also has an on-console catalogue refresh (R3 in the
app / `POST /api/catalog/refresh` via the service): the games-list pages are
read from the dialog's renderer memory, slug-ish titles are repaired and new
games appended to `catalog.jsonl`. See `native/README.md`.

The console app self-updates from GitHub: **v0.4.0** added the same auto-update
flow as Action Man (switch-store). `pspkgd` checks
`github.com/DoctorXGR/pspkg-store` releases on boot and every 15 minutes, the
app shows a Software Update prompt with the release notes (Cross = download +
install, Circle = later), the service downloads `PspkgStore-PPSA99423-vX.zip`
and stages `PPSA99423/` under `/data/pspkgstore/update/stage`, then the app
streams `updater.elf` to the ELF loader; the updater stops pspkgd, closes the
app, swaps the package into `/data/homebrew/PPSA99423` and relaunches it.
Releases: <https://github.com/DoctorXGR/pspkg-store/releases>.

## Fixes after the first console test (2026-12-23)

- **Game sizes**: the game page info grid's `Size` field is now parsed
  (`lib/pspkg.mjs`), stored in `catalog.json` (`size`), carried in the console
  `catalog.jsonl` (`sz`) and returned by the service `/api/game` (`size` per
  game + per option). PS4 pages carry it (~2,168 games); PS5 pages do not list
  a size, so those stay empty. `scripts/fetch_sizes.mjs` filled the field for
  the whole catalogue without a re-crawl (resumable, own browser profile).
- **No raw URLs in the UI**: the game detail download-option rows, the job
  panel and the Downloads rows used to append the download URL / signed link;
  they now show the game Size (or nothing when unknown) instead.
- **Filecrypt links**: some PS4 `download.php` links resolve to a
  `filecrypt.cc/Container/…` captcha container. The console service now
  detects that, skips the link and tries the next captured link of the edition
  (7 Days to Die: Viki→Filecrypt skipped → Akira direct host). If every link is
  Filecrypt it fails immediately with a clear message instead of waiting on the
  dialog. The PC resolver detects direct-host hops (vikingfile/akirabox/…) and
  best-effort solves Filecrypt's Cutcaptcha checkbox PoW (it needs a trusted
  click so the hidden window is moved on-screen for the click; if Filecrypt
  escalates to its jigsaw-puzzle captcha it reports that a manual solve is
  needed).

## What is NOT done

- **PC handoff to PS5Upload engine is still untested** here: `POST /api/install`
  on the *PC store* → PS5Upload engine (127.0.0.1:19113,
  `{ps5_addr, source:{url}, options:{proxy_link:true}}`) was written from the
  engine's OpenAPI but the engine was not running during the build. On the
  console the equivalent handoff IS tested (installer daemon :9115).
- **Archive install only on the console**: the PC store still leaves `.7z`
  files as downloads (e.g. CODENAMEVI's `CODENAME-VICE-Compressed.7z`); the
  console app unpacks and installs them.
- **On-console refresh adds new games with name + slug only** — no cover or
  edition metadata until their pages are visited (download works through the
  normal reveal flow).
- **Turnstile is flaky by nature.** Fresh browser profiles sometimes never get
  a token from a widget. Retries are built in (reveal: 3 rounds; vikingfile:
  up to 4 × 25 s; datanodes: 3 rounds; vault: reload on stale clearance), but
  a reveal or resolve can take 10–90 s. A run that fails says why.

## Run it

```
PS5Store.bat            (or: node server.mjs)
```

It prints:

```
  storefront   http://127.0.0.1:8802
  on the LAN   http://192.168.137.1:8802     ← the hotspot address the PS5 reaches
  catalogue    6906 games (PS5 1268 / PS4 5638)
  PS5          192.168.137.133  engine http://127.0.0.1:19113
```

Port 8802 (8801 is ps5-store, 8799 switch-store, 8787/8788 artex).

**Refresh catalogue** in the UI starts a background crawl (or
`node scripts/crawl-bg.mjs --concurrency 6` → log `data/crawl.log`; foreground:
`node scripts/scrape.mjs [--platform ps5|ps4] [--limit N]`). It is resumable and
picks up new games; the full crawl took ~15 min.

Settings (`data/settings.json`): `port`, `host`, `storeName`, `ps5_addr`,
`engine`, `proxyLink`, `browserPort`. Editable from the API
(`POST /api/settings`) or in the file.

## How the gates are passed (and why it is built this way)

1. **Cloudflare fronts the whole site.** `cf_clearance` harvested from the
   browser worked for plain `fetch` for a handful of requests and then got
   challenged again. So the crawler never uses plain Node fetch for pspkg:
   `PspkgSource` keeps one cleared browser tab (`lib/browser.mjs`, hidden Edge
   over CDP) and fetches every page **inside that tab** with
   `fetch(url, {credentials:'include'})` — same cookies, same TLS fingerprint,
   same connection pool. 6,839 games × 2 pages with 0 errors.
2. **The download page's Turnstile** is passed by the same kind of hidden
   browser (separate `Browser` on `browserPort+1`, own profile, so navigation
   never disturbs the crawler tab). `reveal()` waits for the gates to be
   replaced by the revealed HTML (interactive widgets get a click on the
   Turnstile iframe, after a ≥5 s grace — clicking too early resets it).
3. **`download.php`** — a hand-rolled `fetch` of `dl_action=resolve` gets
   pspkg's 403 page. The page's own flow is accepted: click Continue, wait for
   the Download button (5 s countdown), click it, and follow the navigation to
   `link-vault.org`.
4. **link-vault** is a Next.js page whose own React sometimes never renders
   the widget. `_vaultMirrors` reads `turnstileSiteKey` + `accessToken` out of
   the RSC payload, injects `challenges.cloudflare.com/turnstile/v0/api.js` if
   needed, calls `turnstile.render()` itself, and POSTs the token with the
   access token to `/api/container/<slug>/links`.

pspkg's robots.txt disallows `/*/download-`, `/api/` and search/filter URLs and
the download page carries a "do not help bypass" comment; its mobile API even
answers `X-Notice: Private API — automated or third-party access is not
authorized`. This store ignores the site's wishes on that point because you
asked for it — it is written to be gentle about it: 6 concurrent requests for
the crawl, no hammering, retries with backoff, nothing uploaded anywhere.

## Layout

```
server.mjs            HTTP: static storefront + /api/*   (port 8802)
lib/browser.mjs       hidden Edge/Chrome over CDP (ensure/connect/attach, eval, navigate, click, waitFor, waitTurnstile, cookies)
lib/pspkg.mjs         parsers (game list, game page, download page, edition label) + PspkgSource (cleared-tab fetch)
lib/crawl.mjs         crawler: enumerate → game page → download page, resumable
lib/store.mjs         catalogue collection (key "<platform>:<id>"), query, card shape
lib/resolver.mjs      reveal() → download.php flow → link-vault mirrors
lib/hosts.mjs         filekeeper (server-side) · vikingfile/datanodes (browser) · dispatch
lib/install.mjs       PS5Upload engine handoff: install url/console path, job status, stop
lib/config.mjs        settings + paths
scripts/scrape.mjs    headless crawl           scripts/crawl-bg.mjs   detached crawl (data/crawl.log)
scripts/serve-bg.mjs  detached server         scripts/try-resolve.mjs  one game through reveal+mirrors
scripts/selftest.mjs  spawns the server and checks every route (+ --live)
scripts/fix_names.mjs repairs slug-ish titles from the games-list rows (data/listnames.json cache)
native/               PS5 app (pspkg, PPSA99423) + pspkgd.elf service (see native/README.md)
web/                  index.html · app.js · style.css
data/catalog.json     the catalogue (≈12 MB)  data/settings.json  data/cache/reveal-*.json  data/crawl.log  data/server.log
```

## API

```
GET  /api/store/status                 count, byPlatform, builtAt, crawl state, engine alive?, lan URLs
GET  /api/store/catalog?q=&platform=&sort=&offset=&limit=   cards
GET  /api/store/game/<key>             full entry (+ revealed if one is cached)   key = ps5:14552 | ps4:6657
POST /api/store/refresh                {platform?, limit?}   start a background crawl
POST /api/reveal                       {key}  → reveal the game's download page (Turnstile) → editions + links
POST /api/resolve                      {href} → download.php → link-vault → {vaultUrl, groups, mirrors}
POST /api/hosts/resolve                {url}  → {url: direct, how}   (filekeeper | vikingfile | datanodes)
POST /api/install                      {url, name?, titleId?, proxy?} | {consolePath}  → engine job
GET  /api/install/status?job=<id>      engine job status
POST /api/install/stop                 {job}
POST /api/settings                     {storeName?, ps5_addr?, engine?, proxyLink?}
```

`reveal` writes `data/cache/reveal-<key>.json` and folds revealed edition facts
(size, region, password, links) back into the catalogue. Mirror results are
cached 15 minutes in memory.

## Notes / gotchas

- `Browser.navigate`/`eval` need `ensure()` first (host resolvers do it
  themselves; the server's resolver browser is ensured by the resolver).
- The engine isn't running → the UI shows `engine: not running`; the
  "Send to PS5" button only appears after a direct URL resolves, and it fails
  with the engine's error until PS5Upload is up.
- Signed URLs expire (filekeeper edge, S3 presigned ~48 h, datanodes tunnel);
  resolve again — it's one click (mirror cache TTL 15 min).
- `img.pspkg.com` covers are hotlinked by the browser and load without
  Cloudflare clearance.
- Two hidden browsers live per server run (crawl tab + resolver tab) under
  `data/browser-profile` and `data/resolver-profile`; the server kills them on
  SIGINT/SIGTERM. If a server is hard-killed, a stale browser can linger on
  the CDP port and the next run will simply attach to it.
- pspkg data is whatever the site says: some titles are junk (`pcgotye`),
  covers are whatever `og:image`/`.gp-cover-img` holds, and a few games have no
  editions at all.
