# Kompilowanie programów z biblioteką C (musl). Do włączenia przez: source narzedzia/musl.sh   (z katalogu kicia/)
B=/opt/homebrew/opt/aarch64-elf-binutils/bin/aarch64-elf- M=obce/musl
MUSL="--target=aarch64-linux-musl -std=gnu11 -O2 -fno-stack-protector -fno-pic -nostdinc -isystem $M/include -isystem $(clang -print-resource-dir)/include -D_DEFAULT_SOURCE"
polacz() {	# wynik plik.o...
  local w=$1; shift
  "${B}ld" -static -z max-page-size=4096 --no-warn-rwx-segments --gc-sections -T narzedzia/program.ld -o "$w" $M/lib/crt1.o $M/lib/crti.o "$@" --start-group $M/lib/libc.a $M/lib/libgcc.a --end-group $M/lib/crtn.o
  "${B}strip" "$w"
}
