from __future__ import annotations

import argparse
import asyncio
import inspect
import json
import sys
import time
import uuid
from typing import Any

from bleak import BleakClient, BleakScanner


BLE_UART_SERVICE_UUID = "6E400001-B5A3-F393-E0A9-E50E24DCCA9E"
BLE_UART_RX_UUID = "6E400002-B5A3-F393-E0A9-E50E24DCCA9E"
BLE_UART_TX_UUID = "6E400003-B5A3-F393-E0A9-E50E24DCCA9E"
BLE_UART_SERVICE_UUID_NORM = str(uuid.UUID(BLE_UART_SERVICE_UUID)).lower()


def normalize_uuid(value: Any) -> str:
    text = str(value or "").strip()
    if not text:
        return ""
    try:
        return str(uuid.UUID(text)).lower()
    except (ValueError, AttributeError, TypeError):
        return text.lower()


def adv_name(advertisement: Any) -> str:
    if advertisement is None:
        return ""
    local_name = getattr(advertisement, "local_name", None)
    if local_name:
        return str(local_name).strip()
    return ""


def adv_service_uuids(advertisement: Any) -> list[str]:
    if advertisement is None:
        return []
    values = getattr(advertisement, "service_uuids", None) or []
    return [normalize_uuid(value) for value in values if normalize_uuid(value)]


def render_services(services: Any) -> list[str]:
    items = []
    service_map = getattr(services, "services", None)
    if isinstance(service_map, dict):
        iterable = service_map.values()
    else:
        iterable = services or []
    for service in iterable:
        chars = []
        for char in getattr(service, "characteristics", []) or []:
            props = ",".join(getattr(char, "properties", []))
            chars.append(f"{char.uuid}[{props}]")
        items.append(f"{service.uuid}: {'; '.join(chars)}")
    return items


def find_characteristic(services: Any, target_uuid: str):
    normalized_target = normalize_uuid(target_uuid)
    get_characteristic = getattr(services, "get_characteristic", None)
    if callable(get_characteristic):
        try:
            char = get_characteristic(target_uuid)
        except Exception:
            char = None
        if char is not None:
            return char
    service_map = getattr(services, "services", None)
    iterable = service_map.values() if isinstance(service_map, dict) else (services or [])
    for service in iterable:
        for char in getattr(service, "characteristics", []) or []:
            if normalize_uuid(getattr(char, "uuid", "")) == normalized_target:
                return char
    return None


async def discover_entries(timeout: float):
    result = await BleakScanner.discover(timeout=timeout, return_adv=True)
    if isinstance(result, dict):
        return list(result.values())
    return [(device, None) for device in result]


async def run_diag(args: argparse.Namespace) -> int:
    print(f"BleakScanner.discover signature: {inspect.signature(BleakScanner.discover)}")
    print(f"Target: {args.target}")
    print(f"Timeout: {args.timeout}s")
    print()

    entries = await discover_entries(args.timeout)
    print(f"Visible BLE entries: {len(entries)}")
    selected = None

    target_lower = args.target.lower().strip()
    for device, advertisement in entries:
        name = (device.name or "").strip()
        address = (getattr(device, "address", "") or "").strip()
        local_name = adv_name(advertisement)
        service_uuids = adv_service_uuids(advertisement)
        manufacturer_data = getattr(advertisement, "manufacturer_data", None) or {}
        service_data = getattr(advertisement, "service_data", None) or {}
        rssi = getattr(advertisement, "rssi", None)

        print(f"- device={name or '<no-name>'} address={address or '<no-address>'} adv_name={local_name or '-'} rssi={rssi}")
        if service_uuids:
            print(f"  services={service_uuids}")
        if manufacturer_data:
            print(f"  manufacturer_data={manufacturer_data}")
        if service_data:
            print(f"  service_data={service_data}")

        name_match = target_lower and (target_lower in name.lower() or target_lower in local_name.lower())
        address_match = target_lower and target_lower == address.lower()
        service_match = BLE_UART_SERVICE_UUID_NORM in service_uuids
        if selected is None and (name_match or address_match or service_match):
            selected = (device, advertisement)

    if selected is None:
        print()
        print("No matching WireHID candidate found.")
        return 2

    device, advertisement = selected
    endpoint = (device.name or getattr(device, "address", "") or args.target).strip()
    print()
    print(f"Selected candidate: {endpoint} [{getattr(device, 'address', '')}]")
    print(f"Advertisement local_name: {adv_name(advertisement) or '-'}")
    print(f"Advertisement services: {adv_service_uuids(advertisement)}")
    print()

    disconnect_event = asyncio.Event()
    disconnect_time = None

    def on_disconnect(_client):
        nonlocal disconnect_time
        disconnect_time = time.time()
        print(f"[diag] disconnected callback at {disconnect_time:.3f}")
        disconnect_event.set()

    client = BleakClient(device, disconnected_callback=on_disconnect)
    started = time.time()
    print(f"[diag] connecting at {started:.3f}")
    try:
        await client.connect(timeout=max(args.timeout, 6.0))
    except Exception as exc:
        print(f"[diag] connect exception: {type(exc).__name__}: {exc!r}")
        return 3

    print(f"[diag] connected={client.is_connected}")
    if not client.is_connected:
        return 4

    try:
        await asyncio.sleep(0.3)
        services_loader = getattr(client, "get_services", None)
        if callable(services_loader):
            loaded = services_loader()
            services = await loaded if asyncio.iscoroutine(loaded) else loaded
        else:
            services = getattr(client, "services", None)
            print("[diag] get_services unavailable, using client.services fallback.")

        if services is not None:
            print("[diag] services:")
            for line in render_services(services):
                print(f"  {line}")
        else:
            print("[diag] no services collection available.")

        tx_char = find_characteristic(services, BLE_UART_TX_UUID) if services is not None else None
        rx_char = find_characteristic(services, BLE_UART_RX_UUID) if services is not None else None
        print(f"[diag] tx_char={'ok' if tx_char else 'missing'} rx_char={'ok' if rx_char else 'missing'}")

        if tx_char is not None:
            def note_handler(_sender, data):
                text = bytes(data).decode("utf-8", errors="replace").strip()
                print(f"[diag] notify: {text!r}")

            await client.start_notify(tx_char, note_handler)
            print("[diag] notify subscribed")

        if args.write_hello and rx_char is not None:
            payload = {"type": "hello", "app": "wirehid-ble-diag", "version": 1, "transport": "ble"}
            wire = (json.dumps(payload, separators=(",", ":")) + "\n").encode("utf-8")
            await client.write_gatt_char(rx_char, wire, response=False)
            print("[diag] hello packet written")

        try:
            await asyncio.wait_for(disconnect_event.wait(), timeout=args.hold)
        except asyncio.TimeoutError:
            print(f"[diag] still connected after {args.hold:.1f}s")
    finally:
        try:
            if client.is_connected:
                await client.disconnect()
                print("[diag] disconnected cleanly")
        except Exception as exc:
            print(f"[diag] disconnect cleanup exception: {type(exc).__name__}: {exc!r}")

    return 0


def main() -> int:
    parser = argparse.ArgumentParser(description="WireHID BLE diagnostic tool")
    parser.add_argument("--target", default="WireHID", help="Device name fragment or exact BLE address")
    parser.add_argument("--timeout", type=float, default=6.0, help="Scan/connect timeout")
    parser.add_argument("--hold", type=float, default=8.0, help="How long to keep the connection open")
    parser.add_argument("--write-hello", action="store_true", help="Write a WireHID hello packet after connect")
    args = parser.parse_args()
    return asyncio.run(run_diag(args))


if __name__ == "__main__":
    raise SystemExit(main())
