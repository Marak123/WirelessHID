# WireHID - local ESP-IDF profile (example)
#
# Copy this file to IDF_Powershell_Profile.ps1 (same directory) and adjust
# $IdfPath below to your ESP-IDF installation. The firmware build/flash
# scripts dot-source IDF_Powershell_Profile.ps1 automatically when present.
#
# If you prefer, you can skip this file entirely and simply run the scripts
# from an "ESP-IDF PowerShell" started via the Espressif installer - the
# scripts fall back to an already-activated environment.
#
# Firmware is developed and tested against ESP-IDF v6.0 (target: esp32s3).

$IdfPath = if ($env:IDF_PATH) { $env:IDF_PATH } else { "C:\esp\v6.0\esp-idf" }

if (-not (Test-Path (Join-Path $IdfPath "export.ps1"))) {
    throw "ESP-IDF not found at '$IdfPath'. Edit IDF_Powershell_Profile.ps1 and set `$IdfPath to your ESP-IDF checkout."
}

# The official export script sets IDF_PATH, IDF_PYTHON_ENV_PATH, PATH, etc.
. (Join-Path $IdfPath "export.ps1")
