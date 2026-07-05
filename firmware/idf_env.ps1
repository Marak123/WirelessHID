# Loads the ESP-IDF environment for the WireHID firmware scripts.
#
# Resolution order:
#   1. <repo root>\IDF_Powershell_Profile.ps1 - your local profile
#      (copy IDF_Powershell_Profile.example.ps1 and adjust the paths)
#   2. An already-activated ESP-IDF PowerShell (IDF_PATH + IDF_PYTHON_ENV_PATH set)
#
# Dot-source this file; it defines $idfPython and $idfPy for the caller.

$workspaceRoot = Split-Path -Parent $PSScriptRoot
$idfProfile = Join-Path $workspaceRoot "IDF_Powershell_Profile.ps1"

if (Test-Path $idfProfile) {
    . $idfProfile
}

if (-not $env:IDF_PATH -or -not $env:IDF_PYTHON_ENV_PATH) {
    throw (
        "ESP-IDF environment not found. Run this script from an ESP-IDF PowerShell, " +
        "or copy IDF_Powershell_Profile.example.ps1 to IDF_Powershell_Profile.ps1 " +
        "in the repository root and adjust it to your ESP-IDF installation."
    )
}

$idfPython = Join-Path $env:IDF_PYTHON_ENV_PATH "Scripts\python.exe"
$idfPy = Join-Path $env:IDF_PATH "tools\idf.py"

if (-not (Test-Path $idfPython)) {
    throw "ESP-IDF Python interpreter not found: $idfPython"
}

if (-not (Test-Path $idfPy)) {
    throw "idf.py not found: $idfPy"
}
