param(
    [string]$ExePath = "",
    [string]$TaskName = "WireHID Host",
    [switch]$StartNow
)

$ErrorActionPreference = "Stop"

function Resolve-WireHidExe {
    param([string]$RequestedPath)

    if ($RequestedPath) {
        $resolved = Resolve-Path -LiteralPath $RequestedPath -ErrorAction Stop
        return $resolved.Path
    }

    $candidates = @(
        (Join-Path $PSScriptRoot "WireHIDHost.exe"),
        (Join-Path (Split-Path -Parent $PSScriptRoot) "release\WireHIDHost.exe"),
        (Join-Path (Split-Path -Parent $PSScriptRoot) "dist\WireHIDHost.exe")
    )

    foreach ($candidate in $candidates) {
        if (Test-Path $candidate) {
            return (Resolve-Path -LiteralPath $candidate).Path
        }
    }

    throw "Nie znaleziono WireHIDHost.exe. Podaj -ExePath albo uruchom najpierw build_exe.ps1."
}

$ResolvedExe = Resolve-WireHidExe -RequestedPath $ExePath
$Action = New-ScheduledTaskAction -Execute $ResolvedExe -Argument "--hidden" -WorkingDirectory (Split-Path -Parent $ResolvedExe)
$Trigger = New-ScheduledTaskTrigger -AtLogOn
$Principal = New-ScheduledTaskPrincipal -UserId "$env:USERDOMAIN\$env:USERNAME" -LogonType Interactive -RunLevel Limited
$Settings = New-ScheduledTaskSettingsSet `
    -AllowStartIfOnBatteries `
    -DontStopIfGoingOnBatteries `
    -MultipleInstances IgnoreNew `
    -RestartCount 3 `
    -RestartInterval (New-TimeSpan -Minutes 1) `
    -ExecutionTimeLimit ([TimeSpan]::Zero)

Register-ScheduledTask `
    -TaskName $TaskName `
    -Action $Action `
    -Trigger $Trigger `
    -Principal $Principal `
    -Settings $Settings `
    -Description "WireHID host tray app, hotkeys and dongle reconnect at user logon." `
    -Force | Out-Null

Write-Host "Installed scheduled task '$TaskName' for current user." -ForegroundColor Green
Write-Host "EXE: $ResolvedExe"
Write-Host "Arguments: --hidden"

if ($StartNow) {
    Start-ScheduledTask -TaskName $TaskName
    Write-Host "Started '$TaskName'." -ForegroundColor Green
}
