# kamera / kamera-gui — kamery Hikvision w C

Dwa niezależne programy w C dla NVR Hikvision (`192.168.1.100`, kanały 1–8):

- **`kamera`** — minimalny test połączeń RTSP w konsoli (bez GUI, bez obrazu),
- **`kamera-gui`** — podgląd 8 kamer w oknie SDL2 (FFmpeg dekoduje H.264/H.265).

Oba czytają dane logowania wyłącznie z
`~/.config/nvr-viewer/config.json` (albo z pliku podanego przez `--config`)
i nigdy nie wypisują hasła.

## Budowanie

### `kamera` (test połączeń)

Wymagany tylko kompilator C i biblioteka standardowa:

```bash
cd kamera-c
make            # albo: make kamera
```

### `kamera-gui` (podgląd obrazu)

Wymagane są nagłówki SDL2 i FFmpeg:

```bash
sudo apt install build-essential pkg-config \
    libsdl2-dev libavformat-dev libavcodec-dev libavutil-dev \
    libswscale-dev libswresample-dev
make gui        # tworzy ./kamera-gui
```

Na docelowym komputerze (`PC-KAMERY`) biblioteki uruchomieniowe SDL2 i FFmpeg
są już zainstalowane razem z KVision — wystarczy skopiować sam plik
`kamera-gui`. Można też użyć instalatora, który kopiuje program do
`~/.local/bin` i dodaje skrót do menu:

```bash
./install-gui.sh
```

Instalator kopiuje też ikonę do `~/.local/share/icons/hicolor/scalable/apps/`,
dodaje wpisy w menu (zwykły i z `--ask`) oraz tworzy skrót na pulpicie
`~/Desktop/kamera-nvr-c.desktop`, który uruchamia program z oknem adresu
i logowania. Jeśli GNOME nie wyświetla ikon pulpitu, ten sam skrót jest
dostępny w menu aplikacji.

## Uruchomienie

Domyślnie czytany jest `/home/user/.config/nvr-viewer/config.json`:

```bash
./kamera            # szybki test: 8 z 8?
./kamera-gui        # podgląd obrazu
./kamera-gui --ask  # podgląd z oknem adresu i logowania
./kamera-gui --no-login  # pomiń logowanie (np. podgląd UI bez NVR)
```

Opcje wspólne:

```
--config PLIK       inny plik config.json
--stream sub|main   sub = podstrumień 02 (domyślnie), main = strumień główny 01
--timeout SEKUNDY   timeout połączenia RTSP (domyślnie 5)
-h, --help          pomoc
```

Dodatkowo `kamera-gui`:

```
--snapshot PLIK     zapisz zrzut okna do BMP i zakończ (test bez patrzenia w ekran)
--snapshot-delay N  opóźnienie zrzutu w sekundach (domyślnie 3)
--windowed          uruchom w oknie zamiast pełnego ekranu
--ask               pokaż okno adresu i logowania przed połączeniem
--no-login          pomiń okno logowania (od razu podgląd, np. do testu UI)
```

Okno adresu i logowania (opcja `--ask` albo klawisz `C`) pozwala wpisać adres
NVR, port, użytkownika i hasło — jak w pythonowym `nvr_viewer.py`. Pola są
wstępnie wypełnione danymi z `config.json`; hasło jest maskowane znakami `?`,
a przycisk `POKAZ` / `UKRYJ` po prawej stronie pola (lub klawisz `F2`) pokazuje
i ponownie ukrywa wpisane hasło. Obsługa: `Tab` / strzałki — następne pole,
`Ctrl+U` — wyczyść pole, `Enter` — połącz, `Esc` — anuluj. Zmiany nie są
zapisywane do `config.json` (żeby nie zniszczyć ustawień KVision).

Po kliknięciu `POLACZ` program zapisuje adres, port, użytkownika i hasło
w osobnym pliku `kamera-gui.json` obok `config.json` (domyślnie
`~/.config/nvr-viewer/kamera-gui.json`, uprawnienia `600`). Hasło nie jest
tam zapisane jawnie — jest zamienione na nieczytelny szyfrogram (hex z losowym
nonce), więc przy kolejnych uruchomieniach program sam je podstawia
i nie trzeba go codziennie wpisywać. To ukrycie przed podglądaniem w edytorze,
a nie mocne szyfrowanie: klucz musi być w programie, żeby móc odczytać hasło
i zalogować się do NVR.

### Wybór kamer (po połączeniu)

Po połączeniu z NVR kliknij zębatkę w prawym górnym rogu (albo naciśnij `K`).
Otworzy się pełnoekranowy podgląd wszystkich 8 kamer (4×2): każdy kafelek
pokazuje obraz z kamery i jest podpisany `WLACZONA` (zielona ramka) albo
`WYLACZONA` (przyciemniony kafelek, pomarańczowy napis). Kliknięcie kafelka
(albo klawisze `1`–`8`) przełącza go, a licznik `WYBRANE: n/8` pokazuje, ile
kamer jest zaznaczonych.

- `ZATWIERDZ` / `Enter` — zapisuje wybór w `kamera-gui.json` (pole
  `"channels"`, wersja 3 pliku) i zostawia w siatce tylko zaznaczone kamery;
  odznaczone są zatrzymywane.
- `ANULUJ` / `Esc` — zamyka podgląd bez zmiany zapisanego wyboru (kamery
  uruchomione tylko na czas podglądu są zatrzymywane).
- Przy najmniej jedna kamera musi być zaznaczona — inaczej pojawia się błąd
  `ZAZNACZ PRZYNAJMNIEJ JEDNA KAMERE`.

Wybór jest zapamiętywany: przy następnym uruchomieniu program łączy się tylko
z zapisanymi kamerami (np. `Kamery NVR - 6/8`). Można go zawsze zmienić —
wystarczy ponownie kliknąć zębatkę (lub nacisnąć `K`), przełączyć kafelki
i kliknąć `ZATWIERDZ`. Starsze pliki `kamera-gui.json` bez pola `channels`
działają bez zmian — używana jest wtedy lista kamer z `config.json`.
`config.json` nadal pozostaje nietknięty.

## Obsługa okna `kamera-gui`

- **liczba okien = liczba wybranych kamer** — układ dobiera się sam, bez
  przełączania ręcznego: 1 → jedno okno, 2 → dwa obok siebie, 3 → 1 duże
  u góry + 2 na dole, 4 → 2×2, 5 → 2 u góry + 3 na dole, 6 → 3×2,
  7 → 3 u góry + 4 na dole, 8 → 4×2. Obraz w każdym oknie zachowuje proporcje
  (czarne pasy, jeśli okno ma inny kształt),
- **kliknięcie** kamery — powiększenie na całe okno, `Esc` lub kliknięcie —
  powrót do siatki,
- **przeciągnięcie** kafelka na inny kafelek — zamiana kamer miejscami
  (obowiązuje do końca działania programu; nie jest zapisywana),
- `Esc` — powrót do siatki (w siatce zamyka program),
- `F11` — pełny ekran / okno,
- `H` — pokaż/ukryj podpowiedź na dole okna,
- `C` — okno adresu i logowania (zmiana NVR bez restartu programu),
- **zębatka** w prawym górnym rogu (lub `K`) — podgląd wszystkich 8 kamer
  i wybór, które mają być widoczne (zapis wyboru w `kamera-gui.json`),
- `Q` — wyjście.

Kolory ramek:

- zielona — kamera połączona i odbiera obraz,
- żółta — łączenie / czekanie na pierwszą klatkę,
- czerwona — błąd połączenia lub brak sygnału (program ponawia próbę).

Tytuł okna pokazuje liczbę aktywnych kamer, np. `Kamery NVR - 3/8`
(przy 4 wybranych kamerach program łączy tylko je i pokazuje 4 okna).
Gdy NVR jest nieosiągalny (np. komputer jest w innej sieci), zamiast obrazu
widać napis `CZEKAM` lub `BLAD` — to normalne, program cały czas ponawia
połączenie.

## Konfiguracja

Przykład `~/.config/nvr-viewer/config.json`:

```json
{
  "host": "192.168.1.100",
  "port": 554,
  "username": "admin",
  "password": "HASLO",
  "channels": [1, 2, 3, 4, 5, 6, 7, 8]
}
```

Uprawnienia pliku powinny być `600`, katalogu `~/.config/nvr-viewer` — `700`.

## Wdrożenie na PC-KAMERY

Gdy komputer jest osiągalny w sieci (`user@192.168.1.50`):

```bash
scp kamera-gui install-gui.sh user@192.168.1.50:/home/user/kamera-c/
ssh user@192.168.1.50 'chmod +x /home/user/kamera-c/install-gui.sh && /home/user/kamera-c/install-gui.sh'
```

Uruchomienie w aktywnej sesji graficznej z SSH:

```bash
ssh user@192.168.1.50 '
  DISPLAY=:0 WAYLAND_DISPLAY=wayland-0 XDG_RUNTIME_DIR=/run/user/1000 \
  DBUS_SESSION_BUS_ADDRESS=unix:path=/run/user/1000/bus \
  setsid /home/user/.local/bin/kamera-gui >/tmp/kamera-gui.log 2>&1 &
'
```

Test bez patrzenia w ekran (zapis zrzutu BMP):

```bash
ssh user@192.168.1.50 '
  DISPLAY=:0 WAYLAND_DISPLAY=wayland-0 XDG_RUNTIME_DIR=/run/user/1000 \
  DBUS_SESSION_BUS_ADDRESS=unix:path=/run/user/1000/bus \
  /home/user/.local/bin/kamera-gui --windowed --snapshot /tmp/kamera-gui.bmp \
      --snapshot-delay 4 --timeout 2
'
scp user@192.168.1.50:/tmp/kamera-gui.bmp .
```

## Bezpieczeństwo

- `config.json` zawiera hasło NVR — nie kopiuj go na inne komputery i nie
  wklejaj do czatu.
- Programy czytają hasło tylko z pliku i trzymają je w pamięci procesu.
- Hasło nie jest przekazywane w argumentach procesu ani wypisywane.
- `kamera-gui.json` (tworzony przez `kamera-gui`) ma uprawnienia `600`
  i zawiera hasło tylko jako odwracalnie zamaskowany szyfrogram — chroni
  przed przypadkowym podglądaniem w edytorze, ale nie przed osobą, która ma
  dostęp do pliku i programu. `config.json` KVision pozostaje nietknięty.
- `kamera-gui` nie zapisuje obrazu na dysk (poza jawnym `--snapshot`).

## Stan testów

- `kamera`: kompilacja bez ostrzeżeń; testy offline na makiecie RTSP (Digest
  8/8, Basic, `--stream main`, złe hasło → 401, brak kanału → 404, domyślne
  kanały 1–8, zamknięty port).
- `kamera-gui`: kompilacja bez ostrzeżeń (`gcc -O2 -std=c11 -Wall -Wextra
  -Werror`). Test działania okna i zrzutu BMP wykonano na makiecie/headless.
- **Test na żywym NVR nadal zablokowany** — komputer testowy jest w innej
  sieci niż `192.168.1.100`. Po przełączeniu na sieć kamer należy uruchomić
  `./kamera` (oczekiwane `8 z 8`), a potem `./kamera-gui`.
