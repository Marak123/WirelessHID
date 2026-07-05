from __future__ import annotations

import argparse
import ctypes
import logging
import os
import queue
import subprocess
import sys
import threading
import time
import unicodedata
import tkinter as tk
from ctypes import wintypes
from dataclasses import dataclass
from pathlib import Path
from tkinter import messagebox, scrolledtext, ttk

from wirehid_hid import vk_to_hid
from wirehid_icons import PNG_PATH, ensure_ico, ensure_status_icos
from wirehid_settings import HostSettings
from wirehid_transport import TransportClient
from wirehid_adb_proxy import AdbProxyService, DEFAULT_DONGLE_PORT as ADB_DONGLE_PORT, DEFAULT_LOCAL_PORT as ADB_LOCAL_PORT
from build_native import get_active_dll_path


ROOT = Path(__file__).resolve().parent
BUILD_DIR = ROOT / "build" / "native"
APP_ROOT = Path(sys.executable).resolve().parent if getattr(sys, "frozen", False) else ROOT
LOG_DIR = APP_ROOT / "runtime" / "logs"
LOG_DIR.mkdir(parents=True, exist_ok=True)
LOG_PATH = LOG_DIR / "wirehid-host.log"


WH_EVT_KEY_DOWN = 1
WH_EVT_KEY_UP = 2
WH_EVT_MOUSE_MOVE = 3
WH_EVT_MOUSE_BUTTON_DOWN = 4
WH_EVT_MOUSE_BUTTON_UP = 5
WH_EVT_MOUSE_WHEEL = 6
WH_EVT_HOOK_STARTED = 100
WH_EVT_HOOK_STOPPED = 101
WH_EVT_CAPTURE_ENTER = 102
WH_EVT_CAPTURE_LEAVE = 103

WH_FLAG_EXTENDED = 0x0001
WH_FLAG_INJECTED = 0x0002
WH_FLAG_ALTDOWN = 0x0004
WH_FLAG_MOUSE_INSIDE = 0x0008
WH_FLAG_LEFT_BUTTON = 0x0100
WH_FLAG_RIGHT_BUTTON = 0x0200
WH_FLAG_MIDDLE_BUTTON = 0x0400
WH_FLAG_X1_BUTTON = 0x0800
WH_FLAG_X2_BUTTON = 0x1000

CTRL_VK = 0x11
ALT_VK = 0x12
SHIFT_VK = 0x10
ESC_VK = 0x1B
F12_VK = 0x7B
VK_LCONTROL = 0xA2
VK_RCONTROL = 0xA3
VK_LSHIFT = 0xA0
VK_RSHIFT = 0xA1
VK_LMENU = 0xA4
VK_RMENU = 0xA5
CAPACITY = 512

WM_APP = 0x8000
WM_TRAYICON = WM_APP + 1
WM_TRAY_UPDATE = WM_APP + 2
WM_HOTKEY = 0x0312
WM_DESTROY = 0x0002
WM_CLOSE = 0x0010
WM_RBUTTONUP = 0x0205
WM_LBUTTONDBLCLK = 0x0203
IDI_APPLICATION = 32512

ID_TRAY_SHOW = 1001
ID_TRAY_TOGGLE_REMOTE = 1002
ID_TRAY_EXIT = 1003
ID_TRAY_ENTER_ADB = 1004
ID_TRAY_TOGGLE_ADB_PROXY = 1005
ID_HOTKEY_TOGGLE = 1
ID_HOTKEY_CLIPBOARD = 2

TPM_RETURNCMD = 0x0100
TPM_BOTTOMALIGN = 0x0020
TPM_LEFTALIGN = 0x0000

NIM_ADD = 0x00000000
NIM_MODIFY = 0x00000001
NIM_DELETE = 0x00000002
NIF_MESSAGE = 0x00000001
NIF_ICON = 0x00000002
NIF_TIP = 0x00000004
MOD_ALT = 0x0001
MOD_CONTROL = 0x0002
MOD_SHIFT = 0x0004
IMAGE_ICON = 1
LR_LOADFROMFILE = 0x00000010
LR_DEFAULTSIZE = 0x00000040
ERROR_ALREADY_EXISTS = 183

user32 = ctypes.WinDLL("user32", use_last_error=True)
kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
shell32 = ctypes.WinDLL("shell32", use_last_error=True)
winmm = ctypes.WinDLL("winmm", use_last_error=True)

LRESULT = ctypes.c_longlong if ctypes.sizeof(ctypes.c_void_p) == 8 else ctypes.c_long
WPARAM = ctypes.c_size_t
LPARAM = ctypes.c_ssize_t
HINSTANCE = wintypes.HMODULE
HICON = wintypes.HANDLE
HCURSOR = wintypes.HANDLE
HBRUSH = wintypes.HANDLE
WNDPROC = ctypes.WINFUNCTYPE(LRESULT, wintypes.HWND, wintypes.UINT, WPARAM, LPARAM)
MONITORENUMPROC = ctypes.WINFUNCTYPE(
    wintypes.BOOL,
    wintypes.HMONITOR,
    wintypes.HDC,
    ctypes.c_void_p,
    LPARAM,
)

user32.DefWindowProcW.argtypes = [wintypes.HWND, wintypes.UINT, WPARAM, LPARAM]
user32.DefWindowProcW.restype = LRESULT
user32.LoadImageW.argtypes = [wintypes.HINSTANCE, wintypes.LPCWSTR, wintypes.UINT, ctypes.c_int, ctypes.c_int, wintypes.UINT]
user32.LoadImageW.restype = HICON


class WireHidEvent(ctypes.Structure):
    _fields_ = [
        ("type", wintypes.DWORD),
        ("flags", wintypes.DWORD),
        ("timestamp_ms", wintypes.DWORD),
        ("x", ctypes.c_int32),
        ("y", ctypes.c_int32),
        ("data", ctypes.c_int32),
        ("vk_code", wintypes.DWORD),
        ("scan_code", wintypes.DWORD),
    ]


class POINT(ctypes.Structure):
    _fields_ = [("x", wintypes.LONG), ("y", wintypes.LONG)]


user32.GetCursorPos.argtypes = [ctypes.POINTER(POINT)]
user32.GetCursorPos.restype = wintypes.BOOL


class RECT(ctypes.Structure):
    _fields_ = [
        ("left", wintypes.LONG),
        ("top", wintypes.LONG),
        ("right", wintypes.LONG),
        ("bottom", wintypes.LONG),
    ]


class MONITORINFOEXW(ctypes.Structure):
    _fields_ = [
        ("cbSize", wintypes.DWORD),
        ("rcMonitor", RECT),
        ("rcWork", RECT),
        ("dwFlags", wintypes.DWORD),
        ("szDevice", wintypes.WCHAR * 32),
    ]


class WNDCLASSW(ctypes.Structure):
    _fields_ = [
        ("style", wintypes.UINT),
        ("lpfnWndProc", WNDPROC),
        ("cbClsExtra", ctypes.c_int),
        ("cbWndExtra", ctypes.c_int),
        ("hInstance", HINSTANCE),
        ("hIcon", HICON),
        ("hCursor", HCURSOR),
        ("hbrBackground", HBRUSH),
        ("lpszMenuName", wintypes.LPCWSTR),
        ("lpszClassName", wintypes.LPCWSTR),
    ]


class GUID(ctypes.Structure):
    _fields_ = [
        ("Data1", wintypes.DWORD),
        ("Data2", wintypes.WORD),
        ("Data3", wintypes.WORD),
        ("Data4", ctypes.c_ubyte * 8),
    ]


class NOTIFYICONDATAW(ctypes.Structure):
    _fields_ = [
        ("cbSize", wintypes.DWORD),
        ("hWnd", wintypes.HWND),
        ("uID", wintypes.UINT),
        ("uFlags", wintypes.UINT),
        ("uCallbackMessage", wintypes.UINT),
        ("hIcon", HICON),
        ("szTip", wintypes.WCHAR * 128),
        ("dwState", wintypes.DWORD),
        ("dwStateMask", wintypes.DWORD),
        ("szInfo", wintypes.WCHAR * 256),
        ("uVersion", wintypes.UINT),
        ("szInfoTitle", wintypes.WCHAR * 64),
        ("dwInfoFlags", wintypes.DWORD),
        ("guidItem", GUID),
        ("hBalloonIcon", HICON),
    ]


class UILogHandler(logging.Handler):
    def __init__(self) -> None:
        super().__init__()
        self.queue: queue.Queue[str] = queue.Queue()

    def emit(self, record: logging.LogRecord) -> None:
        self.queue.put(self.format(record))


@dataclass(slots=True)
class MonitorSpec:
    name: str
    left: int
    top: int
    right: int
    bottom: int
    primary: bool

    @property
    def width(self) -> int:
        return self.right - self.left

    @property
    def height(self) -> int:
        return self.bottom - self.top

    @property
    def label(self) -> str:
        suffix = " [primary]" if self.primary else ""
        return f"{self.name}: {self.width}x{self.height} @ ({self.left},{self.top}){suffix}"


def setup_logging() -> tuple[logging.Logger, UILogHandler]:
    logger = logging.getLogger("wirehid")
    logger.setLevel(logging.INFO)
    logger.handlers.clear()

    formatter = logging.Formatter("%(asctime)s | %(levelname)s | %(message)s")

    log_path = LOG_PATH
    try:
        file_handler = logging.FileHandler(log_path, encoding="utf-8")
    except PermissionError:
        log_path = LOG_DIR / f"wirehid-host-{os.getpid()}.log"
        file_handler = logging.FileHandler(log_path, encoding="utf-8")
    file_handler.setFormatter(formatter)

    ui_handler = UILogHandler()
    ui_handler.setFormatter(formatter)

    logger.addHandler(file_handler)
    logger.addHandler(ui_handler)
    logger.info("Logging to %s", log_path)
    return logger, ui_handler


def _native_dll_loads(dll_path: Path) -> bool:
    try:
        add_runtime_search_paths(dll_path)
        ctypes.WinDLL(str(dll_path))
        return True
    except OSError:
        return False


def ensure_native_built(force: bool = False) -> Path:
    active_path = get_active_dll_path()
    if getattr(sys, "frozen", False):
        if active_path.exists():
            return active_path
        raise RuntimeError(
            "Packaged native DLL is missing. Rebuild WireHIDHost.exe with scripts\\build-host-exe.bat."
        )

    if active_path.exists() and not force:
        if _native_dll_loads(active_path):
            return active_path
        # The pointed-at DLL exists but cannot be loaded (stale artifact or
        # missing runtime deps) - rebuild a fresh one instead of failing later.
        logging.getLogger("wirehid").warning(
            "Active native DLL failed to load (%s); rebuilding.", active_path
        )
        force = True

    cmd = [sys.executable, str(ROOT / "build_native.py")]
    if force:
        cmd.append("--force")

    result = subprocess.run(cmd, cwd=ROOT, text=True, capture_output=True)
    if result.returncode != 0:
        details = "\n".join(part for part in (result.stdout.strip(), result.stderr.strip()) if part)
        raise RuntimeError(details or "Native build failed.")

    output_path: Path | None = None
    for line in reversed(result.stdout.splitlines()):
        candidate = Path(line.strip())
        if candidate.suffix.lower() == ".dll":
            output_path = candidate
            break

    if output_path is None:
        output_path = get_active_dll_path()

    if not output_path.exists():
        raise RuntimeError("Native build completed but DLL is missing.")
    return output_path


_DLL_DIRECTORY_HANDLES: list[object] = []
_APP_SINGLETON_HANDLE = None


def add_runtime_search_paths(dll_path: Path) -> None:
    candidates = [dll_path.parent]
    for directory in candidates:
        path = Path(directory)
        if not path.exists():
            continue
        os.environ["PATH"] = str(path) + os.pathsep + os.environ.get("PATH", "")
        try:
            _DLL_DIRECTORY_HANDLES.append(os.add_dll_directory(str(path)))
        except (AttributeError, FileNotFoundError):
            pass


def acquire_single_instance() -> bool:
    global _APP_SINGLETON_HANDLE
    _APP_SINGLETON_HANDLE = kernel32.CreateMutexW(None, False, "Local\\WireHidHostSingleton")
    if not _APP_SINGLETON_HANDLE:
        return True
    return ctypes.get_last_error() != ERROR_ALREADY_EXISTS


def release_single_instance() -> None:
    global _APP_SINGLETON_HANDLE
    if _APP_SINGLETON_HANDLE:
        kernel32.CloseHandle(_APP_SINGLETON_HANDLE)
        _APP_SINGLETON_HANDLE = None


class NativeBridge:
    def __init__(self, dll_path: Path) -> None:
        self.path = Path(dll_path)
        add_runtime_search_paths(self.path)
        self.dll = ctypes.WinDLL(str(self.path))
        self._configure_signatures()
        # Reused by poll_events; safe because the single pump thread consumes
        # the returned views before it polls again.
        self._poll_buffer = (WireHidEvent * CAPACITY)()

    def _configure_signatures(self) -> None:
        self.dll.wirehid_start.argtypes = []
        self.dll.wirehid_start.restype = ctypes.c_int
        self.dll.wirehid_stop.argtypes = []
        self.dll.wirehid_stop.restype = None
        self.dll.wirehid_is_running.argtypes = []
        self.dll.wirehid_is_running.restype = ctypes.c_int
        self.dll.wirehid_set_remote_active.argtypes = [ctypes.c_int]
        self.dll.wirehid_set_remote_active.restype = None
        self.dll.wirehid_set_keyboard_capture.argtypes = [ctypes.c_int]
        self.dll.wirehid_set_keyboard_capture.restype = None
        self.dll.wirehid_set_mouse_capture.argtypes = [ctypes.c_int]
        self.dll.wirehid_set_mouse_capture.restype = None
        self.dll.wirehid_set_swallow_keyboard.argtypes = [ctypes.c_int]
        self.dll.wirehid_set_swallow_keyboard.restype = None
        self.dll.wirehid_set_swallow_mouse_buttons.argtypes = [ctypes.c_int]
        self.dll.wirehid_set_swallow_mouse_buttons.restype = None
        self.dll.wirehid_set_swallow_input.argtypes = [ctypes.c_int]
        self.dll.wirehid_set_swallow_input.restype = None
        self.dll.wirehid_set_capture_rect.argtypes = [ctypes.c_int, ctypes.c_int, ctypes.c_int, ctypes.c_int]
        self.dll.wirehid_set_capture_rect.restype = None
        self.dll.wirehid_poll_events.argtypes = [ctypes.POINTER(WireHidEvent), ctypes.c_int]
        self.dll.wirehid_poll_events.restype = ctypes.c_int
        self.dll.wirehid_get_queue_depth.argtypes = []
        self.dll.wirehid_get_queue_depth.restype = ctypes.c_int
        self.dll.wirehid_get_last_error.argtypes = [ctypes.c_wchar_p, ctypes.c_int]
        self.dll.wirehid_get_last_error.restype = ctypes.c_int

    def start(self) -> bool:
        return bool(self.dll.wirehid_start())

    def stop(self) -> None:
        self.dll.wirehid_stop()

    def is_running(self) -> bool:
        return bool(self.dll.wirehid_is_running())

    def set_remote_active(self, active: bool) -> None:
        self.dll.wirehid_set_remote_active(int(active))

    def configure(
        self,
        *,
        keyboard_capture: bool,
        mouse_capture: bool,
        swallow_keyboard: bool,
        swallow_mouse_buttons: bool,
    ) -> None:
        self.dll.wirehid_set_keyboard_capture(int(keyboard_capture))
        self.dll.wirehid_set_mouse_capture(int(mouse_capture))
        self.dll.wirehid_set_swallow_keyboard(int(swallow_keyboard))
        self.dll.wirehid_set_swallow_mouse_buttons(int(swallow_mouse_buttons))

    def set_capture_rect(self, monitor: MonitorSpec | None) -> None:
        if monitor is None:
            self.dll.wirehid_set_capture_rect(0, 0, 0, 0)
        else:
            self.dll.wirehid_set_capture_rect(monitor.left, monitor.top, monitor.right, monitor.bottom)

    def poll_events(self) -> list[WireHidEvent]:
        buffer = self._poll_buffer
        count = self.dll.wirehid_poll_events(buffer, CAPACITY)
        return [buffer[index] for index in range(count)]

    def get_queue_depth(self) -> int:
        return int(self.dll.wirehid_get_queue_depth())

    def get_last_error(self) -> str:
        buffer = ctypes.create_unicode_buffer(512)
        self.dll.wirehid_get_last_error(buffer, len(buffer))
        return buffer.value


class TrayIconService:
    def __init__(self, logger: logging.Logger, icon_paths: dict[str, Path] | None = None) -> None:
        self.logger = logger
        self.actions: queue.Queue[str] = queue.Queue()
        self._thread: threading.Thread | None = None
        self._class_name = f"WireHidTrayWindow_{id(self)}"
        self._wndproc_ref = None
        self._ready = threading.Event()
        self._hwnd = None
        self._tooltip = "WireHID Host"
        self._icon_paths = dict(icon_paths or {})
        self._icon_handles: dict[str, object] = {}
        self._icon_state = "default"

    def start(self) -> None:
        if self._thread and self._thread.is_alive():
            return
        self._thread = threading.Thread(target=self._run, name="WireHidTray", daemon=True)
        self._thread.start()
        self._ready.wait(timeout=5)

    def stop(self) -> None:
        if self._hwnd:
            user32.PostMessageW(self._hwnd, WM_CLOSE, 0, 0)
        if self._thread and self._thread.is_alive():
            self._thread.join(timeout=3)

    def set_tooltip(self, text: str) -> None:
        self._tooltip = text[:120]
        if self._hwnd:
            user32.PostMessageW(self._hwnd, WM_TRAY_UPDATE, 0, 0)

    def set_status_icon(self, state: str) -> None:
        normalized = state if state in self._icon_paths else "default"
        if normalized == self._icon_state:
            return
        self._icon_state = normalized
        if self._hwnd:
            user32.PostMessageW(self._hwnd, WM_TRAY_UPDATE, 0, 0)

    def drain_actions(self) -> list[str]:
        items: list[str] = []
        while True:
            try:
                items.append(self.actions.get_nowait())
            except queue.Empty:
                return items

    def _run(self) -> None:
        hinstance = kernel32.GetModuleHandleW(None)
        self._wndproc_ref = WNDPROC(self._window_proc)

        window_class = WNDCLASSW()
        window_class.lpfnWndProc = self._wndproc_ref
        window_class.hInstance = hinstance
        window_class.lpszClassName = self._class_name

        if not user32.RegisterClassW(ctypes.byref(window_class)):
            self.logger.warning("Tray window class registration failed.")
            self._ready.set()
            return

        self._hwnd = user32.CreateWindowExW(
            0,
            self._class_name,
            "WireHID Host Tray",
            0,
            0,
            0,
            0,
            0,
            None,
            None,
            hinstance,
            None,
        )
        if not user32.RegisterHotKey(self._hwnd, ID_HOTKEY_TOGGLE, MOD_CONTROL | MOD_ALT, F12_VK):
            self.logger.warning("Global hotkey Ctrl+Alt+F12 registration failed. Keyboard-hook fallback remains enabled.")
            self.actions.put("hotkey_register_failed")
        else:
            self.logger.info("Global hotkey Ctrl+Alt+F12 registered.")
            self.actions.put("hotkey_registered")
        if not user32.RegisterHotKey(self._hwnd, ID_HOTKEY_CLIPBOARD, MOD_CONTROL | MOD_SHIFT, ord("V")):
            self.logger.warning("Global hotkey Ctrl+Shift+V registration failed. Keyboard-hook fallback remains enabled.")
            self.actions.put("clipboard_hotkey_register_failed")
        else:
            self.logger.info("Global hotkey Ctrl+Shift+V registered.")
            self.actions.put("clipboard_hotkey_registered")
        self._add_icon()
        self._ready.set()

        message = wintypes.MSG()
        while user32.GetMessageW(ctypes.byref(message), None, 0, 0) > 0:
            user32.TranslateMessage(ctypes.byref(message))
            user32.DispatchMessageW(ctypes.byref(message))

        if self._hwnd:
            user32.UnregisterHotKey(self._hwnd, ID_HOTKEY_TOGGLE)
            user32.UnregisterHotKey(self._hwnd, ID_HOTKEY_CLIPBOARD)
            user32.DestroyWindow(self._hwnd)
            self._hwnd = None
        user32.UnregisterClassW(self._class_name, hinstance)

    def _resolve_icon_handle(self):
        if self._icon_state in self._icon_handles:
            return self._icon_handles[self._icon_state]

        icon_handle = None
        icon_path = self._icon_paths.get(self._icon_state) or self._icon_paths.get("default")
        if icon_path and icon_path.exists():
            icon_handle = user32.LoadImageW(None, str(icon_path), IMAGE_ICON, 0, 0, LR_LOADFROMFILE | LR_DEFAULTSIZE)
        if not icon_handle:
            icon_handle = user32.LoadIconW(None, ctypes.c_void_p(IDI_APPLICATION))
        self._icon_handles[self._icon_state] = icon_handle
        return icon_handle

    def _add_icon(self) -> None:
        nid = NOTIFYICONDATAW()
        nid.cbSize = ctypes.sizeof(NOTIFYICONDATAW)
        nid.hWnd = self._hwnd
        nid.uID = 1
        nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP
        nid.uCallbackMessage = WM_TRAYICON
        nid.hIcon = self._resolve_icon_handle()
        nid.szTip = self._tooltip
        shell32.Shell_NotifyIconW(NIM_ADD, ctypes.byref(nid))

    def _modify_icon(self) -> None:
        nid = NOTIFYICONDATAW()
        nid.cbSize = ctypes.sizeof(NOTIFYICONDATAW)
        nid.hWnd = self._hwnd
        nid.uID = 1
        nid.uFlags = NIF_ICON | NIF_TIP
        nid.hIcon = self._resolve_icon_handle()
        nid.szTip = self._tooltip
        shell32.Shell_NotifyIconW(NIM_MODIFY, ctypes.byref(nid))

    def _remove_icon(self) -> None:
        nid = NOTIFYICONDATAW()
        nid.cbSize = ctypes.sizeof(NOTIFYICONDATAW)
        nid.hWnd = self._hwnd
        nid.uID = 1
        shell32.Shell_NotifyIconW(NIM_DELETE, ctypes.byref(nid))

    def _show_menu(self) -> None:
        menu = user32.CreatePopupMenu()
        user32.AppendMenuW(menu, 0, ID_TRAY_SHOW, "Show / Hide")
        user32.AppendMenuW(menu, 0, ID_TRAY_TOGGLE_REMOTE, "Toggle Remote")
        user32.AppendMenuW(menu, 0, ID_TRAY_ENTER_ADB, "Enter ADB Bridge")
        user32.AppendMenuW(menu, 0, ID_TRAY_TOGGLE_ADB_PROXY, "Toggle ADB Proxy")
        user32.AppendMenuW(menu, 0, ID_TRAY_EXIT, "Exit")
        point = POINT()
        user32.GetCursorPos(ctypes.byref(point))
        user32.SetForegroundWindow(self._hwnd)
        command = user32.TrackPopupMenu(
            menu,
            TPM_RETURNCMD | TPM_LEFTALIGN | TPM_BOTTOMALIGN,
            point.x,
            point.y,
            0,
            self._hwnd,
            None,
        )
        if command == ID_TRAY_SHOW:
            self.actions.put("show")
        elif command == ID_TRAY_TOGGLE_REMOTE:
            self.actions.put("toggle_remote")
        elif command == ID_TRAY_ENTER_ADB:
            self.actions.put("enter_adb_bridge")
        elif command == ID_TRAY_TOGGLE_ADB_PROXY:
            self.actions.put("toggle_adb_proxy")
        elif command == ID_TRAY_EXIT:
            self.actions.put("exit")
        user32.DestroyMenu(menu)

    def _window_proc(self, hwnd, msg, w_param, l_param):
        if msg == WM_TRAYICON:
            if l_param == WM_RBUTTONUP:
                self._show_menu()
                return 0
            if l_param == WM_LBUTTONDBLCLK:
                self.actions.put("show")
                return 0
        elif msg == WM_HOTKEY:
            if w_param == ID_HOTKEY_TOGGLE:
                self.actions.put("hotkey_toggle_remote")
                return 0
            if w_param == ID_HOTKEY_CLIPBOARD:
                self.actions.put("hotkey_clipboard")
                return 0
        elif msg == WM_TRAY_UPDATE:
            self._modify_icon()
            return 0
        elif msg == WM_CLOSE or msg == WM_DESTROY:
            self._remove_icon()
            user32.PostQuitMessage(0)
            return 0
        return user32.DefWindowProcW(hwnd, msg, w_param, l_param)


def enumerate_monitors() -> list[MonitorSpec]:
    monitors: list[MonitorSpec] = []

    def callback(hmonitor, hdc, rect_ptr, lparam):
        info = MONITORINFOEXW()
        info.cbSize = ctypes.sizeof(MONITORINFOEXW)
        if user32.GetMonitorInfoW(hmonitor, ctypes.byref(info)):
            monitors.append(
                MonitorSpec(
                    name=info.szDevice,
                    left=info.rcMonitor.left,
                    top=info.rcMonitor.top,
                    right=info.rcMonitor.right,
                    bottom=info.rcMonitor.bottom,
                    primary=bool(info.dwFlags & 1),
                )
            )
        return True

    if not user32.EnumDisplayMonitors(None, None, MONITORENUMPROC(callback), 0):
        raise RuntimeError("EnumDisplayMonitors failed.")

    monitors.sort(key=lambda item: (not item.primary, item.left, item.top))
    return monitors


class WireHidHostApp:
    def __init__(self, *, start_hidden: bool | None = None) -> None:
        self.logger, self.ui_log_handler = setup_logging()
        self.logger.info("Starting WireHID host app.")
        self.settings = HostSettings.load()
        self.start_hidden_override = start_hidden

        self.root = tk.Tk()
        self.root.title("WireHID Host")
        self.root.geometry("1540x820")
        self.root.minsize(1120, 680)
        self.root.protocol("WM_DELETE_WINDOW", self.hide_window)
        self.window_icon = None
        self.ico_path = ensure_ico()
        self.tray_icon_paths = ensure_status_icos()
        if self.ico_path is not None:
            self.tray_icon_paths.setdefault("default", self.ico_path)
        if PNG_PATH.exists():
            try:
                self.window_icon = tk.PhotoImage(file=str(PNG_PATH))
                self.root.iconphoto(True, self.window_icon)
            except tk.TclError:
                self.window_icon = None

        self.bridge: NativeBridge | None = None
        self.monitors = enumerate_monitors()
        self.monitor_lookup = {monitor.label: monitor for monitor in self.monitors}

        default_monitor = self.settings.monitor_label if self.settings.monitor_label in self.monitor_lookup else (self.monitors[0].label if self.monitors else "")
        self.monitor_var = tk.StringVar(value=default_monitor)
        self.capture_keyboard_var = tk.BooleanVar(value=self.settings.capture_keyboard)
        self.capture_mouse_var = tk.BooleanVar(value=self.settings.capture_mouse)
        self.swallow_keyboard_var = tk.BooleanVar(value=self.settings.swallow_keyboard)
        self.swallow_mouse_buttons_var = tk.BooleanVar(value=self.settings.swallow_mouse_buttons)
        self.transport_mode_var = tk.StringVar(value=self.settings.transport_mode)
        self.client_host_var = tk.StringVar(value=self.settings.client_host)
        self.client_port_var = tk.StringVar(value=str(self.settings.client_port))
        self.ble_target_var = tk.StringVar(value=self.settings.ble_target)
        self.hooks_var = tk.StringVar(value="STOPPED")
        self.remote_var = tk.StringVar(value="DISARMED")
        self.mouse_zone_var = tk.StringVar(value="OUTSIDE")
        self.capture_state_var = tk.StringVar(value="IDLE")
        self.queue_depth_var = tk.StringVar(value="0")
        self.status_var = tk.StringVar(value="Ready")
        self.connection_var = tk.StringVar(value="disconnected")
        self.dongle_var = tk.StringVar(value="probing...")
        self.hotkey_var = tk.StringVar(value="registering...")
        self.adb_proxy_var = tk.StringVar(value="stopped")
        self.forwarded_keys_var = tk.StringVar(value="0")
        self.forwarded_mouse_var = tk.StringVar(value="0")
        self.current_buttons_var = tk.StringVar(value="none")
        self.last_event_label = tk.StringVar(value="none")

        self.routing_enabled = False
        self.capture_inside = False
        self.key_state = bytearray(256)
        self.pressed_vks: set[int] = set()
        self.button_state: set[str] = set()
        self.forwarded_keys = 0
        self.forwarded_mouse = 0
        self.client_text = ""
        self.mouse_screen_x = 0
        self.mouse_screen_y = 0
        self.last_sent_mouse_x: int | None = None
        self.last_sent_mouse_y: int | None = None
        self.last_queue_ui_refresh_at = 0.0
        self.last_capture_cursor_sync_at = 0.0
        self.last_input_drop_log_at = 0.0
        self.dropped_input_packets = 0
        self.last_hotkey_toggle_at = 0.0
        self.last_clipboard_hotkey_at = 0.0
        self.overlay_window: tk.Toplevel | None = None
        self.overlay_title_label: tk.Label | None = None
        self.overlay_status_label: tk.Label | None = None
        self.overlay_hint_label: tk.Label | None = None
        self.build_in_progress = False
        self.probe_in_progress = False
        self.is_shutting_down = False
        self.last_probe_visible_at = 0.0
        self.native_dll_path = get_active_dll_path()
        self.tray = TrayIconService(self.logger, self.tray_icon_paths)
        self.transport = TransportClient(self.logger, self._set_connection_status)
        self.adb_proxy = AdbProxyService(self.logger)
        self.transport_desired = False
        self.transport_connect_in_progress = False
        self.transport_disconnect_in_progress = False
        self.transport_reconnect_after_id: str | None = None
        self.transport_reconnect_attempts = 0

        # Hot-path event pump: a dedicated thread drains the native hook queue
        # every couple of milliseconds and feeds the transport directly, so
        # mouse latency does not depend on the Tk event loop. UI-relevant
        # items are handed to Tk through self._ui_events.
        self._pump_thread: threading.Thread | None = None
        self._pump_stop = threading.Event()
        self._ui_events: queue.Queue[tuple] = queue.Queue()

        self._build_ui()
        self._register_setting_traces()
        self._update_transport_fields()
        self._update_sandbox_cursor(force_center=True)
        self.tray.start()
        self._refresh_tray_tooltip()

        should_start_hidden = self.settings.start_hidden if self.start_hidden_override is None else self.start_hidden_override
        if should_start_hidden:
            self.root.after(100, self.hide_window)

        self.root.after(2, self._poll_native_events)
        self.root.after(150, self._flush_ui_logs)
        self.root.after(80, self._poll_tray_actions)
        self.root.after(1200, self._probe_dongle_presence)

    def _build_ui(self) -> None:
        self.root.configure(bg="#111318")
        style = ttk.Style(self.root)
        style.theme_use("clam")

        outer = ttk.Frame(self.root, padding=12)
        outer.pack(fill=tk.BOTH, expand=True)

        top = ttk.Frame(outer)
        top.pack(fill=tk.X)

        controls = ttk.LabelFrame(top, text="Control", padding=10)
        controls.pack(side=tk.LEFT, fill=tk.X, expand=True)

        build_button_state = tk.DISABLED if getattr(sys, "frozen", False) else tk.NORMAL
        ttk.Button(controls, text="Build Native DLL", command=self.build_native, state=build_button_state).grid(
            row=0, column=0, padx=4, pady=4, sticky="ew"
        )
        ttk.Button(controls, text="Start Hooks", command=self.start_hooks).grid(row=0, column=1, padx=4, pady=4, sticky="ew")
        ttk.Button(controls, text="Stop Hooks", command=self.stop_hooks).grid(row=0, column=2, padx=4, pady=4, sticky="ew")
        ttk.Button(controls, text="Arm Monitor Routing", command=self.toggle_remote).grid(row=0, column=3, padx=4, pady=4, sticky="ew")
        ttk.Button(controls, text="Connect / Recover", command=self.toggle_transport).grid(row=0, column=4, padx=4, pady=4, sticky="ew")
        ttk.Button(controls, text="Send Clipboard", command=self.send_clipboard).grid(row=0, column=5, padx=4, pady=4, sticky="ew")
        ttk.Button(controls, text="Clear Sandbox", command=self.clear_sandbox).grid(row=0, column=6, padx=4, pady=4, sticky="ew")
        ttk.Button(controls, text="Refresh Monitors", command=self.refresh_monitors).grid(row=0, column=7, padx=4, pady=4, sticky="ew")
        ttk.Button(controls, text="Enter ADB Bridge", command=self.enter_adb_bridge_mode).grid(row=0, column=8, padx=4, pady=4, sticky="ew")
        ttk.Button(controls, text="ADB Proxy", command=self.toggle_adb_proxy).grid(row=0, column=9, padx=4, pady=4, sticky="ew")

        ttk.Label(controls, text="Monitor").grid(row=1, column=0, padx=4, pady=(10, 4), sticky="w")
        self.monitor_combo = ttk.Combobox(controls, textvariable=self.monitor_var, values=list(self.monitor_lookup), state="readonly")
        self.monitor_combo.grid(row=1, column=1, columnspan=3, padx=4, pady=(10, 4), sticky="ew")
        self.monitor_combo.bind("<<ComboboxSelected>>", lambda _event: self._apply_monitor_rect())

        ttk.Label(controls, text="Transport").grid(row=1, column=4, padx=4, pady=(10, 4), sticky="w")
        self.transport_combo = ttk.Combobox(controls, textvariable=self.transport_mode_var, values=["auto", "tcp", "ble"], state="readonly", width=8)
        self.transport_combo.grid(row=1, column=5, padx=4, pady=(10, 4), sticky="ew")
        ttk.Label(controls, text="Port").grid(row=1, column=6, padx=4, pady=(10, 4), sticky="w")
        self.port_entry = ttk.Entry(controls, textvariable=self.client_port_var, width=8)
        self.port_entry.grid(row=1, column=7, padx=4, pady=(10, 4), sticky="ew")
        ttk.Label(controls, text=f"ADB local 127.0.0.1:{ADB_LOCAL_PORT}").grid(row=1, column=8, columnspan=2, padx=4, pady=(10, 4), sticky="e")

        ttk.Label(controls, text="TCP Host").grid(row=2, column=0, padx=4, pady=4, sticky="w")
        self.host_entry = ttk.Entry(controls, textvariable=self.client_host_var)
        self.host_entry.grid(row=2, column=1, columnspan=3, padx=4, pady=4, sticky="ew")
        ttk.Label(controls, text="BLE Target").grid(row=2, column=4, padx=4, pady=4, sticky="w")
        self.ble_entry = ttk.Entry(controls, textvariable=self.ble_target_var)
        self.ble_entry.grid(row=2, column=5, columnspan=3, padx=4, pady=4, sticky="ew")

        ttk.Checkbutton(controls, text="Capture Keyboard", variable=self.capture_keyboard_var, command=self._on_settings_changed).grid(row=3, column=0, padx=4, pady=4, sticky="w")
        ttk.Checkbutton(controls, text="Capture Mouse", variable=self.capture_mouse_var, command=self._on_settings_changed).grid(row=3, column=1, padx=4, pady=4, sticky="w")
        ttk.Checkbutton(controls, text="Block Host Keyboard", variable=self.swallow_keyboard_var, command=self._on_settings_changed).grid(row=3, column=2, padx=4, pady=4, sticky="w")
        ttk.Checkbutton(controls, text="Block Host Mouse Clicks", variable=self.swallow_mouse_buttons_var, command=self._on_settings_changed).grid(row=3, column=3, columnspan=2, padx=4, pady=4, sticky="w")
        ttk.Label(controls, text="Hotkey: Ctrl + Alt + F12").grid(row=3, column=5, columnspan=5, padx=4, pady=4, sticky="e")

        for column in range(10):
            controls.columnconfigure(column, weight=1)

        status_box = ttk.LabelFrame(top, text="Status", padding=10)
        status_box.pack(side=tk.RIGHT, fill=tk.Y, padx=(12, 0))

        rows = [
            ("Hooks", self.hooks_var),
            ("Routing", self.remote_var),
            ("Mouse Zone", self.mouse_zone_var),
            ("Capture", self.capture_state_var),
            ("Client", self.connection_var),
            ("Dongle", self.dongle_var),
            ("Hotkey", self.hotkey_var),
            ("ADB Proxy", self.adb_proxy_var),
            ("Queue Depth", self.queue_depth_var),
            ("State", self.status_var),
        ]
        for row, (label, variable) in enumerate(rows):
            ttk.Label(status_box, text=label).grid(row=row, column=0, sticky="w", padx=(0, 8), pady=3)
            ttk.Label(status_box, textvariable=variable).grid(row=row, column=1, sticky="w", pady=3)

        notebook = ttk.Notebook(outer)
        notebook.pack(fill=tk.BOTH, expand=True, pady=(12, 0))

        sandbox_tab = ttk.Frame(notebook, padding=10)
        logs_tab = ttk.Frame(notebook, padding=10)
        help_tab = ttk.Frame(notebook, padding=10)
        notebook.add(sandbox_tab, text="Sandbox")
        notebook.add(logs_tab, text="Logs")
        notebook.add(help_tab, text="Help")

        sandbox_top = ttk.Frame(sandbox_tab)
        sandbox_top.pack(fill=tk.BOTH, expand=True)

        canvas_frame = ttk.LabelFrame(sandbox_top, text="Remote Client Sandbox", padding=8)
        canvas_frame.pack(side=tk.LEFT, fill=tk.BOTH, expand=True)

        self.sandbox_canvas = tk.Canvas(canvas_frame, bg="#1b1f24", width=520, height=300, highlightthickness=0)
        self.sandbox_canvas.pack(fill=tk.BOTH, expand=True)
        self.sandbox_canvas.create_rectangle(10, 10, 510, 290, outline="#b5121b", width=2)
        self.sandbox_canvas.create_text(20, 20, anchor="nw", fill="#f8f9fa", text="Mouse preview")
        self.cursor_item = self.sandbox_canvas.create_oval(190, 190, 210, 210, fill="#ff4d4d", outline="")

        details_frame = ttk.LabelFrame(sandbox_top, text="Forwarded Input", padding=8)
        details_frame.pack(side=tk.RIGHT, fill=tk.BOTH, expand=True, padx=(12, 0))

        stats = ttk.Frame(details_frame)
        stats.pack(fill=tk.X)
        ttk.Label(stats, text="Forwarded Keys").grid(row=0, column=0, sticky="w", padx=(0, 6), pady=2)
        ttk.Label(stats, textvariable=self.forwarded_keys_var).grid(row=0, column=1, sticky="w", pady=2)
        ttk.Label(stats, text="Forwarded Mouse").grid(row=1, column=0, sticky="w", padx=(0, 6), pady=2)
        ttk.Label(stats, textvariable=self.forwarded_mouse_var).grid(row=1, column=1, sticky="w", pady=2)
        ttk.Label(stats, text="Buttons").grid(row=2, column=0, sticky="w", padx=(0, 6), pady=2)
        ttk.Label(stats, textvariable=self.current_buttons_var).grid(row=2, column=1, sticky="w", pady=2)
        ttk.Label(stats, text="Last Event").grid(row=3, column=0, sticky="w", padx=(0, 6), pady=2)
        ttk.Label(stats, textvariable=self.last_event_label).grid(row=3, column=1, sticky="w", pady=2)

        ttk.Label(details_frame, text="Typed Text Preview").pack(anchor="w", pady=(10, 4))
        self.text_preview = scrolledtext.ScrolledText(details_frame, wrap=tk.WORD, height=14)
        self.text_preview.pack(fill=tk.BOTH, expand=True)

        ttk.Label(details_frame, text="Recent Forwarded Keys").pack(anchor="w", pady=(10, 4))
        self.key_preview = tk.Listbox(details_frame, height=8)
        self.key_preview.pack(fill=tk.BOTH, expand=True)

        self.log_text = scrolledtext.ScrolledText(logs_tab, wrap=tk.WORD, state=tk.DISABLED)
        self.log_text.pack(fill=tk.BOTH, expand=True)

        help_text = (
            "Hotkey: Ctrl + Alt + F12\n"
            "Clipboard: Ctrl + Shift + V or Send Clipboard button\n"
            "Esc disarms routing completely\n\n"
            "Recommended safe flow:\n"
            "1. Choose transport: auto for detection, tcp for tester, ble for ESP32-S3\n"
            "2. Build native DLL (source run only; packaged EXE already contains it)\n"
            "3. Start hooks\n"
            "4. Connect the selected link\n"
            "5. Arm monitor routing with Ctrl + Alt + F12\n"
            "6. Move onto the selected monitor to begin capture\n"
            "7. Move out of the monitor to stop capture\n\n"
            "ADB Bridge test flow:\n"
            f"1. Flash HID+ADB firmware and switch dongle to ADB mode\n"
            f"2. Connect Windows Wi-Fi to the dongle SoftAP\n"
            f"3. Start ADB Proxy here or run: python wirehid_adb_proxy.py --adb-connect\n"
            f"4. In CMD run: adb connect 127.0.0.1:{ADB_LOCAL_PORT}\n"
            f"5. Then use: adb shell, adb push, adb pull, adb logcat\n"
        )
        ttk.Label(help_tab, text=help_text, justify=tk.LEFT).pack(anchor="nw")

    def _register_setting_traces(self) -> None:
        for variable in (self.monitor_var, self.transport_mode_var, self.client_host_var, self.client_port_var, self.ble_target_var):
            variable.trace_add("write", lambda *_args: self._on_settings_changed())

    def _on_settings_changed(self) -> None:
        self._push_native_settings()
        self._update_transport_fields()
        self._save_settings()
        self._refresh_tray_tooltip()

    def _save_settings(self) -> None:
        try:
            port = int(self.client_port_var.get())
        except ValueError:
            port = self.settings.client_port

        self.settings.monitor_label = self.monitor_var.get()
        self.settings.capture_keyboard = self.capture_keyboard_var.get()
        self.settings.capture_mouse = self.capture_mouse_var.get()
        self.settings.swallow_keyboard = self.swallow_keyboard_var.get()
        self.settings.swallow_mouse_buttons = self.swallow_mouse_buttons_var.get()
        self.settings.transport_mode = self.transport_mode_var.get().strip().lower() or "auto"
        self.settings.client_host = self.client_host_var.get().strip() or "127.0.0.1"
        self.settings.client_port = port
        self.settings.ble_target = self.ble_target_var.get().strip() or "WireHID"
        self.settings.ble_last_address = self.transport.get_last_ble_address()
        self.settings.save()

    def _update_transport_fields(self) -> None:
        mode = self.transport_mode_var.get().strip().lower()
        tcp_enabled = mode in {"auto", "tcp"}
        ble_enabled = mode in {"auto", "ble"}
        self.host_entry.configure(state="normal" if tcp_enabled else "disabled")
        self.port_entry.configure(state="normal" if tcp_enabled else "disabled")
        self.ble_entry.configure(state="normal" if ble_enabled else "disabled")

    def _set_connection_status(self, text: str) -> None:
        if self.is_shutting_down:
            return

        def apply() -> None:
            if self.is_shutting_down:
                return
            self.connection_var.set(text)
            if text.startswith("connected"):
                self.transport_desired = True
                self.transport_reconnect_attempts = 0
                self._cancel_transport_reconnect()
                self.dongle_var.set(text.replace("connected ", "", 1))
                self._save_settings()
            elif self.transport_desired and (
                text == "disconnected" or "connect failed" in text or "device not found" in text
            ):
                if self.transport_connect_in_progress or self.transport_disconnect_in_progress:
                    self._refresh_overlay_state()
                    self._refresh_tray_tooltip()
                    return
                self.status_var.set("Link lost, reconnecting...")
                self._schedule_transport_reconnect(delay_ms=self._next_transport_reconnect_delay(text), reason=text)
            self._refresh_overlay_state()
            self._refresh_tray_tooltip()

        self.root.after(0, apply)

    def _cancel_transport_reconnect(self) -> None:
        if self.transport_reconnect_after_id is None:
            return
        try:
            self.root.after_cancel(self.transport_reconnect_after_id)
        except tk.TclError:
            pass
        self.transport_reconnect_after_id = None

    def _next_transport_reconnect_delay(self, reason: str = "") -> int:
        self.transport_reconnect_attempts = min(self.transport_reconnect_attempts + 1, 8)
        delay_ms = min(12000, 1400 + (self.transport_reconnect_attempts - 1) * 1400)
        lowered = (reason or "").lower()
        if "device not found" in lowered:
            delay_ms = min(14000, delay_ms + 2200)
        elif "gatt incomplete" in lowered or "disconnected during gatt discovery" in lowered:
            delay_ms = min(15000, delay_ms + 2800)
        elif "busy" in lowered:
            delay_ms = max(delay_ms, 2200)
        return delay_ms

    def _request_transport_connect(self, *, reason: str) -> None:
        if self.is_shutting_down or self.transport.is_connected():
            return
        if self.transport_connect_in_progress or self.transport_disconnect_in_progress:
            return
        self.transport_desired = True
        self._cancel_transport_reconnect()
        self._start_transport_connect(reason=reason)

    def _schedule_transport_reconnect(self, delay_ms: int = 1200, reason: str = "") -> None:
        if self.is_shutting_down or not self.transport_desired or self.transport.is_connected():
            return
        if self.transport_reconnect_after_id is not None:
            return

        def kickoff() -> None:
            self.transport_reconnect_after_id = None
            if self.is_shutting_down or not self.transport_desired or self.transport.is_connected():
                return
            if self.transport_connect_in_progress or self.transport_disconnect_in_progress or self.transport.is_busy() or self.probe_in_progress:
                self._schedule_transport_reconnect(delay_ms=max(delay_ms, 2200), reason="busy")
                return
            self._start_transport_connect(reason="reconnect")

        self.logger.info(
            "Scheduling transport reconnect in %d ms (%s).",
            delay_ms,
            reason or "retry",
        )
        self.transport_reconnect_after_id = self.root.after(delay_ms, kickoff)

    def _start_transport_disconnect(self, *, reason: str) -> None:
        if self.is_shutting_down or self.transport_disconnect_in_progress:
            return

        self.transport_desired = False
        self._cancel_transport_reconnect()
        self.transport_disconnect_in_progress = True
        self.status_var.set("Disconnecting link...")
        self._refresh_overlay_state()
        self._refresh_tray_tooltip()

        def worker() -> None:
            error: Exception | None = None
            try:
                self.transport.disconnect()
            except Exception as exc:  # pragma: no cover - defensive logging
                error = exc
                self.logger.exception("Transport disconnect worker failed: %s", exc)

            def apply() -> None:
                self.transport_disconnect_in_progress = False
                if self.is_shutting_down:
                    return
                if error is not None:
                    self.status_var.set(f"Link disconnect error: {error}")
                elif reason == "cancel_connect":
                    self.status_var.set("Link connection cancelled")
                else:
                    self.transport_reconnect_attempts = 0
                    self.status_var.set("Link disconnected")
                self._refresh_overlay_state()
                self._refresh_tray_tooltip()

            self.root.after(0, apply)

        threading.Thread(target=worker, name="WireHidTransportDisconnect", daemon=True).start()

    def _configure_transport_from_ui(self, *, show_messageboxes: bool) -> bool:
        try:
            self.transport.configure(
                mode=self.transport_mode_var.get(),
                tcp_host=self.client_host_var.get(),
                tcp_port=int(self.client_port_var.get()),
                ble_target=self.ble_target_var.get(),
                ble_last_address=self.transport.get_last_ble_address() or self.settings.ble_last_address,
            )
            return True
        except ValueError:
            if show_messageboxes:
                messagebox.showerror("Invalid port", "Client port must be a number.")
            return False

    def _start_transport_connect(self, *, reason: str) -> None:
        if self.is_shutting_down or self.transport_connect_in_progress or self.transport_disconnect_in_progress:
            return
        if not self._configure_transport_from_ui(show_messageboxes=(reason == "manual")):
            if reason == "manual":
                self.transport_desired = False
            return

        self._cancel_transport_reconnect()
        self._save_settings()
        self.transport_connect_in_progress = True
        self.logger.info(
            "Transport connect requested: reason=%s desired=%d routing=%d last_ble=%s target=%s",
            reason,
            1 if self.transport_desired else 0,
            1 if self.routing_enabled else 0,
            self.transport.get_last_ble_address() or "-",
            self.ble_target_var.get().strip() or "WireHID",
        )
        self.status_var.set("Connecting link..." if reason in {"manual", "armed"} else "Reconnecting link...")
        self._refresh_overlay_state()
        self._refresh_tray_tooltip()

        def worker() -> None:
            connected = False
            error: Exception | None = None
            try:
                connected = self.transport.connect(timeout=4.5)
            except Exception as exc:  # pragma: no cover - defensive logging
                error = exc
                self.logger.exception("Transport connect worker failed: %s", exc)

            def apply() -> None:
                self.transport_connect_in_progress = False
                if self.is_shutting_down:
                    return
                if error is not None:
                    self.status_var.set(f"Link connection error: {error}")
                if connected and not self.transport_desired:
                    self.logger.info("Transport connected after cancel request; disconnecting immediately.")
                    self._start_transport_disconnect(reason="cancel_connect")
                elif connected:
                    self.transport_desired = True
                    self.transport_reconnect_attempts = 0
                    self._cancel_transport_reconnect()
                    self._save_settings()
                    self.status_var.set(f"Link connected -> {self.transport.describe_target()}")
                    if not (self.bridge and self.bridge.is_running()):
                        self.start_hooks()
                else:
                    if self.transport_desired and not self.is_shutting_down:
                        if reason in {"manual", "armed"}:
                            self.status_var.set("Link connection failed, retrying...")
                        self._schedule_transport_reconnect(delay_ms=self._next_transport_reconnect_delay(reason), reason=reason)
                    elif reason in {"manual", "armed"}:
                        self.status_var.set("Link connection failed")
                self._refresh_overlay_state()
                self._refresh_tray_tooltip()

            self.root.after(0, apply)

        threading.Thread(target=worker, name="WireHidTransportConnect", daemon=True).start()

    def build_native(self) -> None:
        if getattr(sys, "frozen", False):
            self.status_var.set("Native DLL bundled in EXE")
            self.logger.info("Build Native DLL ignored in packaged EXE.")
            messagebox.showinfo("Native DLL", "This packaged EXE already contains the native hook DLL.")
            return
        if self.build_in_progress:
            return
        self.build_in_progress = True
        self.status_var.set("Building native DLL...")
        self.logger.info("Building native DLL.")

        def worker() -> None:
            try:
                dll_path = ensure_native_built(force=True)
                self.root.after(0, lambda dll_path=dll_path: self._on_build_complete(None, dll_path))
            except Exception as exc:
                self.root.after(0, lambda exc=exc: self._on_build_complete(exc, None))

        threading.Thread(target=worker, name="WireHidBuild", daemon=True).start()

    def _on_build_complete(self, error: Exception | None, dll_path: Path | None) -> None:
        self.build_in_progress = False
        if error is None:
            self.status_var.set("Native DLL ready")
            if dll_path is not None:
                self.native_dll_path = dll_path
            self.logger.info("Native DLL build completed: %s", self.native_dll_path)
            if self.bridge is None and self.native_dll_path.exists():
                self.bridge = NativeBridge(self.native_dll_path)
            elif self.bridge is not None and not self.bridge.is_running() and self.bridge.path != self.native_dll_path:
                self.bridge = NativeBridge(self.native_dll_path)
            elif self.bridge is not None and self.bridge.path != self.native_dll_path:
                self.logger.info("A newer native DLL is ready and will be used after hooks are restarted.")
        else:
            self.status_var.set("Build failed")
            self.logger.error("Native DLL build failed: %s", error)
            messagebox.showerror("Build failed", str(error))

    def refresh_monitors(self) -> None:
        self.monitors = enumerate_monitors()
        self.monitor_lookup = {monitor.label: monitor for monitor in self.monitors}
        self.monitor_combo["values"] = list(self.monitor_lookup)
        if self.monitors and self.monitor_var.get() not in self.monitor_lookup:
            self.monitor_var.set(self.monitors[0].label)
        self.logger.info("Refreshed monitor list: %s", len(self.monitors))
        self._apply_monitor_rect()

    def start_hooks(self) -> None:
        try:
            if self.bridge is None:
                self.native_dll_path = ensure_native_built()
                self.bridge = NativeBridge(self.native_dll_path)
            elif not self.bridge.is_running() and self.native_dll_path.exists() and self.bridge.path != self.native_dll_path:
                self.bridge = NativeBridge(self.native_dll_path)
            if self.bridge.is_running():
                self.status_var.set("Hooks already running")
                return
            self._push_native_settings()
            self._apply_monitor_rect()
            if not self.bridge.start():
                raise RuntimeError(self.bridge.get_last_error() or "Unknown native error.")
            self._start_event_pump()
            self.hooks_var.set("RUNNING")
            self.status_var.set("Hooks active")
            self.logger.info("Hooks started.")
            self._refresh_tray_tooltip()
        except Exception as exc:
            self.logger.exception("Could not start hooks: %s", exc)
            self.status_var.set("Hook start failed")
            messagebox.showerror("Hooks failed", str(exc))

    def stop_hooks(self) -> None:
        self._stop_event_pump()
        if self.bridge and self.bridge.is_running():
            self.bridge.stop()
            self.logger.info("Hooks stopped.")
        self.hooks_var.set("STOPPED")
        self.status_var.set("Hooks stopped")
        if self.routing_enabled:
            self._set_remote_active(False, reason="hooks stopped")
        self._refresh_tray_tooltip()

    def toggle_transport(self) -> None:
        if self.transport_disconnect_in_progress:
            return

        if self.transport_connect_in_progress and not self.transport.is_connected():
            self.transport_desired = False
            self._cancel_transport_reconnect()
            self.status_var.set("Connection cancel requested")
            self._refresh_tray_tooltip()
            return

        if self.transport.is_connected():
            self._start_transport_disconnect(reason="manual")
            return

        if self.transport_desired:
            self._cancel_transport_reconnect()
            self.status_var.set("Forcing reconnect now...")
            self._refresh_tray_tooltip()
            self._start_transport_connect(reason="manual")
            return

        self._request_transport_connect(reason="manual")

    def send_clipboard(self) -> None:
        self._send_clipboard_internal(source="button", show_messageboxes=True)

    def enter_adb_bridge_mode(self) -> None:
        if not self.transport.is_connected():
            self.status_var.set("Connect to dongle before requesting ADB Bridge mode")
            messagebox.showinfo("ADB Bridge", "Connect to the dongle over BLE or TCP first, then request ADB Bridge mode.")
            return
        if self.routing_enabled:
            self._set_remote_active(False, reason="adb mode")
        self._send_release_all()
        if self.transport.send_enter_adb_mode():
            self.status_var.set("ADB Bridge reboot requested")
            self.logger.info("ADB Bridge mode requested from host app.")
            # Give the writer a moment to flush the command, then adapt to ADB
            # mode: the dongle stops exposing the BLE/TCP HID link entirely,
            # so HID reconnect attempts would just spin and look broken.
            self.root.after(700, self._after_adb_mode_requested)
        else:
            self.status_var.set("ADB Bridge request failed")
            self.logger.warning("ADB Bridge mode request could not be sent.")

    def _after_adb_mode_requested(self) -> None:
        if self.is_shutting_down:
            return
        self.transport_desired = False
        self._cancel_transport_reconnect()
        if self.transport.is_connected() or self.transport_connect_in_progress:
            self._start_transport_disconnect(reason="adb mode")
        self.logger.info(
            "Dongle is rebooting into ADB Bridge mode; HID transport is unavailable until it returns to runtime (triple-click BOOT)."
        )
        self.status_var.set("Dongle in ADB Bridge mode - HID link off; starting ADB tunnel...")
        if not self.adb_proxy.is_running():
            self.toggle_adb_proxy()

    def toggle_adb_proxy(self) -> None:
        if self.adb_proxy.is_running():
            self.adb_proxy.stop()
            self.adb_proxy_var.set("stopped")
            self.status_var.set("ADB proxy stopped")
            self.logger.info("ADB proxy stopped from UI.")
            return

        dongle_host = self.client_host_var.get().strip() or "192.168.4.1"
        try:
            self.adb_proxy.start(
                local_host="127.0.0.1",
                local_port=ADB_LOCAL_PORT,
                dongle_host=dongle_host,
                dongle_port=ADB_DONGLE_PORT,
            )
        except OSError as exc:
            self.adb_proxy_var.set("failed")
            self.status_var.set(f"ADB proxy failed: {exc}")
            self.logger.exception("ADB proxy start failed: %s", exc)
            messagebox.showerror("ADB Proxy", str(exc))
            return

        self.adb_proxy_var.set(f"{self.adb_proxy.describe()} (waiting for dongle)")
        self.status_var.set(f"ADB proxy listening on 127.0.0.1:{ADB_LOCAL_PORT}, waiting for dongle tunnel...")
        self.logger.info("ADB proxy started from UI: %s", self.adb_proxy.describe())
        self._start_adb_tunnel_preflight()

    def _start_adb_tunnel_preflight(self, timeout_s: float = 30.0) -> None:
        """Waits for the dongle ADB port before running 'adb connect'.

        The dongle reboots into ADB Bridge mode, so the tunnel port shows up
        several seconds late; running adb connect earlier leaves a confusing
        permanently-offline entry in 'adb devices'.
        """
        proxy = self.adb_proxy

        def worker() -> None:
            deadline = time.monotonic() + timeout_s
            reachable = False
            while time.monotonic() < deadline:
                if self.is_shutting_down or not proxy.is_running():
                    return
                if proxy.probe_dongle(timeout=1.2):
                    reachable = True
                    break
                time.sleep(1.0)

            def apply() -> None:
                if self.is_shutting_down or not proxy.is_running():
                    return
                if reachable:
                    proxy.run_adb_connect()
                    self.adb_proxy_var.set(proxy.describe())
                    self.status_var.set(f"ADB tunnel ready, adb connect 127.0.0.1:{ADB_LOCAL_PORT} issued")
                    self.logger.info("Dongle ADB tunnel reachable; adb connect issued.")
                else:
                    self.adb_proxy_var.set(f"{proxy.describe()} (dongle unreachable)")
                    self.status_var.set(
                        f"Dongle not listening on {proxy.dongle_host}:{proxy.dongle_port} - "
                        "enter ADB Bridge mode and make sure the ADB-enabled firmware is flashed"
                    )
                    self.logger.warning(
                        "Dongle ADB tunnel unreachable after %.0f s (%s). "
                        "Check that the dongle rebooted into ADB Bridge mode and runs the ADB-enabled firmware.",
                        timeout_s,
                        proxy.last_dongle_error or "no error detail",
                    )

            self.root.after(0, apply)

        threading.Thread(target=worker, name="WireHidAdbPreflight", daemon=True).start()

    def _normalize_clipboard_text(self, text: str) -> tuple[str, bool]:
        if text.isascii():
            return text, False

        normalized = unicodedata.normalize("NFKD", text)
        stripped = "".join(ch for ch in normalized if not unicodedata.combining(ch))
        ascii_text = stripped.encode("ascii", errors="replace").decode("ascii")
        return ascii_text, True

    def _send_clipboard_internal(self, *, source: str, show_messageboxes: bool) -> bool:
        if not self.transport.is_connected():
            if show_messageboxes:
                messagebox.showinfo("WireHID", "Connect TCP or BLE first.")
            return False

        try:
            text = self.root.clipboard_get()
        except tk.TclError:
            if show_messageboxes:
                messagebox.showwarning("Clipboard", "Clipboard does not contain text.")
            return False

        text = text.replace("\r\n", "\n")
        if not text:
            if show_messageboxes:
                messagebox.showinfo("Clipboard", "Clipboard text is empty.")
            return False

        text, normalized = self._normalize_clipboard_text(text)
        if not text:
            if show_messageboxes:
                messagebox.showwarning("Clipboard", "Clipboard does not contain supported ASCII text for typed paste.")
            return False

        if self._is_capture_live():
            self._send_release_all()
            self._release_local_state()

        max_chars = 1024
        clipped = text[:max_chars]
        truncated = len(clipped) != len(text)
        if self.transport.send_clipboard_text(clipped):
            suffix = " (trimmed)" if truncated else ""
            self.status_var.set(f"Clipboard sent: {len(clipped)} chars{suffix}")
            self.logger.info(
                "Clipboard sent via %s over %s (%s chars%s%s).",
                source,
                self.transport_mode_var.get(),
                len(clipped),
                ", trimmed" if truncated else "",
                ", normalized to ASCII" if normalized else "",
            )
            return True
        else:
            self.status_var.set("Clipboard send failed")
            self.logger.warning("Clipboard send failed.")
            return False

    def toggle_remote(self) -> None:
        if self.bridge is None or not self.bridge.is_running():
            self.start_hooks()
            if self.bridge is None or not self.bridge.is_running():
                return
        self._set_remote_active(not self.routing_enabled, reason="toggle")

    def _set_remote_active(self, active: bool, *, reason: str) -> None:
        if not active and self._is_capture_live():
            self._send_release_all()

        self.routing_enabled = active
        if active:
            self._release_local_state()
            self._sync_capture_from_cursor(force=True, release_on_leave=False)
        else:
            self.capture_inside = False
            self.mouse_zone_var.set("OUTSIDE")
        self.remote_var.set("ARMED" if active else "DISARMED")
        self.capture_state_var.set("LIVE" if self._is_capture_live() else "IDLE")
        self.status_var.set(f"Routing {'armed' if active else 'disabled'} ({reason})")
        self.logger.info("Routing mode -> %s (%s)", active, reason)

        if self.bridge:
            self._push_native_settings()
            self._apply_monitor_rect()
            self.bridge.set_remote_active(active)

        if active:
            if not self.transport.is_connected():
                self._request_transport_connect(reason="armed")
            self._show_overlay()
        else:
            self._hide_overlay()
            self._release_local_state()

        self._refresh_tray_tooltip()

    def _push_native_settings(self) -> None:
        if self.bridge:
            self.bridge.configure(
                keyboard_capture=self.capture_keyboard_var.get(),
                mouse_capture=self.capture_mouse_var.get(),
                swallow_keyboard=self.swallow_keyboard_var.get(),
                swallow_mouse_buttons=self.swallow_mouse_buttons_var.get(),
            )

    def _current_monitor(self) -> MonitorSpec | None:
        return self.monitor_lookup.get(self.monitor_var.get())

    def _is_capture_live(self) -> bool:
        return self.routing_enabled and self._cursor_inside_selected_monitor()

    def _current_cursor_point(self) -> POINT | None:
        point = POINT()
        if not user32.GetCursorPos(ctypes.byref(point)):
            return None
        return point

    def _cursor_inside_selected_monitor(self) -> bool:
        monitor = self._current_monitor()
        if monitor is None:
            return self.capture_inside
        point = self._current_cursor_point()
        if point is None:
            return self.capture_inside
        return monitor.left <= point.x < monitor.right and monitor.top <= point.y < monitor.bottom

    def _sync_capture_from_cursor(self, *, force: bool = False, release_on_leave: bool = True) -> None:
        monitor = self._current_monitor()
        point = self._current_cursor_point()
        if monitor is None or point is None:
            return

        inside = monitor.left <= point.x < monitor.right and monitor.top <= point.y < monitor.bottom
        was_inside = self.capture_inside
        if not force and inside == was_inside:
            return

        self.capture_inside = inside
        if inside and (force or not was_inside):
            self.last_sent_mouse_x = int(point.x)
            self.last_sent_mouse_y = int(point.y)
        self.mouse_zone_var.set("INSIDE" if inside else "OUTSIDE")
        self.capture_state_var.set("LIVE" if self.routing_enabled and inside else "IDLE")
        if self.routing_enabled and not inside and was_inside and release_on_leave:
            self._send_release_all()
            self._release_local_state()
        self._refresh_overlay_state()
        self._refresh_tray_tooltip()
        if force:
            self.logger.info(
                "Capture cursor sync: inside=%d cursor=(%d,%d) monitor=%s rect=%d,%d,%d,%d",
                1 if inside else 0,
                point.x,
                point.y,
                monitor.name,
                monitor.left,
                monitor.top,
                monitor.right,
                monitor.bottom,
            )

    def _apply_monitor_rect(self) -> None:
        if self.bridge:
            self.bridge.set_capture_rect(self._current_monitor())
        if self.routing_enabled:
            self._sync_capture_from_cursor(force=True, release_on_leave=False)
        if self.overlay_window and self.routing_enabled:
            self._position_overlay()

    def _show_overlay(self) -> None:
        monitor = self._current_monitor()
        if monitor is None:
            return
        if self.overlay_window is None:
            self.overlay_window = tk.Toplevel(self.root)
            self.overlay_window.withdraw()
            self.overlay_window.overrideredirect(True)
            self.overlay_window.attributes("-topmost", True)
            self.overlay_window.configure(bg="#5a0000")
            self.overlay_window.attributes("-alpha", 0.78)

            outer = tk.Frame(self.overlay_window, bg="#b5121b")
            outer.pack(fill=tk.BOTH, expand=True)
            inner = tk.Frame(outer, bg="#0f1114")
            inner.pack(fill=tk.BOTH, expand=True, padx=10, pady=10)

            self.overlay_title_label = tk.Label(
                inner,
                text="MONITOR ROUTING ARMED",
                fg="#ffffff",
                bg="#0f1114",
                font=("Segoe UI", 36, "bold"),
            )
            self.overlay_title_label.pack(expand=True)
            self.overlay_status_label = tk.Label(
                inner,
                text="DONGLE: CHECKING",
                fg="#f59e0b",
                bg="#0f1114",
                font=("Segoe UI", 22, "bold"),
            )
            self.overlay_status_label.pack(pady=(0, 18))
            self.overlay_hint_label = tk.Label(
                inner,
                text="Move cursor here to capture | Ctrl + Alt + F12 to disarm",
                fg="#ffb0b0",
                bg="#0f1114",
                font=("Segoe UI", 18),
            )
            self.overlay_hint_label.pack(pady=(0, 40))

        self._position_overlay()
        self._refresh_overlay_state()
        self.overlay_window.deiconify()
        self.overlay_window.lift()

    def _position_overlay(self) -> None:
        monitor = self._current_monitor()
        if self.overlay_window is None or monitor is None:
            return
        self.overlay_window.geometry(f"{monitor.width}x{monitor.height}+{monitor.left}+{monitor.top}")

    def _hide_overlay(self) -> None:
        if self.overlay_window:
            self.overlay_window.withdraw()

    def _refresh_overlay_state(self) -> None:
        if (
            self.overlay_window is None or
            self.overlay_title_label is None or
            self.overlay_status_label is None or
            self.overlay_hint_label is None
        ):
            return

        link_text, link_color = self._overlay_link_status()
        self.overlay_status_label.configure(text=link_text, fg=link_color)
        if self._is_capture_live():
            self.overlay_title_label.configure(text="REMOTE INPUT LIVE", fg="#ffffff")
            self.overlay_hint_label.configure(text="Keyboard and clicks are routed | Ctrl+Shift+V sends clipboard | Esc or leave monitor to stop capture")
        elif self.routing_enabled:
            self.overlay_title_label.configure(text="MONITOR ROUTING ARMED", fg="#ffffff")
            self.overlay_hint_label.configure(text="Move cursor onto this monitor to start capture | Ctrl+Shift+V sends clipboard | Ctrl+Alt+F12 disarms")
        else:
            self.overlay_title_label.configure(text="ROUTING DISABLED", fg="#ffffff")
            self.overlay_hint_label.configure(text="Use Ctrl + Alt + F12 to arm this monitor")

    def _overlay_link_status(self) -> tuple[str, str]:
        if self.transport.is_connected():
            return f"DONGLE CONNECTED: {self.transport.describe_target()}", "#22c55e"
        if self.transport_connect_in_progress:
            return "DONGLE CONNECTING...", "#f59e0b"
        if self.probe_in_progress:
            return "DONGLE SCANNING...", "#f59e0b"
        if self.transport_desired:
            return "DONGLE DISCONNECTED - RECONNECTING", "#f59e0b"
        return "DONGLE DISCONNECTED - PLUG IN OR CONNECT", "#ef4444"

    def hide_window(self) -> None:
        self.root.withdraw()
        self.logger.info("Main window hidden to tray.")

    def show_window(self) -> None:
        self.root.deiconify()
        self.root.lift()
        self.root.focus_force()
        self.logger.info("Main window restored from tray.")

    def clear_sandbox(self) -> None:
        self.client_text = ""
        self.forwarded_keys = 0
        self.forwarded_mouse = 0
        self.pressed_vks.clear()
        self.button_state.clear()
        self.forwarded_keys_var.set("0")
        self.forwarded_mouse_var.set("0")
        self.current_buttons_var.set("none")
        self.last_event_label.set("cleared")
        self.text_preview.delete("1.0", tk.END)
        self.key_preview.delete(0, tk.END)
        self._update_sandbox_cursor(force_center=True)
        self.logger.info("Sandbox cleared.")

    def _release_local_state(self) -> None:
        self.key_state = bytearray(256)
        self.pressed_vks.clear()
        self.button_state.clear()
        self.current_buttons_var.set("none")
        self.last_sent_mouse_x = None
        self.last_sent_mouse_y = None

    def _flush_ui_logs(self) -> None:
        if self.is_shutting_down:
            return
        while True:
            try:
                line = self.ui_log_handler.queue.get_nowait()
            except queue.Empty:
                break
            try:
                self.log_text.configure(state=tk.NORMAL)
                self.log_text.insert(tk.END, line + "\n")
                self.log_text.see(tk.END)
                self.log_text.configure(state=tk.DISABLED)
            except tk.TclError:
                return
        self.root.after(150, self._flush_ui_logs)

    def _poll_tray_actions(self) -> None:
        if self.is_shutting_down:
            return
        for action in self.tray.drain_actions():
            if action == "show":
                if self.root.state() == "withdrawn":
                    self.show_window()
                else:
                    self.hide_window()
            elif action == "toggle_remote":
                self.toggle_remote()
            elif action == "enter_adb_bridge":
                self.enter_adb_bridge_mode()
            elif action == "toggle_adb_proxy":
                self.toggle_adb_proxy()
            elif action == "hotkey_toggle_remote":
                self._trigger_hotkey_toggle(source="winapi")
            elif action == "hotkey_clipboard":
                self._trigger_clipboard_hotkey(source="winapi")
            elif action == "hotkey_registered":
                self.hotkey_var.set("global")
            elif action == "clipboard_hotkey_registered":
                if self.hotkey_var.get() == "global":
                    self.hotkey_var.set("global + clipboard")
            elif action == "hotkey_register_failed":
                self.hotkey_var.set("hook fallback")
                self.status_var.set("Global hotkey unavailable; close other WireHID host instances or use keyboard-hook fallback.")
                if not (self.bridge and self.bridge.is_running()):
                    self.start_hooks()
            elif action == "clipboard_hotkey_register_failed":
                self.logger.info("Clipboard hotkey will use keyboard-hook fallback when hooks are active.")
            elif action == "exit":
                self.shutdown()
                return
        next_delay = 40 if (self.routing_enabled or self.transport_connect_in_progress) else 120
        self.root.after(next_delay, self._poll_tray_actions)

    def _poll_native_events(self) -> None:
        """Tk-side consumer: UI updates only; forwarding runs in the pump thread."""
        if self.is_shutting_down:
            return
        if self.bridge and self.bridge.is_running():
            now = time.monotonic()
            if now - self.last_queue_ui_refresh_at >= 0.12:
                self.last_queue_ui_refresh_at = now
                self.queue_depth_var.set(str(self.bridge.get_queue_depth()))
                self._refresh_forwarding_ui()
            if self.routing_enabled and now - self.last_capture_cursor_sync_at >= 0.10:
                self.last_capture_cursor_sync_at = now
                self._sync_capture_from_cursor()
            next_delay = 30 if self.routing_enabled else 100
        else:
            next_delay = 250

        for _ in range(64):
            try:
                item = self._ui_events.get_nowait()
            except queue.Empty:
                break
            self._apply_ui_event(item)

        self.root.after(next_delay, self._poll_native_events)

    def _refresh_forwarding_ui(self) -> None:
        self.forwarded_keys_var.set(str(self.forwarded_keys))
        self.forwarded_mouse_var.set(str(self.forwarded_mouse))
        if self._is_capture_live():
            self.last_event_label.set(f"mouse move: {self.mouse_screen_x}, {self.mouse_screen_y}")
            self._update_sandbox_cursor()

    # ---- event pump (runs on a worker thread) ----

    def _start_event_pump(self) -> None:
        if self._pump_thread and self._pump_thread.is_alive():
            return
        self._pump_stop.clear()
        self._pump_thread = threading.Thread(target=self._pump_loop, name="WireHidEventPump", daemon=True)
        self._pump_thread.start()

    def _stop_event_pump(self) -> None:
        self._pump_stop.set()
        if self._pump_thread and self._pump_thread.is_alive() and threading.current_thread() is not self._pump_thread:
            self._pump_thread.join(timeout=1.5)
        self._pump_thread = None

    def _pump_loop(self) -> None:
        # 1 ms timer resolution keeps the 2 ms poll sleeps honest on Windows.
        winmm.timeBeginPeriod(1)
        try:
            while not self._pump_stop.is_set():
                bridge = self.bridge
                if bridge is None or not bridge.is_running():
                    time.sleep(0.05)
                    continue
                events = bridge.poll_events()
                if not events:
                    time.sleep(0.002)
                    continue
                for event in events:
                    try:
                        self._pump_handle_event(event)
                    except Exception:
                        self.logger.exception("Event pump failed to handle a native event.")
        finally:
            winmm.timeEndPeriod(1)

    def _pump_is_live(self) -> bool:
        return self.routing_enabled and self.capture_inside

    def _pump_handle_event(self, event: WireHidEvent) -> None:
        event_type = event.type
        if event_type == WH_EVT_MOUSE_MOVE:
            if event.flags & WH_FLAG_INJECTED or not self._pump_is_live():
                return
            self.mouse_screen_x = event.x
            self.mouse_screen_y = event.y
            self._pump_send_mouse_move(event)
            return
        if event_type in (WH_EVT_KEY_DOWN, WH_EVT_KEY_UP):
            self._pump_handle_key(event)
            return
        if event_type in (WH_EVT_MOUSE_BUTTON_DOWN, WH_EVT_MOUSE_BUTTON_UP, WH_EVT_MOUSE_WHEEL):
            if event.flags & WH_FLAG_INJECTED or not self._pump_is_live():
                return
            self._pump_send_mouse_aux(event)
            self._ui_events.put(("mouse_aux", event_type, int(event.flags), int(event.data)))
            return
        if event_type == WH_EVT_CAPTURE_ENTER:
            self.capture_inside = True
            self.last_sent_mouse_x = int(event.x)
            self.last_sent_mouse_y = int(event.y)
            self._ui_events.put(("capture", True))
            return
        if event_type == WH_EVT_CAPTURE_LEAVE:
            was_live = self._pump_is_live()
            self.capture_inside = False
            if was_live:
                self.transport.send_control("release_all")
                self._pump_clear_input_state()
            self._ui_events.put(("capture", False))
            return
        if event_type in (WH_EVT_HOOK_STARTED, WH_EVT_HOOK_STOPPED):
            self._ui_events.put(("hooks", event_type == WH_EVT_HOOK_STARTED))

    def _pump_clear_input_state(self) -> None:
        self.key_state = bytearray(256)
        self.pressed_vks.clear()
        self.button_state.clear()
        self.last_sent_mouse_x = None
        self.last_sent_mouse_y = None

    def _pump_handle_key(self, event: WireHidEvent) -> None:
        if event.flags & WH_FLAG_INJECTED:
            return

        vk = int(event.vk_code)
        is_down = event.type == WH_EVT_KEY_DOWN

        if is_down:
            self.key_state[vk] = 0x80
            self.pressed_vks.add(vk)
        else:
            self.key_state[vk] = 0
            self.pressed_vks.discard(vk)

        if is_down and vk == F12_VK and self._is_ctrl_alt_down():
            self._ui_events.put(("action", "hotkey_toggle"))
            return
        if is_down and vk == ord("V") and (self._is_ctrl_right_alt_down() or self._is_ctrl_shift_down()):
            self._ui_events.put(("action", "hotkey_clipboard"))
            return
        if is_down and vk == ESC_VK and self.routing_enabled:
            self._ui_events.put(("action", "escape"))
            return

        if not self._pump_is_live():
            return

        self.forwarded_keys += 1
        event_name = "key_down" if is_down else "key_up"
        hid_usage, hid_modifier = vk_to_hid(vk, int(event.scan_code), int(event.flags))
        payload = {
            "event_name": event_name,
            "vk": vk,
            "scan_code": int(event.scan_code),
            "flags": int(event.flags),
            "timestamp_ms": int(event.timestamp_ms),
            "hid_usage": hid_usage,
            "hid_modifier": hid_modifier,
        }
        if not self.transport.send_event(payload):
            self._note_input_drop("key", event_name)
        self._ui_events.put(("key_ui", vk, int(event.scan_code), is_down))

    def _pump_send_mouse_move(self, event: WireHidEvent) -> None:
        dx = 0 if self.last_sent_mouse_x is None else int(event.x - self.last_sent_mouse_x)
        dy = 0 if self.last_sent_mouse_y is None else int(event.y - self.last_sent_mouse_y)
        self.last_sent_mouse_x = int(event.x)
        self.last_sent_mouse_y = int(event.y)
        if dx == 0 and dy == 0:
            return
        self.forwarded_mouse += 1
        if not self.transport.send_event({"event_name": "mouse_move", "dx": dx, "dy": dy}):
            self._note_input_drop("mouse", "mouse_move")

    def _pump_send_mouse_aux(self, event: WireHidEvent) -> None:
        self.last_sent_mouse_x = int(event.x)
        self.last_sent_mouse_y = int(event.y)
        self.forwarded_mouse += 1

        if event.type == WH_EVT_MOUSE_WHEEL:
            payload = {"event_name": "mouse_wheel", "data": int(event.data)}
        else:
            event_name = "mouse_button_down" if event.type == WH_EVT_MOUSE_BUTTON_DOWN else "mouse_button_up"
            payload = {"event_name": event_name, "flags": int(event.flags)}
        if not self.transport.send_event(payload):
            self._note_input_drop("mouse", str(payload.get("event_name")))

    # ---- UI-side handling of pump notifications ----

    def _apply_ui_event(self, item: tuple) -> None:
        kind = item[0]
        if kind == "action":
            action = item[1]
            if action == "hotkey_toggle":
                self._trigger_hotkey_toggle(source="keyboard-hook")
            elif action == "hotkey_clipboard":
                self._trigger_clipboard_hotkey(source="keyboard-hook")
            elif action == "escape" and self.routing_enabled:
                self._set_remote_active(False, reason="escape")
            return
        if kind == "capture":
            inside = bool(item[1])
            self.mouse_zone_var.set("INSIDE" if inside else "OUTSIDE")
            self.capture_state_var.set("LIVE" if (self.routing_enabled and inside) else "IDLE")
            if not inside:
                self.current_buttons_var.set("none")
            self._refresh_overlay_state()
            self._refresh_tray_tooltip()
            self.last_event_label.set("mouse entered capture zone" if inside else "mouse left capture zone")
            return
        if kind == "hooks":
            running = bool(item[1])
            self.hooks_var.set("RUNNING" if running else "STOPPED")
            self.logger.info("Native hook thread reported %s.", "start" if running else "stop")
            return
        if kind == "key_ui":
            _, vk, scan_code, is_down = item
            self.forwarded_keys_var.set(str(self.forwarded_keys))
            key_name = self._vk_name(vk, scan_code)
            self.last_event_label.set(f"key {'down' if is_down else 'up'}: {key_name}")
            if is_down:
                self.key_preview.insert(0, f"{time.strftime('%H:%M:%S')} | {key_name}")
                if self.key_preview.size() > 40:
                    self.key_preview.delete(40, tk.END)
                self._apply_typed_text(vk, scan_code)
            return
        if kind == "mouse_aux":
            _, event_type, flags, data = item
            self.forwarded_mouse_var.set(str(self.forwarded_mouse))
            if event_type == WH_EVT_MOUSE_BUTTON_DOWN:
                self._update_button_state(flags, True)
                self.last_event_label.set(f"mouse down: {self.current_buttons_var.get()}")
            elif event_type == WH_EVT_MOUSE_BUTTON_UP:
                self._update_button_state(flags, False)
                self.last_event_label.set(f"mouse up: {self.current_buttons_var.get()}")
            else:
                self.last_event_label.set(f"mouse wheel: {data}")

    def _mark_hotkey_toggle(self) -> None:
        self.last_hotkey_toggle_at = time.monotonic()

    def _trigger_hotkey_toggle(self, *, source: str) -> None:
        now = time.monotonic()
        if now - self.last_hotkey_toggle_at < 0.3:
            return
        self.last_hotkey_toggle_at = now
        self.logger.info("Remote hotkey triggered via %s.", source)
        self.toggle_remote()

    def _trigger_clipboard_hotkey(self, *, source: str) -> None:
        now = time.monotonic()
        if now - self.last_clipboard_hotkey_at < 0.35:
            return
        self.last_clipboard_hotkey_at = now
        if self._send_clipboard_internal(source=source, show_messageboxes=False):
            self.logger.info("Clipboard hotkey triggered via %s.", source)

    def _is_ctrl_alt_down(self) -> bool:
        ctrl_down = any(self.key_state[vk] & 0x80 for vk in (CTRL_VK, VK_LCONTROL, VK_RCONTROL))
        alt_down = any(self.key_state[vk] & 0x80 for vk in (ALT_VK, VK_LMENU, VK_RMENU))
        return ctrl_down and alt_down

    def _is_ctrl_right_alt_down(self) -> bool:
        ctrl_down = any(self.key_state[vk] & 0x80 for vk in (CTRL_VK, VK_LCONTROL, VK_RCONTROL))
        right_alt_down = bool(self.key_state[VK_RMENU] & 0x80)
        return ctrl_down and right_alt_down

    def _is_ctrl_shift_down(self) -> bool:
        ctrl_down = any(self.key_state[vk] & 0x80 for vk in (CTRL_VK, VK_LCONTROL, VK_RCONTROL))
        shift_down = any(self.key_state[vk] & 0x80 for vk in (SHIFT_VK, VK_LSHIFT, VK_RSHIFT))
        return ctrl_down and shift_down

    def _probe_dongle_presence(self) -> None:
        if self.is_shutting_down:
            return
        if self.transport.is_connected():
            self.dongle_var.set(self.transport.describe_target())
            self.root.after(5000, self._probe_dongle_presence)
            return
        if self.transport_connect_in_progress or self.transport_disconnect_in_progress:
            target = self.transport.get_last_ble_address() or self.ble_target_var.get().strip() or "WireHID"
            state = "disconnecting" if self.transport_disconnect_in_progress else "reconnecting"
            self.dongle_var.set(f"{state} {target}")
            self.root.after(1200, self._probe_dongle_presence)
            return
        if self.transport.is_busy():
            self.root.after(2000, self._probe_dongle_presence)
            return
        if self.probe_in_progress:
            self.root.after(3000, self._probe_dongle_presence)
            return

        self.probe_in_progress = True

        def worker() -> None:
            try:
                self.transport.configure(
                    mode=self.transport_mode_var.get(),
                    tcp_host=self.client_host_var.get(),
                    tcp_port=int(self.client_port_var.get()),
                    ble_target=self.ble_target_var.get(),
                    ble_last_address=self.transport.get_last_ble_address() or self.settings.ble_last_address,
                )
                available = self.transport.probe_availability()
            except Exception as exc:
                available = [f"probe error: {exc}"]

            def apply() -> None:
                self.probe_in_progress = False
                if self.is_shutting_down:
                    return
                target_visible = self._probe_lists_live_target(available)
                if target_visible:
                    self.last_probe_visible_at = time.monotonic()
                self.logger.info(
                    "Probe summary: visible=%d desired=%d routing=%d connected=%d entries=%s",
                    1 if target_visible else 0,
                    1 if self.transport_desired else 0,
                    1 if self.routing_enabled else 0,
                    1 if self.transport.is_connected() else 0,
                    " | ".join(available) if available else "<none>",
                )
                self.dongle_var.set(", ".join(available) if available else "not detected")
                self._refresh_overlay_state()
                self._refresh_tray_tooltip()
                if (
                    target_visible and
                    (self.transport_desired or self.routing_enabled) and
                    not self.transport.is_connected() and
                    not self.transport_connect_in_progress and
                    not self.transport_disconnect_in_progress
                ):
                    self.logger.info("Probe detected live dongle availability; attempting reconnect.")
                    self._request_transport_connect(reason="probe")
                next_delay = 2200 if (self.transport_desired or self.routing_enabled) else 15000
                self.root.after(next_delay, self._probe_dongle_presence)

            self.root.after(0, apply)

        threading.Thread(target=worker, name="WireHidProbe", daemon=True).start()

    def _probe_lists_live_target(self, available: list[str]) -> bool:
        mode = self.transport_mode_var.get().strip().lower() or "auto"
        if mode not in {"auto", "ble"}:
            return False
        for item in available:
            lowered = item.lower()
            if lowered.startswith("ble ") and "cached" not in lowered and "missing" not in lowered:
                return True
        return False

    def _note_input_drop(self, kind: str, detail: str) -> None:
        self.dropped_input_packets += 1
        now = time.monotonic()
        if now - self.last_input_drop_log_at < 1.5:
            return
        self.last_input_drop_log_at = now
        self.logger.warning(
            "Input dropped before transport send: kind=%s detail=%s dropped=%d connected=%d capture_live=%d routing=%d",
            kind,
            detail,
            self.dropped_input_packets,
            1 if self.transport.is_connected() else 0,
            1 if self._is_capture_live() else 0,
            1 if self.routing_enabled else 0,
        )

    def _send_release_all(self) -> None:
        self.transport.send_control("release_all")
        self.button_state.clear()
        self.current_buttons_var.set("none")

    def _update_button_state(self, flags: int, pressed: bool) -> None:
        mapping = [
            (WH_FLAG_LEFT_BUTTON, "LMB"),
            (WH_FLAG_RIGHT_BUTTON, "RMB"),
            (WH_FLAG_MIDDLE_BUTTON, "MMB"),
            (WH_FLAG_X1_BUTTON, "X1"),
            (WH_FLAG_X2_BUTTON, "X2"),
        ]
        for flag, label in mapping:
            if flags & flag:
                if pressed:
                    self.button_state.add(label)
                else:
                    self.button_state.discard(label)
        self.current_buttons_var.set(", ".join(sorted(self.button_state)) if self.button_state else "none")

    def _update_sandbox_cursor(self, force_center: bool = False) -> None:
        width = max(self.sandbox_canvas.winfo_width(), 520)
        height = max(self.sandbox_canvas.winfo_height(), 300)

        if force_center or self._current_monitor() is None:
            x = width / 2
            y = height / 2
        else:
            monitor = self._current_monitor()
            assert monitor is not None
            x_ratio = 0.5 if monitor.width == 0 else (self.mouse_screen_x - monitor.left) / monitor.width
            y_ratio = 0.5 if monitor.height == 0 else (self.mouse_screen_y - monitor.top) / monitor.height
            x = min(max(x_ratio, 0.0), 1.0) * (width - 40) + 20
            y = min(max(y_ratio, 0.0), 1.0) * (height - 40) + 20
        self.sandbox_canvas.coords(self.cursor_item, x - 10, y - 10, x + 10, y + 10)

    def _apply_typed_text(self, vk: int, scan_code: int) -> None:
        if vk in {CTRL_VK, ALT_VK, SHIFT_VK, F12_VK}:
            return
        if vk == 0x08:
            self.client_text = self.client_text[:-1]
        elif vk == 0x0D:
            self.client_text += "\n"
        elif vk == 0x09:
            self.client_text += "\t"
        else:
            translated = self._translate_vk(vk, scan_code)
            if translated:
                self.client_text += translated

        self.text_preview.delete("1.0", tk.END)
        self.text_preview.insert("1.0", self.client_text)

    def _translate_vk(self, vk: int, scan_code: int) -> str:
        keyboard_state = (ctypes.c_ubyte * 256).from_buffer_copy(bytes(self.key_state))
        buffer = ctypes.create_unicode_buffer(8)
        layout = user32.GetKeyboardLayout(0)
        result = user32.ToUnicodeEx(vk, scan_code, keyboard_state, buffer, len(buffer), 0, layout)
        if result > 0:
            return buffer.value[:result]
        return ""

    def _vk_name(self, vk: int, scan_code: int) -> str:
        l_param = scan_code << 16
        if vk in {0x25, 0x26, 0x27, 0x28}:
            l_param |= 1 << 24
        buffer = ctypes.create_unicode_buffer(128)
        if user32.GetKeyNameTextW(l_param, buffer, len(buffer)):
            return buffer.value
        return f"VK_{vk:02X}"

    def _refresh_tray_tooltip(self) -> None:
        hooks = "hooks:on" if self.bridge and self.bridge.is_running() else "hooks:off"
        routing = "routing:armed" if self.routing_enabled else "routing:off"
        capture = "capture:live" if self._is_capture_live() else "capture:idle"
        client = "client:on" if self.transport.is_connected() else "client:off"
        adb = "adb:on" if self.adb_proxy.is_running() else "adb:off"
        icon_state = "connected" if self.transport.is_connected() else (
            "reconnecting" if (self.transport_desired or self.transport_connect_in_progress) else "disconnected"
        )
        self.tray.set_status_icon(icon_state)
        self.tray.set_tooltip(f"WireHID | {hooks} | {routing} | {capture} | {client} | {adb}")

    def shutdown(self) -> None:
        if self.is_shutting_down:
            return
        self.is_shutting_down = True
        self.transport_desired = False
        self._cancel_transport_reconnect()
        self.logger.info("Shutting down WireHID host app.")
        self._save_settings()
        if self.routing_enabled:
            self._set_remote_active(False, reason="shutdown")
        self._stop_event_pump()
        if self.bridge and self.bridge.is_running():
            self.bridge.stop()
        if self.adb_proxy.is_running():
            self.adb_proxy.stop()
        self.transport.disconnect()
        self.tray.stop()
        self.root.destroy()

    def run(self) -> None:
        self.root.mainloop()


def run_smoke_test() -> int:
    logger, _ = setup_logging()
    logger.info("Running smoke test.")
    dll_path = ensure_native_built()
    bridge = NativeBridge(dll_path)
    if not bridge.start():
        raise RuntimeError(bridge.get_last_error() or "Unknown native error.")
    bridge.configure(
        keyboard_capture=True,
        mouse_capture=True,
        swallow_keyboard=True,
        swallow_mouse_buttons=True,
    )
    time.sleep(0.25)
    logger.info("Smoke test queue depth: %s", bridge.get_queue_depth())
    bridge.stop()
    logger.info("Smoke test finished.")
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(description="WireHID host app")
    parser.add_argument("--smoke-test", action="store_true", help="build and test hooks without starting the full UI")
    parser.add_argument("--hidden", "--start-hidden", action="store_true", help="start minimized to tray for user-logon autostart")
    args = parser.parse_args()

    if args.smoke_test:
        return run_smoke_test()

    if not acquire_single_instance():
        user32.MessageBoxW(
            None,
            "WireHID Host is already running. Use the existing tray icon or close the previous instance first.",
            "WireHID Host",
            0x00000030,
        )
        return 1

    try:
        app = WireHidHostApp(start_hidden=True if args.hidden else None)
        app.run()
        return 0
    finally:
        release_single_instance()
