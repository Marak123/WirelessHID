# WireHID Host Deployment

Build:

```powershell
.\deploy\build_exe.ps1 -InstallRequirements
```

Output:

- `dist\WireHIDHost.exe` - single-file Windows app, no console window.
- `release\WireHIDHost.exe` - copy ready for daily use.
- `WireHIDHost-deployment.zip` - EXE plus startup install/uninstall scripts.

Autostart:

```powershell
.\release\install_startup_task.ps1 -StartNow
```

This creates a per-user Scheduled Task at logon. It is intentionally not a Windows Service, because services run in Session 0 and cannot reliably own a tray icon, desktop overlay or low-level input hooks in the logged-in user's session.

Remove autostart:

```powershell
.\release\uninstall_startup_task.ps1
```

Runtime:

- `Ctrl+Alt+F12` arms or disarms the selected monitor.
- `Ctrl+Shift+V` sends host clipboard text to the dongle.
- The tray icon uses green/yellow/red status badges.
- The app starts with `--hidden` from autostart, stays in tray, and keeps hooks off until needed.
- The native hook DLL is bundled into the EXE; target laptops do not need Python, CMake or GCC.
