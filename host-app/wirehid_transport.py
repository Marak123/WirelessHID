from __future__ import annotations

import asyncio
import concurrent.futures
import importlib.metadata
import json
import logging
import socket
import sys
import threading
import time
import uuid
from collections import deque
from contextlib import contextmanager
from typing import Callable

try:
    from bleak import BleakClient, BleakScanner
except ImportError:  # pragma: no cover - optional dependency for TCP-only use
    BleakClient = None
    BleakScanner = None

try:
    from winrt.windows.devices.bluetooth import BluetoothCacheMode
except ImportError:  # pragma: no cover - non-Windows or missing WinRT package
    BluetoothCacheMode = None


BLE_UART_SERVICE_UUID = "6E400001-B5A3-F393-E0A9-E50E24DCCA9E"
BLE_UART_RX_UUID = "6E400002-B5A3-F393-E0A9-E50E24DCCA9E"
BLE_UART_TX_UUID = "6E400003-B5A3-F393-E0A9-E50E24DCCA9E"
BLE_UART_SERVICE_UUID_NORM = str(uuid.UUID(BLE_UART_SERVICE_UUID)).lower()
BLE_GATT_DISCOVERY_TIMEOUT = 6.5
BLE_GATT_DISCOVERY_POLL = 0.35
BLE_RECONNECT_COOLDOWN_S = 2.2
BLE_POISONED_CACHE_COOLDOWN_S = 6.0
BLE_RECENT_VISIBILITY_LEASE_S = 10.0
WIREHID_PROTOCOL_VERSION = 3
TX_STATS_INTERVAL_S = 2.0
TX_IDLE_STATS_INTERVAL_S = 15.0
TCP_BATCH_BUDGET_BYTES = 1024
# Above this backlog the writer starts merging queued mouse deltas instead of
# preserving each sample; below it every delta is kept for smooth motion.
QUEUE_BACKPRESSURE_THRESHOLD = 24


class TransportClient:
    def __init__(self, logger: logging.Logger, status_callback: Callable[[str], None] | None = None) -> None:
        self.logger = logger
        self.status_callback = status_callback

        self.mode = "auto"
        self.host = "127.0.0.1"
        self.port = 39891
        self.ble_target = "WireHID"

        self._socket: socket.socket | None = None
        self._writer_lock = threading.Lock()
        self._queue_condition = threading.Condition()
        self._send_queue: deque[dict] = deque()
        self._writer_thread: threading.Thread | None = None
        self._heartbeat_thread: threading.Thread | None = None
        self._stop_event = threading.Event()
        self._sequence = 0

        self._ble_loop: asyncio.AbstractEventLoop | None = None
        self._ble_loop_thread: threading.Thread | None = None
        self._ble_loop_ready = threading.Event()
        self._ble_client: BleakClient | None = None
        self._ble_write_size = 180
        self._ble_endpoint = ""
        self._ble_rx_buffer = bytearray()
        self._ble_rx_char = None
        self._ble_tx_char = None
        self._ble_disconnect_seen = False
        self._transport_lock = threading.RLock()
        self._transport_state_lock = threading.Lock()
        self._transport_busy_depth = 0
        self._bleak_version = self._detect_package_version("bleak")
        self._ble_last_seen_address = ""
        self._ble_failure_streak = 0
        self._ble_reconnect_reset_pending = False
        self._ble_reconnect_not_before = 0.0
        self._ble_recent_visible_address = ""
        self._ble_recent_visible_until = 0.0
        self._ble_disconnect_expected = False
        self._ble_loop_generation = 0
        self._last_tx_stats_at = time.monotonic()
        self._tx_interval_total = 0
        self._tx_interval_key = 0
        self._tx_interval_mouse = 0
        self._tx_interval_control = 0
        self._tx_interval_bytes = 0
        self._tx_total = 0

    def configure(self, *, mode: str, tcp_host: str, tcp_port: int, ble_target: str, ble_last_address: str = "") -> None:
        self.mode = (mode or "auto").strip().lower()
        if self.mode not in {"auto", "tcp", "ble"}:
            self.mode = "auto"
        self.host = tcp_host.strip() or "127.0.0.1"
        self.port = int(tcp_port)
        self.ble_target = ble_target.strip() or "WireHID"
        if self._looks_like_ble_address(ble_last_address):
            self._ble_last_seen_address = ble_last_address.strip()

    def describe_target(self) -> str:
        if self.mode == "ble":
            return self._ble_endpoint or self.ble_target
        if self.mode == "auto":
            if self._ble_endpoint:
                return self._ble_endpoint
            if self._socket is not None:
                return f"{self.host}:{self.port}"
            return f"auto({self.ble_target} | {self.host}:{self.port})"
        return f"{self.host}:{self.port}"

    def connect(self, timeout: float = 3.0) -> bool:
        with self._transport_operation():
            if self.mode in {"auto", "ble"} and self._ble_reconnect_reset_pending:
                self.logger.info("Soft-resetting BLE runtime before connect attempt.")
                self._reset_ble_runtime_locked(reason="pre-connect reconnect recovery")
            self.disconnect()

            if self.mode == "ble":
                return self._connect_ble(timeout=timeout)
            if self.mode == "auto":
                return self._connect_auto(timeout=timeout)
            return self._connect_tcp(timeout=timeout)

    def probe_availability(self, timeout: float = 1.5) -> list[str]:
        with self._transport_operation():
            available: list[str] = []
            ble_device = self._probe_ble(timeout=max(timeout, 2.0))
            if ble_device:
                available.append(f"ble {ble_device}")
            elif self.mode in {"auto", "ble"} and (BleakScanner is None or BleakClient is None):
                available.append("ble missing: install 'bleak'")
            elif self._ble_last_seen_address:
                available.append(f"ble cached {self._ble_last_seen_address}")
            if self.mode in {"auto", "tcp"}:
                available.append(f"tcp configured {self.host}:{self.port}")
            return available

    def disconnect(self) -> None:
        with self._transport_operation():
            sock = self._socket
            self._socket = None
            self._stop_event.set()

            with self._queue_condition:
                self._send_queue.clear()
                self._queue_condition.notify_all()

            if self._writer_thread and self._writer_thread.is_alive() and threading.current_thread() is not self._writer_thread:
                self._writer_thread.join(timeout=1)
            self._writer_thread = None

            if self._heartbeat_thread and self._heartbeat_thread.is_alive():
                self._heartbeat_thread.join(timeout=1)
            self._heartbeat_thread = None

            if sock is not None:
                try:
                    sock.shutdown(socket.SHUT_RDWR)
                except OSError:
                    pass
                sock.close()
                self.logger.info("Disconnected TCP transport.")

            if self._ble_client is not None:
                try:
                    self._run_ble_coro(self._ble_disconnect_async(), timeout=5.0)
                except Exception as exc:  # pragma: no cover - defensive cleanup
                    self.logger.debug("BLE disconnect cleanup failed: %s", exc)
            self._ble_client = None
            self._ble_endpoint = ""
            self._ble_rx_buffer.clear()
            self._ble_rx_char = None
            self._ble_tx_char = None
            self._ble_disconnect_seen = False
            self._ble_disconnect_expected = False
            self._ble_reconnect_reset_pending = False
            self._ble_reconnect_not_before = 0.0

            self._emit_status("disconnected")

    def reset_ble_runtime(self) -> None:
        with self._transport_operation():
            self._reset_ble_runtime_locked(reason="manual reset")

    def is_connected(self) -> bool:
        return self._socket is not None or self._ble_client is not None

    def is_busy(self) -> bool:
        with self._transport_state_lock:
            return self._transport_busy_depth > 0

    def get_last_ble_address(self) -> str:
        return self._ble_last_seen_address

    def send_event(self, payload: dict) -> bool:
        return self._enqueue_packet({"type": "event", **payload})

    def send_control(self, command: str, **payload) -> bool:
        return self._enqueue_packet({"type": "control", "command": command, **payload})

    def send_clipboard_text(self, text: str) -> bool:
        return self.send_control("clipboard_text", text=text)

    def send_enter_adb_mode(self) -> bool:
        return self.send_control("enter_adb_mode")

    def _connect_auto(self, timeout: float) -> bool:
        if self._connect_ble(timeout=timeout):
            return True
        return self._connect_tcp(timeout=timeout)

    def _probe_tcp(self, timeout: float) -> bool:
        try:
            with socket.create_connection((self.host, self.port), timeout=max(timeout, 0.25)):
                return True
        except OSError:
            return False

    def _connect_tcp(self, timeout: float) -> bool:
        sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        sock.settimeout(timeout)
        sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        try:
            sock.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, 8 * 1024)
        except OSError:
            pass

        try:
            sock.connect((self.host, self.port))
            sock.settimeout(None)
            self._socket = sock
            self._start_background_threads()
            self._emit_status(f"connected tcp: {self.host}:{self.port}")
            self._enqueue_packet({"type": "hello", "app": "wirehid-host", "version": WIREHID_PROTOCOL_VERSION, "transport": "tcp"})
            self.logger.info("Connected to TCP target at %s:%s", self.host, self.port)
            return True
        except OSError as exc:
            sock.close()
            self._socket = None
            self._emit_status(f"tcp connect failed: {exc}")
            self.logger.warning("TCP transport connect failed: %s", exc)
            return False

    def _connect_ble(self, timeout: float) -> bool:
        if BleakScanner is None or BleakClient is None:
            self._emit_status("BLE unavailable: python -m pip install -r requirements.txt")
            self.logger.error(
                "BLE transport requested but 'bleak' is not installed. Run: python -m pip install -r requirements.txt"
            )
            return False

        remaining_cooldown = self._ble_reconnect_not_before - time.monotonic()
        if remaining_cooldown > 0:
            self.logger.info("Delaying BLE reconnect for %.1f s to let the Windows stack settle.", remaining_cooldown)
            time.sleep(min(remaining_cooldown, 5.0))

        try:
            self._ensure_ble_loop()
            self.logger.info(
                "BLE connect start: target=%s last_seen=%s recent_visible=%s reset_pending=%d failure_streak=%d",
                self.ble_target,
                self._ble_last_seen_address or "-",
                self._recent_ble_visibility_address() or "-",
                1 if self._ble_reconnect_reset_pending else 0,
                self._ble_failure_streak,
            )
            self._emit_status(f"scanning ble: {self.ble_target}")
            connected = self._run_ble_coro(self._ble_connect_async(timeout), timeout=max(timeout + 8.0, 10.0))
        except Exception as exc:
            message = str(exc).strip() or repr(exc)
            self._ble_failure_streak += 1
            self._handle_ble_connect_failure(message)
            if self._should_reset_ble_runtime(message):
                self.logger.warning("Resetting BLE runtime after connect failure: %s", message)
                self._reset_ble_runtime_locked(reason=f"connect failure: {message}")
            self._emit_status(f"ble connect failed: {message}")
            self.logger.warning("BLE transport connect failed: %s", message)
            return False

        if not connected:
            self._ble_failure_streak += 1
            if self._ble_failure_streak >= 2:
                self.logger.info("Resetting BLE runtime after unresolved BLE target miss.")
                self._reset_ble_runtime_locked(reason="unresolved target miss")
            self._emit_status(f"ble device not found: {self.ble_target}")
            return False

        self._ble_failure_streak = 0
        self._ble_reconnect_reset_pending = False
        self._start_background_threads()
        endpoint = self.describe_target()
        self._emit_status(f"connected ble: {endpoint}")
        self._enqueue_packet({"type": "hello", "app": "wirehid-host", "version": WIREHID_PROTOCOL_VERSION, "transport": "ble"})
        self.logger.info("Connected to BLE target: %s", endpoint)
        return True

    def _probe_ble(self, timeout: float) -> str | None:
        if BleakScanner is None or BleakClient is None:
            return None
        try:
            self._ensure_ble_loop()
            device = self._run_ble_coro(self._ble_find_device_async(timeout), timeout=max(timeout + 4.0, 6.0))
        except Exception:
            return None
        if device is None:
            return None
        address = (getattr(device, "address", "") or "").strip()
        if self._looks_like_ble_address(address):
            self._ble_last_seen_address = address
            self._note_recent_ble_visibility(address)
        return device.name or device.address

    def _build_bleak_client_attempts(self, address_text: str) -> list[tuple[str, dict]]:
        attempts: list[tuple[str, dict]] = [("plain", {})]
        preferred_kwargs = self._build_bleak_client_kwargs(address_text)
        if preferred_kwargs:
            attempts.insert(0, ("winrt-uncached", preferred_kwargs))
        return attempts

    def _should_retry_ble_connect_with_plain_options(self, exc: Exception, attempt_label: str) -> bool:
        if attempt_label != "winrt-uncached":
            return False
        message = str(exc).lower()
        markers = (
            "winerror -2147024874",
            "device does not recognize the command",
            "urządzenie nie rozpoznaje polecenia",
            "not recognize the command",
        )
        return any(marker in message for marker in markers)

    def _should_retry_ble_gatt_with_next_attempt(self, exc: Exception, attempt_label: str, has_more_attempts: bool) -> bool:
        return False

    def _start_background_threads(self) -> None:
        self._stop_event.clear()
        self._reset_tx_stats()
        self._writer_thread = threading.Thread(target=self._writer_loop, name="WireHidTransportWriter", daemon=True)
        self._writer_thread.start()
        self._heartbeat_thread = threading.Thread(target=self._heartbeat_loop, name="WireHidTransportHeartbeat", daemon=True)
        self._heartbeat_thread.start()

    def _reset_tx_stats(self) -> None:
        self._last_tx_stats_at = time.monotonic()
        self._tx_interval_total = 0
        self._tx_interval_key = 0
        self._tx_interval_mouse = 0
        self._tx_interval_control = 0
        self._tx_interval_bytes = 0

    @contextmanager
    def _transport_operation(self):
        with self._transport_state_lock:
            self._transport_busy_depth += 1
        try:
            with self._transport_lock:
                yield
        finally:
            with self._transport_state_lock:
                self._transport_busy_depth = max(0, self._transport_busy_depth - 1)

    def _enqueue_packet(self, payload: dict) -> bool:
        if not self.is_connected():
            return False

        payload = dict(payload)
        payload.setdefault("seq", self._next_sequence())

        with self._queue_condition:
            if not self.is_connected():
                return False
            if self._merge_mouse_move_locked(payload):
                return True
            self._send_queue.append(payload)
            self._queue_condition.notify()
        return True

    def _merge_mouse_move_locked(self, payload: dict) -> bool:
        if payload.get("type") != "event" or payload.get("event_name") != "mouse_move":
            return False
        if len(self._send_queue) < QUEUE_BACKPRESSURE_THRESHOLD:
            # Healthy link: keep every delta so the client cursor moves smoothly
            # instead of jumping by one giant merged step.
            return False

        tail = self._send_queue[-1]
        if tail.get("type") != "event" or tail.get("event_name") != "mouse_move":
            return False

        tail["dx"] = int(tail.get("dx", 0)) + int(payload.get("dx", 0))
        tail["dy"] = int(tail.get("dy", 0)) + int(payload.get("dy", 0))
        for field in ("x", "y", "x_norm", "y_norm", "flags", "data", "timestamp_ms"):
            if field in payload:
                tail[field] = payload[field]
        return True

    def _payload_needs_own_write(self, payload: dict) -> bool:
        # Long or critical packets are written alone (and over BLE with a
        # confirmed write): the hello banner and clipboard text.
        if payload.get("type") == "hello":
            return True
        return payload.get("type") == "control" and payload.get("command") == "clipboard_text"

    def _current_batch_budget(self) -> int:
        if self._socket is not None:
            return TCP_BATCH_BUDGET_BYTES
        return max(20, self._ble_write_size)

    def _writer_loop(self) -> None:
        while True:
            batch: list[tuple[dict, bytes]] = []
            with self._queue_condition:
                while not self._send_queue and not self._stop_event.is_set():
                    self._queue_condition.wait(timeout=0.25)
                if self._stop_event.is_set() and not self._send_queue:
                    return
                if not self._send_queue:
                    continue

                # Pack as many whole lines as fit into one transport write:
                # one BLE write carries many small events per connection
                # interval instead of paying the per-write latency each time.
                budget = self._current_batch_budget()
                batch_bytes = 0
                while self._send_queue:
                    candidate = self._send_queue[0]
                    if self._payload_needs_own_write(candidate) and batch:
                        break
                    data = self._encode_packet(candidate)
                    if batch and batch_bytes + len(data) > budget:
                        break
                    self._send_queue.popleft()
                    batch.append((candidate, data))
                    batch_bytes += len(data)
                    if self._payload_needs_own_write(candidate):
                        break

            try:
                self._send_batch(batch)
            except OSError as exc:
                self.logger.warning("Transport send failed: %s", exc)
                self._handle_send_failure(exc)
                return
            except Exception as exc:  # pragma: no cover - BLE backend failures
                self.logger.warning("Transport send failed: %s", exc)
                self._handle_send_failure(OSError(str(exc)))
                return

    def _heartbeat_loop(self) -> None:
        while not self._stop_event.wait(0.5):
            if not self.is_connected():
                continue
            self._enqueue_packet(
                {
                    "type": "control",
                    "command": "heartbeat",
                    "timestamp_ms": int(time.time() * 1000),
                }
            )

    def _send_batch(self, batch: list[tuple[dict, bytes]]) -> None:
        if not batch:
            return
        data = b"".join(chunk for _, chunk in batch)
        ble_response = any(self._should_use_ble_response(payload) for payload, _ in batch)
        with self._writer_lock:
            if self._socket is not None:
                self._socket.sendall(data)
            elif self._ble_client is not None:
                self._run_ble_coro(self._ble_write_bytes_async(data, response=ble_response), timeout=5.0)
            else:
                raise OSError("transport not connected")
        for payload, chunk in batch:
            self._record_tx(payload, len(chunk))

    def _encode_packet(self, payload: dict) -> bytes:
        packet_type = payload.get("type", "")
        if packet_type == "hello":
            app = self._compact_text(payload.get("app", "wirehid-host"))
            transport = self._compact_text(payload.get("transport", self.mode))
            version = int(payload.get("version", WIREHID_PROTOCOL_VERSION))
            return f"H,{app},{version},{transport}\n".encode("ascii")

        if packet_type == "control":
            command = payload.get("command", "")
            if command == "heartbeat":
                return b"P\n"
            if command == "release_all":
                return b"R\n"

        if packet_type == "event":
            event_name = payload.get("event_name", "")
            if event_name in {"key_down", "key_up"}:
                down = 1 if event_name == "key_down" else 0
                return (
                    f"K,{down},{int(payload.get('hid_usage', 0))},"
                    f"{int(payload.get('hid_modifier', 0))}\n"
                ).encode("ascii")
            if event_name == "mouse_move":
                return f"m,{int(payload.get('dx', 0))},{int(payload.get('dy', 0))}\n".encode("ascii")
            if event_name in {"mouse_button_down", "mouse_button_up"}:
                down = 1 if event_name == "mouse_button_down" else 0
                return f"b,{down},{int(payload.get('flags', 0))}\n".encode("ascii")
            if event_name == "mouse_wheel":
                return f"w,{int(payload.get('data', 0))}\n".encode("ascii")

        return (json.dumps(payload, separators=(",", ":")) + "\n").encode("utf-8")

    def _compact_text(self, value: object) -> str:
        text = str(value or "").strip() or "-"
        return "".join(ch if ch.isalnum() or ch in {"-", "_", "."} else "_" for ch in text)[:40]

    def _record_tx(self, payload: dict, byte_count: int) -> None:
        self._tx_total += 1
        self._tx_interval_total += 1
        self._tx_interval_bytes += byte_count

        packet_type = payload.get("type")
        event_name = payload.get("event_name", "")
        if packet_type == "event" and event_name.startswith("key_"):
            self._tx_interval_key += 1
        elif packet_type == "event" and event_name.startswith("mouse_"):
            self._tx_interval_mouse += 1
        elif packet_type == "control":
            self._tx_interval_control += 1

        now = time.monotonic()
        elapsed = now - self._last_tx_stats_at
        stats_interval = TX_STATS_INTERVAL_S if (self._tx_interval_key or self._tx_interval_mouse) else TX_IDLE_STATS_INTERVAL_S
        if elapsed < stats_interval:
            return

        self.logger.info(
            "TX stats: total=%d interval=%d key=%d mouse=%d control=%d bytes=%d queue=%d target=%s",
            self._tx_total,
            self._tx_interval_total,
            self._tx_interval_key,
            self._tx_interval_mouse,
            self._tx_interval_control,
            self._tx_interval_bytes,
            len(self._send_queue),
            self.describe_target(),
        )
        self._reset_tx_stats()

    def _should_use_ble_response(self, payload: dict) -> bool:
        # The dongle RX characteristic supports write-without-response, and BLE
        # guarantees ordered, retransmitted delivery for both write types, so
        # input events avoid the one-round-trip-per-write latency. Only the
        # hello banner and clipboard text use a confirmed write.
        return self._payload_needs_own_write(payload)

    def _handle_send_failure(self, exc: OSError) -> None:
        self._stop_event.set()

        with self._queue_condition:
            self._send_queue.clear()
            self._queue_condition.notify_all()

        if self._socket is not None:
            try:
                self._socket.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass
            self._socket.close()
            self._socket = None

        if self._ble_client is not None:
            try:
                self._run_ble_coro(self._ble_disconnect_async(), timeout=4.0)
            except Exception:  # pragma: no cover - cleanup only
                pass
            self._ble_client = None
            self._ble_endpoint = ""

        self._emit_status(f"send failed: {exc}")

    def _next_sequence(self) -> int:
        self._sequence += 1
        return self._sequence

    def _emit_status(self, text: str) -> None:
        if self.status_callback:
            self.status_callback(text)

    def _handle_ble_loop_exception(self, loop: asyncio.AbstractEventLoop, context: dict) -> None:
        message = context.get("message") or "BLE event loop exception"
        exception = context.get("exception")
        if exception is not None:
            self.logger.warning("BLE loop exception: %s: %s", message, exception)
        else:
            self.logger.warning("BLE loop exception: %s", message)

    def _ensure_ble_loop(self) -> None:
        if (
            self._ble_loop_thread and
            self._ble_loop_thread.is_alive() and
            self._ble_loop is not None and
            not self._ble_loop.is_closed()
        ):
            return

        self._ble_loop_ready.clear()
        self._ble_loop_generation += 1
        generation = self._ble_loop_generation

        def runner() -> None:
            loop = asyncio.new_event_loop()
            asyncio.set_event_loop(loop)
            loop.set_exception_handler(self._handle_ble_loop_exception)
            self._ble_loop = loop
            self.logger.info("BLE event loop #%d started.", generation)
            self._ble_loop_ready.set()
            try:
                loop.run_forever()
            finally:
                pending = asyncio.all_tasks(loop)
                for task in pending:
                    task.cancel()
                if pending:
                    loop.run_until_complete(asyncio.gather(*pending, return_exceptions=True))
                loop.close()
                if self._ble_loop is loop:
                    self._ble_loop = None
                self.logger.info("BLE event loop #%d stopped.", generation)

        self._ble_loop_thread = threading.Thread(target=runner, name="WireHidBleLoop", daemon=True)
        self._ble_loop_thread.start()
        if not self._ble_loop_ready.wait(timeout=5.0):
            raise RuntimeError("BLE event loop failed to start")

    def _clear_ble_session_state(self, *, clear_recent_visibility: bool) -> None:
        self._ble_client = None
        self._ble_endpoint = ""
        self._ble_rx_buffer.clear()
        self._ble_rx_char = None
        self._ble_tx_char = None
        if clear_recent_visibility:
            self._ble_recent_visible_address = ""
            self._ble_recent_visible_until = 0.0

    def _reset_ble_runtime_locked(self, reason: str = "") -> None:
        loop_alive = bool(
            self._ble_loop_thread and
            self._ble_loop_thread.is_alive() and
            self._ble_loop is not None and
            not self._ble_loop.is_closed()
        )
        self.logger.info(
            "BLE soft reset%s: client=%s endpoint=%s loop_alive=%d reconnect_pending=%d",
            f" ({reason})" if reason else "",
            "yes" if self._ble_client is not None else "no",
            self._ble_endpoint or "-",
            1 if loop_alive else 0,
            1 if self._ble_reconnect_reset_pending else 0,
        )
        try:
            if self._ble_client is not None and loop_alive:
                try:
                    self._run_ble_coro(self._ble_disconnect_async(), timeout=4.0)
                except Exception as exc:
                    self.logger.debug("BLE runtime reset disconnect failed: %s", exc)
        finally:
            self._clear_ble_session_state(clear_recent_visibility=False)
            self._ble_disconnect_seen = False
            self._ble_disconnect_expected = False
            self._ble_reconnect_reset_pending = False

    def _note_recent_ble_visibility(self, address: str) -> None:
        if not self._looks_like_ble_address(address):
            return
        self._ble_recent_visible_address = address
        self._ble_recent_visible_until = time.monotonic() + BLE_RECENT_VISIBILITY_LEASE_S

    def _recent_ble_visibility_address(self) -> str:
        if time.monotonic() > self._ble_recent_visible_until:
            return ""
        if self._looks_like_ble_address(self._ble_recent_visible_address):
            return self._ble_recent_visible_address
        return ""

    def _should_reset_ble_runtime(self, message: str) -> bool:
        text = (message or "").lower()
        markers = (
            "device with address",
            "not found",
            "not ready",
            "bluetooth radio is not powered on",
            "unreachable",
            "during gatt discovery",
            "gatt incomplete",
            "timeout",
            "timed out",
            "timeouterror",
            "event loop is closed",
            "ble loop not ready",
            "winerror -2147024874",
            "urządzenie nie rozpoznaje polecenia",
            "device does not recognize the command",
        )
        return any(marker in text for marker in markers)

    def _handle_ble_connect_failure(self, message: str) -> None:
        text = (message or "").lower()
        poisoned_markers = (
            "gatt incomplete",
            "tx=missing",
            "rx=missing",
            "device with address",
            "not found",
            "during gatt discovery",
        )
        if not any(marker in text for marker in poisoned_markers):
            return

        self._ble_recent_visible_address = ""
        self._ble_recent_visible_until = 0.0
        self._ble_reconnect_not_before = max(
            self._ble_reconnect_not_before,
            time.monotonic() + BLE_POISONED_CACHE_COOLDOWN_S,
        )
        if not self._looks_like_ble_address((self.ble_target or "").strip()):
            old_address = self._ble_last_seen_address
            self._ble_last_seen_address = ""
            self.logger.warning(
                "BLE cache marked stale after reconnect failure; ignoring previous address %s until a fresh advertisement is seen.",
                old_address or "-",
            )

    def _run_ble_coro(self, coro, *, timeout: float):
        if self._ble_loop is None or self._ble_loop.is_closed():
            raise RuntimeError("BLE loop not ready")
        future = asyncio.run_coroutine_threadsafe(coro, self._ble_loop)
        try:
            return future.result(timeout=timeout)
        except concurrent.futures.TimeoutError as exc:
            future.cancel()
            raise TimeoutError(f"BLE operation timed out after {timeout:.1f}s") from exc

    async def _ble_connect_async(self, timeout: float) -> bool:
        if self._ble_client is not None:
            await self._ble_disconnect_async()

        target_is_address = self._looks_like_ble_address((self.ble_target or "").strip())
        reconnect_address = self._resolve_ble_direct_address()
        device = None
        if target_is_address and reconnect_address and (self._ble_reconnect_reset_pending or self._ble_failure_streak > 0):
            self.logger.info("Trying OS-linked BLE recovery for %s before a fresh scan.", reconnect_address)
            device = await self._ble_find_cached_device_async(
                timeout=max(min(timeout, 3.5), 2.0),
                address=reconnect_address,
                label="pre-scan reconnect",
            )

        if device is None:
            device = await self._ble_find_device_async(timeout)

        if device is None and target_is_address:
            device = await self._ble_find_cached_device_async(
                timeout=max(timeout, 3.5),
                address=(self.ble_target or "").strip(),
                label="target-address",
            )
        if device is None and target_is_address and reconnect_address:
            device = await self._ble_find_cached_device_async(
                timeout=max(min(timeout, 3.5), 2.0),
                address=reconnect_address,
                label="last-seen reconnect",
            )
        direct_address = ""
        if device is None:
            if target_is_address:
                direct_address = self._resolve_ble_direct_address()
            else:
                self.logger.info(
                    "Skipping direct-address BLE fallback because target %s is a name and was not visible in a fresh scan.",
                    self.ble_target,
                )
        if device is None and not direct_address:
            return False

        device_address = getattr(device, "address", "") if device is not None else ""
        endpoint = (device.name or device_address or self.ble_target).strip() if device is not None else direct_address
        client_target = device if device is not None else direct_address
        client = None
        last_connect_error: Exception | None = None
        client_attempts = self._build_bleak_client_attempts(device_address or direct_address)

        for attempt_index, (attempt_label, client_kwargs) in enumerate(client_attempts):
            client = BleakClient(
                client_target,
                disconnected_callback=self._on_ble_disconnected,
                services=[BLE_UART_SERVICE_UUID],
                **client_kwargs,
            )
            if self._bleak_version:
                self.logger.info("BLE connect using bleak %s -> %s (%s)", self._bleak_version, endpoint, attempt_label)
            if device is None and direct_address:
                self.logger.info("BLE direct-address fallback -> %s", direct_address)
            try:
                await client.connect(timeout=timeout)
            except Exception as exc:
                last_connect_error = exc
                try:
                    if getattr(client, "is_connected", False):
                        await client.disconnect()
                except Exception:
                    pass
                if self._should_retry_ble_connect_with_plain_options(exc, attempt_label):
                    self.logger.warning("BLE connect retrying with simpler client options after %s: %s", attempt_label, exc)
                    continue
                raise
            if client.is_connected:
                try:
                    await asyncio.sleep(0.45)
                    if device is not None:
                        self._ble_last_seen_address = (getattr(device, "address", "") or "").strip()
                        self._note_recent_ble_visibility(self._ble_last_seen_address)
                    elif direct_address:
                        self._ble_last_seen_address = direct_address
                        self._note_recent_ble_visibility(direct_address)

                    service_collection, services, tx_char, rx_char, discovered = await self._ble_wait_for_uart_gatt(
                        client,
                        endpoint,
                        timeout=max(BLE_GATT_DISCOVERY_TIMEOUT, timeout + 1.5),
                    )
                    if services and (tx_char is None or rx_char is None):
                        discovered_text = " | ".join(discovered) if discovered else "<no services discovered>"
                        self.logger.warning("BLE GATT mismatch on %s after retry. Services: %s", endpoint, discovered_text)
                        raise RuntimeError(
                            f"BLE GATT incomplete on {endpoint}: "
                            f"tx={'ok' if tx_char else 'missing'} rx={'ok' if rx_char else 'missing'}"
                        )

                    await client.start_notify(tx_char or BLE_UART_TX_UUID, self._ble_notification_handler)
                    mtu_size = getattr(client, "mtu_size", 185)
                    self._ble_write_size = max(20, min(244, int(mtu_size) - 3))
                    self._ble_client = client
                    self._ble_endpoint = endpoint
                    self._ble_rx_char = rx_char
                    self._ble_tx_char = tx_char
                    self._ble_disconnect_seen = False
                    if discovered:
                        self.logger.info("BLE services on %s: %s", endpoint, " | ".join(discovered))
                    self.logger.info("BLE connected: %s (mtu=%s write=%s)", endpoint, mtu_size, self._ble_write_size)
                    return True
                except Exception as exc:
                    last_connect_error = exc
                    has_more_attempts = attempt_index + 1 < len(client_attempts)
                    try:
                        if getattr(client, "is_connected", False):
                            await client.disconnect()
                    except Exception:
                        pass
                    if self._should_retry_ble_gatt_with_next_attempt(exc, attempt_label, has_more_attempts):
                        self.logger.warning(
                            "BLE GATT discovery retrying with simpler client options after %s: %s",
                            attempt_label,
                            exc,
                        )
                        await asyncio.sleep(0.35)
                        continue
                    raise

        if last_connect_error is not None:
            raise last_connect_error
        return False

    async def _ble_wait_for_uart_gatt(self, client, endpoint: str, timeout: float):
        deadline = time.monotonic() + max(timeout, BLE_GATT_DISCOVERY_POLL)
        attempt = 0
        last_services = []
        last_discovered = []
        last_collection = None
        last_tx = None
        last_rx = None

        while time.monotonic() < deadline:
            if self._ble_disconnect_seen or not getattr(client, "is_connected", False):
                raise RuntimeError(f"BLE disconnected during GATT discovery on {endpoint}")
            attempt += 1
            service_collection = await self._ble_load_services_snapshot(client)
            services = self._collect_services(service_collection)
            discovered: list[str] = []
            for service in services:
                char_parts = []
                for char in getattr(service, "characteristics", []):
                    props = ",".join(getattr(char, "properties", []))
                    char_parts.append(f"{char.uuid}[{props}]")
                discovered.append(f"{service.uuid}: {'; '.join(char_parts)}")

            tx_char = self._find_characteristic(service_collection, BLE_UART_TX_UUID)
            rx_char = self._find_characteristic(service_collection, BLE_UART_RX_UUID)
            if tx_char is not None and rx_char is not None:
                if attempt > 1:
                    self.logger.info("BLE GATT became ready on attempt %d for %s.", attempt, endpoint)
                return service_collection, services, tx_char, rx_char, discovered

            last_collection = service_collection
            last_services = services
            last_discovered = discovered
            last_tx = tx_char
            last_rx = rx_char

            if services:
                self.logger.info(
                    "BLE GATT pending on %s (attempt %d): tx=%s rx=%s",
                    endpoint,
                    attempt,
                    "ok" if tx_char else "missing",
                    "ok" if rx_char else "missing",
                )
            await asyncio.sleep(BLE_GATT_DISCOVERY_POLL)

        return last_collection, last_services, last_tx, last_rx, last_discovered

    async def _ble_load_services_snapshot(self, client):
        service_collection = None
        
        # Force Bleak to refetch services instead of using its Python-level cache
        if hasattr(client, "_services"):
            client._services = None

        load_services = getattr(client, "get_services", None)
        if callable(load_services):
            loaded = load_services()
            if asyncio.iscoroutine(loaded):
                await loaded
                service_collection = getattr(client, "services", None)
            else:
                service_collection = loaded or getattr(client, "services", None)
        else:
            backend = getattr(client, "_backend", None)
            backend_get_services = getattr(backend, "_get_services", None)
            if callable(backend_get_services):
                kwargs = {}
                if BluetoothCacheMode is not None:
                    kwargs["service_cache_mode"] = BluetoothCacheMode.UNCACHED
                    kwargs["cache_mode"] = BluetoothCacheMode.UNCACHED
                loaded = backend_get_services(**kwargs)
                if asyncio.iscoroutine(loaded):
                    service_collection = await loaded
                else:
                    service_collection = loaded
                if service_collection is not None:
                    return service_collection
            service_collection = getattr(client, "services", None)
            self.logger.info("Bleak client has no get_services(); using backend UUID fallback for BLE discovery.")
        return service_collection

    async def _ble_disconnect_async(self) -> None:
        client = self._ble_client
        if client is None:
            return
        self._ble_disconnect_expected = True
        try:
            try:
                if self._ble_tx_char is not None:
                    await client.stop_notify(self._ble_tx_char)
            except Exception:
                pass
            if client.is_connected:
                await client.disconnect()
        finally:
            self._clear_ble_session_state(clear_recent_visibility=False)
            self._ble_disconnect_seen = False
            self._ble_disconnect_expected = False

    async def _ble_find_device_async(self, timeout: float):
        assert BleakScanner is not None

        target = self.ble_target.strip()
        target_lower = target.lower()
        discovered = await BleakScanner.discover(timeout=max(timeout, 2.5), return_adv=True)
        entries: list[tuple[object, object]] = []
        if isinstance(discovered, dict):
            entries = list(discovered.values())
        else:
            entries = [(device, None) for device in discovered]

        self.logger.info("BLE scan finished: %s visible device(s).", len(entries))
        service_match = None
        target_is_address = self._looks_like_ble_address(target)
        for device, advertisement in entries:
            name = (device.name or "").strip()
            address = (getattr(device, "address", "") or "").strip()
            adv_name = self._extract_adv_name(advertisement)
            service_uuids = self._extract_adv_service_uuids(advertisement)
            candidate_name = name or adv_name or "<no-name>"
            if name or address or adv_name:
                extras = []
                if adv_name and adv_name != name:
                    extras.append(f"adv_name={adv_name}")
                if service_uuids:
                    extras.append(f"services={','.join(service_uuids)}")
                suffix = f" ({'; '.join(extras)})" if extras else ""
                self.logger.info("BLE candidate: %s [%s]%s", candidate_name, address or "<no-address>", suffix)

            name_match = target_lower and (target_lower in name.lower() or target_lower in adv_name.lower())
            address_match = target_lower and target_lower == address.lower()
            service_uuid_match = BLE_UART_SERVICE_UUID_NORM in service_uuids
            if name_match or (target_is_address and address_match):
                if self._looks_like_ble_address(address):
                    self._note_recent_ble_visibility(address)
                return device
            if service_uuid_match and service_match is None:
                service_match = device

        if service_match is not None:
            self.logger.info("BLE fallback selected device by WireHID service UUID")
            service_address = (getattr(service_match, "address", "") or "").strip()
            if self._looks_like_ble_address(service_address):
                self._note_recent_ble_visibility(service_address)
            return service_match
        return None

    async def _ble_find_cached_device_async(self, timeout: float, address: str | None = None, label: str = "cached"):
        assert BleakScanner is not None

        address = (address or self._resolve_ble_direct_address()).strip()
        if not address:
            return None
        try:
            device = await BleakScanner.find_device_by_address(address, timeout=max(timeout, 4.0))
        except Exception as exc:
            self.logger.info("BLE %s lookup failed for %s: %s", label, address, exc)
            return None
        if device is not None:
            device_name = (getattr(device, "name", "") or "").strip()
            self.logger.info("BLE %s lookup succeeded for %s (%s)", label, address, device_name or "<no-name>")
            self._note_recent_ble_visibility(address)
        else:
            self.logger.info("BLE %s lookup found nothing for %s", label, address)
        return device

    def _resolve_ble_direct_address(self) -> str:
        target = (self.ble_target or "").strip()
        if self._looks_like_ble_address(target):
            return target
        if self._looks_like_ble_address(self._ble_last_seen_address):
            return self._ble_last_seen_address
        return ""

    def _build_bleak_client_kwargs(self, address_text: str) -> dict:
        if sys.platform != "win32":
            return {}

        winrt_args: dict[str, object] = {"use_cached_services": False}
        return {"winrt": winrt_args}

    def _looks_like_ble_address(self, value: str) -> bool:
        text = (value or "").strip()
        if len(text) != 17:
            return False
        parts = text.split(":")
        if len(parts) != 6:
            return False
        try:
            return all(len(part) == 2 and int(part, 16) >= 0 for part in parts)
        except ValueError:
            return False

    async def _ble_write_bytes_async(self, data: bytes, *, response: bool) -> None:
        client = self._ble_client
        if client is None or not client.is_connected:
            raise OSError("BLE transport not connected")

        chunk_size = max(20, self._ble_write_size)
        for offset in range(0, len(data), chunk_size):
            chunk = data[offset : offset + chunk_size]
            await client.write_gatt_char(self._ble_rx_char or BLE_UART_RX_UUID, chunk, response=response)

    def _on_ble_disconnected(self, _client) -> None:
        if self._ble_disconnect_seen:
            return
        expected = self._ble_disconnect_expected
        self._ble_disconnect_seen = True
        self._ble_reconnect_reset_pending = not expected
        self._ble_reconnect_not_before = time.monotonic() + BLE_RECONNECT_COOLDOWN_S
        endpoint = self._ble_endpoint or self.ble_target
        self._clear_ble_session_state(clear_recent_visibility=False)
        self._ble_disconnect_expected = False
        self._stop_event.set()

        with self._queue_condition:
            self._send_queue.clear()
            self._queue_condition.notify_all()

        self.logger.info(
            "BLE transport disconnected: %s (expected=%d reconnect_pending=%d)",
            endpoint,
            1 if expected else 0,
            1 if self._ble_reconnect_reset_pending else 0,
        )
        self._emit_status("disconnected")

    def _ble_notification_handler(self, _sender, data: bytearray) -> None:
        self._ble_rx_buffer.extend(data)
        while b"\n" in self._ble_rx_buffer:
            line, _, remainder = self._ble_rx_buffer.partition(b"\n")
            self._ble_rx_buffer = bytearray(remainder)
            text = line.decode("utf-8", errors="replace").strip()
            if not text:
                continue
            try:
                packet = json.loads(text)
            except json.JSONDecodeError:
                self.logger.info("BLE note: %s", text)
                continue
            self.logger.info("BLE RX: %s", packet)

    def _detect_package_version(self, package_name: str) -> str:
        try:
            return importlib.metadata.version(package_name)
        except importlib.metadata.PackageNotFoundError:
            return ""
        except Exception:
            return ""

    def _normalize_uuid(self, value) -> str:
        if value is None:
            return ""
        text = str(value).strip()
        if not text:
            return ""
        try:
            return str(uuid.UUID(text)).lower()
        except (ValueError, AttributeError, TypeError):
            return text.lower()

    def _extract_adv_name(self, advertisement) -> str:
        if advertisement is None:
            return ""
        local_name = getattr(advertisement, "local_name", None)
        if local_name:
            return str(local_name).strip()
        platform_data = getattr(advertisement, "platform_data", None)
        if isinstance(platform_data, tuple):
            for item in platform_data:
                if hasattr(item, "local_name") and getattr(item, "local_name"):
                    return str(getattr(item, "local_name")).strip()
        return ""

    def _extract_adv_service_uuids(self, advertisement) -> list[str]:
        if advertisement is None:
            return []
        raw = getattr(advertisement, "service_uuids", None) or []
        normalized = []
        for value in raw:
            text = self._normalize_uuid(value)
            if text:
                normalized.append(text)
        return normalized

    def _collect_services(self, service_collection) -> list:
        if service_collection is None:
            return []
        services_map = getattr(service_collection, "services", None)
        if isinstance(services_map, dict):
            return list(services_map.values())
        if services_map is not None:
            try:
                return list(services_map)
            except TypeError:
                pass
        try:
            return list(service_collection)
        except TypeError:
            return []

    def _find_characteristic(self, service_collection, target_uuid: str):
        normalized_target = self._normalize_uuid(target_uuid)
        if service_collection is None:
            return None

        get_characteristic = getattr(service_collection, "get_characteristic", None)
        if callable(get_characteristic):
            try:
                char = get_characteristic(target_uuid)
            except Exception:
                char = None
            if char is not None:
                return char

        for service in self._collect_services(service_collection):
            for char in getattr(service, "characteristics", []) or []:
                if self._normalize_uuid(getattr(char, "uuid", "")) == normalized_target:
                    return char
        return None
