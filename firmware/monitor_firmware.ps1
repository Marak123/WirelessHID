param(
    [Parameter(Mandatory = $true)]
    [string]$Port,
    [switch]$Adb
)

$ErrorActionPreference = "Stop"

. (Join-Path $PSScriptRoot "idf_env.ps1")
Set-Location $PSScriptRoot

# -Adb points the monitor at the HID+ADB build so backtraces decode
# against the ELF that is actually flashed.
$idfArgs = @()
if ($Adb) {
    $idfArgs = @(
        "-B", (Join-Path $PSScriptRoot "build-adb"),
        "-D", "SDKCONFIG=sdkconfig.adb",
        "-D", "SDKCONFIG_DEFAULTS=sdkconfig.defaults;sdkconfig.adb.defaults"
    )
}

& $idfPython $idfPy @idfArgs -p $Port monitor
exit $LASTEXITCODE
