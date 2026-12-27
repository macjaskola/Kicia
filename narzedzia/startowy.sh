#!/bin/bash
# Robi obraz pendrive'a, który uruchamia się sam na komputerze z UEFI (ARM).   startowy.sh JADRO INITRAMFS WYNIK.img
set -euo pipefail
cd "$(dirname "$0")/.."; B=/opt/homebrew/opt/aarch64-elf-binutils/bin/aarch64-elf-; t=$(mktemp -d); trap 'rm -rf "$t"' EXIT
FL="--target=aarch64-unknown-none-elf -std=gnu11 -O2 -ffreestanding -fno-builtin -fno-stack-protector -fpic -fshort-wchar -fvisibility=hidden -mgeneral-regs-only -mstrict-align -fno-asynchronous-unwind-tables -Wall -Wextra"
clang $FL -c start/uefi.c -o "$t/u.o"; clang $FL -c start/naglowek.S -o "$t/n.o"
"${B}ld" -nostdlib -z max-page-size=4096 --no-warn-rwx-segments --emit-relocs -T start/start.ld -o "$t/s.elf" "$t/n.o" "$t/u.o"
# Kod ma działać pod każdym adresem, więc nie może zawierać adresów wpisanych na stałe.
if "${B}readelf" -rW "$t/s.elf" | grep -q 'R_AARCH64_ABS64'; then echo "Program startowy zależy od adresu."; exit 1; fi
"${B}objcopy" -O binary "$t/s.elf" "$t/s.efi"
printf 'cicho%200s\n' "" > "$t/opcje.txt"	# parametry jądra; spacje to miejsce, w które ikona wpisuje strefę czasową
python3 narzedzia/fat.py "$t/p1" 30720 2048 "EFI/BOOT/BOOTAA64.EFI=$t/s.efi" "KICIA.IMG=$1" "START.IMG=$2" "OPCJE.TXT=$t/opcje.txt"
gunzip -c grafika/pendrive.img.gz | dd of="$3" bs=64k iflag=fullblock conv=sparse 2>/dev/null
dd if="$t/p1" of="$3" bs=512 seek=2048 conv=notrunc 2>/dev/null
echo "Gotowe: $3 (program startowy $(( $(stat -f %z "$t/s.efi") / 1024 )) KB)"
