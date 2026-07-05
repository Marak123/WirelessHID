# WireHID

**Zamień swój codzienny laptop w bezprzewodową klawiaturę, mysz i schowek dla innego komputera — przez dongla USB z ESP32‑S3.**

WireHID to mały dongiel USB (na bazie **ESP32‑S3**), który wpinasz do komputera, którym chcesz sterować. Ten komputer widzi zwykłą **klawiaturę i mysz USB** — bez sterowników i bez instalowania czegokolwiek. Ze swojego laptopa uruchamiasz aplikację hosta WireHID, uzbrajasz monitor, a Twoje klawisze, ruch myszy i schowek lecą do dongla przez **Bluetooth Low Energy** (główny transport) albo **Wi‑Fi/TCP** (awaryjnie).

> Autor: **[Marak123](https://github.com/Marak123)**, z użyciem narzędzi AI (Claude Code — Opus 4.6 i Fable 5).

🇬🇧 **English version:** [README.md](README.md)

---

## Po co to?

Nie chciałem nosić klawiatury po warsztacie tylko po to, żeby coś wpisać na serwisowanych maszynach. Laptop mam zawsze pod ręką, więc WireHID pozwala używać go jako przenośnej klawiatury/myszy dla dowolnego hosta — i wklejać tekst prosto ze schowka laptopa do tego hosta.

## Funkcje

- 🖱️ **Klawiatura + mysz bezprzewodowo** — komputer docelowy widzi natywne urządzenie USB HID, nic nie trzeba na nim instalować.
- 📶 **Transport BLE‑first** z automatycznym **fallbackiem Wi‑Fi/TCP** (dongiel stawia własny SoftAP).
- 📋 **Schowek → cel** jako bezpieczny „typed paste" (ASCII‑first).
- 🖥️ **Capture per monitor** — wejście idzie do celu tylko gdy kursor jest na uzbrojonym monitorze; pełnoekranowy overlay jasno pokazuje stan.
- ⌨️ **Globalne skróty** — `Ctrl+Alt+F12` uzbraja/rozbraja, `Ctrl+Shift+V` wysyła schowek, `Esc` awaryjnie wychodzi.
- 🛡️ **Zabezpieczenia** — heartbeat, timeout sesji i automatyczne *release‑all* (nic nie zostaje wciśnięte po stronie celu).
- 🧪 **Client tester** — przetestujesz cały pipeline hosta na jednym PC, bez dongla.
- 🔌 Opcjonalny tryb firmware **ADB Wireless Bridge** (patrz uwaga niżej — **w budowie**).

## ⚠️ ADB Wireless Bridge — eksperymentalny / w trakcie rozwoju

**Czym jest:** ADB (Android Debug Bridge) to standardowe narzędzie do komunikacji z Androidem z poziomu PC — `adb shell`, `adb push/pull`, `adb logcat`, instalacja APK itd. Normalnie wymaga kabla USB. Tryb **ADB Bridge** przełącza rolę dongla tak, że **ESP32‑S3 staje się USB Hostem**: podłączasz telefon do dongla po USB, dongiel wystawia tunel TCP po Wi‑Fi, a aplikacja hosta udostępnia lokalny endpoint `adb connect`. Cel: w pełni bezprzewodowe `adb`, bez kabla przywiązującego Cię do biurka.

**Status: ten tryb NIE jest ukończony i jest aktywnie rozwijany.** Podstawowe połączenie i tunel USB↔TCP działają, ale handshake/ramkowanie są dopiero stabilizowane i nie nadają się jeszcze do codziennego użytku. Traktuj to jako podgląd. Domyślny obraz firmware **nie zawiera** tego trybu — trzeba świadomie wgrać osobny obraz HID+ADB. Jeśli potrzebujesz tylko bezprzewodowej klawiatury/myszy, użyj zwykłego obrazu **HID** i zignoruj ADB.

---

## Sprzęt

Firmware celuje w **ESP32‑S3** i jest rozwijany na **LilyGO T‑Dongle‑S3** (sprzedawany też jako *„Pocket‑Dongle‑S3 0.96\""*):

| Element | Szczegół |
|---|---|
| MCU | ESP32‑S3 (natywne USB OTG, BLE 5, Wi‑Fi) |
| Wyświetlacz | ST7735 0.96" 80×160 TFT |
| Pamięć | slot microSD (SD_MMC) — logi runtime i `config.json` |
| Przycisk | jeden `BOOT` (GPIO0) |
| USB | wtyk USB‑A (wpinany wprost do PC docelowego) |

Dlaczego ESP32‑S3: ma **natywny kontroler USB device**, więc emuluje złożone HID (klawiatura+mysz) bezpośrednio, a w trybie ADB przełącza ten sam port w USB Host. Pełny pinout (LCD / microSD / BOOT) w [`docs/HARDWARE.md`](docs/HARDWARE.md).

> Materiały producenta T‑Dongle‑S3 są w repo LilyGO: <https://github.com/Xinyuan-LilyGO/T-Dongle-S3>.

---

## Struktura repo

```
WirelessHID/
├─ firmware/      Firmware ESP‑IDF v6.0 na dongla ESP32‑S3 (C)
├─ host-app/      Aplikacja hosta Windows (Python + natywna DLL z hookami WinAPI) + client tester
├─ scripts/       Skróty .bat do build / flash / run
├─ docs/          Specyfikacja, roadmap, pinout, notatki o ADB bridge
└─ README.md
```

README komponentów: [`firmware/README.md`](firmware/README.md) · [`host-app/README.md`](host-app/README.md).

---

## Szybki start

### 1. Wgraj firmware na dongla

Zainstaluj [ESP‑IDF **v6.0**](https://docs.espressif.com/projects/esp-idf/en/v6.0/esp32s3/get-started/index.html), potem z **ESP‑IDF PowerShell**:

```powershell
cd firmware
.\build_firmware.ps1                 # obraz HID (klawiatura + mysz, domyślny)
.\flash_firmware.ps1 -Port COM5      # wgranie (podaj port COM swojego dongla)
```

Chcesz podgląd ADB? Użyj `.\build_firmware_adb.ps1` + `.\flash_firmware_adb.ps1`.
Nie masz lokalnego profilu IDF? Skopiuj `IDF_Powershell_Profile.example.ps1` → `IDF_Powershell_Profile.ps1` i wskaż swoją instalację, albo po prostu odpalaj skrypty z ESP‑IDF PowerShell. Szczegóły: [`firmware/README.md`](firmware/README.md).

### 2. Uruchom aplikację hosta (Windows)

Wymaga **Python 3.12+** i toolchainu C (`cmake` + `gcc` + `ninja`/`mingw32-make`) do zbudowania małej natywnej DLL z hookami.

```powershell
cd host-app
pip install -r requirements.txt
python build_native.py
python run_host.py
```

Albo pobierz gotowy `WireHIDHost.exe` ze strony [Releases](https://github.com/Marak123/WirelessHID/releases) — ma spakowaną natywną DLL, nie wymaga Pythona ani toolchainu.

### 3. Używaj

1. Wepnij dongla do komputera, którym chcesz sterować.
2. W aplikacji hosta wybierz **monitor** i **transport** (`auto` w zupełności wystarczy) i kliknij **Connect**.
3. Wciśnij **`Ctrl+Alt+F12`** aby uzbroić. Najedź kursorem na uzbrojony monitor — czerwony overlay pokaże, że capture jest aktywny i wejście idzie do celu.
4. Skopiuj coś na laptopie i wciśnij **`Ctrl+Shift+V`**, aby wkleić to do celu.
5. Wciśnij **`Ctrl+Alt+F12`** (lub `Esc`), aby rozbroić i wrócić do sterowania laptopem.

Nie masz jeszcze dongla? Odpal `python run_client_tester.py` — przetestujesz pipeline hosta na lokalnej pętli zwrotnej.

---

## Jak to działa

Host przechwytuje wejście niskopoziomowymi hookami Windows, koduje każde zdarzenie jako zwięzłą linię (`m,dx,dy` dla myszy, `K,down,usage,mod` dla klawiszy…), zbija je w paczki i strumieniuje do dongla, który odtwarza je jako raporty USB HID. Szczegóły i tabela wiadomości w [`docs/PROTOCOL.md`](docs/PROTOCOL.md).

---

## Dokumentacja

| Dokument | Zawartość |
|---|---|
| [`docs/HARDWARE.md`](docs/HARDWARE.md) | Płytka, pinout (LCD / microSD / BOOT), zasilanie |
| [`docs/PROTOCOL.md`](docs/PROTOCOL.md) | Protokół liniowy WireHID, UUID‑y GATT, transporty |
| [`docs/ADB_BRIDGE.md`](docs/ADB_BRIDGE.md) | Czym jest tryb ADB, jak spróbować, aktualne ograniczenia |
| [`docs/MVP_SPEC.md`](docs/MVP_SPEC.md) | Pierwotna specyfikacja produktu |
| [`docs/ROADMAP.md`](docs/ROADMAP.md) | Planowane prace |

---

## Ograniczenia

- **Aplikacja hosta tylko na Windows** (hooki Win32 + tray). Firmware i protokół są niezależne od OS; host na Linux/macOS to mile widziany wkład.
- **Schowek to typed paste ASCII‑first**, nie prawdziwy współdzielony schowek; znaki spoza ASCII są transliterowane.
- ESP32‑S3 wspiera **BLE, nie Bluetooth Classic SPP**.
- **Tryb ADB Bridge jest eksperymentalny** — patrz uwaga wyżej.

## Wkład

Issue i PR mile widziane — patrz [`CONTRIBUTING.md`](CONTRIBUTING.md). Projekt powstał z intensywnym użyciem AI pair‑programming (Claude Code, Opus 4.6 i Fable 5); ten kontekst jest udokumentowany, a nie ukrywany.

## Licencja

[MIT](LICENSE) © 2026 Marak123
