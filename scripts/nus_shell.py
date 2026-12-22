#!/usr/bin/env python3
"""Interactive Zephyr shell over BLE NUS (laptop side of modules/devwall).

Lines you type are sent to NUS RX; NUS TX notifications are printed.
With CONFIG_DEVWALL_LOCKED=y run "devwall unlock" (e.g. SMP shell exec) first,
then press Enter here within 60 s to claim the shell.

  python scripts/nus_shell.py [--name Nordic_Memfault | --addr AA:BB:..]
Ctrl+C to quit.
"""
from __future__ import annotations

import argparse
import asyncio
import sys
import threading

from bleak import BleakClient, BleakScanner

NUS_RX = "6e400002-b5a3-f393-e0a9-e50e24dcca9e"
NUS_TX = "6e400003-b5a3-f393-e0a9-e50e24dcca9e"


async def run(args: argparse.Namespace) -> int:
    if args.addr:
        target = args.addr
    else:
        target = await BleakScanner.find_device_by_name(args.name, timeout=args.scan_timeout)
        if target is None:
            print(f"No device named {args.name!r} found", file=sys.stderr)
            return 2

    loop = asyncio.get_running_loop()
    lines: asyncio.Queue[str | None] = asyncio.Queue()

    def stdin_reader() -> None:
        # input() blocks; a thread keeps it off the asyncio loop (works on Windows).
        try:
            while True:
                loop.call_soon_threadsafe(lines.put_nowait, input())
        except (EOFError, KeyboardInterrupt):
            loop.call_soon_threadsafe(lines.put_nowait, None)

    async with BleakClient(target) as client:
        try:
            # With the dev wall on, only an encrypted link may claim the shell.
            await client.pair()
        except Exception as e:
            print(f"pair: {e}", file=sys.stderr)
        print(f"Connected to {client.address}. Press Enter for a prompt.", file=sys.stderr)
        await client.start_notify(
            NUS_TX, lambda _h, data: (sys.stdout.write(data.decode(errors="replace")),
                                      sys.stdout.flush()))
        threading.Thread(target=stdin_reader, daemon=True).start()

        while client.is_connected:
            line = await lines.get()
            if line is None:
                break
            payload = (line + "\r\n").encode()
            mtu = max(client.mtu_size - 3, 20)
            try:
                for i in range(0, len(payload), mtu):
                    await client.write_gatt_char(NUS_RX, payload[i:i + mtu], response=True)
            except Exception as e:  # Insufficient Authorization while the wall is locked
                print(f"\n[write rejected: {e}]", file=sys.stderr)
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--name", default="Nordic_Memfault", help="advertised name to scan for")
    ap.add_argument("--addr", help="connect to this BLE address instead of scanning")
    ap.add_argument("--scan-timeout", type=float, default=15.0)
    try:
        return asyncio.run(run(ap.parse_args()))
    except KeyboardInterrupt:
        return 0


if __name__ == "__main__":
    sys.exit(main())
