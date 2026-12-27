#!/bin/bash
# Buduje jądro Kicia. Użycie:
#   ./zbuduj.sh              zbuduj jądro (wynik/kicia.img)
#   ./zbuduj.sh wszystko    zbuduj jądro, programy, aplikację Kicia.app i pendrive, który startuje sam
#   ./zbuduj.sh gdzie ADRES  pokaż, która linia kodu leży pod adresem z komunikatu o błędzie
# Zmienna WYNIK pozwala budować do innego folderu, a APKA wskazuje, gdzie położyć Kicia.app.
set -euo pipefail
cd "$(dirname "$0")"
B=/opt/homebrew/opt/aarch64-elf-binutils/bin/aarch64-elf-
W=${WYNIK:-wynik}; mkdir -p "$W/o"
if [ "${1:-}" = gdzie ]; then shift; exec "${B}addr2line" -pfiae "$W/kicia.elf" "$@"; fi
FL="--target=aarch64-unknown-none-elf -std=gnu11 -O2 -g -ffreestanding -fno-builtin -fno-stack-protector -fno-pic -mcmodel=small
 -mgeneral-regs-only -mstrict-align -fno-omit-frame-pointer -fno-common -fwrapv -fno-strict-aliasing -fno-delete-null-pointer-checks
 -Wall -Wextra -Wno-unused-parameter -Wno-sign-compare -Wno-deprecated-non-prototype -Werror=implicit-function-declaration -Werror=return-type -Ijadro"
pids=(); objs=()
for f in jadro/*.c jadro/*.S; do
  o="$W/o/$(basename "$f").o"; objs+=("$o")
  nowe=0; [ -f "$o" ] || nowe=1
  if [ $nowe = 0 ]; then for h in "$f" jadro/*.h jadro/*.def zbuduj.sh; do [ "$h" -nt "$o" ] && nowe=1; done; fi
  if [ $nowe = 1 ]; then rm -f "$o"; clang $FL -c "$f" -o "$o" & pids+=($!); fi
done
ok=1; for p in ${pids[@]+"${pids[@]}"}; do wait "$p" || ok=0; done
[ $ok = 1 ] || { echo "Nie udało się skompilować."; exit 1; }
# Łączymy dwa razy: z pierwszego wyniku bierzemy nazwy funkcji i wkładamy je do jądra, żeby umiało
# powiedzieć, w której funkcji coś się zepsuło.
polacz() { "${B}ld" -nostdlib -z max-page-size=4096 --no-warn-rwx-segments -T jadro/link.ld -o "$1" "${objs[@]}" "$W/o/nazwy.o"; }
funkcje() { "${B}nm" -n "$1" | awk '$2 ~ /^[tT]$/ && $3 !~ /^[$_.]/ { print $1, $3 }'; }
nazwy() { awk 'BEGIN { print ".section .nazwy, \"a\"\n.balign 8\n.globl ksyms, nksyms, ksym_names\nksyms:" }
  { print ".word 0x" $1 " - 0xffffff8040200000, " o + 0; o += length($2) + 1; n[NR] = $2 }
  END { print "nksyms: .word " NR "\nksym_names:"; for (i = 1; i <= NR; i++) print ".asciz \"" n[i] "\"" }' > "$W/o/nazwy.S"
  clang --target=aarch64-unknown-none-elf -c "$W/o/nazwy.S" -o "$W/o/nazwy.o"; }
nazwy < /dev/null; polacz "$W/o/bez-nazw.elf"; funkcje "$W/o/bez-nazw.elf" > "$W/o/nazwy.txt"
nazwy < "$W/o/nazwy.txt"; polacz "$W/kicia.elf"
funkcje "$W/kicia.elf" | cmp -s - "$W/o/nazwy.txt" || { echo "Nazwy funkcji nie zgadzają się z kodem."; exit 1; }
"${B}objcopy" -O binary "$W/kicia.elf" "$W/kicia.img"
echo "Gotowe: $W/kicia.img ($(( $(stat -f %z "$W/kicia.img") / 1024 )) KB)"
[ "${1:-}" = wszystko ] || exit 0

# Nasze małe programy (bez żadnej zewnętrznej biblioteki)
mkdir -p "$W/korzen/bin"
UF="--target=aarch64-unknown-none-elf -std=gnu11 -O2 -ffreestanding -fno-builtin -fno-stack-protector -fno-pic -Wall -Wno-unused -Wno-infinite-recursion -Iprogramy"
clang $UF -c programy/mini.c -o "$W/o/mini.o"
for f in programy/*.c; do
  n=$(basename "$f" .c); [ "$n" = mini ] && continue
  clang $UF -c "$f" -o "$W/o/p-$n.o"
  "${B}ld" -static -z max-page-size=4096 --no-warn-rwx-segments -o "$W/korzen/bin/$n" "$W/o/p-$n.o" "$W/o/mini.o"; "${B}strip" "$W/korzen/bin/$n"
done
narzedzia/doom.sh "$W/o/doom" "$W/korzen/bin/doom"; mkdir -p "$W/korzen/usr/share"; cp obce/doom/doom1.wad "$W/korzen/usr/share/"
python3 narzedzia/initramfs.py "$W/start.cpio" korzen "$W/korzen" --busybox obce/busybox/busybox
narzedzia/startowy.sh "$W/kicia.img" "$W/start.cpio" "$W/pendrive-startowy.img"
narzedzia/aplikacja.sh "$W/kicia.img" "$W/start.cpio" "$W/pendrive-startowy.img" grafika/ikona.png "${APKA:-.}"
