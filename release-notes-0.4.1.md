# Pspkg Store v0.4.1

**Fresh-install fix — the bundled store catalogue now loads on a clean console.**

## Fixes

- **No games on a fresh install.** On a console that had never run the store
  before, `pspkgd` looked for the catalogue only at `/data/pspkgstore/catalog.jsonl`
  and `/app0/catalog.jsonl`. The elfldr-spawned service does not see the title's
  `/app0` mount, so it booted with 0 games. It now also reads the bundled copy
  at `/data/homebrew/PPSA99423/catalog.jsonl`, and the app seeds
  `/data/pspkgstore/catalog.jsonl` from the package on first launch before the
  service starts.
- **R3 catalogue refresh on an empty catalogue.** When no catalogue was loaded,
  the refresh job wrote the first captured game through a NULL array and the
  service crashed — R3 looked like it did nothing. The refresh now allocates the
  catalogue array itself, so R3 builds the list even with no bundled catalogue.
