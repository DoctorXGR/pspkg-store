import os, zipfile
ROOT = r"E:\Vera\app\Vera\pspkg-store"
PKG = os.path.join(ROOT, "native", "package", "PPSA99423")
INSTALL = os.path.join(ROOT, "dist", "INSTALL.txt")
OUT = os.path.join(ROOT, "dist", "PspkgStore-PPSA99423-v0.5.0.zip")
files = [
    ("PPSA99423/catalog.jsonl", os.path.join(PKG, "catalog.jsonl")),
    ("PPSA99423/eboot.bin", os.path.join(PKG, "eboot.bin")),
    ("PPSA99423/installer.elf", os.path.join(PKG, "installer.elf")),
    ("PPSA99423/pspkgd.elf", os.path.join(PKG, "pspkgd.elf")),
    ("PPSA99423/updater.elf", os.path.join(PKG, "updater.elf")),
    ("PPSA99423/sce_module/libc.prx", os.path.join(PKG, "sce_module", "libc.prx")),
    ("PPSA99423/sce_sys/icon0.png", os.path.join(PKG, "sce_sys", "icon0.png")),
    ("PPSA99423/sce_sys/param.json", os.path.join(PKG, "sce_sys", "param.json")),
]
with zipfile.ZipFile(OUT, "w", zipfile.ZIP_DEFLATED) as z:
    for arc, src in files:
        assert os.path.exists(src), src
        z.write(src, arc)
    z.write(INSTALL, "INSTALL.txt")
print("wrote", OUT, os.path.getsize(OUT))
with zipfile.ZipFile(OUT) as z:
    for i in z.infolist():
        print(" ", i.filename, i.file_size)
