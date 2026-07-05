# WireHID transport & protocol

The host app and firmware speak a lightweight **line protocol ("WireHID v3")**
for realtime input, with JSON as a fallback and for clipboard payloads. The same
protocol runs over both transports (BLE and TCP); only the framing differs.

## Transports

| Transport | Role | Endpoint |
|---|---|---|
| **BLE** (primary) | Nordic‑UART‑style GATT service | see UUIDs below |
| **Wi‑Fi / TCP** (fallback) | dongle SoftAP + TCP server | `192.168.4.1:39891` |
| **TCP** (local tester) | loopback for the client tester | `127.0.0.1:39891` |

The host `auto` mode tries BLE first and falls back to TCP. When a BLE session is
active the dongle pauses Wi‑Fi to keep a single owner of the HID state.

### BLE GATT service

Nordic‑UART‑compatible, so no classic Windows pairing is required:

| Role | UUID |
|---|---|
| Service | `6E400001-B5A3-F393-E0A9-E50E24DCCA9E` |
| RX (host → dongle, write / write‑no‑response) | `6E400002-B5A3-F393-E0A9-E50E24DCCA9E` |
| TX (dongle → host, notify) | `6E400003-B5A3-F393-E0A9-E50E24DCCA9E` |

Input events use **write‑without‑response** for low latency; the hello banner and
clipboard text use confirmed writes. Multiple event lines are packed into a
single BLE write (up to the negotiated MTU) so many events ship per connection
interval instead of paying per‑write latency.

## Line protocol (host → dongle)

Each message is one `\n`‑terminated ASCII line:

| Line | Meaning |
|---|---|
| `H,<app>,3,<transport>` | hello / handshake (e.g. `H,wirehid-host,3,ble`) |
| `P` | heartbeat (keep‑alive) |
| `R` | release all keys/buttons |
| `K,<down>,<hid_usage>,<hid_modifier>` | key event (`down` = 1/0) |
| `m,<dx>,<dy>` | relative mouse move |
| `b,<down>,<flags>` | mouse button (`flags` = button bitmask) |
| `w,<delta>` | mouse wheel |

Anything that is not a recognized fast line is parsed as JSON. Control JSON is
used for `clipboard_text`, `release_all`, `heartbeat` and `enter_adb_mode`.

### Timing / safety

- Host sends a heartbeat (`P`) roughly every 0.5 s.
- The dongle's safety guard releases all input if no packet arrives within the
  heartbeat timeout (~1.2 s), so nothing sticks on the target if the link drops.
- On disconnect (BLE or TCP) the dongle issues a `release_all` locally.

## Diagnostics

- Host log: `host-app/runtime/logs/wirehid-host.log` prints `TX stats`
  (events/sec, bytes, queue depth).
- Dongle log (microSD `logs/wirehid.log`, or `idf.py monitor`) prints `RX stats`
  (received key/mouse/control counts) plus HID report counters.
- If the host shows `TX stats` but the dongle shows no `RX stats`, the problem is
  in the link (BLE/TCP), not in the HID layer.

For BLE discovery issues use `host-app/wirehid_ble_diag.py` — it dumps scan
results, advertised name/service UUIDs, RSSI, the GATT service/characteristic
list, and the moment Windows tears the link down.
