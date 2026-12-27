# Pliki, których nie napisaliśmy sami

| Co | Skąd | Suma SHA-256 paczki |
|---|---|---|
| `busybox/busybox_1.37.0.orig.tar.bz2` | Debian 13, źródła pakietu busybox 1.37.0-6 | `3311dff32e746499f4df0d5df04d7eb396382d7e108bb9250e7b519b837043a4` |
| `busybox/poprawka-debiana.patch` | Debian 13, `busybox_1.37.0-6.debian.tar.xz` | `10b2cd64b41c26ae134e1cd6135b68575bbe79356c20985f35e32f32a1746c34` |
| `linux/include` (35 plików) | Debian 13, `linux-libc-dev_6.12.117-1_all.deb` | `8b4848725a2705e5b1612f2135c44300716690ba762368ab87df127e9a5ed416` |
| `czcionka/*.ttf` | Debian 13, `fonts-dejavu-mono_2.37-8_all.deb` | `3003e98a5debfdeadc7040a7f715fe9fe6fb67f68deacf6049b54e30f07fc014` |
| `musl/include`, `musl/lib` (bez `libgcc.a`) | Debian 13, `musl-dev_1.2.5-3.1~deb13u1_arm64.deb` | `384ea029e3694baac696d3993d93246f9a4b3741c493697e1ceb7256d8820748` |
| `musl/lib/libgcc.a` | Debian 13, `libgcc-14-dev_14.2.0-19_arm64.deb` | `64b8ebc7182a69aa9525df6eab5e7eb849b947e350d821549f8a8a3e9b19e5ba` |
| `doom/kod` | github.com/ozkl/doomgeneric, wersja `e257a09527062bfb986b6e5e0780839b6cbd5b71` | `26f8f60daa6c6e4d3c01e5eac9fb700d592dede803d13ac848154ff356b2a2e7` |
| `doom/doom1.wad` | Debian 13 (non-free), `doom-wad-shareware_1.9.fixed-5_all.deb` | `5802f176c0303e228095b5312def53de602781cf4c53e79842257484a0d9e938` |

BusyBox (licencja GPL-2) to zwykły program linuksowy: wiersz poleceń i ponad 200 poleceń. Budujemy go ze źródeł skryptem `narzedzia/busybox.sh`,
bo wersja z Debiana nie zapisuje historii poleceń. Ustawienia są w `busybox/ustawienia`. Kod BusyBoxa zmienia tylko poprawka Debiana.
Nagłówki Linuksa (GPL-2 z wyjątkiem dla programów) są potrzebne tylko do tego budowania.
Z czcionki DejaVu (wolna licencja) powstają litery na ekranie.
Doom to oryginalny kod gry (licencja GPL-2) w przeróbce, którą łatwo przenosić na nowe systemy. Są tu tylko potrzebne pliki.
Jedyna nasza zmiana jest w `doom/kod/config.h`: gra znowu zapisuje ustawienia. Część łącząca grę z Kicią leży w `programy/doom`.
`doom1.wad` to grafika i poziomy z darmowego pierwszego odcinka. Autorzy pozwalają go rozdawać, ale nie jest to wolne oprogramowanie.
musl (licencja MIT) to biblioteka języka C, a `libgcc.a` zawiera brakujące obliczenia (GPL-3 z wyjątkiem, który pozwala dołączać ją do programów). Z obu usunęliśmy części, których nie używamy.

Sumy paczek z Debiana zgadzają się z jego spisem. Suma Dooma jest policzona z pliku pobranego z GitHuba. Licencje leżą obok plików.
