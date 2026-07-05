param(
    [switch]$Reconfigure
)

$ErrorActionPreference = "Stop"

. (Join-Path $PSScriptRoot "idf_env.ps1")
Set-Location $PSScriptRoot

$buildDir = Join-Path $PSScriptRoot "build-adb"

function Get-CMakeHomeDirectory {
    param(
        [string]$CachePath
    )

    if (-not (Test-Path $CachePath)) {
        return $null
    }

    $entry = Select-String -Path $CachePath -Pattern '^CMAKE_HOME_DIRECTORY:INTERNAL=(.+)$' | Select-Object -First 1
    if (-not $entry) {
        return $null
    }

    return $entry.Matches[0].Groups[1].Value.Trim()
}

$expectedProjectDir = [System.IO.Path]::GetFullPath($PSScriptRoot)
$cachedProjectDir = Get-CMakeHomeDirectory -CachePath (Join-Path $buildDir "CMakeCache.txt")
if ($cachedProjectDir -and ([System.IO.Path]::GetFullPath($cachedProjectDir) -ne $expectedProjectDir)) {
    Write-Host "Detected stale ESP-IDF build cache for '$cachedProjectDir'. Removing $buildDir..." -ForegroundColor Yellow
    Remove-Item -LiteralPath $buildDir -Recurse -Force
}

$idfArgs = @(
    "-B", $buildDir,
    "-D", "SDKCONFIG=sdkconfig.adb",
    "-D", "SDKCONFIG_DEFAULTS=sdkconfig.defaults;sdkconfig.adb.defaults"
)

if ($Reconfigure) {
    & $idfPython $idfPy @idfArgs reconfigure
    if ($LASTEXITCODE -ne 0) {
        exit $LASTEXITCODE
    }
}

function Invoke-WireHidAdbBuild {
    & $idfPython $idfPy @idfArgs build
    $script:WireHidAdbBuildExitCode = $LASTEXITCODE
}

$script:WireHidAdbBuildExitCode = 0
Invoke-WireHidAdbBuild
$buildExitCode = $script:WireHidAdbBuildExitCode
if ($buildExitCode -ne 0 -and (Test-Path $buildDir)) {
    Write-Host "ADB build failed. Removing firmware\\build-adb and retrying once..." -ForegroundColor Yellow
    Remove-Item -LiteralPath $buildDir -Recurse -Force
    Invoke-WireHidAdbBuild
    $buildExitCode = $script:WireHidAdbBuildExitCode
}

if ($buildExitCode -eq 0) {
    $outDir = Join-Path $PSScriptRoot "out\hid-adb"
    New-Item -ItemType Directory -Force -Path $outDir | Out-Null
    Copy-Item -LiteralPath (Join-Path $buildDir "bootloader\bootloader.bin") -Destination (Join-Path $outDir "bootloader.bin") -Force
    Copy-Item -LiteralPath (Join-Path $buildDir "partition_table\partition-table.bin") -Destination (Join-Path $outDir "partition-table.bin") -Force
    Copy-Item -LiteralPath (Join-Path $buildDir "wirehid_esp32s3.bin") -Destination (Join-Path $outDir "wirehid_hid_adb.bin") -Force
    Write-Host "HID+ADB firmware artifacts copied to: $outDir" -ForegroundColor Green
}

exit $buildExitCode
