#!/usr/bin/env python3
"""Sends status updates to BLEmetheus on a Flipper Zero over Bluetooth LE.

    blemetheus.py scan                  # IDs of the boards in range
    export BLEMETHEUS_DEVICE=ID         # or pass --device ID to each command
    blemetheus.py send '{"id":1,"name":"build","state":"active","msg":"running"}'
    some_tool | blemetheus.py stream    # one JSON update per line
    blemetheus.py config rules.json     # rules and stale/expire times

The first run asks macOS for Bluetooth permission. The first write starts
pairing: confirm the code that both the Flipper and the Mac show.
Needs `pip install -r requirements.txt`.
"""

import argparse
import asyncio
import json
import os
import sys
from pathlib import Path

SERVICE_UUID = "9d5baf2f-d12d-4853-bbd3-115d9a18f15c"
CHAR_UUID = "437108a2-090f-4d89-bd1f-6fe3621e3131"
MAX_WRITE = 512  # ATT caps one attribute value at 512 bytes
SCAN_TIMEOUT_S = 10
MAX_BACKOFF_S = 30


def _parse(text):
    try:
        return json.loads(text)
    except json.JSONDecodeError as e:
        raise ValueError(f"not JSON: {e}") from None


def _minify(obj) -> bytes:
    # ensure_ascii=False keeps "✓" as 3 UTF-8 bytes rather than a 6-byte escape.
    data = json.dumps(obj, separators=(",", ":"), ensure_ascii=False).encode()
    if len(data) > MAX_WRITE:
        raise ValueError(f"{len(data)} bytes, over the {MAX_WRITE}-byte limit")
    return data


def encode_update(text: str) -> bytes:
    """Returns the bytes of one update, or raises ValueError with the reason."""
    msg = _parse(text)
    if not isinstance(msg, dict):
        raise ValueError("an update must be a JSON object")
    id_ = msg.get("id")
    # type() rather than isinstance(): True is an int in Python.
    if type(id_) is not int or not 0 <= id_ <= 0xFFFFFFFF:
        raise ValueError("id must be an integer from 0 to 4294967295")
    return _minify(msg)


CONFIG_KEYS = {"stale_min", "expire_min", "rules"}


def encode_config(text: str) -> bytes:
    """Wraps a rules file's object as {"config": ...}. The Flipper checks the limits.

    Unknown keys are refused: the Flipper fills a missing key with its default,
    so a misspelt one would quietly restore the defaults.
    """
    cfg = _parse(text)
    if not isinstance(cfg, dict):
        raise ValueError("a config must be a JSON object")
    unknown = sorted(set(cfg) - CONFIG_KEYS)
    if unknown:
        raise ValueError(f"unknown config keys {unknown}; expected {sorted(CONFIG_KEYS)}")
    return _minify({"config": cfg})


def _bleak():
    try:
        import bleak
    except ImportError:
        sys.exit("blemetheus needs bleak: pip install -r requirements.txt")
    return bleak


async def _scan():
    found = await _bleak().BleakScanner.discover(timeout=SCAN_TIMEOUT_S, return_adv=True)
    boards = [(dev, adv) for dev, adv in found.values() if SERVICE_UUID in adv.service_uuids]
    if not boards:
        raise ConnectionError("no BLEmetheus board found. Is the app open on the Flipper?")
    for dev, adv in boards:
        # Any device can advertise any name, so the name is left out.
        print(f"{dev.address}  {adv.rssi} dBm")


async def _connect(device_id):
    # Any device can advertise the service, and a write to one that asks for no
    # pairing goes out unencrypted. So only the chosen board will do.
    bleak = _bleak()
    device = await bleak.BleakScanner.find_device_by_filter(
        lambda dev, adv: dev.address.lower() == device_id.lower()
        and SERVICE_UUID in adv.service_uuids,
        timeout=SCAN_TIMEOUT_S)
    if device is None:
        raise ConnectionError(f"board {device_id} not found. Is the app open on the Flipper?")
    client = bleak.BleakClient(device)
    await client.connect()
    return client


async def _write_once(device_id, data: bytes):
    client = await _connect(device_id)
    try:
        await client.write_gatt_char(CHAR_UUID, data, response=True)
    finally:
        await client.disconnect()


async def _connect_with_backoff(device_id):
    backoff = 1
    while True:
        try:
            return await _connect(device_id)
        except Exception as e:  # bleak raises its own types, and asyncio timeouts
            print(f"connect failed ({e}); retrying in {backoff} s", file=sys.stderr)
            await asyncio.sleep(backoff)
            backoff = min(backoff * 2, MAX_BACKOFF_S)


async def _stream(device_id):
    loop = asyncio.get_running_loop()
    client = None
    while True:
        line = await loop.run_in_executor(None, sys.stdin.readline)
        if not line:
            break
        line = line.strip()
        if not line:
            continue
        try:
            data = encode_update(line)
        except ValueError as e:
            print(f"skipped ({e}): {line[:60]}", file=sys.stderr)
            continue
        # A line that fails is retried once, after a reconnect.
        for attempt in range(2):
            try:
                if client is None or not client.is_connected:
                    client = await _connect_with_backoff(device_id)
                await client.write_gatt_char(CHAR_UUID, data, response=True)
                break
            except Exception as e:
                # A client left connected would hold the Flipper's only connection.
                if client is not None:
                    try:
                        await client.disconnect()
                    except Exception:
                        pass
                client = None
                if attempt:
                    print(f"dropped ({e}): {line[:60]}", file=sys.stderr)
    if client is not None:
        await client.disconnect()


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    sub = parser.add_subparsers(dest="cmd", required=True)
    target = argparse.ArgumentParser(add_help=False)
    target.add_argument("--device", metavar="ID", default=os.environ.get("BLEMETHEUS_DEVICE"),
                        help="the board's ID from scan (default: $BLEMETHEUS_DEVICE)")
    sub.add_parser("scan", help="list the IDs of the boards in range")
    sub.add_parser("send", parents=[target], help="write one update").add_argument("json")
    sub.add_parser("stream", parents=[target], help="write one update per stdin line")
    sub.add_parser("config", parents=[target], help="write a rules file").add_argument("file")
    args = parser.parse_args(argv)
    if args.cmd != "scan" and not args.device:
        parser.error("no board chosen: run scan, then pass --device ID or set BLEMETHEUS_DEVICE")
    try:
        if args.cmd == "scan":
            asyncio.run(_scan())
        elif args.cmd == "send":
            asyncio.run(_write_once(args.device, encode_update(args.json)))
        elif args.cmd == "config":
            asyncio.run(_write_once(args.device, encode_config(Path(args.file).read_text())))
        else:
            asyncio.run(_stream(args.device))
    except KeyboardInterrupt:
        sys.exit(130)
    except Exception as e:
        sys.exit(f"blemetheus: {e}")


if __name__ == "__main__":
    main()
