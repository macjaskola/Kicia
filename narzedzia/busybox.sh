#!/bin/bash
# Buduje obce/busybox/busybox ze źródeł. Potrzebne tylko po zmianie ustawień, gotowy plik jest w folderze.
#   busybox.sh [PLIK_WYNIKOWY]
set -euo pipefail
K="$(cd "$(dirname "$0")/.." && pwd)"; cel=${1:-$K/obce/busybox/busybox}; case $cel in /*) ;; *) cel=$PWD/$cel;; esac
t=$(mktemp -d); trap 'rm -rf "$t"' EXIT; cd "$t"
tar xjf "$K/obce/busybox/busybox_1.37.0.orig.tar.bz2"; cd busybox-*; patch -sp1 <"$K/obce/busybox/poprawka-debiana.patch"; cp "$K/obce/busybox/ustawienia" .config
mk() { KCONFIG_NOTIMESTAMP=1 make "$@" ARCH=aarch64 CROSS_COMPILE=/opt/homebrew/opt/aarch64-elf-binutils/bin/aarch64-elf- CC="$K/narzedzia/busybox-cc.sh" HOSTCC=clang SKIP_STRIP=y; }
{ yes '' || true; } | mk oldconfig >"$t/zapis" 2>&1 || true
mk -j4 >>"$t/zapis" 2>&1 || { grep -E -A3 'rror|undefined' "$t/zapis" | head -40; exit 1; }
/opt/homebrew/opt/aarch64-elf-binutils/bin/aarch64-elf-strip -o "$cel" busybox_unstripped; chmod 755 "$cel"
echo "Gotowe: $cel ($(( $(stat -f %z "$cel") / 1024 )) KB)"
