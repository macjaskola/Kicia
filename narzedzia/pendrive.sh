#!/bin/bash
# Robi pusty obraz pendrive'a: grafika/pendrive.img.gz. Potrzebne tylko wtedy, gdy zmienia się jego układ (brew install e2fsprogs).
#   sektory     0          tablica partycji
#            2048 - 32767  partycja 1 (15 MB): miejsce na jądro, żeby pendrive uruchamiał się sam
#           32768 - 129023 partycja 2 (47 MB): katalog domowy, linuksowy system plików ext3
set -euo pipefail
cd "$(dirname "$0")/.."; E=/opt/homebrew/opt/e2fsprogs/sbin; t=$(mktemp -d); trap 'rm -rf "$t"' EXIT
truncate -s 47m "$t/p2"
"$E/mke2fs" -q -t ext3 -b 4096 -I 256 -N 3072 -m 0 -J size=4 -O none,has_journal,filetype,sparse_super,large_file,extra_isize -L kicia-dom -E root_owner=0:0,lazy_itable_init=0 "$t/p2"
"$E/debugfs" -w -R 'rmdir lost+found' "$t/p2" 2>/dev/null
"$E/e2fsck" -fn "$t/p2" >/dev/null
python3 - "$t/p2" "${1:-grafika/pendrive.img.gz}" <<'P'
import gzip, struct, sys
p2 = open(sys.argv[1], 'rb').read(); img = bytearray(64 << 20)
czesc = lambda typ, od, ile: struct.pack('<B3sB3sII', 0, b'\xfe\xff\xff', typ, b'\xfe\xff\xff', od, ile)
img[446:478] = czesc(0xEF, 2048, 32768 - 2048) + czesc(0x83, 32768, len(p2) // 512); img[510:512] = b'\x55\xaa'
img[32768 * 512:32768 * 512 + len(p2)] = p2
open(sys.argv[2], 'wb').write(gzip.compress(bytes(img), 9, mtime=0))
P
