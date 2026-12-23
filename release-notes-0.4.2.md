# Pspkg Store v0.4.2

**Vikingfile downloads start by themselves, swapped detail-screen buttons, and a new doomerwave soundtrack.**

## Changes

- **Vikingfile auto-start.** Hosts like Vikingfile deliver the download link in an AJAX JSON answer (`{"link":"https:\/\/vikingfile.com\/d\/..."}`), which used to be invisible to the browser-memory scanner because its slashes were JSON-escaped — so the Download button had to be pressed by hand. The scanner now finds and decodes JSON-escaped URLs (`\/` and `\u0026`) as well as plain ones, validates the link with the 16-byte Range probe, and the console download starts without touching the dialog.
- **Buttons swapped while downloading (game detail).** Circle now opens Downloads and Square cancels the active download job. With no active job, Circle stays Back and Square stays Downloads. Job panel text and hints updated.
- **New soundtrack.** Procedural doomerwave loop replaces the old chill pad: slow 56 BPM A-minor progression (Am – Fmaj7 – Cmaj7 – G), tape wow/flutter, muffled low-pass, cassette hiss and vinyl crackle, warm detuned pad, sub bass, soft heartbeat kick + brushed snare, sparse fading arpeggio and a lonely lead with long feedback echo. Still fully synthesised in the audio callback with no external files.

## Verified on the console (192.168.137.133)

- Service and app both report **0.4.2**; catalogue 6,907 games; update check says up to date.
- Autotest job for 7 Days to Die (edition 31372, Vikingfile mirror): page dialog → `download.php` → Vikingfile link captured from the JSON answer with no controller input; job entered `downloading` and transferred ~3.8 MB before cancellation; partial file cleaned up.
