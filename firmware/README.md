# WireHID Firmware

Docelowy firmware dla Twojej płytki `Pocket-Dongle-S3 0.96"` na `ESP32-S3`.

## Tryby pracy

### Runtime

- `USB HID + CDC`
- `BLE` jako główny link do hosta
- `Wi‑Fi SoftAP + TCP` jako fallback
- logi na `microSD`
- typed paste `host -> dongle`
- LCD ze statusem pracy

### Maintenance

- `USB MSC + CDC`
- karta `microSD` widoczna jako dysk USB
- import `config.json`
- odczyt logów runtime

Tryb maintenance uruchamiasz na dwa sposoby:
- trzymając `BOOT` podczas resetu lub podłączenia zasilania
- przytrzymując `BOOT` przez około `2 sekundy` już w czasie normalnej pracy; dongle zrestartuje się wtedy do `MSC + CDC`

### ADB Bridge (tylko obraz HID+ADB)

- `USB Host` do telefonu Android + tunel `TCP :5039` po Wi‑Fi
- wejście: komenda `enter_adb_mode` z hosta albo `3x krótki klik BOOT`
- wyjście: `3x krótki klik BOOT` (powrót do HID runtime)

## Dwa obrazy firmware

| Obraz | Build | Flash | Katalog builda | Artefakty |
|---|---|---|---|---|
| HID (domyślny, bez ADB) | `.\build_firmware.ps1` | `.\flash_firmware.ps1 -Port COM5` | `build/` | `out/hid/` |
| HID+ADB | `.\build_firmware_adb.ps1` | `.\flash_firmware_adb.ps1 -Port COM5` | `build-adb/` | `out/hid-adb/` |

Obraz HID nie zawiera mostka ADB (`CONFIG_WIREHID_ENABLE_ADB_BRIDGE` wyłączony w `sdkconfig`);
na żądanie trybu ADB odpowie komunikatem `Not enabled / Flash HID+ADB bin` na LCD.
Wariant ADB używa `sdkconfig.adb` + `sdkconfig.adb.defaults` i buduje się do osobnego katalogu,
więc oba obrazy mogą istnieć równolegle.

## Funkcje

- klawiatura HID
- mysz HID
- `BLE GATT UART` zgodny z hostem Windows
- `Wi‑Fi SoftAP`
- heartbeat i `release_all`
- typed paste
- ekran `ST7735 80x160`
- logi runtime na `microSD`
- import konfiguracji z `config.json`

## Build

```powershell
cd P:\Programowanie\Github-Projects\WirelessHID\firmware
.\build_firmware.ps1        # obraz HID
.\build_firmware_adb.ps1    # obraz HID+ADB
```

Ręcznie:

```powershell
cd P:\Programowanie\Github-Projects\WirelessHID
. .\IDF_Powershell_Profile.ps1
Set-Location .\firmware
idf.py build
```

## Flash i monitor

```powershell
cd P:\Programowanie\Github-Projects\WirelessHID\firmware
.\flash_firmware.ps1 -Port COM5         # obraz HID
.\flash_firmware_adb.ps1 -Port COM5     # obraz HID+ADB
.\monitor_firmware.ps1 -Port COM5       # monitor (ELF z build/)
.\monitor_firmware.ps1 -Port COM5 -Adb  # monitor obrazu HID+ADB (ELF z build-adb/)
```

## Artefakty

Po buildzie:

- obraz HID: `firmware/out/hid/` (`bootloader.bin`, `partition-table.bin`, `wirehid_hid.bin`)
- obraz HID+ADB: `firmware/out/hid-adb/` (`bootloader.bin`, `partition-table.bin`, `wirehid_hid_adb.bin`)

## `config.json`

Przykład:

```json
{
  "device_name": "WireHID-Desk",
  "wifi": {
    "enabled": true,
    "ssid": "WireHID-Desk",
    "password": "wirehid123",
    "channel": 6,
    "port": 39891
  },
  "bluetooth": {
    "enabled": true,
    "name": "WireHID-Desk"
  }
}
```

W maintenance firmware:

- pokazuje kartę jako dysk USB,
- pozwala wrzucić `config.json`,
- po następnym zwykłym starcie wczytuje konfigurację do `NVS`,
- usuwa `config.json`,
- zapisuje błędy importu do `logs/config-error.log`.

## Piny dopasowane do Twojej płytki

### LCD ST7735

- `MOSI = GPIO 11`
- `SCLK = GPIO 10`
- `CS = GPIO 12`
- `DC = GPIO 13`
- `RST = GPIO 14`
- `BCKL = GPIO 38`

### SD_MMC

- `D0 = GPIO 16`
- `D1 = GPIO 15`
- `D2 = GPIO 48`
- `D3 = GPIO 47`
- `CLK = GPIO 17`
- `CMD = GPIO 18`

### BOOT

- `GPIO 0`

### Opcjonalny LED

Kod ma obsługę linii `GPIO 40/39`, ale Twoja rewizja płytki najpewniej nie ma faktycznie obsadzonej diody, więc brak świecenia jest normalny.

## Transport hosta

Firmware przyjmuje protokół `WireHID v3`:

- `H,app,3,transport` handshake
- `P` heartbeat
- `R` release all
- `K,down,hid_usage,hid_modifier` klawiatura
- `m,dx,dy` ruch myszy
- `b,down,flags` przyciski myszy
- `w,delta` kółko myszy

JSON jest zachowany jako fallback i dla schowka. Log `RX stats` pokazuje liczbę odebranych pakietów `key`, `mouse` i `control`; jeśli host pokazuje `TX stats`, a dongiel nie pokazuje `RX stats`, problem jest w linku BLE/TCP, nie w HID.

### BLE

Usługa:

- `6E400001-B5A3-F393-E0A9-E50E24DCCA9E`

Charakterystyki:

- RX `6E400002-B5A3-F393-E0A9-E50E24DCCA9E`
- TX `6E400003-B5A3-F393-E0A9-E50E24DCCA9E`

Firmware używa stabilnej publicznej tożsamości BLE i trybu `unpaired GATT`, czyli host łączy się bez klasycznego parowania systemowego. To upraszcza reconnect i usuwa problemy z bondami po restarcie dongla.

### Wi‑Fi fallback

- SoftAP domyślnie startuje z konfiguracji w `NVS`
- port domyślny: `39891`
- po wejściu aktywnej sesji BLE Wi‑Fi przestaje być transportem aktywnym

## Logi i diagnostyka

- USB `CDC` do `idf.py monitor`
- `microSD/logs/wirehid.log`
- `microSD/logs/config-error.log`

## Ograniczenia

- `ESP32-S3` wspiera `BLE`, nie `Bluetooth Classic SPP`
- typed paste na donglu jest aktualnie `ASCII-first`
- maintenance mode wymaga restartu; możesz go wymusić przytrzymaniem `BOOT` w czasie pracy albo trzymając `BOOT` przy starcie
