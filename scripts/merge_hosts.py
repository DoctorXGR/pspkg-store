# Merge data/hosts.json (uid key -> csv) into native/data/catalog.jsonl and the package copy.
# Run: python scripts/merge_hosts.py   (from pspkg-store root or anywhere)
import io, json, os, shutil

ROOT = r"E:\Vera\app\Vera\pspkg-store"
hosts = {}
hp = os.path.join(ROOT, "data", "hosts.json")
if os.path.exists(hp):
    hosts = json.load(io.open(hp, encoding="utf-8"))
out = []
n = 0
for line in io.open(os.path.join(ROOT, "native", "data", "catalog.jsonl"), encoding="utf-8"):
    line = line.strip()
    if not line:
        continue
    o = json.loads(line)
    key = ("ps4:" if o.get("p") == 1 else "ps5:") + str(o.get("id"))
    h = hosts.get(key, "")
    if h:
        o["h"] = h
        n += 1
    else:
        o.pop("h", None)
    out.append(json.dumps(o, ensure_ascii=False, separators=(",", ":")))
data = "\n".join(out) + "\n"
for d in [os.path.join(ROOT, "native", "data"), os.path.join(ROOT, "native", "package", "PPSA99423")]:
    if os.path.isdir(d):
        io.open(os.path.join(d, "catalog.jsonl"), "w", encoding="utf-8", newline="\n").write(data)
print("merged hosts for", n, "games into catalog.jsonl")
