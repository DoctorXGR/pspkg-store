#!/usr/bin/env python3
"""Sync sce_sys/param.json contentVersion from native/package.json.

PS5 contentVersion is NN.NNN.NNN and both the console and the homebrew
catalog compare it to detect updates, so it must go up on every release.
package.json's X.Y.Z version maps straight onto it:  0.1.0 -> 00.001.000

Writes the source copy (native/sce_sys/param.json) and the build package copy
(native/package/PPSA99423/sce_sys/param.json).
"""
from __future__ import annotations

import json
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SRC = ROOT / "sce_sys" / "param.json"
PKG = ROOT / "package" / "PPSA99423" / "sce_sys" / "param.json"
TITLE_ID = "PPSA99423"


def content_version(version: str) -> str:
    m = re.fullmatch(r"(\d+)\.(\d+)\.(\d+)(?:[-+].*)?", version.strip())
    if not m:
        raise SystemExit(f"package.json version {version!r} is not X.Y.Z")
    major, minor, patch = (int(part) for part in m.groups())
    return f"{major:02d}.{minor:03d}.{patch:03d}"


def write(path: Path, text: str) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    with open(path, "w", encoding="utf-8", newline="") as fh:
        fh.write(text)


def main() -> int:
    pkg = json.loads((ROOT / "package.json").read_text(encoding="utf-8"))
    pkg_version = pkg["version"]
    want = content_version(pkg_version)

    if not SRC.is_file():
        raise SystemExit(f"missing {SRC.relative_to(ROOT)}")
    text = SRC.read_text(encoding="utf-8")
    try:
        param = json.loads(text)
    except json.JSONDecodeError as exc:
        raise SystemExit(f"{SRC.relative_to(ROOT)} is not valid JSON: {exc}")
    if param.get("titleId") != TITLE_ID:
        raise SystemExit(f"{SRC.relative_to(ROOT)} titleId is {param.get('titleId')!r}, expected {TITLE_ID}")

    old = param.get("contentVersion")
    updated, count = re.subn(
        r'("contentVersion"\s*:\s*")[^"]*(")',
        lambda m: m.group(1) + want + m.group(2),
        text,
        count=1,
    )
    if count != 1:
        raise SystemExit(f"{SRC.relative_to(ROOT)} has no contentVersion field")
    if json.loads(updated).get("contentVersion") != want:
        raise SystemExit("contentVersion update failed")

    if updated != text:
        write(SRC, updated)
        print(f"param.json: contentVersion {old} -> {want} (package.json {pkg_version})")
    else:
        print(f"param.json: contentVersion {want} (unchanged, package.json {pkg_version})")

    write(PKG, updated)
    print(f"package param.json written -> {PKG.relative_to(ROOT)}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
