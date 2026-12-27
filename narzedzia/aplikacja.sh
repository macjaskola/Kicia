#!/bin/bash
# Składa ikony, które klika się na Macu: "Kicia" i "Pendrive z Kicią" (ten sam pendrive, ale komputer startuje z niego sam).
#   aplikacja.sh JADRO INITRAMFS PENDRIVE_STARTOWY IKONA.png DOKAD
set -euo pipefail
k=$1 i=$2 ps=$3 png=$4 dokad=$5; t=$(mktemp -d); trap 'rm -rf "$t"' EXIT
mkdir "$t/Kicia.iconset"
for s in 16 32 128 256 512; do sips -z $s $s "$png" --out "$t/Kicia.iconset/icon_${s}x$s.png" >/dev/null; sips -z $((s*2)) $((s*2)) "$png" --out "$t/Kicia.iconset/icon_${s}x$s@2x.png" >/dev/null; done
iconutil -c icns "$t/Kicia.iconset" -o "$t/Kicia.icns"
# Licencje Kicii i cudzych programów jadą razem z aplikacją.
z="$(dirname "$0")/.."; mkdir "$t/licencje"; cp "$z/LICENSE" "$t/licencje/kicia.txt"
for f in "$z"/obce/*/LICENCJA*; do cp "$f" "$t/licencje/$(basename "$(dirname "$f")")-$(basename "$f")"; done
cat > "$t/skrypt" <<'S'
#!/bin/bash
# Uruchamia Kicię w oknie emulatora QEMU, bezpośrednio na procesorze Maca.
R="$(cd "$(dirname "$0")/../Resources" && pwd)"; TRYB=@TRYB@	# jadro: QEMU dostaje jądro od razu; pendrive: komputer startuje z pendrive'a sam
Q=/opt/homebrew/bin/qemu-system-aarch64
if [ ! -x "$Q" ]; then
  osascript -e 'display alert "Brakuje emulatora QEMU" message "Kicia działa w programie QEMU, a nie ma go na tym Macu. Można go zainstalować poleceniem: brew install qemu"'
  exit 1
fi
# Gdyby okno zamknęło się samo, w tych plikach zostaje powód: komunikaty jądra i emulatora z ostatniego uruchomienia.
L="$HOME/Library/Logs/Kicia"; mkdir -p "$L"
exec 2>"$L/emulator.txt"
# Pendrive to jeden plik na Macu. Powstaje przy pierwszym uruchomieniu i zostaje, także po podmianie aplikacji.
D="$HOME/Library/Application Support/Kicia"; P="$D/pendrive.img"; mkdir -p "$D"
exec 9>"$D/zajety"
if ! /usr/bin/lockf -s -t 0 9; then
  osascript -e 'display alert "Kicia jest już włączona" message "Działa w innym oknie. Najpierw trzeba je zamknąć."'
  exit 1
fi
if [ ! -s "$P" ]; then
  gunzip -c "$R/pendrive.img.gz" | dd of="$P.nowy" bs=4k iflag=fullblock conv=sparse && mv "$P.nowy" "$P"
fi
# Strefa czasowa Maca, żeby zegar w Kici pokazywał tę samą godzinę.
tz=$(tail -1 /etc/localtime 2>/dev/null | LC_ALL=C tr -cd 'A-Za-z0-9+,./:<>-'); [ ${#tz} -lt 60 ] || tz=
dysk=(); [ -s "$P" ] && dysk=(-drive "file=$P,format=raw,if=none,id=pendrive,discard=unmap" -device virtio-blk-device,drive=pendrive)
if [ $TRYB = pendrive ]; then
  # Na pierwszą partycję trafia jądro z programem startowym. Druga, z katalogiem domowym, zostaje nietknięta.
  gunzip -c "$R/startowa.img.gz" | dd of="$P" bs=512 seek=2048 conv=notrunc iflag=fullblock
  [ -n "$tz" ] && printf ' TZ=%s' "$tz" | dd of="$P" bs=1 seek=$(( 2048 * 512 + $(cat "$R/opcje.miejsce") + 5 )) conv=notrunc
  nazwa="Pendrive z Kicią"; start=(-drive "if=pflash,format=raw,readonly=on,file=${Q%/bin/*}/share/qemu/edk2-aarch64-code.fd")
else nazwa=Kicia; start=(-kernel "$R/kicia.img" -initrd "$R/start.cpio" -append "cicho${tz:+ TZ=$tz}"); fi
exec "$Q" -name "$nazwa" -M virt,gic-version=3 -accel hvf -cpu host -m 512 "${start[@]}" \
  -device ramfb -global virtio-mmio.force-legacy=false -device virtio-keyboard-device -device virtio-tablet-device \
  ${dysk[@]+"${dysk[@]}"} \
  -display cocoa,zoom-to-fit=on -serial "file:$L/jadro.txt" -monitor none
S
zloz() {	# nazwa identyfikator tryb pliki...
  local app="$dokad/$1.app" n=$1 id=$2 tryb=$3; shift 3
  rm -rf "$app"; mkdir -p "$app/Contents/MacOS" "$app/Contents/Resources"
  cp "$t/Kicia.icns" "$(dirname "$0")/../grafika/pendrive.img.gz" "$@" "$app/Contents/Resources/"
  cp -R "$t/licencje" "$app/Contents/Resources/"
  sed "s/@TRYB@/$tryb/" "$t/skrypt" > "$app/Contents/MacOS/Kicia"; chmod +x "$app/Contents/MacOS/Kicia"
  cat > "$app/Contents/Info.plist" <<P
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict>
<key>CFBundleName</key><string>$n</string>
<key>CFBundleIdentifier</key><string>$id</string>
<key>CFBundleExecutable</key><string>Kicia</string>
<key>CFBundleIconFile</key><string>Kicia</string>
<key>CFBundlePackageType</key><string>APPL</string>
<key>CFBundleShortVersionString</key><string>0.2</string>
<key>NSHighResolutionCapable</key><true/>
</dict></plist>
P
  echo "Gotowe: $app"
}
cp "$k" "$t/kicia.img"; cp "$i" "$t/start.cpio"
zloz Kicia local.kicia.jadro jadro "$t/kicia.img" "$t/start.cpio"
dd if="$ps" of="$t/startowa.img" bs=512 skip=2048 count=30720 2>/dev/null
# Gdzie w partycji leży OPCJE.TXT ("cicho" i spacje): tam ikona dopisuje strefę czasową Maca.
LC_ALL=C grep -aboF "cicho$(printf '%80s')" "$t/startowa.img" | head -1 | cut -d: -f1 > "$t/opcje.miejsce"; [ -s "$t/opcje.miejsce" ]
gzip -9n "$t/startowa.img"
zloz "Pendrive z Kicią" local.kicia.pendrive pendrive "$t/startowa.img.gz" "$t/opcje.miejsce"
