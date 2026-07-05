# Reference material

- `Pinout_From_Seller/ESP32-S3-0.96LCD.pdf` - the board pinout sheet shipped by
  the seller of the "Pocket-Dongle-S3 0.96" (a LilyGO T-Dongle-S3 variant).
  A distilled pin table lives in [`../HARDWARE.md`](../HARDWARE.md).

Not included in the repository (kept only in local checkouts, see `.gitignore`):

- `OriginalFirmwareFor_PocketDongleS3/` - a copy of the vendor firmware repo;
  use the upstream instead: <https://github.com/Xinyuan-LilyGO/T-Dongle-S3>
- `Pinout_From_Seller/Pocket-Dongle-S3-0.96/` - the seller's full Arduino demo
  package (third-party libraries, ~600 MB)
- `logs_from_microSD/` - personal debug logs pulled from a dongle's microSD card
