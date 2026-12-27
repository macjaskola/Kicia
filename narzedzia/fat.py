#!/usr/bin/env python3
"""Robi partycję FAT16 z podanymi plikami. Nazwy tylko krótkie: do 8 liter, kropka, do 3 liter.
  fat.py WYNIK SEKTORY SEKTORY_PRZED  SCIEZKA_W_OBRAZIE=PLIK ..."""
import struct, sys
def main():
    cel, sekt, przed = sys.argv[1], int(sys.argv[2]), int(sys.argv[3])
    klaster = 4; kat = 512; fs = (sekt // klaster * 2 + 511) // 512		# sektory: klaster, wpisy katalogu głównego, jedna tablica FAT
    pocz = 1 + 2 * fs + kat * 32 // 512; ile = (sekt - pocz) // klaster
    assert 4085 <= ile < 65525, "zły rozmiar dla FAT16"
    fat = [0xfff8, 0xffff]; dane = bytearray(); drzewo = {}
    def zapisz(b):		# zwraca numer pierwszego klastra
        if not b: return 0
        n = (len(b) + klaster * 512 - 1) // (klaster * 512); p = len(fat)
        fat.extend(list(range(p + 1, p + n)) + [0xffff]); dane.extend(b + b"\0" * (n * klaster * 512 - len(b)))
        assert len(fat) - 2 <= ile, "pliki się nie mieszczą"
        return p
    def wpis(n, atr, kl, roz):
        a, _, e = n.partition(".") if n.strip(".") else (n, "", "")
        assert len(a) <= 8 and len(e) <= 3 and n == n.upper(), n
        return struct.pack("<8s3sBBBHHHHHHHI", a.encode().ljust(8), e.encode().ljust(3), atr, 0, 0, 0, 0x5c21, 0x5c21, 0, 0, 0x5c21, kl, roz)
    for a in sys.argv[4:]:
        s, p = a.split("=", 1); k = drzewo; *kt, n = s.split("/")
        for x in kt: k = k.setdefault(x, {})
        k[n] = open(p, "rb").read()
    def katalog(d, rodzic):	# katalog musi znać swój numer, więc rezerwuje klaster przed zawartością
        nr = len(fat); fat.append(0xffff); poz = len(dane); dane.extend(b"\0" * klaster * 512)
        b = wpis(".", 16, nr, 0) + wpis("..", 16, rodzic, 0) + tresc(d, nr); assert len(b) <= klaster * 512
        dane[poz:poz + len(b)] = b; return nr
    def tresc(d, nr): return b"".join(wpis(n, 16, katalog(v, nr), 0) if isinstance(v, dict) else wpis(n, 32, zapisz(v), len(v)) for n, v in d.items())
    glowny = struct.pack("<11sB20x", b"KICIA      ", 8) + tresc(drzewo, 0); assert len(glowny) <= kat * 32
    boot = struct.pack("<3s8sHBHBHHBHHHII", b"\xeb\x3c\x90", b"KICIA0.2", 512, klaster, 1, 2, kat, sekt if sekt < 65536 else 0, 0xf8, fs, 32, 64, przed, 0 if sekt < 65536 else sekt)
    boot += struct.pack("<BBBI11s8s", 0x80, 0, 0x29, 0x6b696369, b"KICIA      ", b"FAT16   "); boot = boot.ljust(510, b"\0") + b"\x55\xaa"
    t = struct.pack(f"<{len(fat)}H", *fat).ljust(fs * 512, b"\0")
    with open(cel, "wb") as f: f.write((boot + t + t + glowny.ljust(kat * 32, b"\0") + dane).ljust(sekt * 512, b"\0"))
main()
