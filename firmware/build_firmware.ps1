param(
    [switch]$Reconfigure
)

$ErrorActionPreference = "Stop"

. (Join-Path $PSScriptRoot "idf_env.ps1")
Set-Location $PSScriptRoot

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
$buildDir = Join-Path $PSScriptRoot "build"
$cachedProjectDir = Get-CMakeHomeDirectory -CachePath (Join-Path $buildDir "CMakeCache.txt")
if ($cachedProjectDir -and ([System.IO.Path]::GetFullPath($cachedProjectDir) -ne $expectedProjectDir)) {
    Write-Host "Detected stale ESP-IDF build cache for '$cachedProjectDir'. Removing $buildDir..." -ForegroundColor Yellow
    Remove-Item -LiteralPath $buildDir -Recurse -Force
}

if ($Reconfigure) {
    & $idfPython $idfPy reconfigure
    if ($LASTEXITCODE -ne 0) {
        exit $LASTEXITCODE
    }
}

function Invoke-WireHidBuild {
    & $idfPython $idfPy build
    $script:WireHidBuildExitCode = $LASTEXITCODE
}

$script:WireHidBuildExitCode = 0
Invoke-WireHidBuild
$buildExitCode = $script:WireHidBuildExitCode
if ($buildExitCode -ne 0) {
    $buildDir = Join-Path $PSScriptRoot "build"
    if (Test-Path $buildDir) {
        Write-Host "Build failed. Removing firmware\\build and retrying once..." -ForegroundColor Yellow
        Remove-Item -LiteralPath $buildDir -Recurse -Force
        Invoke-WireHidBuild
        $buildExitCode = $script:WireHidBuildExitCode
    }
}

if ($buildExitCode -eq 0) {
    $outDir = Join-Path $PSScriptRoot "out\hid"
    New-Item -ItemType Directory -Force -Path $outDir | Out-Null
    Copy-Item -LiteralPath (Join-Path $PSScriptRoot "build\bootloader\bootloader.bin") -Destination (Join-Path $outDir "bootloader.bin") -Force
    Copy-Item -LiteralPath (Join-Path $PSScriptRoot "build\partition_table\partition-table.bin") -Destination (Join-Path $outDir "partition-table.bin") -Force
    Copy-Item -LiteralPath (Join-Path $PSScriptRoot "build\wirehid_esp32s3.bin") -Destination (Join-Path $outDir "wirehid_hid.bin") -Force
    Write-Host "HID firmware artifacts copied to: $outDir" -ForegroundColor Green
}

exit $buildExitCode
