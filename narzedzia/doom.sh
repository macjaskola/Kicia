#!/bin/bash
# Kompiluje Dooma dla Kicii.   doom.sh KATALOG_ROBOCZY PLIK_WYNIKOWY
set -euo pipefail
cd "$(dirname "$0")/.."
source narzedzia/musl.sh
R=$1 wynik=$2; mkdir -p "$R"
# Kod gry jest z lat dziewięćdziesiątych: -w wyłącza ostrzeżenia, a znaki char mają mieć znak, jak na PC.
FL="$MUSL -w -fsigned-char -fwrapv -fno-strict-aliasing -Iobce/doom/kod -DNORMALUNIX -DLINUX -DDOOMGENERIC_RESX=320 -DDOOMGENERIC_RESY=200"
obj=(); pids=()
for f in obce/doom/kod/*.c programy/doom/doom_kicia.c; do
  o="$R/$(basename "$f" .c).o"; obj+=("$o"); dod=
  [ "$(basename "$f")" = m_config.c ] && dod="-DORIGCODE -DKICIA_USTAWIENIA"	# w tej przeróbce Dooma zapis ustawień jest wyłączony, a my go chcemy
  [ "$o" -nt "$f" ] && [ "$o" -nt narzedzia/doom.sh ] && [ "$o" -nt narzedzia/musl.sh ] && [ "$o" -nt narzedzia/program.ld ] || { clang $FL $dod -c "$f" -o "$o" & pids+=($!); }
done
for p in ${pids[@]+"${pids[@]}"}; do wait "$p"; done
[ ${#pids[@]} = 0 ] && [ -f "$wynik" ] && exit 0
polacz "$wynik" "${obj[@]}"
echo "Gotowe: $wynik ($(( $(stat -f %z "$wynik") / 1024 )) KB)"
