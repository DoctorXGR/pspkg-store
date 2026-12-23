# Pspkg Store v0.5.0

**Only AkiraBox, DataNodes and Vikingfile. Downloads that actually fall through hosts, host badges on every game, and a new look for both the console app and the web storefront.**

## Host policy (1fichier removed)

- **Only three hosts are kept: AkiraBox, DataNodes and Vikingfile.** Everything else is removed from the console service, the PC store and the UI: 1fichier (`OneFile`), Mocha, FileKeeper, Gofile, Buzzheavier, DataVaults, Yandex, Filecrypt.
- `download.php` links that land on a removed host (e.g. `1fichier.com`) are skipped before any download starts, with the exact host named in the error when a game has nothing else.
- Link-vault mirror lists are filtered to the three kept hosts; the console and PC resolvers only keep AkiraBox / DataNodes / Vikingfile entries.
- pspkg button labels are classified (`Viki` → Vikingfile, `Akira`/`AKR` → AkiraBox, `Data` → DataNodes; `OneFile`/`Mocha`/`FileK`/`Filk`/`Sharer`/`Rootz`/`LetsU`/`DataV` are dropped before resolving). Candidates are tried in the order AkiraBox → DataNodes → unknown/MultiHost → Vikingfile.

## Download fixes (from the console reports)

- **Falls through hosts instead of failing.** If a host page gives no link or the download fails (e.g. Vikingfile's OVH S3 gateway answering `503 SlowDown`), the job tries the next kept host of that mirror list and then the next `download.php` button. Previously one bad host failed the whole job.
- **Stale verification recovers itself.** When pspkg bounced `download.php` back to the download page ("HTTP 200" failures in the logs), the job now re-opens the pspkg download page in the browser dialog once, captures fresh links and resolves the same link again.
- **Vikingfile timeouts cut from ~3 min to seconds.** A kept-provider URL whose 16-byte Range probe gets `503`/`429` (the S3 SlowDown) is accepted as a candidate instead of being rejected and re-scanned until the 180 s capture timed out.
- **Crash between link capture and download fixed.** The job thread's large scratch buffers now live on the heap (the console's worker-thread stack is tiny); a job no longer takes `pspkgd` down right after AkiraBox/Datanodes/Vikingfile gives its direct URL.
- **Removed hosts no longer linger in the mirror loop.** FileKeeper/Buzzheavier/Gofile server-side branches are unreachable; only the three kept hosts are tried.

## Host badges on games

- When a game's download page is revealed, the service records which kept hosts it offers (`h` field in `catalog.jsonl`, e.g. `akirabox,vikingfile`) and persists it.
- `/api/game` returns `hosts` and `/api/catalog` items carry `hosts`, so the app shows **host chips on poster cards** (`AKIRA` `DATA` `VIKI`) and a **HOSTED ON** row on the game detail screen (full names).
- **41** of the most-downloaded games (out of 67 pspkg download pages checked) are pre-labelled in the bundled catalogue; the rest learn their hosts the first time a download page is revealed (`scripts/crawl-hosts.mjs` can label more, safe to rerun).
- The web storefront shows the same host chips on cards and in the game sheet, and only lists kept links (removed-host links are counted and hidden).

## New UI (no longer looks like Switch Store)

- **Console app:** left navigation rail (brand, STORE / LIBRARY / DOWNLOADS, categories, status) with an electric-lime + mint palette on forest black; 5 × 2 poster wall with cover-art tiles (platform + format chips top-right, host chips top-left, title/status on a bottom scrim); redesigned game detail (framed poster, meta chips, HOSTED ON row, numbered edition rows with a lime DOWNLOAD pill, ABOUT THIS GAME block, live job panel with the host it is downloading from); restyled Library, Downloads, search keyboard and hints.
- **Web storefront:** left sidebar navigation + sort/refresh/status, big search header, 6-column poster wall with host chips, and a right-hand slide-over game sheet with edition cards, host-tagged link rows, kept-host mirror list and PS5 install status.
- New app/web versioning: app 0.5.0, service `pspkgd` 0.5.0, `param.json` 00.005.000.

## Also in this build (since v0.4.1)

- **Vikingfile auto-start.** JSON-escaped download URLs (`\/`, `\u0026`) from the AJAX answer are decoded by the browser-memory scanner, so the console download starts without pressing Download.
- **Swapped detail-screen buttons while downloading:** Square cancels the job, Circle opens Downloads (idle: Circle Back, Square Downloads).
- **New soundtrack:** procedural doomerwave loop (56 BPM A-minor, tape wow/flutter, hiss and vinyl crackle, heartbeat kick, arpeggio and echo) replaces the old chill pad.

## Verified on the console (192.168.137.133)

- App + service **0.5.0** booted, catalogue 6,907 games, update check up to date.
- **Dying Light Definitive Edition** (PS4, edition 31285) via the pspkg page: `Akira` button → `akirabox.to/.../file` → direct `us1.akirabox.com/...pkg` (12.0 GB) → download ran at ~430 KB/s, cancelled cleanly after ~46 MB with the partial file removed.
- **#KILLALLZOMBIES** (1fichier-only): link skipped, job failed immediately with `this link goes to 1fichier.com - only AkiraBox, DataNodes and Vikingfile are kept` (no hang, no 1fichier download).
- **Five Nights at Freddys Core Collection** (Filecrypt-only): links skipped, job failed with `the links are Filecrypt captcha containers the console cannot open`.
- New catalog, detail, search and download-panel screens verified by screenshot over the controller loop.
