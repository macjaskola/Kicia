#!/bin/bash
# Kompilator dla BusyBoxa (zob. narzedzia/busybox.sh): clang, a do łączenia nasz układ programu i biblioteka musl.
K="$(cd "$(dirname "$0")/.." && pwd)"; M="$K/obce/musl"; B=/opt/homebrew/opt/aarch64-elf-binutils/bin/aarch64-elf-
C=(clang --target=aarch64-linux-musl -fno-stack-protector -fno-pic -nostdinc -isystem "$M/include" -isystem "$(clang -print-resource-dir)/include" -isystem "$K/obce/linux/include" -Qunused-arguments -w
   -DBB_GLOBAL_CONST=)	# bez tego clang odczytuje wskaźnik na dane programu, zanim zostanie ustawiony
for a in "$@"; do case $a in -c|-E|-S|--version|-v|-print*|-dump*) exec "${C[@]}" "$@";; esac; done
r=; case " $* " in *" -r "*|*" -nostdlib "*) r=1;; esac
o=a.out; f=()
while [ $# -gt 0 ]; do case $1 in -o) o=$2; shift;; *.o|*.a) f+=("$1");; *.c) "${C[@]}" -c "$1" -o "$o.t.o" || exit 1; f+=("$o.t.o");; esac; shift; done
[ -n "$r" ] && exec "${B}ld" -r -o "$o" "${f[@]}"
exec "${B}ld" -static -z max-page-size=4096 --no-warn-rwx-segments --gc-sections -T "$K/narzedzia/program.ld" -o "$o" "$M/lib/crt1.o" "$M/lib/crti.o" --start-group "${f[@]}" "$M/lib/libc.a" "$M/lib/libgcc.a" --end-group "$M/lib/crtn.o"
