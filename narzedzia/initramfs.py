#!/usr/bin/env python3
"""Pakuje pliki startowe systemu do formatu cpio "newc", który wypakowuje jądro.

  initramfs.py WYNIK KATALOG [KATALOG...] [--busybox PLIK] [--link SCIEZKA=CEL]
Katalogi nakładają się na siebie w podanej kolejności. --busybox dokłada /bin/busybox
i dowiązania dla wszystkich jego poleceń."""
import os, stat, sys

def main():
    args = sys.argv[1:]; out = args.pop(0); trees = []; bb = None; links = {}
    while args:
        a = args.pop(0)
        if a == "--busybox": bb = args.pop(0)
        elif a == "--link": k, v = args.pop(0).split("=", 1); links[k.lstrip("/")] = v
        else: trees.append(a)
    items = {}  # ścieżka -> (tryb, dane)
    for d in ("bin", "dev", "proc", "sys", "tmp", "root", "etc", "home", "var", "run"):
        items[d] = (0o41777 if d == "tmp" else 0o40755, b"")
    for t in trees:
        for r, ds, fs in os.walk(t):
            rel = os.path.relpath(r, t)
            for n in ds + fs:
                if n == ".DS_Store": continue
                p = os.path.join(r, n); k = os.path.normpath(os.path.join(rel, n)); st = os.lstat(p)
                if stat.S_ISLNK(st.st_mode): items[k] = (0o120777, os.readlink(p).encode())
                elif stat.S_ISDIR(st.st_mode): items.setdefault(k, (0o40755, b""))
                else: items[k] = (0o100755 if st.st_mode & 0o100 else 0o100644, open(p, "rb").read())
    if bb:
        data = open(bb, "rb").read(); items["bin/busybox"] = (0o104755, data)	# prawa właściciela potrzebne do su; do innych poleceń BusyBox sam je oddaje
        i = data.index(b"[\0[[\0")
        for n in data[i:data.index(b"\0\0", i)].split(b"\0"):
            items.setdefault("bin/" + n.decode(), (0o120777, b"/bin/busybox"))
    if "etc/shadow" in items: items["etc/shadow"] = (0o100600, items["etc/shadow"][1])	# hasła czyta tylko root
    for k, v in links.items(): items[k] = (0o120777, v.encode())
    with open(out, "wb") as f:
        def put(ino, name, mode, data):
            nm = name.encode() + b"\0"
            h = b"070701" + b"".join(b"%08X" % x for x in (ino, mode, 0, 0, 2 if stat.S_ISDIR(mode) else 1, 1798300800, len(data), 0, 0, 0, 0, len(nm), 0))
            b = h + nm; b += b"\0" * (-len(b) % 4) + data; f.write(b + b"\0" * (-len(b) % 4))
        for i, k in enumerate(sorted(items), 1): put(i, k, *items[k])
        put(0, "TRAILER!!!", 0, b"")
    print(f"{out}: {len(items)} plików, {os.path.getsize(out) // 1024} KB")
main()
