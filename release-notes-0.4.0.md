# Pspkg Store v0.4.0

**First public release — with console auto-update built in.**

## Auto-update on the console

- `pspkgd` checks `github.com/DoctorXGR/pspkg-store` releases on boot and every 15 minutes (GitHub API, Atom feed and releases-page fallbacks, DoH-pinned when the console DNS cannot resolve GitHub).
- When a newer release is out the app opens a **Software Update** prompt with the release notes. Cross downloads and installs it; Circle skips it ("Later"). Nothing is downloaded until you confirm.
- On confirm the service downloads `PspkgStore-PPSA99423-vX.zip`, unpacks only `PPSA99423/` into `/data/pspkgstore/update/stage`, then the app streams `updater.elf` to the ELF loader (`:9021`). The updater stops pspkgd, closes the app, copies the new package over `/data/homebrew/PPSA99423` and relaunches it. Active downloads finish first.
- An announced release survives a service restart (`/data/pspkgstore/update/pending.json`).
- While porting the updater its service port was fixed to **34280** (the Action Man fork's 34279 was still in the file).

## On-console store

- 6,907-game pspkg catalogue bundled (`catalog.jsonl`: 1,269 PS5 / 5,638 PS4) with covers, sizes, title ids, formats and editions; covers cached under `/data/pspkgstore/covers/`.
- Download chain resolves on the console: pspkg download page in the in-app browser dialog, then `download.php`, link-vault and the mirror hosts (FileKeeper, Buzzheavier, Gofile, Vikingfile, DataNodes, Akirabox). Captured `download.php` links are tried smallest `link_id` first; Filecrypt captcha containers are skipped and the next link is used.
- libcurl download with pause / resume / cancel into `/data/pspkgstore/downloads/`.
- Archives (`.7z` / `.rar` / `.zip` / `.tar`) are unpacked with libarchive and installed through the bundled PS5Upload installer daemon (`installer.elf`, `:9115`); a bare `.pkg` is installed directly. Failed installs stay in Downloads and can be retried.
- R3 refreshes the catalogue on the console.
- Game detail, job panel and Downloads show the file **Size** instead of raw URLs.

## PC storefront

- `node server.mjs` (or `PS5Store.bat`) serves the web storefront on port 8802 with search, filters, reveal, mirror resolution and "Send to PS5" through PS5Upload.

**Install:** unzip, copy `PPSA99423/` into `/data/homebrew/` — see `INSTALL.txt`.

v0.3.0 had no working updater (stub endpoints), so install v0.4.0 manually once; every release from here on updates itself.
