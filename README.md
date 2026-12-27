# Kicia

[Pobierz](https://github.com/macjaskola/Kicia/releases) · [Poradnik: jak działa jądro (PDF)](Jak%20dzia%C5%82a%20j%C4%85dro.pdf)

![Kicia tuż po włączeniu: logo z kotem i wiersz poleceń](zrzuty/start.png)

Kicia to jądro systemu operacyjnego, napisana od zera, wzorująca się na jądrze Linuxa.

Kicia działa na procesorach ARM i rozumie programy napisane dla Linuksa. Dzięki temu można na niej zagrać w Dooma.

![Doom uruchomiony w Kici](zrzuty/doom.png)

**To projekt do nauki i zabawy.** Kicia działa w emulatorze QEMU na Macu z procesorem Apple. Plan napisania Kicii na procesory x86-64 jest w Naszym backlogu :).

## Co potrafi

- Uruchamia Dooma z zapisem gry i ponad 200 poleceń z BusyBoxa.
- Ma cztery ekrany, konta z hasłami i prosty edytor tekstu.
- Zachowuje pliki z katalogu domowego po wyłączeniu. Dziennik chroni je przed skutkami nagłego zaniku prądu.
- Startuje z obrazu pendrive'a przez UEFI, tak jak zwykły komputer.

Polecenie `zepsuj` uruchamia programy, które celowo próbują zepsuć system. Jądro zamyka je i pracuje dalej:

![Wynik polecenia zepsuj: osiem prób, wszystkie zatrzymane](zrzuty/zepsuj.png)

Option+0 zatrzymuje system i otwiera konsolę ratunkową. Jest częścią jądra, więc działa także wtedy, gdy jakiś program zajmie cały procesor:

![Konsola ratunkowa z listą programów](zrzuty/ratunek.png)

## Wypróbuj

Potrzebujesz Maca z procesorem M1 lub nowszym.

1. Zainstaluj QEMU przez [Homebrew](https://brew.sh): `brew install qemu`.
2. [Pobierz plik zip](https://github.com/macjaskola/Kicia/releases), rozpakuj go i kliknij dwa razy ikonę Kicia.
3. Aplikacja nie jest podpisana w Apple, więc za pierwszym razem Mac ją zablokuje. Wejdź w Ustawienia systemowe → Prywatność i ochrona i kliknij „Otwórz mimo to”.
4. Wpisz `pomoc` i naciśnij Enter.

| Polecenie lub klawisz | Co robi |
|---|---|
| `doom` | gra Doom; `doom -h` wypisuje klawisze |
| `pokaz` | krótki pokaz możliwości |
| `zepsuj` | programy, które próbują zepsuć system |
| `pisz lista.txt` | edytor tekstu |
| `system`, `dysk` | pamięć, działające programy, wolne miejsce |
| `adduser ala`, `su - ala` | zakłada konto i na nie przechodzi |
| `wylacz` | wyłącza Kicię |
| Option+1 do Option+4 | przełącza ekrany |
| Option+0 | konsola ratunkowa; `wroc` wraca do systemu |

Druga ikona, „Pendrive z Kicią”, uruchamia ten sam system przez UEFI. Pliki są wspólne, ale obu ikon nie da się włączyć naraz.

Pliki z Kici są na Macu w `~/Library/Application Support/Kicia/pendrive.img`. Zajmują najwyżej 64 MB.

## Jak to działa

[Poradnik „Jak działa jądro systemu”](Jak%20dzia%C5%82a%20j%C4%85dro.pdf) wyjaśnia to na przykładzie Kici: jak jądro dzieli procesor, skąd program bierze pamięć i co się dzieje po naciśnięciu klawisza. Są w nim zdjęcia z działającego systemu i doświadczenia na jądrze, w którym coś celowo wyłączono. Nie trzeba umieć programować.

Kod jądra jest w folderze [`jadro`](jadro). Ma około 11 tysięcy linii i komentarze po polsku.

## Zbuduj samodzielnie

    xcode-select --install
    brew install qemu aarch64-elf-binutils
    ./zbuduj.sh wszystko

Obie aplikacje pojawią się w tym samym folderze.

## Czego jeszcze nie ma

Internetu, dźwięku, obsługi kilku rdzeni procesora i wersji na zwykłego peceta z prawdziwym pendrive'em.

Najważniejsza informacja - "jeszcze". Kicia to kernel z potencjałem, który jest w planach rozwoju. 
Plan na przyszłość? Wydanie Kici na procesory x86-64 na początek. Skompilowanie Kici na takich minimalnych wymaganiach, by odpalić ją na jakimś śmiesznym układzie typu Lidlomix albo Pralka because why hot?

## Licencja

Kod Kici jest na licencji [GNU GPL 3.0](LICENSE). W folderze [`obce`](obce) są BusyBox, Doom, biblioteka musl i czcionka DejaVu, każde z własną licencją; [skąd pochodzą](obce/SKAD.md). Poziomy i grafika Dooma to darmowy pierwszy odcinek gry. Wolno go rozdawać, ale nie jest wolnym oprogramowaniem.

Kicia to niezależny projekt. Twórcy Linuksa, BusyBoxa i Dooma nie mają z nim nic wspólnego.
