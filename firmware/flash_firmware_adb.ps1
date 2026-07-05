param(
    [Parameter(Mandatory = $true)]
    [string]$Port,
    [switch]$Monitor
)

$ErrorActionPreference = "Stop"

. (Join-Path $PSScriptRoot "idf_env.ps1")
Set-Location $PSScriptRoot

$buildDir = Join-Path $PSScriptRoot "build-adb"

# idf.py flash rebuilds first, so drop a build cache left by another checkout path.
$cacheEntry = $null
if (Test-Path (Join-Path $buildDir "CMakeCache.txt")) {
    $cacheEntry = Select-String -Path (Join-Path $buildDir "CMakeCache.txt") -Pattern '^CMAKE_HOME_DIRECTORY:INTERNAL=(.+)$' | Select-Object -First 1
}
if ($cacheEntry) {
    $cachedProjectDir = [System.IO.Path]::GetFullPath($cacheEntry.Matches[0].Groups[1].Value.Trim())
    if ($cachedProjectDir -ne [System.IO.Path]::GetFullPath($PSScriptRoot)) {
        Write-Host "Detected stale ESP-IDF build cache for '$cachedProjectDir'. Removing $buildDir..." -ForegroundColor Yellow
        Remove-Item -LiteralPath $buildDir -Recurse -Force
    }
}

$idfArgs = @(
    "-B", $buildDir,
    "-D", "SDKCONFIG=sdkconfig.adb",
    "-D", "SDKCONFIG_DEFAULTS=sdkconfig.defaults;sdkconfig.adb.defaults"
)

& $idfPython $idfPy @idfArgs -p $Port flash
if ($LASTEXITCODE -ne 0) {
    exit $LASTEXITCODE
}

if ($Monitor) {
    & $idfPython $idfPy @idfArgs -p $Port monitor
    exit $LASTEXITCODE
}
