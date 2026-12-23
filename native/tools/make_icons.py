#!/usr/bin/env python3
"""Build the pspkg app icon + top-bar brand mark from assets/pspkg-logo.webp.

Outputs:
  src/brand_pspkg.h            embedded 96x96 PNG (top bar mark + fallback)
  sce_sys/icon0.png            512x512 PS5 title icon
  package/PPSA99423/sce_sys/icon0.png  copy of the icon
Run from native/: python tools/make_icons.py
"""
from __future__ import annotations

import os
import sys
from PIL import Image, ImageDraw, ImageFilter

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SRC = os.path.join(ROOT, "assets", "pspkg-logo.webp")
BRAND_H = os.path.join(ROOT, "src", "brand_pspkg.h")
ICON = os.path.join(ROOT, "sce_sys", "icon0.png")
PKG_ICON = os.path.join(ROOT, "package", "PPSA99423", "sce_sys", "icon0.png")


def radial_bg(size: int, inner=(13, 27, 15, 255), outer=(4, 5, 6, 255)) -> Image.Image:
    bg = Image.new("RGBA", (size, size), outer)
    glow = Image.new("RGBA", (size, size), (0, 0, 0, 0))
    gd = ImageDraw.Draw(glow)
    cx = cy = size // 2
    for r in range(size // 2, 0, -4):
        t = 1.0 - r / (size / 2)
        a = int(150 * (t ** 2))
        col = (60, 220, 60, max(0, a // 3))
        gd.ellipse([cx - r, cy - r * 0.62, cx + r, cy + r * 0.62], fill=col)
    glow = glow.filter(ImageFilter.GaussianBlur(28))
    bg.alpha_composite(glow)
    # faint vertical vignette to keep the edges black like the console tiles
    vign = Image.new("L", (size, size), 0)
    vd = ImageDraw.Draw(vign)
    for y in range(size):
        d = abs(y - size / 2) / (size / 2)
        vd.line([(0, y), (size, y)], fill=int(110 * (d ** 2.2)))
    black = Image.new("RGBA", (size, size), (0, 0, 0, 255))
    black.putalpha(vign)
    bg.alpha_composite(black)
    return bg


def make_icon() -> Image.Image:
    logo = Image.open(SRC).convert("RGBA")
    size = 512
    bg = radial_bg(size)
    target_w = 476
    ratio = target_w / logo.width
    lw, lh = int(logo.width * ratio), int(logo.height * ratio)
    small = logo.resize((lw, lh), Image.LANCZOS)
    # soft green halo behind the dragon
    halo = Image.new("RGBA", (size, size), (0, 0, 0, 0))
    hd = ImageDraw.Draw(halo)
    hd.ellipse([size // 2 - 220, size // 2 - 150, size // 2 + 220, size // 2 + 150], fill=(60, 210, 60, 46))
    halo = halo.filter(ImageFilter.GaussianBlur(46))
    bg.alpha_composite(halo)
    x = (size - lw) // 2
    y = (size - lh) // 2
    bg.alpha_composite(small, (x, y))
    return bg.convert("RGB")


def make_brand() -> Image.Image:
    logo = Image.open(SRC).convert("RGBA")
    # the dragon head is the left ~208 px of the 560x209 logo
    side = logo.height
    crop = logo.crop((0, 0, side, side))
    # square canvas: the crop is already square; centre it on a dark disc-less tile
    return crop.resize((96, 96), Image.LANCZOS)


def embed_png(path: str, png_bytes: bytes) -> None:
    name = "brand_pspkg_png"
    out = ["// pspkg brand mark (embedded 96x96 PNG from assets/pspkg-logo.webp).",
           "// Drawn in the native app top bar; loaded once with ui_img_load().",
           "#pragma once",
           f"static const unsigned char {name}[] = {{"]
    step = 24
    for i in range(0, len(png_bytes), step):
        out.append(",".join(f"0x{b:02x}" for b in png_bytes[i:i + step]) + ",")
    out.append("};")
    out.append(f"static const unsigned int {name}_len = {len(png_bytes)}u;")
    with open(path, "w", newline="\n") as fh:
        fh.write("\n".join(out) + "\n")


def main() -> int:
    icon = make_icon()
    icon.save(ICON, "PNG", optimize=True)
    os.makedirs(os.path.dirname(PKG_ICON), exist_ok=True)
    icon.save(PKG_ICON, "PNG", optimize=True)

    brand = make_brand()
    preview = os.path.join(ROOT, "..", "..", "..", "..", "scratch", "pspkg-brand-preview.png")
    brand.save(preview, "PNG")
    import io
    buf = io.BytesIO()
    brand.save(buf, "PNG", optimize=True)
    embed_png(BRAND_H, buf.getvalue())
    print(f"icon0.png {icon.size} -> {ICON}")
    print(f"brand_pspkg.h {len(buf.getvalue())} bytes")
    return 0


if __name__ == "__main__":
    sys.exit(main())
