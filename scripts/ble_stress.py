#!/usr/bin/env python3
"""BLE stress: SMP image upload while the log-stream service floods notifications.

Runs on one BLE link (laptop): uploads build/dfu/app_update.bin to the secondary
slot (no test/confirm, no reset) with the log characteristic subscribed and
"blelog flood <period>" running, then reports throughput and log stats.

  python scripts/ble_stress.py --ble Nordic_Memfault --period 5
  python scripts/ble_stress.py --ble AA:BB:.. --period 0     # baseline, no flood
"""
from __future__ import annotations

import argparse
import asyncio
import contextlib
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

LOG_TX = "8e7f1a51-087a-44c9-b292-a2c628fdd9b0"


class _Quiet:
    """Minimal ui stand-in for dfu_common helpers."""

    def print(self, *a, **k):
        print(*a)

    def status(self, *a, **k):
        return contextlib.nullcontext()


async def shell(client, *argv: str) -> str:
    from smpclient.generics import error
    from smpclient.requests.shell_management import Execute

    r = await client.request(Execute(argv=list(argv)))
    if error(r):
        raise RuntimeError(f"shell {argv}: {r}")
    return r.o.strip()


async def run(a: argparse.Namespace) -> int:
    from bleak import BleakClient
    from smpclient import SMPClient
    from smpclient.transport.ble import SMPBLETransport
    from smpclient.generics import error
    from smpclient.requests.image_management import ImageStatesRead

    from dfu_common import ensure_ab_slot_ready

    data = Path(a.image).read_bytes()
    kw = {"winrt": {"use_cached_services": False}} if sys.platform == "win32" else {}
    client = SMPClient(SMPBLETransport(**kw), a.ble, timeout_s=a.timeout)
    await client.connect(connect_timeout_s=45)
    log_bytes = 0
    log_lines = 0
    logc = None

    def on_log(_h, d: bytearray) -> None:
        nonlocal log_bytes, log_lines
        log_bytes += len(d)
        log_lines += d.count(b"\n")

    try:
        await ensure_ab_slot_ready(client, a.timeout, _Quiet())
        print("blelog:", await shell(client, "blelog", "reset"))
        # smpclient discovers only the SMP service; a second client object on the
        # same address shares the OS link (WinRT/BlueZ) and sees the log service.
        logc = BleakClient(a.ble, **kw)
        await logc.connect()
        await logc.start_notify(LOG_TX, on_log)
        if a.period:
            print("blelog:", await shell(client, "blelog", "flood", str(a.period)))

        t0 = time.monotonic()
        last = 0
        async for off in client.upload(data):
            if off - last >= len(data) // 10:
                print(f"  {off * 100 // len(data):3d}%  {off / (time.monotonic() - t0) / 1024:6.1f} KiB/s"
                      f"  logs rx {log_lines} lines")
                last = off
        dt = time.monotonic() - t0

        if a.period:
            await shell(client, "blelog", "flood", "0")
        await asyncio.sleep(1.0)
        status = await shell(client, "blelog", "status")

        r = await client.request(ImageStatesRead())
        slot1 = next((i for i in r.images if i.slot == 1), None) if not error(r) else None
        slot1_desc = f"v={slot1.version}" if slot1 is not None else "missing"
    finally:
        if logc is not None:
            await logc.disconnect()
        await client.disconnect()

    print("\nRESULT")
    print(f"  upload      {len(data):,} B in {dt:.1f} s = {len(data) / dt / 1024:.1f} KiB/s")
    print(f"  slot1       {slot1_desc}")
    print(f"  log rx      {log_lines} lines, {log_bytes:,} B ({log_bytes / dt:.0f} B/s)")
    print(f"  device      {status}")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--ble", default="Nordic_Memfault", help="name or address")
    ap.add_argument("--image", default=str(Path(__file__).resolve().parents[1] / "build/dfu/app_update.bin"))
    ap.add_argument("--period", type=int, default=5, help="flood period ms (0 = baseline)")
    ap.add_argument("--timeout", type=float, default=20.0)
    return asyncio.run(run(ap.parse_args()))


if __name__ == "__main__":
    sys.exit(main())
