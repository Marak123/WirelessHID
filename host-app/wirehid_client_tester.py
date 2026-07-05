from __future__ import annotations

import ctypes
import json
import logging
import queue
import socket
import threading
import tkinter as tk
from ctypes import wintypes
from pathlib import Path
from tkinter import messagebox, scrolledtext, ttk

from wirehid_icons import PNG_PATH


ROOT = Path(__file__).resolve().parent
LOG_DIR = ROOT / "runtime" / "logs"
LOG_DIR.mkdir(parents=True, exist_ok=True)
LOG_PATH = LOG_DIR / "wirehid-client-tester.log"

WH_FLAG_EXTENDED = 0x0001
WH_FLAG_LEFT_BUTTON = 0x0100
WH_FLAG_RIGHT_BUTTON = 0x0200
WH_FLAG_MIDDLE_BUTTON = 0x0400
WH_FLAG_X1_BUTTON = 0x0800
WH_FLAG_X2_BUTTON = 0x1000

CTRL_VK = 0x11
ALT_VK = 0x12
SHIFT_VK = 0x10
F12_VK = 0x7B

INPUT_MOUSE = 0
INPUT_KEYBOARD = 1
KEYEVENTF_EXTENDEDKEY = 0x0001
KEYEVENTF_KEYUP = 0x0002
KEYEVENTF_UNICODE = 0x0004
MOUSEEVENTF_MOVE = 0x0001
MOUSEEVENTF_LEFTDOWN = 0x0002
MOUSEEVENTF_LEFTUP = 0x0004
MOUSEEVENTF_RIGHTDOWN = 0x0008
MOUSEEVENTF_RIGHTUP = 0x0010
MOUSEEVENTF_MIDDLEDOWN = 0x0020
MOUSEEVENTF_MIDDLEUP = 0x0040
MOUSEEVENTF_XDOWN = 0x0080
MOUSEEVENTF_XUP = 0x0100
MOUSEEVENTF_WHEEL = 0x0800
MOUSEEVENTF_ABSOLUTE = 0x8000
MOUSEEVENTF_VIRTUALDESK = 0x4000
XBUTTON1 = 0x0001
XBUTTON2 = 0x0002

SM_XVIRTUALSCREEN = 76
SM_YVIRTUALSCREEN = 77
SM_CXVIRTUALSCREEN = 78
SM_CYVIRTUALSCREEN = 79

user32 = ctypes.WinDLL("user32", use_last_error=True)


class MOUSEINPUT(ctypes.Structure):
    _fields_ = [
        ("dx", wintypes.LONG),
        ("dy", wintypes.LONG),
        ("mouseData", wintypes.DWORD),
        ("dwFlags", wintypes.DWORD),
        ("time", wintypes.DWORD),
        ("dwExtraInfo", ctypes.c_size_t),
    ]


class KEYBDINPUT(ctypes.Structure):
    _fields_ = [
        ("wVk", wintypes.WORD),
        ("wScan", wintypes.WORD),
        ("dwFlags", wintypes.DWORD),
        ("time", wintypes.DWORD),
        ("dwExtraInfo", ctypes.c_size_t),
    ]


class HARDWAREINPUT(ctypes.Structure):
    _fields_ = [
        ("uMsg", wintypes.DWORD),
        ("wParamL", wintypes.WORD),
        ("wParamH", wintypes.WORD),
    ]


class INPUT_UNION(ctypes.Union):
    _fields_ = [
        ("mi", MOUSEINPUT),
        ("ki", KEYBDINPUT),
        ("hi", HARDWAREINPUT),
    ]


class INPUT(ctypes.Structure):
    _fields_ = [
        ("type", wintypes.DWORD),
        ("union", INPUT_UNION),
    ]


class UILogHandler(logging.Handler):
    def __init__(self) -> None:
        super().__init__()
        self.queue: queue.Queue[str] = queue.Queue()

    def emit(self, record: logging.LogRecord) -> None:
        self.queue.put(self.format(record))


def setup_logging() -> tuple[logging.Logger, UILogHandler]:
    logger = logging.getLogger("wirehid-client")
    logger.setLevel(logging.INFO)
    logger.handlers.clear()

    formatter = logging.Formatter("%(asctime)s | %(levelname)s | %(message)s")

    file_handler = logging.FileHandler(LOG_PATH, encoding="utf-8")
    file_handler.setFormatter(formatter)

    ui_handler = UILogHandler()
    ui_handler.setFormatter(formatter)

    logger.addHandler(file_handler)
    logger.addHandler(ui_handler)
    return logger, ui_handler


class ClientServer:
    def __init__(self, logger: logging.Logger, packet_callback) -> None:
        self.logger = logger
        self.packet_callback = packet_callback
        self.listen_socket: socket.socket | None = None
        self.client_socket: socket.socket | None = None
        self._accept_thread: threading.Thread | None = None
        self._reader_thread: threading.Thread | None = None
        self._stop_event = threading.Event()
        self.port = 39891
        self.status = "stopped"

    def start(self, port: int) -> bool:
        self.stop()
        self.port = port
        self._stop_event.clear()
        try:
            sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
            sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
            sock.bind(("0.0.0.0", port))
            sock.listen(1)
            self.listen_socket = sock
        except OSError as exc:
            self.logger.error("Server start failed: %s", exc)
            self.status = f"error: {exc}"
            return False

        self.status = f"listening on :{port}"
        self._accept_thread = threading.Thread(target=self._accept_loop, name="WireHidClientAccept", daemon=True)
        self._accept_thread.start()
        self.logger.info("Client tester listening on port %s", port)
        return True

    def stop(self) -> None:
        self._stop_event.set()
        for sock in (self.client_socket, self.listen_socket):
            if sock is not None:
                try:
                    sock.shutdown(socket.SHUT_RDWR)
                except OSError:
                    pass
                try:
                    sock.close()
                except OSError:
                    pass
        self.client_socket = None
        self.listen_socket = None
        self.status = "stopped"

    def _accept_loop(self) -> None:
        sock = self.listen_socket
        if sock is None:
            return
        while not self._stop_event.is_set():
            try:
                client, address = sock.accept()
            except OSError:
                break

            if self.client_socket is not None:
                try:
                    self.client_socket.close()
                except OSError:
                    pass

            client.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
            self.client_socket = client
            self.status = f"connected: {address[0]}:{address[1]}"
            self.logger.info("Client tester accepted connection from %s:%s", address[0], address[1])
            self._reader_thread = threading.Thread(target=self._reader_loop, args=(client,), name="WireHidClientReader", daemon=True)
            self._reader_thread.start()

    def _reader_loop(self, sock: socket.socket) -> None:
        buffer = b""
        try:
            while not self._stop_event.is_set():
                chunk = sock.recv(4096)
                if not chunk:
                    break
                buffer += chunk
                while b"\n" in buffer:
                    line, buffer = buffer.split(b"\n", 1)
                    if not line.strip():
                        continue
                    try:
                        packet = self._decode_packet_line(line)
                    except (json.JSONDecodeError, ValueError) as exc:
                        self.logger.warning("Bad packet: %s", exc)
                        continue
                    self.packet_callback(packet)
        except OSError as exc:
            if not self._stop_event.is_set():
                self.logger.warning("Client read error: %s", exc)
        finally:
            if self.client_socket is sock:
                self.client_socket = None
            if not self._stop_event.is_set():
                self.status = f"listening on :{self.port}"
                self.logger.info("Client disconnected.")

    def _decode_packet_line(self, line: bytes) -> dict:
        text = line.decode("utf-8", errors="replace").strip()
        if text in {"P", "p"}:
            return {"type": "control", "command": "heartbeat"}
        if text in {"R", "r"}:
            return {"type": "control", "command": "release_all"}
        if text[:2] in {"H,", "h,"}:
            parts = text.split(",", 3)
            if len(parts) == 4:
                return {"type": "hello", "app": parts[1], "version": int(parts[2]), "transport": parts[3]}
        if text[:2] in {"K,", "k,"}:
            _tag, down, usage, modifier = text.split(",", 3)
            return {
                "type": "event",
                "event_name": "key_down" if int(down) else "key_up",
                "vk": 0,
                "scan_code": 0,
                "flags": 0,
                "hid_usage": int(usage),
                "hid_modifier": int(modifier),
            }
        if text[:2] in {"m,", "M,"}:
            _tag, dx, dy = text.split(",", 2)
            return {"type": "event", "event_name": "mouse_move", "dx": int(dx), "dy": int(dy)}
        if text[:2] in {"w,", "W,"}:
            _tag, data = text.split(",", 1)
            return {"type": "event", "event_name": "mouse_wheel", "data": int(data)}
        if text[:2] in {"b,", "B,"}:
            _tag, down, flags = text.split(",", 2)
            return {
                "type": "event",
                "event_name": "mouse_button_down" if int(down) else "mouse_button_up",
                "flags": int(flags),
            }
        return json.loads(text)


class WireHidClientTesterApp:
    def __init__(self) -> None:
        self.logger, self.ui_log_handler = setup_logging()
        self.logger.info("Starting client tester.")

        self.root = tk.Tk()
        self.root.title("WireHID Client Tester")
        self.root.geometry("1180x820")
        self.root.minsize(980, 700)
        self.root.protocol("WM_DELETE_WINDOW", self.shutdown)
        self.window_icon = None
        if PNG_PATH.exists():
            try:
                self.window_icon = tk.PhotoImage(file=str(PNG_PATH))
                self.root.iconphoto(True, self.window_icon)
            except tk.TclError:
                self.window_icon = None

        self.server = ClientServer(self.logger, self._queue_packet)
        self.pending_packets: queue.Queue[dict] = queue.Queue()

        self.port_var = tk.StringVar(value="39891")
        self.server_status_var = tk.StringVar(value="stopped")
        self.connection_var = tk.StringVar(value="no client")
        self.inject_var = tk.BooleanVar(value=False)
        self.packet_count_var = tk.StringVar(value="0")
        self.key_count_var = tk.StringVar(value="0")
        self.mouse_count_var = tk.StringVar(value="0")
        self.last_event_var = tk.StringVar(value="none")
        self.button_state_var = tk.StringVar(value="none")

        self.packet_count = 0
        self.key_count = 0
        self.mouse_count = 0
        self.client_text = ""
        self.is_shutting_down = False
        self.inject_enabled = False
        self.key_state = bytearray(256)
        self.pressed_vks: set[int] = set()
        self.pressed_mouse_flags: set[int] = set()
        self.cursor_x_norm = 0.5
        self.cursor_y_norm = 0.5
        self._mouse_packet_lock = threading.Lock()
        self._latest_mouse_packet: dict | None = None

        self._build_ui()
        self.inject_enabled = self.inject_var.get()
        self.inject_var.trace_add("write", lambda *_args: self._sync_inject_setting())
        self._update_canvas_cursor()

        self.root.after(1, self._process_packets)
        self.root.after(150, self._flush_ui_logs)
        self.root.after(250, self._refresh_server_status)

    def _build_ui(self) -> None:
        outer = ttk.Frame(self.root, padding=12)
        outer.pack(fill=tk.BOTH, expand=True)

        top = ttk.Frame(outer)
        top.pack(fill=tk.X)

        control_box = ttk.LabelFrame(top, text="Control", padding=10)
        control_box.pack(side=tk.LEFT, fill=tk.X, expand=True)

        ttk.Label(control_box, text="Port").grid(row=0, column=0, padx=4, pady=4, sticky="w")
        ttk.Entry(control_box, textvariable=self.port_var, width=10).grid(row=0, column=1, padx=4, pady=4, sticky="w")
        ttk.Button(control_box, text="Start Server", command=self.start_server).grid(row=0, column=2, padx=4, pady=4, sticky="ew")
        ttk.Button(control_box, text="Stop Server", command=self.stop_server).grid(row=0, column=3, padx=4, pady=4, sticky="ew")
        ttk.Button(control_box, text="Release All", command=self.release_all).grid(row=0, column=4, padx=4, pady=4, sticky="ew")
        ttk.Button(control_box, text="Clear", command=self.clear_preview).grid(row=0, column=5, padx=4, pady=4, sticky="ew")
        ttk.Checkbutton(control_box, text="Inject Into Windows", variable=self.inject_var).grid(row=1, column=0, columnspan=3, padx=4, pady=4, sticky="w")
        ttk.Label(control_box, text="Use injection preferably on a different client machine.").grid(row=1, column=3, columnspan=3, padx=4, pady=4, sticky="e")

        for column in range(6):
            control_box.columnconfigure(column, weight=1)

        status_box = ttk.LabelFrame(top, text="Status", padding=10)
        status_box.pack(side=tk.RIGHT, fill=tk.Y, padx=(12, 0))

        rows = [
            ("Server", self.server_status_var),
            ("Client", self.connection_var),
            ("Packets", self.packet_count_var),
            ("Keys", self.key_count_var),
            ("Mouse", self.mouse_count_var),
            ("Buttons", self.button_state_var),
            ("Last Event", self.last_event_var),
        ]
        for row, (label, variable) in enumerate(rows):
            ttk.Label(status_box, text=label).grid(row=row, column=0, sticky="w", padx=(0, 8), pady=3)
            ttk.Label(status_box, textvariable=variable).grid(row=row, column=1, sticky="w", pady=3)

        notebook = ttk.Notebook(outer)
        notebook.pack(fill=tk.BOTH, expand=True, pady=(12, 0))

        preview_tab = ttk.Frame(notebook, padding=10)
        logs_tab = ttk.Frame(notebook, padding=10)
        notebook.add(preview_tab, text="Preview")
        notebook.add(logs_tab, text="Logs")

        preview_top = ttk.Frame(preview_tab)
        preview_top.pack(fill=tk.BOTH, expand=True)

        canvas_box = ttk.LabelFrame(preview_top, text="Client Pointer Preview", padding=8)
        canvas_box.pack(side=tk.LEFT, fill=tk.BOTH, expand=True)
        self.canvas = tk.Canvas(canvas_box, bg="#1c1f26", height=420, highlightthickness=0)
        self.canvas.pack(fill=tk.BOTH, expand=True)
        self.canvas.create_rectangle(10, 10, 790, 410, outline="#2d6cdf", width=2)
        self.canvas.create_text(20, 20, anchor="nw", fill="#f8f9fa", text="Remote pointer position")
        self.cursor_item = self.canvas.create_oval(190, 190, 210, 210, fill="#2d6cdf", outline="")

        preview_box = ttk.LabelFrame(preview_top, text="Received Text / Keys", padding=8)
        preview_box.pack(side=tk.RIGHT, fill=tk.BOTH, expand=True, padx=(12, 0))
        ttk.Label(preview_box, text="Typed Text Preview").pack(anchor="w")
        self.text_preview = scrolledtext.ScrolledText(preview_box, wrap=tk.WORD, height=14)
        self.text_preview.pack(fill=tk.BOTH, expand=True, pady=(4, 8))
        ttk.Label(preview_box, text="Recent Events").pack(anchor="w")
        self.event_list = tk.Listbox(preview_box, height=12)
        self.event_list.pack(fill=tk.BOTH, expand=True, pady=(4, 0))

        self.log_text = scrolledtext.ScrolledText(logs_tab, wrap=tk.WORD, state=tk.DISABLED)
        self.log_text.pack(fill=tk.BOTH, expand=True)

    def start_server(self) -> None:
        try:
            port = int(self.port_var.get())
        except ValueError:
            messagebox.showerror("Invalid port", "Port must be a number.")
            return

        if self.server.start(port):
            self.server_status_var.set(self.server.status)
        else:
            messagebox.showerror("Server start failed", self.server.status)

    def stop_server(self) -> None:
        self.server.stop()
        self.server_status_var.set(self.server.status)

    def clear_preview(self) -> None:
        self.packet_count = 0
        self.key_count = 0
        self.mouse_count = 0
        self.client_text = ""
        self.packet_count_var.set("0")
        self.key_count_var.set("0")
        self.mouse_count_var.set("0")
        self.button_state_var.set("none")
        self.last_event_var.set("cleared")
        self.text_preview.delete("1.0", tk.END)
        self.event_list.delete(0, tk.END)
        self.pressed_vks.clear()
        self.pressed_mouse_flags.clear()
        self.key_state = bytearray(256)

    def release_all(self) -> None:
        self._release_all_inputs()
        self.last_event_var.set("release_all")
        self.logger.info("Release-all executed.")

    def _sync_inject_setting(self) -> None:
        self.inject_enabled = self.inject_var.get()

    def _queue_packet(self, packet: dict) -> None:
        if packet.get("type") == "event" and packet.get("event_name") == "mouse_move":
            with self._mouse_packet_lock:
                if self._latest_mouse_packet is None:
                    self._latest_mouse_packet = dict(packet)
                else:
                    merged = self._latest_mouse_packet
                    merged["dx"] = int(merged.get("dx", 0)) + int(packet.get("dx", 0))
                    merged["dy"] = int(merged.get("dy", 0)) + int(packet.get("dy", 0))
                    for field in ("x", "y", "x_norm", "y_norm", "flags", "data", "timestamp_ms"):
                        if field in packet:
                            merged[field] = packet[field]
            return
        self.pending_packets.put(packet)

    def _process_packets(self) -> None:
        if self.is_shutting_down:
            return
        while True:
            try:
                packet = self.pending_packets.get_nowait()
            except queue.Empty:
                break
            self._handle_packet(packet)
        latest_mouse_packet = None
        with self._mouse_packet_lock:
            latest_mouse_packet = self._latest_mouse_packet
            self._latest_mouse_packet = None
        if latest_mouse_packet is not None:
            self._handle_packet(latest_mouse_packet)
        self.root.after(1, self._process_packets)

    def _handle_packet(self, packet: dict) -> None:
        packet_type = packet.get("type")
        self.packet_count += 1
        self.packet_count_var.set(str(self.packet_count))

        if packet_type == "hello":
            self.connection_var.set(packet.get("app", "client connected"))
            self.last_event_var.set("hello")
            self.logger.info("Handshake received: %s", packet)
            return

        if packet_type == "control":
            command = packet.get("command", "unknown")
            self.last_event_var.set(command)
            if command == "release_all":
                self._release_all_inputs()
            elif command == "clipboard_text":
                self._handle_clipboard_text(str(packet.get("text", "")))
            self._append_event(f"control | {command}")
            return

        if packet_type != "event":
            self.logger.warning("Unknown packet: %s", packet)
            return

        event_name = packet.get("event_name", "unknown")
        self.last_event_var.set(event_name)
        if event_name != "mouse_move":
            self._append_event(event_name)

        if event_name in {"key_down", "key_up"}:
            self.key_count += 1
            self.key_count_var.set(str(self.key_count))
            self._handle_key_packet(packet)
        elif event_name.startswith("mouse_"):
            self.mouse_count += 1
            self.mouse_count_var.set(str(self.mouse_count))
            self._handle_mouse_packet(packet)

    def _handle_key_packet(self, packet: dict) -> None:
        vk = int(packet.get("vk", 0))
        scan_code = int(packet.get("scan_code", 0))
        flags = int(packet.get("flags", 0))
        is_down = packet.get("event_name") == "key_down"

        if vk <= 0:
            self._append_event(
                f"{packet.get('event_name')} | hid={int(packet.get('hid_usage', 0))} mod={int(packet.get('hid_modifier', 0))}"
            )
            return

        if is_down:
            self.key_state[vk] = 0x80
            self.pressed_vks.add(vk)
        else:
            self.key_state[vk] = 0
            self.pressed_vks.discard(vk)

        if is_down:
            self._append_typed_text(vk, scan_code)

        if self.inject_enabled:
            self._inject_key(vk, flags, key_up=not is_down)

    def _handle_mouse_packet(self, packet: dict) -> None:
        event_name = packet.get("event_name", "")
        flags = int(packet.get("flags", 0))
        if "x_norm" in packet and "y_norm" in packet:
            self.cursor_x_norm = float(packet.get("x_norm", self.cursor_x_norm))
            self.cursor_y_norm = float(packet.get("y_norm", self.cursor_y_norm))

        if event_name == "mouse_move":
            if "x_norm" not in packet or "y_norm" not in packet:
                preview_width = max(self.canvas.winfo_width(), 640)
                preview_height = max(self.canvas.winfo_height(), 360)
                self.cursor_x_norm = min(max(self.cursor_x_norm + (int(packet.get("dx", 0)) / max(preview_width, 1)), 0.0), 1.0)
                self.cursor_y_norm = min(max(self.cursor_y_norm + (int(packet.get("dy", 0)) / max(preview_height, 1)), 0.0), 1.0)
            self._update_canvas_cursor()
            if self.inject_enabled:
                self._inject_mouse_move(
                    dx=int(packet.get("dx", 0)),
                    dy=int(packet.get("dy", 0)),
                    x_norm=self.cursor_x_norm,
                    y_norm=self.cursor_y_norm,
                )
            return

        if event_name == "mouse_wheel":
            if self.inject_enabled:
                self._inject_mouse_wheel(int(packet.get("data", 0)))
            return

        pressed = event_name == "mouse_button_down"
        self._update_button_state(flags, pressed)
        if self.inject_enabled:
            self._inject_mouse_button(flags, pressed)

    def _handle_clipboard_text(self, text: str) -> None:
        if not text:
            self.logger.info("Clipboard packet received with empty text.")
            return

        self.client_text += text
        self.text_preview.delete("1.0", tk.END)
        self.text_preview.insert("1.0", self.client_text)
        self.logger.info("Clipboard text received (%s chars).", len(text))

        if self.inject_enabled:
            self._inject_text(text)

    def _append_event(self, label: str) -> None:
        self.event_list.insert(0, label)
        if self.event_list.size() > 60:
            self.event_list.delete(60, tk.END)

    def _append_typed_text(self, vk: int, scan_code: int) -> None:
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

    def _update_canvas_cursor(self) -> None:
        width = max(self.canvas.winfo_width(), 800)
        height = max(self.canvas.winfo_height(), 420)
        x = min(max(self.cursor_x_norm, 0.0), 1.0) * (width - 40) + 20
        y = min(max(self.cursor_y_norm, 0.0), 1.0) * (height - 40) + 20
        self.canvas.coords(self.cursor_item, x - 10, y - 10, x + 10, y + 10)

    def _update_button_state(self, flags: int, pressed: bool) -> None:
        mapping = [
            (WH_FLAG_LEFT_BUTTON, "LMB"),
            (WH_FLAG_RIGHT_BUTTON, "RMB"),
            (WH_FLAG_MIDDLE_BUTTON, "MMB"),
            (WH_FLAG_X1_BUTTON, "X1"),
            (WH_FLAG_X2_BUTTON, "X2"),
        ]
        labels = set()
        for flag, label in mapping:
            if flags & flag:
                if pressed:
                    self.pressed_mouse_flags.add(flag)
                else:
                    self.pressed_mouse_flags.discard(flag)
            if flag in self.pressed_mouse_flags:
                labels.add(label)
        self.button_state_var.set(", ".join(sorted(labels)) if labels else "none")

    def _inject_key(self, vk: int, flags: int, *, key_up: bool) -> None:
        keyboard_flags = KEYEVENTF_KEYUP if key_up else 0
        if flags & WH_FLAG_EXTENDED:
            keyboard_flags |= KEYEVENTF_EXTENDEDKEY
        event = INPUT(type=INPUT_KEYBOARD, union=INPUT_UNION(ki=KEYBDINPUT(wVk=vk, wScan=0, dwFlags=keyboard_flags, time=0, dwExtraInfo=0)))
        user32.SendInput(1, ctypes.byref(event), ctypes.sizeof(INPUT))

    def _inject_text(self, text: str) -> None:
        for char in text:
            for key_up in (False, True):
                event = INPUT(
                    type=INPUT_KEYBOARD,
                    union=INPUT_UNION(
                        ki=KEYBDINPUT(
                            wVk=0,
                            wScan=ord(char),
                            dwFlags=KEYEVENTF_UNICODE | (KEYEVENTF_KEYUP if key_up else 0),
                            time=0,
                            dwExtraInfo=0,
                        )
                    ),
                )
                user32.SendInput(1, ctypes.byref(event), ctypes.sizeof(INPUT))

    def _inject_mouse_move(self, dx: int, dy: int, x_norm: float, y_norm: float) -> None:
        if dx or dy:
            event = INPUT(
                type=INPUT_MOUSE,
                union=INPUT_UNION(
                    mi=MOUSEINPUT(
                        dx=dx,
                        dy=dy,
                        mouseData=0,
                        dwFlags=MOUSEEVENTF_MOVE,
                        time=0,
                        dwExtraInfo=0,
                    )
                ),
            )
            user32.SendInput(1, ctypes.byref(event), ctypes.sizeof(INPUT))
            return

        left = user32.GetSystemMetrics(SM_XVIRTUALSCREEN)
        top = user32.GetSystemMetrics(SM_YVIRTUALSCREEN)
        width = max(user32.GetSystemMetrics(SM_CXVIRTUALSCREEN), 1)
        height = max(user32.GetSystemMetrics(SM_CYVIRTUALSCREEN), 1)
        x = left + int(min(max(x_norm, 0.0), 1.0) * (width - 1))
        y = top + int(min(max(y_norm, 0.0), 1.0) * (height - 1))
        abs_x = int(((x - left) * 65535) / max(width - 1, 1))
        abs_y = int(((y - top) * 65535) / max(height - 1, 1))
        event = INPUT(
            type=INPUT_MOUSE,
            union=INPUT_UNION(
                mi=MOUSEINPUT(
                    dx=abs_x,
                    dy=abs_y,
                    mouseData=0,
                    dwFlags=MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK,
                    time=0,
                    dwExtraInfo=0,
                )
            ),
        )
        user32.SendInput(1, ctypes.byref(event), ctypes.sizeof(INPUT))

    def _inject_mouse_button(self, flags: int, pressed: bool) -> None:
        mapping = [
            (WH_FLAG_LEFT_BUTTON, MOUSEEVENTF_LEFTDOWN if pressed else MOUSEEVENTF_LEFTUP, 0),
            (WH_FLAG_RIGHT_BUTTON, MOUSEEVENTF_RIGHTDOWN if pressed else MOUSEEVENTF_RIGHTUP, 0),
            (WH_FLAG_MIDDLE_BUTTON, MOUSEEVENTF_MIDDLEDOWN if pressed else MOUSEEVENTF_MIDDLEUP, 0),
            (WH_FLAG_X1_BUTTON, MOUSEEVENTF_XDOWN if pressed else MOUSEEVENTF_XUP, XBUTTON1),
            (WH_FLAG_X2_BUTTON, MOUSEEVENTF_XDOWN if pressed else MOUSEEVENTF_XUP, XBUTTON2),
        ]
        for flag, event_flag, extra_data in mapping:
            if flags & flag:
                event = INPUT(
                    type=INPUT_MOUSE,
                    union=INPUT_UNION(
                        mi=MOUSEINPUT(dx=0, dy=0, mouseData=extra_data, dwFlags=event_flag, time=0, dwExtraInfo=0)
                    ),
                )
                user32.SendInput(1, ctypes.byref(event), ctypes.sizeof(INPUT))

    def _inject_mouse_wheel(self, delta: int) -> None:
        event = INPUT(
            type=INPUT_MOUSE,
            union=INPUT_UNION(
                mi=MOUSEINPUT(dx=0, dy=0, mouseData=delta & 0xFFFFFFFF, dwFlags=MOUSEEVENTF_WHEEL, time=0, dwExtraInfo=0)
            ),
        )
        user32.SendInput(1, ctypes.byref(event), ctypes.sizeof(INPUT))

    def _release_all_inputs(self) -> None:
        if self.inject_enabled:
            for vk in list(self.pressed_vks):
                self._inject_key(vk, 0, key_up=True)
            for flag in list(self.pressed_mouse_flags):
                self._inject_mouse_button(flag, False)

        self.pressed_vks.clear()
        self.pressed_mouse_flags.clear()
        self.key_state = bytearray(256)
        self.button_state_var.set("none")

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

    def _refresh_server_status(self) -> None:
        if self.is_shutting_down:
            return
        self.server_status_var.set(self.server.status)
        self.connection_var.set("connected" if self.server.client_socket else "no client")
        self.root.after(250, self._refresh_server_status)

    def shutdown(self) -> None:
        if self.is_shutting_down:
            return
        self.is_shutting_down = True
        self.logger.info("Shutting down client tester.")
        self.server.stop()
        self.root.destroy()

    def run(self) -> None:
        self.root.mainloop()


def main() -> int:
    app = WireHidClientTesterApp()
    app.run()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
