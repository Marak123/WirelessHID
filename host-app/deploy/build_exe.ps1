param(
    [switch]$InstallRequirements,
    [switch]$SkipUpx,
    [switch]$ForceFinalUpx
)

$ErrorActionPreference = "Stop"

$HostAppRoot = Split-Path -Parent $PSScriptRoot
$DistDir = Join-Path $HostAppRoot "dist"
$ReleaseDir = Join-Path $HostAppRoot "release"
$PyInstallerBuildDir = Join-Path $HostAppRoot "build\pyinstaller"
$PackageAssetDir = Join-Path $HostAppRoot "runtime\package-assets\native"
$PackageDll = Join-Path $PackageAssetDir "wirehid_capture_native.dll"
$IconPath = Join-Path $HostAppRoot "runtime\wirehid.ico"
$PngPath = Join-Path $HostAppRoot "icon.png"
$EntryPoint = Join-Path $HostAppRoot "run_host.py"

function Invoke-Checked {
    param(
        [Parameter(Mandatory = $true)]
        [scriptblock]$Command,
        [Parameter(Mandatory = $true)]
        [string]$Message
    )

    & $Command
    if ($LASTEXITCODE -ne 0) {
        throw "$Message Exit code: $LASTEXITCODE"
    }
}

$Python = (Get-Command python -ErrorAction Stop).Source

Push-Location $HostAppRoot
try {
    if ($InstallRequirements) {
        Invoke-Checked -Message "pip install failed." -Command {
            & $Python -m pip install -r (Join-Path $HostAppRoot "requirements.txt")
        }
    }

    Invoke-Checked -Message "Icon generation failed." -Command {
        & $Python -c "from wirehid_icons import ensure_ico, ensure_status_icos; ensure_ico(); ensure_status_icos()"
    }

    $NativeOutput = & $Python (Join-Path $HostAppRoot "build_native.py") --force
    if ($LASTEXITCODE -ne 0) {
        throw "Native DLL build failed."
    }
    $NativeDll = ($NativeOutput | Where-Object { $_ -match '\.dll$' } | Select-Object -Last 1).Trim()
    if (-not $NativeDll -or -not (Test-Path $NativeDll)) {
        throw "Native DLL path was not produced by build_native.py."
    }

    New-Item -ItemType Directory -Force -Path $PackageAssetDir | Out-Null
    Copy-Item -LiteralPath $NativeDll -Destination $PackageDll -Force

    $Upx = Get-Command upx -ErrorAction SilentlyContinue
    if (-not $Upx) {
        $KnownUpx = "C:\Programs\Python\upx-4.2.4\upx.exe"
        if (Test-Path $KnownUpx) {
            $Upx = Get-Item $KnownUpx
        }
    }

    $PyInstallerArgs = @(
        "-m", "PyInstaller",
        "--noconfirm",
        "--clean",
        "--onefile",
        "--windowed",
        "--name", "WireHIDHost",
        "--distpath", $DistDir,
        "--workpath", $PyInstallerBuildDir,
        "--specpath", $PyInstallerBuildDir,
        "--icon", $IconPath,
        "--add-data", "$PngPath;.",
        "--add-binary", "$PackageDll;native",
        "--collect-submodules", "bleak",
        "--collect-submodules", "winrt",
        "--collect-submodules", "winrt.windows.foundation",
        "--collect-submodules", "winrt.windows.devices",
        "--collect-submodules", "winrt.windows.storage",
        "--hidden-import", "winrt.windows.foundation",
        "--hidden-import", "winrt.windows.foundation.collections",
        "--hidden-import", "winrt.windows.devices.bluetooth",
        "--hidden-import", "winrt.windows.devices.bluetooth.genericattributeprofile",
        "--hidden-import", "winrt.windows.devices.enumeration",
        "--hidden-import", "winrt.windows.devices.radios",
        "--hidden-import", "winrt.windows.storage.streams"
    )

    if (-not $SkipUpx -and $Upx) {
        $PyInstallerArgs += @("--upx-dir", (Split-Path -Parent $Upx.Source))
        $PyInstallerArgs += @("--upx-exclude", "wirehid_capture_native.dll")
    } elseif ($SkipUpx) {
        $PyInstallerArgs += "--noupx"
    }

    $PyInstallerArgs += $EntryPoint

    Invoke-Checked -Message "PyInstaller build failed." -Command {
        & $Python @PyInstallerArgs
    }

    $ExePath = Join-Path $DistDir "WireHIDHost.exe"
    if (-not (Test-Path $ExePath)) {
        throw "Expected EXE is missing: $ExePath"
    }

    if (-not $SkipUpx -and $Upx -and $ForceFinalUpx) {
        & $Upx.Source --best --lzma --force $ExePath
        if ($LASTEXITCODE -ne 0) {
            Write-Warning "Forced UPX final EXE compression failed. The PyInstaller EXE is still usable."
        }
    } elseif (-not $SkipUpx) {
        if ($Upx) {
            Write-Host "UPX was used by PyInstaller for eligible bundled binaries. Final EXE compression is skipped by default because PyInstaller bootloaders with GUARD_CF are not safely packable." -ForegroundColor DarkYellow
        } else {
            Write-Warning "UPX not found. PyInstaller onefile compression was used, but bundled binaries were not UPX-compressed."
        }
    }

    New-Item -ItemType Directory -Force -Path $ReleaseDir | Out-Null
    $ReleaseRuntime = Join-Path $ReleaseDir "runtime"
    if (Test-Path $ReleaseRuntime) {
        Remove-Item -LiteralPath $ReleaseRuntime -Recurse -Force
    }
    Copy-Item -LiteralPath $ExePath -Destination (Join-Path $ReleaseDir "WireHIDHost.exe") -Force
    Copy-Item -LiteralPath (Join-Path $PSScriptRoot "install_startup_task.ps1") -Destination $ReleaseDir -Force
    Copy-Item -LiteralPath (Join-Path $PSScriptRoot "uninstall_startup_task.ps1") -Destination $ReleaseDir -Force
    Copy-Item -LiteralPath (Join-Path $PSScriptRoot "install_startup_task.bat") -Destination $ReleaseDir -Force
    Copy-Item -LiteralPath (Join-Path $PSScriptRoot "uninstall_startup_task.bat") -Destination $ReleaseDir -Force
    Copy-Item -LiteralPath (Join-Path $PSScriptRoot "README_DEPLOYMENT.md") -Destination $ReleaseDir -Force

    $ZipPath = Join-Path $HostAppRoot "WireHIDHost-deployment.zip"
    if (Test-Path $ZipPath) {
        Remove-Item -LiteralPath $ZipPath -Force
    }
    Compress-Archive -Path (Join-Path $ReleaseDir "*") -DestinationPath $ZipPath -CompressionLevel Optimal

    Write-Host ""
    Write-Host "WireHID Host EXE ready:" -ForegroundColor Green
    Write-Host "  $ExePath"
    Write-Host "Release folder:" -ForegroundColor Green
    Write-Host "  $ReleaseDir"
    Write-Host "Deployment ZIP:" -ForegroundColor Green
    Write-Host "  $ZipPath"
}
finally {
    Pop-Location
}
