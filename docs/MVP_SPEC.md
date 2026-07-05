# WireHID MVP Spec

## 1. Cel produktu

WireHID to mały dongle USB oparty o `ESP32-S3`, który po wpięciu do komputera-klienta udaje:

- klawiaturę HID
- mysz HID

Laptop użytkownika uruchamia aplikację Windows, która:

- działa w tle w trayu
- pozwala aktywować tryb zdalnego sterowania skrótem klawiszowym
- przechwytuje wejście użytkownika tylko w wybranym obszarze pracy
- wysyła zdarzenia do dongla

Komputer-klient nie wymaga instalacji żadnego dodatkowego oprogramowania.

## 2. Założenia MVP

### W zakresie MVP

- Sterowanie klawiaturą i myszą na komputerze-kliencie przez dongle USB.
- Jedno urządzenie klienckie na raz.
- Transport `laptop <-> dongle` po `Wi-Fi`.
- Aplikacja hosta na `Windows`.
- Overlay fullscreen tylko na jednym wybranym monitorze.
- Globalny skrót do wejścia i wyjścia z trybu zdalnego.
- Clipboard tekstowy `host -> client`.
- Prosty mechanizm parowania i zapamiętania zaufanego laptopa.
- Mechanizmy bezpieczeństwa: heartbeat, timeout, release-all-keys.

### Poza MVP

- Audio.
- Wideo / screen streaming.
- Bluetooth jako jedyny transport danych.
- Clipboard binarny i pliki.
- Obsługa wielu klientow jednocześnie.
- Obsługa `Ctrl+Alt+Del` jako prawdziwego Secure Attention Sequence.
- Wersja macOS / Linux host.

## 3. Najważniejsze decyzje techniczne

### 3.1 Mikrokontroler

Docelowo wybieramy:

- `ESP32-S3`

Nie wybieramy na start:

- `ESP8266MOD`
- `ATmega32u4 + ESP8266`

Powód:

- `ESP32-S3` ma natywne `USB Device`, więc może bezpośrednio emulować `HID keyboard + mouse`.
- Jeden układ upraszcza firmware, zasilanie, obudowę i debugowanie.
- `ESP8266` nie ma Bluetooth i nie ma sensu jako główna baza dla tego projektu.
- `ATmega32u4 + ESP8266` zwiększa złożoność komunikacji między układami i ryzyko problemów synchronizacji.

### 3.2 Transport

Transportem MVP będzie:

- `Wi-Fi`

Dlaczego nie Bluetooth jako podstawa:

- `ESP32-S3` nie obsługuje Bluetooth Classic `SPP`.
- `BLE` da się użyć, ale dla częstych zdarzeń myszy i klawiatury jest bardziej ograniczające i bardziej złożone.
- `Wi-Fi` da niższe ryzyko przy MVP, łatwiejszy własny protokół i lepszą przepustowość.

### 3.3 Aplikacja hosta

Docelowy stack:

- `C#`
- `.NET 8`
- `WPF`
- `Win32 interop` tam, gdzie potrzebne są hooki, raw input, tray i monitor handling

Nie wybieramy na start `Python` jako wersji docelowej.

Powód:

- `Python` nadaje się do szybkiego prototypu.
- Dla stabilnej aplikacji trayowej z niskopoziomowym inputem, autostartem, packagingiem i integracją z Windows, `C#` będzie praktyczniejszy.
- `C++` byłby najbardziej natywny, ale znacząco podnosi koszt developmentu MVP.

## 4. Model działania użytkownika

### 4.1 Normalny tryb

- Aplikacja działa w tle.
- Użytkownik pracuje normalnie na laptopie.
- Dongle jest sparowany i gotowy.

### 4.2 Wejście w tryb zdalny

- Użytkownik wciska globalny skrót, np. `Ctrl + Alt + F12`.
- Na wybranym monitorze pojawia się fullscreen overlay.
- Overlay ma czerwoną ramkę i lekki blur, aby jasno pokazać, że wejście nie idzie do hosta.
- Gdy overlay jest aktywny, zdarzenia klawiatury i myszy są kierowane do klienta.

### 4.3 Wyjście z trybu zdalnego

- Użytkownik wciska ponownie skrót aktywacji albo `Esc`.
- Overlay znika.
- Wszystkie wciśnięte klawisze są zwalniane po stronie dongla.
- Mysz i klawiatura wracają do hosta.

### 4.4 Zasada monitora

W MVP przyjmujemy prostą zasadę:

- tryb zdalny jest jawnie aktywowany
- klawiatura jest przekazywana do klienta tylko wtedy, gdy overlay jest aktywny
- mysz jest przekazywana do klienta tylko gdy overlay jest aktywny i kursor znajduje się na monitorze z overlayem

Uwaga:

- Nie próbujemy w MVP realizować pełnej niezależności klawiatury na jednym monitorze i lokalnej klawiatury na drugim.
- To ograniczenie Windows, a nie tylko implementacji.

## 5. Architektura systemu

## 5.1 Komponenty

### Host App

Moduły:

- `TrayApp`
- `GlobalHotkeyService`
- `OverlayWindow`
- `InputCaptureService`
- `ClipboardBridge`
- `TransportClient`
- `DeviceManager`
- `SettingsStore`
- `TelemetryLogger`

### Dongle Firmware

Moduły:

- `UsbHidService`
- `WifiLinkService`
- `PairingService`
- `PacketCodec`
- `SessionState`
- `SafetyGuard`
- `DisplayUi`
- `PersistentStore`

## 5.2 Przepływ danych

1. Użytkownik aktywuje tryb zdalny.
2. Host App przechodzi w stan `RemoteActive`.
3. Host App przechwytuje:
   - key down / key up
   - mouse move
   - mouse button down / up
   - wheel
4. Zdarzenia są serializowane do lekkiego własnego protokołu.
5. Pakiety trafiają przez `Wi-Fi` do dongla.
6. Dongle tłumaczy zdarzenia na raporty `USB HID`.
7. Komputer-klient widzi zwykłą klawiaturę i mysz.

## 6. Stan maszyny hosta

Proponowane stany:

- `Idle`
- `Connecting`
- `Ready`
- `RemoteActive`
- `RemoteSuspended`
- `Error`

### Przejścia

- `Idle -> Connecting`
- `Connecting -> Ready`
- `Ready -> RemoteActive`
- `RemoteActive -> Ready`
- `RemoteActive -> Error`
- `Error -> Connecting`

## 7. Protokół komunikacyjny MVP

Transport:

- `TCP` na start dla prostoty i niezawodności

Alternatywa do późniejszej oceny:

- `UDP` dla myszy + własna niezawodność dla klawiatury

Na MVP prostszy będzie:

- jeden kanał `TCP`

### 7.1 Format pakietu

Prosty binarny frame:

- `magic` 2B
- `version` 1B
- `type` 1B
- `seq` 4B
- `length` 2B
- `payload` nB
- `crc16` 2B

### 7.2 Typy wiadomości

- `HELLO`
- `AUTH_CHALLENGE`
- `AUTH_RESPONSE`
- `AUTH_OK`
- `HEARTBEAT`
- `KEY_DOWN`
- `KEY_UP`
- `MOUSE_MOVE_REL`
- `MOUSE_BUTTON_DOWN`
- `MOUSE_BUTTON_UP`
- `MOUSE_WHEEL`
- `CLIPBOARD_TEXT`
- `RELEASE_ALL`
- `PING`
- `PONG`
- `ERROR`

### 7.3 Wymagania protokołu

- Idempotentne `RELEASE_ALL`.
- Numeracja sekwencyjna do logowania i diagnostyki.
- Heartbeat co `250 ms`.
- Timeout sesji po `1000 ms` bez heartbeat.
- Po timeout dongle zawsze:
  - puszcza wszystkie klawisze
  - puszcza wszystkie przyciski myszy
  - zeruje ruch względny

## 8. Zakres wejścia dla MVP

### 8.1 Klawiatura

Obsługujemy:

- standardowe klawisze alfanumeryczne
- modyfikatory: `Ctrl`, `Alt`, `Shift`, `Win`
- `Enter`, `Tab`, `Backspace`, `Esc`
- strzałki
- `F1-F12`

Ograniczenia:

- Nie gwarantujemy poprawnego przekazania wszystkich skrótów systemowych hosta.
- `Ctrl+Alt+Del` nie będzie prawdziwym SAS.

### 8.2 Mysz

Obsługujemy:

- ruch względny
- lewy przycisk
- prawy przycisk
- środkowy przycisk
- scroll pionowy

Później można dodać:

- scroll poziomy
- dodatkowe przyciski myszy

## 9. Clipboard MVP

Zakres:

- tylko tekst `UTF-8`
- kierunek `host -> client`

Scenariusz:

1. Użytkownik kopiuje tekst na hoście.
2. W trybie zdalnym naciska skrót aplikacji, np. `Ctrl + Shift + V`.
3. Host App pobiera tekst ze schowka.
4. Tekst jest wysyłany jako `CLIPBOARD_TEXT`.
5. Dongle wpisuje tekst po stronie klienta jako sekwencję klawiszy HID.

Uwaga:

- To nie jest prawdziwy współdzielony schowek systemowy po stronie klienta.
- W MVP to jest po prostu bezpieczne "typed paste".

## 10. UI aplikacji Windows

## 10.1 Tray

Menu tray:

- `Connect`
- `Remote On/Off`
- `Select Monitor`
- `Pair Device`
- `Settings`
- `Exit`

## 10.2 Overlay

Overlay powinien:

- być fullscreen na wybranym monitorze
- mieć czerwoną ramkę
- mieć półprzezroczyste tło
- mieć wyraźny napis `REMOTE INPUT ACTIVE`
- pokazywać nazwę sparowanego dongla
- pokazywać stan połączenia i opóźnienie

## 10.3 Ustawienia

Minimalne ustawienia:

- nazwa profilu urządzenia
- adres połączenia
- skrót aktywacji
- monitor dla overlay
- czułość myszy
- autostart z Windows
- dźwięk / powiadomienie przy wejściu w tryb zdalny

## 11. Firmware ESP32-S3

## 11.1 Warstwy firmware

### USB HID

Responsibility:

- enumeracja jako `composite HID keyboard + mouse`
- wysyłanie raportów HID
- utrzymywanie aktualnego stanu klawiszy i przycisków

### Wi-Fi Link

Responsibility:

- tryb połączenia
- socket server lub client mode
- odbiór pakietów
- heartbeat
- reconnect

### Pairing

Responsibility:

- pierwsze zaufanie urządzeniu hosta
- zapis klucza / tokenu w `NVS`

### Safety Guard

Responsibility:

- timeout sesji
- release-all przy błędzie
- watchdog

### Display UI

Responsibility:

- ekran boot
- ekran parowania
- status połączenia
- IP / nazwa urządzenia
- błąd / timeout

## 11.2 Tryby sieciowe

MVP rekomendacja:

- dongle uruchamia własny `Wi-Fi AP`
- laptop łączy się bezpośrednio do dongla

Zalety:

- brak zależności od lokalnej infrastruktury
- bardziej przewidywalne demo i wdrożenie

Wady:

- laptop na tym interfejsie może nie mieć internetu
- UX parowania jest trochę mniej wygodny

Alternatywa v2:

- oba urządzenia w tej samej sieci LAN

## 12. Bezpieczeństwo

MVP powinno mieć minimalnie:

- pairing z fizycznym przyciskiem na donglu
- unikalny klucz sesji zapisany po obu stronach
- szyfrowanie transportu albo co najmniej HMAC dla wiadomości sterujących
- blokadę nieautoryzowanych połączeń

Jeśli trzeba uprościć pierwszy PoC:

- najpierw lokalne AP + token parowania
- potem dołożenie mocniejszego szyfrowania

## 13. Logowanie i debug

### Host App

Logujemy:

- start aplikacji
- enumerację monitorów
- wejście i wyjście z trybu zdalnego
- połączenie z donglem
- timeouty
- błędy hooków
- liczbę pakietów na sekundę

### Dongle

Logujemy:

- boot
- stan USB
- stan Wi-Fi
- pairing
- timeouty heartbeat
- błędy dekodowania pakietów

## 14. Kryteria akceptacji MVP

MVP uznajemy za działające, jeśli:

1. Dongle po wpięciu do klienta jest widziany jako mysz i klawiatura.
2. Host App wykrywa dongle i może nawiązać sesję.
3. Skrót aktywuje overlay na wybranym monitorze.
4. W trybie zdalnym wpisywane znaki trafiają do klienta.
5. Ruch myszy i kliknięcia trafiają do klienta.
6. Po wyjściu z trybu zdalnego host działa normalnie.
7. Po zerwaniu połączenia wszystkie klawisze po stronie klienta zostają zwolnione.
8. Wklejenie tekstu ze schowka hosta działa dla zwykłego tekstu.

## 15. Plan realizacji MVP

## Faza 0. Spike techniczny

Cel:

- potwierdzić, że wybrana płytka `ESP32-S3` stabilnie działa jako `USB HID keyboard + mouse`

Deliverable:

- firmware testowe z prostymi raportami HID

## Faza 1. Dongle HID

Cel:

- mieć działające HID bez sieci

Zakres:

- keyboard report
- mouse report
- release-all
- ekran statusu

## Faza 2. Link Wi-Fi

Cel:

- wysyłać do dongla proste komendy przez sieć

Zakres:

- TCP server po stronie dongla
- format pakietów
- heartbeat
- pairing button

## Faza 3. Host App Core

Cel:

- tray app i transport

Zakres:

- autostart
- tray icon
- connect / disconnect
- logi
- ustawienia

## Faza 4. Input Capture

Cel:

- wejście użytkownika trafia do klienta

Zakres:

- globalny skrót
- overlay
- keyboard hook / raw input
- mouse capture
- release-all przy wyjściu

## Faza 5. Clipboard

Cel:

- prosty typed paste

Zakres:

- odczyt schowka hosta
- wysyłka tekstu
- bezpieczne wpisanie tekstu po stronie klienta

## Faza 6. Stabilizacja

Cel:

- dopracowanie UX i recovery

Zakres:

- test reconnect
- test timeout
- test stuck keys
- test długich sesji

## 16. Struktura repo rekomendowana

```text
WireHID/
  docs/
    MVP_SPEC.md
  host-app/
    WireHID.Host.sln
    src/
      WireHID.App/
      WireHID.Core/
      WireHID.Transport/
      WireHID.Input/
      WireHID.Clipboard/
      WireHID.Platform.Windows/
  firmware/
    esp32s3/
      CMakeLists.txt
      sdkconfig.defaults
      main/
      components/
        wirehid_protocol/
        wirehid_usb_hid/
        wirehid_wifi_link/
        wirehid_pairing/
        wirehid_display/
```

## 17. Otwarte pytania do akceptacji

Do potwierdzenia przed implementacją:

1. Czy MVP ma działać w trybie `dongle as Wi-Fi AP`, czy od razu w `same LAN`?
2. Czy overlay ma być całkowicie fullscreen, czy może tylko duże okno na jednym monitorze?
3. Czy skrót `Esc` ma zawsze wychodzić z trybu zdalnego, nawet jeśli normalnie miałby trafić do klienta?
4. Czy typed paste ma symulować wpisywanie znak po znaku, czy ma mieć limit długości i paczkowanie?
5. Czy w MVP chcemy wspierać tylko układ klawiatury `PL programisty / EN-US`, czy więcej layoutów?

## 18. Rekomendacja na start

Najbezpieczniejszy kierunek dla MVP:

- `ESP32-S3`
- `ESP-IDF`
- `TinyUSB`
- `Wi-Fi AP`
- `TCP`
- `C# .NET 8 WPF`
- overlay fullscreen na jednym monitorze
- jawny tryb `Remote Active`
- clipboard tylko jako typed paste

To da wersję, którą da się zbudować szybko, testować lokalnie i potem rozszerzać bez przepisywania podstaw całej architektury.
