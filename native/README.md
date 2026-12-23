# pspkg — native PS5 console store (PPSA99423)

The on-console (PS5) half of the pspkg store: everything runs on the console,
no PC server. A native SDL app (title **PPSA99423**, "pspkg", dragon logo 
## v0.5.0 (2026-12-23)

- **Only AkiraBox, DataNodes and Vikingfile.** 1fichier/OneFile, Mocha, FileKeeper, Gofile,
  Buzzheavier, Yandex and Filecrypt links are skipped/removed. Mirror lists are filtered to the
  three kept hosts, ordered AkiraBox > DataNodes > Vikingfile, and a failed host/download falls
  through to the next kept host or next download.php button.
- **Recovery fixes:** stale pspkg verification re-opens the download page once; Range probes that
  get 503/429 from a kept file CDN (vikingfile OVH S3) keep the candidate instead of timing out;
  the job thread's scratch buffers moved to the heap (thread stack crash fix).
- **Host badges:** the service records kept hosts per game (`h` in catalog.jsonl) and returns them
  from `/api/game` and `/api/catalog`; the app shows host chips on posters and HOSTED ON on detail.
- **New UI:** left lime-accented rail, 5x2 poster wall, redesigned detail/About screen, job panel
  showing the host in use, restyled Library/Downloads/search.

from
pspkg.com/icon.webp) plus a payload service **pspkgd.elf** (auto-started by the
app through elfldr on :9021) that serves the 6,906-game pspkg catalogue,
resolves every download link on the console with the in-app browser dialog +
browser-memory capture (the Orbit Store / BlackBox technique), downloads the
file, unpacks it when it is an archive and hands it to the PS5 installer.

## Flow (verified on the console, 2026-12-23)

1. App opens → starts `pspkgd.elf` from `/app0` (ELF loader) → catalogue
   (`/data/pspkgstore/catalog.jsonl`, 6,906 games, 1,269 PS5 / 5,638 PS4),
   covers cached under `/data/pspkgstore/covers/`.
2. Game detail → Cross on an edition → `POST /api/download`
   (`url` = pspkg download page, `filename` = edition id).
3. **Browser stage #1**: the app opens the in-app WebBrowserDialog on
   `https://pspkg.com/ps5/download-<slug>-<id>.html`; the console's WebKit
   passes Cloudflare/Turnstile itself, pspkg's page script reveals the
   `download.php?game_id=&edition_id=&link_id=` buttons and the service
   captures them from the WebKit network-process memory.
   Picked link = smallest `link_id` of the wanted edition (Game group, first
   host button).
4. **download.php** (plain HTTP, no browser): the service reads the dialog's
   cookies from the WebKit cookie DB (`webkit/common_dialog/webbrowser/
   NKCookie.jar.db`, expiry in ms), GETs download.php, parses `CSRF_TOKEN`,
   waits out the page's 5 s countdown (~7.6 s), then POSTs
   `csrf=…&dl_action=resolve` and gets the link-vault URL — or, for PS4 links,
   straight a file-host page (e.g. `akirabox.to/<id>/file`).
5. **Mirror list**: if the resolve landed on link-vault, dialog opens the
   vault page, Turnstile passes, mirror host pages are captured from memory
   (static/junk URLs filtered out). If it landed directly on a host page that
   page is the only mirror. Mirrors are tried in preference order until one
   resolves:
   - `filekeeper` — server-side GET chain (302 → `/download` with the
     `file_code` cookie kept manually — its `expires` is in the past — then
     countdown → `op=download2&down_direct=1` → 302 signed `edge01.fetchio.cc`).
   - `buzzheavier` — dialog loads the page (session cookies), then server-side
     `hx-get="/<id>/download?t=…"` with `HX-Request: true` → 204 +
     `HX-Redirect` = signed `ts.buzzheavier.com/d/…` URL.
   - `gofile` — after the dialog loaded the page (accountToken cookie in the
     browser DB), server-side `api.gofile.io/contents/<code>` with
     `X-Website-Token` + `Authorization: Bearer <accountToken>` → the child
     file's `link`; memory capture as fallback.
   - `vikingfile` / `datanodes` / `akirabox` — dialog opens the host page;
     the generated direct URL is captured from memory and validated with a
     16-byte Range probe (with the page URL as Referer — akirabox needs it).
6. **Download** on the console with libcurl Range resume into
   `/data/pspkgstore/downloads/` (pause/resume/cancel supported).
7. **Install handoff** (`job_install_file`), automatic after the download:
   - bare `.pkg` → installed as-is;
   - archive (`.7z` / `.rar` / `.zip` / `.tar`… libarchive) → unpacked into
     `/data/pspkgstore/extract/job<id>/` (progress on the job as
     `extracting`), the archive is deleted to win the space back, every
     `.pkg` found is installed largest first (base game before add-ons);
   - install goes through **PS5Upload's installer daemon**
     (`ps5upload-installer.elf`, TCP `:9115`, JSON lines:
     `{"op":"hello"}`, `{"op":"install","path":"/data/…/x.pkg","name_hint":
     "<title>","card_name":"<title>","wait_s":N}`, `{"op":"job","job":"<id>"}`).
     The bundled copy (`/app0/installer.elf`, v1.6.5) is sent to the console
     ELF loader on :9021 when :9115 does not answer hello; the daemon serves
     the file to Sony's installer over its own 127.0.0.1 HTTP listener, and
     `bytes_served/total` is shown as the `installing` progress.
   - installed files are removed from the extract/downloads folder; a failed
     install leaves the file in `/data/pspkgstore/downloads` so the Downloads
     screen can retry it (Cross on a failed row → `POST /api/install`).
8. **On-console catalogue refresh** (`POST /api/catalog/refresh`, R3 in the
   app): the refresh job opens both games-list pages in the browser dialog
   (WebKit passes Cloudflare), captures the list rows from renderer memory
   (`capture_games_list`: `href="/ps5/slug-123.html"` +
   `<span class="gl-t">Real Name</span>`), repairs any slug-ish title from the
   list name, appends games that are new, rewrites `catalog.jsonl` and reloads
   nothing (catalogue lives in memory; saved file replaces the old one).
   The app follows the refresh job like any download (it adopts it from
   `/api/status`'s `crawlJobId` even when it was started from the API).

## Auto-update (added 0.4.0)

Ported from Action Man (switch-store) and verified end to end on the console:

- `pspkgd` checks `https://api.github.com/repos/DoctorXGR/pspkg-store/releases/latest`
  at boot (+15 s) and every 15 min, with Atom feed and releases-page fallbacks
  and DoH-pinned retries when the console DNS cannot resolve GitHub. It never
  downloads anything on its own — a newer release is announced through
  `/api/status` (`updateState=available`, `updateVersion`, `updateNotes`, …)
  and saved to `/data/pspkgstore/update/pending.json` so the announcement
  survives a service restart.
- The app opens the Software Update prompt with the release notes (Cross =
  download & install, Circle = Later). `POST /api/update/install` downloads the
  `PspkgStore-PPSA99423-*.zip` asset to `/data/pspkgstore/update/latest.zip`
  (3 attempts), `extract_update_zip` unpacks only `PPSA99423/` into
  `update/stage/PPSA99423/` (zip-slip checked), writes `stage/ready` +
  `stage/notes.txt` and reports `updateState=ready`.
- When the user confirmed and no download/install job is running, the app
  streams `updater.elf` (preferring the staged release's copy) to the ELF
  loader on `:9021`. The updater POSTs `/api/shutdown` to pspkgd on
  **:34280**, kills PPSA99423, copies the staged tree over
  `/data/homebrew/PPSA99423`, writes `update/applied` and relaunches the
  title. The new pspkgd cleans the stage when `stage/ready <= SVC_VERSION`.
- `update.conf` (`api=<url>` / `api=off` / `atom=off` / `web=off`) points a
  build at a local test feed; `POST /api/update/check` forces a check,
  `GET /api/update/status` returns the snapshot.
- Service API additions: `/api/update/status`, `/api/update/check` (POST),
  `/api/update/install` (POST), plus `updateState/updateVersion/updateMessage/
  updateNotes/updateGot/updateTotal` in `/api/status`.

## Changed 2026-12-23 (second pass)

- **Sizes instead of URLs**: game detail options, job panel and Downloads rows
  show the game Size (from the catalogue `sz` field, scraped from the pspkg
  game page `Size` info row) instead of the pspkg link / signed URL.
- **Link fallback**: captured `download.php` links of the wanted edition are
  tried smallest `link_id` first; a link that resolves to a Filecrypt captcha
  container (`filecrypt.cc/...`) is skipped at once and the next link is tried.
  Only when all links are Filecrypt does the job fail (clear error, no 120 s
  dialog wait).

## Fixed in this stage (2026-12-23)

- **Titles**: 6,703 games had slug-ish titles ("tss", "kxtbp", "gt7"…) because
  pspkg's game page `<h1>` is the slug for most games. The games-list rows
  carry the real display names (`<span class="gl-t">`), so the PC catalogue was
  repaired (`scripts/fix_names.mjs`, list names → 6,703 titles fixed, the one
  dead stub `ps4:3233` removed) and `lib/pspkg.mjs` + `lib/crawl.mjs` now read
  and keep those list names. The console refresh repairs from the same source.
- **Brand**: app renamed to **pspkg** (`param.json` titleName, window title,
  UI strings, logs), icon0 rebuilt from the pspkg.com dragon logo
  (`assets/pspkg-logo.webp` → `tools/make_icons.py` → `sce_sys/icon0.png` +
  embedded top-bar mark `src/brand_pspkg.h`), accent colour switched from
  orange to dragon green.
- **Mirrors**: akirabox / gofile / buzzheavier resolve now (console and PC
  store `lib/hosts.mjs`); mirrors are tried in order until one works; PS4
  resolves landing on a host page skip link-vault.
- **Catalogue metadata**: catalogue cards showed "In Eglantine" for every game
  (`ready` was hard-coded 1) and library/downloads texts still named the old
  app — both fixed.

## Known limits (honest)

- Games added by an on-console refresh have their name + slug only: no cover
  and no edition list until their pages are visited (their download page is
  resolved by the normal flow when picked: "Download (all editions)" picks the
  first host button of the Game group). Covers show the initial-letter
  placeholder until then.
- Turnstile on pspkg is flaky: a reveal can take 20–90 s and occasionally
  fails ("did not reveal its download links") — press Cross again. The refresh
  capture fails cleanly the same way; retry R3.
- Split packages (`.pkg.0` + `.pkg.1`) / folder dumps from an archive are not
  installed (the installer daemon only takes one `.pkg` path at a time).

## Build & deploy

```
WSL:   bash native/build-service.sh     # pspkgd.elf + updater.elf -> package/PPSA99423
       bash native/build.sh             # eboot.bin (eboot.elf signed)    -> package/PPSA99423
       node  native/tools/build_catalog.mjs   # catalog.jsonl (package + data)
Windows:
       python native\tools\make_icons.py    # icon0.png + src/brand_pspkg.h (only when the logo changes)
       powershell -File native\tools\deploy.ps1 -Host_ 192.168.137.133 ^
           -PackageDir E:\Vera\app\Vera\pspkg-store\native\package\PPSA99423 ^
           -RemoteRoot /data/homebrew/PPSA99423
       FTP catalog.jsonl -> /data/pspkgstore/catalog.jsonl   (tools\ftpput.ps1)
       payload-send.cjs 192.168.137.133 9021 build/ps5launch-99423.elf
```

Deploy order that works: kill the app (`ps5kill.elf` over :9021) → shut the
service down (`POST http://192.168.137.133:34280/api/shutdown` — the app
restarts it from `/app0`) → FTP upload → launch. Redeploying only the service
needs just the shutdown (the running app starts the new `pspkgd.elf` from
`/app0`); a service-only change with the same version number is NOT picked up
while the old service process is still alive — shut it down after uploading.

The installer daemon `ps5upload-installer.elf` (223 KB, v1.6.5) is bundled at
`package/PPSA99423/installer.elf` (copy kept at `tools/ps5upload-installer.elf`);
it comes from github.com/phantomptr/ps5upload (payload/installer).

Autotest hook: `/data/pspkgstore.conf` with `autotest=<download page url>|
<edition id>` makes the app start a `test_capture` job on boot (used to test
the chain without a controller).

Service API (loopback `:34280`, LAN-reachable): `/api/status` (now includes
`crawlJobId`), `/api/categories`, `/api/catalog?cat=&sort=&offset=&limit=&q=`,
`/api/game/<uid>`, `/api/cover/<uid>`, `/api/download`, `/api/test_capture`,
`/api/job/<id>`, `/api/jobs`, `/api/job/<id>/opened`, `/api/cancel|pause|resume/<id>`,
`/api/install` (`{name}` or `{job}`), `/api/catalog/refresh`,
`/api/library`, `/api/library/delete`, `/api/shutdown`,
debug: `/api/debug/env`, `/api/debug/dns?host=`, `/api/debug/cookies?host=`.

## Console facts worth keeping

- Browser UA (in-app WebBrowserDialog): `Mozilla/5.0 (PlayStation; PlayStation
  5/13.60) AppleWebKit/605.1.15 (KHTML, like Gecko) Version/17.0
  Safari/605.1.15` (read from browser memory by the capture scanner).
- Browser memory scan works on FW 13.60 with the current jailbreak
  (`kernel_proc_copyout`). The dialog is several processes: the **network
  process** (`SceNKNetworkProcess`) holds responses/requests, the **UI process**
  (`SceNKUIProcess`) holds the page DOM — the games-list capture scans both
  (`scan_loop(..., wide=1)`); the URL/links captures use the network process.
- pspkg's WebKit session has no `cf_clearance` cookie (Cloudflare lets WebKit
  through some other way), so plain libcurl gets a challenge page — do NOT
  fetch pspkg pages with libcurl; capture them from the dialog.
- Worker threads have a small default stack: keep big buffers heap-allocated
  (a ~50 KB `job_thread_main` frame killed the job thread on entry).
- `/api/shutdown` must `_exit(0)` after responding (main thread blocks in
  `accept()`).
- The dialog's cookie DB stores expiry in **milliseconds**; `file_code`
  Set-Cookie from FileKeeper has an expiry in the past (curl drops it) → keep
  and replay FK cookies manually.
- Akirabox direct URLs (`akirabox.com/download/e1.…`) answer 403 without a
  `Referer` of the akirabox page — the capture probe and download both send it.
