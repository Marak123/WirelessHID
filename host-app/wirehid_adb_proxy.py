from __future__ import annotations

import argparse
import logging
import select
import socket
import subprocess
import threading
import time
from dataclasses import dataclass


DEFAULT_LOCAL_HOST = "127.0.0.1"
DEFAULT_LOCAL_PORT = 5038
DEFAULT_DONGLE_HOST = "192.168.4.1"
DEFAULT_DONGLE_PORT = 5039


@dataclass(slots=True)
class AdbProxyStats:
    sessions: int = 0
    host_to_dongle: int = 0
    dongle_to_host: int = 0


class AdbProxyService:
    def __init__(self, logger: logging.Logger | None = None) -> None:
        self.logger = logger or logging.getLogger("wirehid.adb_proxy")
        self.local_host = DEFAULT_LOCAL_HOST
        self.local_port = DEFAULT_LOCAL_PORT
        self.dongle_host = DEFAULT_DONGLE_HOST
        self.dongle_port = DEFAULT_DONGLE_PORT
        self.stats = AdbProxyStats()
        self.last_dongle_error = ""
        self._dongle_failure_streak = 0
        self._thread: threading.Thread | None = None
        self._stop_event = threading.Event()
        self._listen_socket: socket.socket | None = None
        self._active_sockets: set[socket.socket] = set()
        self._lock = threading.RLock()

    def probe_dongle(self, timeout: float = 1.5) -> bool:
        try:
            with socket.create_connection((self.dongle_host, self.dongle_port), timeout=timeout):
                return True
        except OSError as exc:
            self.last_dongle_error = str(exc)
            return False

    def dongle_failure_streak(self) -> int:
        return self._dongle_failure_streak

    def start(
        self,
        *,
        local_host: str = DEFAULT_LOCAL_HOST,
        local_port: int = DEFAULT_LOCAL_PORT,
        dongle_host: str = DEFAULT_DONGLE_HOST,
        dongle_port: int = DEFAULT_DONGLE_PORT,
    ) -> None:
        if self.is_running():
            return

        self.local_host = local_host
        self.local_port = int(local_port)
        self.dongle_host = dongle_host
        self.dongle_port = int(dongle_port)
        self._stop_event.clear()
        self._thread = threading.Thread(target=self._run, name="WireHidAdbProxy", daemon=True)
        self._thread.start()

    def stop(self) -> None:
        self._stop_event.set()
        with self._lock:
            sockets = list(self._active_sockets)
            listen_socket = self._listen_socket
            self._listen_socket = None
        for sock in sockets:
            self._close_socket(sock)
        if listen_socket is not None:
            self._close_socket(listen_socket)
        if self._thread and self._thread.is_alive():
            self._thread.join(timeout=2.5)
        self._thread = None

    def is_running(self) -> bool:
        return bool(self._thread and self._thread.is_alive())

    def describe(self) -> str:
        return f"{self.local_host}:{self.local_port} -> {self.dongle_host}:{self.dongle_port}"

    def run_adb_connect(self, adb_path: str = "adb") -> subprocess.Popen | None:
        target = f"{self.local_host}:{self.local_port}"
        try:
            return subprocess.Popen(
                [adb_path, "connect", target],
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
                creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0),
            )
        except OSError as exc:
            self.logger.warning("Could not run '%s connect %s': %s", adb_path, target, exc)
            return None

    def _run(self) -> None:
        listen_socket = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        listen_socket.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        listen_socket.bind((self.local_host, self.local_port))
        listen_socket.listen(1)
        listen_socket.settimeout(0.5)
        with self._lock:
            self._listen_socket = listen_socket

        self.logger.info("ADB proxy listening: %s", self.describe())
        try:
            while not self._stop_event.is_set():
                try:
                    adb_client, client_addr = listen_socket.accept()
                except socket.timeout:
                    continue
                except OSError:
                    break

                try:
                    dongle = socket.create_connection((self.dongle_host, self.dongle_port), timeout=6.0)
                except OSError as exc:
                    self.last_dongle_error = str(exc)
                    self._dongle_failure_streak += 1
                    # adb retries the offline device every ~2 s; log the first miss
                    # and then only every 15th so the host log stays readable.
                    if self._dongle_failure_streak == 1 or self._dongle_failure_streak % 15 == 0:
                        self.logger.warning(
                            "ADB proxy cannot reach dongle %s:%s (attempt %d): %s. "
                            "Is the dongle in ADB Bridge mode with the ADB-enabled firmware?",
                            self.dongle_host,
                            self.dongle_port,
                            self._dongle_failure_streak,
                            exc,
                        )
                    self._close_socket(adb_client)
                    continue

                if self._dongle_failure_streak:
                    self.logger.info(
                        "ADB proxy reached the dongle after %d failed attempt(s).",
                        self._dongle_failure_streak,
                    )
                self._dongle_failure_streak = 0
                self.last_dongle_error = ""
                self.logger.info("ADB client connected from %s:%s", *client_addr[:2])

                adb_client.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
                dongle.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
                self._register_socket(adb_client)
                self._register_socket(dongle)
                self.stats.sessions += 1

                stop_pair = threading.Event()
                t1 = threading.Thread(
                    target=self._pipe,
                    args=(adb_client, dongle, stop_pair, "adb->dongle"),
                    daemon=True,
                )
                t2 = threading.Thread(
                    target=self._pipe,
                    args=(dongle, adb_client, stop_pair, "dongle->adb"),
                    daemon=True,
                )
                t1.start()
                t2.start()
        finally:
            self._close_socket(listen_socket)
            with self._lock:
                self._listen_socket = None
            self.logger.info("ADB proxy stopped.")

    def _pipe(self, source: socket.socket, target: socket.socket, stop_pair: threading.Event, label: str) -> None:
        try:
            while not self._stop_event.is_set() and not stop_pair.is_set():
                readable, _, _ = select.select([source], [], [], 0.5)
                if not readable:
                    continue
                data = source.recv(65536)
                if not data:
                    break
                target.sendall(data)
                if label == "adb->dongle":
                    self.stats.host_to_dongle += len(data)
                else:
                    self.stats.dongle_to_host += len(data)
        except OSError as exc:
            self.logger.info("ADB proxy pipe %s closed: %s", label, exc)
        finally:
            stop_pair.set()
            self._unregister_socket(source)
            self._unregister_socket(target)
            self._close_socket(source)
            self._close_socket(target)

    def _register_socket(self, sock: socket.socket) -> None:
        with self._lock:
            self._active_sockets.add(sock)

    def _unregister_socket(self, sock: socket.socket) -> None:
        with self._lock:
            self._active_sockets.discard(sock)

    def _close_socket(self, sock: socket.socket) -> None:
        try:
            sock.shutdown(socket.SHUT_RDWR)
        except OSError:
            pass
        try:
            sock.close()
        except OSError:
            pass


def main() -> int:
    parser = argparse.ArgumentParser(description="WireHID ADB Wireless Bridge proxy")
    parser.add_argument("--local-host", default=DEFAULT_LOCAL_HOST)
    parser.add_argument("--local-port", type=int, default=DEFAULT_LOCAL_PORT)
    parser.add_argument("--dongle-host", default=DEFAULT_DONGLE_HOST)
    parser.add_argument("--dongle-port", type=int, default=DEFAULT_DONGLE_PORT)
    parser.add_argument("--adb-connect", action="store_true", help="run 'adb connect local-host:local-port' after startup")
    parser.add_argument("--adb-path", default="adb")
    args = parser.parse_args()

    logging.basicConfig(level=logging.INFO, format="%(asctime)s | %(levelname)s | %(message)s")
    proxy = AdbProxyService(logging.getLogger("wirehid.adb_proxy"))
    proxy.start(
        local_host=args.local_host,
        local_port=args.local_port,
        dongle_host=args.dongle_host,
        dongle_port=args.dongle_port,
    )
    if args.adb_connect:
        # The dongle needs a few seconds to reboot into ADB Bridge mode; running
        # adb connect earlier leaves a permanently-offline entry in adb devices.
        deadline = time.monotonic() + 30.0
        while time.monotonic() < deadline and proxy.is_running():
            if proxy.probe_dongle(timeout=1.2):
                proxy.run_adb_connect(args.adb_path)
                logging.getLogger("wirehid.adb_proxy").info("Dongle tunnel reachable; adb connect issued.")
                break
            time.sleep(1.0)
        else:
            logging.getLogger("wirehid.adb_proxy").warning(
                "Dongle %s:%s not reachable within 30 s (%s). Enter ADB Bridge mode and flash the HID+ADB image.",
                proxy.dongle_host,
                proxy.dongle_port,
                proxy.last_dongle_error or "no error detail",
            )

    try:
        while proxy.is_running():
            time.sleep(0.5)
    except KeyboardInterrupt:
        pass
    finally:
        proxy.stop()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
