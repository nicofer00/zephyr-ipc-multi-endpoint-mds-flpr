#!/usr/bin/env python3
"""Signed developer-wall unlock over BLE SMP (CONFIG_APP_DEVWALL_SIGNED).

1. (Windows, --passkey) pair with passkey entry so the link is authenticated;
   SMP over BLE requires it (CONFIG_MCUMGR_TRANSPORT_BT_PERM_RW_AUTHEN).
2. SMP shell exec "devwall challenge" -> nonce
3. SMP shell exec "devwall unlock <HMAC-SHA256(key, nonce)>"
Then connect the laptop NUS shell (just nus) within 60 s.

Key: DEVWALL_KEY env (64 hex chars), else CONFIG_APP_DEVWALL_KEY from the
build's .config. Never commit a production key.

  python scripts/devwall_unlock.py --ble AA:BB:CC:DD:EE:FF --passkey 123456
  python scripts/devwall_unlock.py --nonce <hex from "devwall challenge">   # phone flow
"""
from __future__ import annotations

import argparse
import asyncio
import hashlib
import hmac
import os
import re
import sys
from pathlib import Path

APP_DIR = Path(__file__).resolve().parents[1]
DOT_CONFIG = APP_DIR / "build" / APP_DIR.name / "zephyr" / ".config"


def load_key() -> bytes:
    key_hex = os.environ.get("DEVWALL_KEY")
    if not key_hex and DOT_CONFIG.exists():
        m = re.search(r'^CONFIG_APP_DEVWALL_KEY="([0-9a-fA-F]+)"', DOT_CONFIG.read_text(), re.M)
        key_hex = m.group(1) if m else None
    if not key_hex or len(key_hex) != 64:
        raise SystemExit("Set DEVWALL_KEY (64 hex chars) or build with CONFIG_APP_DEVWALL_KEY")
    return bytes.fromhex(key_hex)


async def pair_with_passkey(addr: str, passkey: int, repair: bool) -> None:
    """Windows only: bleak pairs Just Works only, so drive WinRT passkey entry."""
    from winrt.windows.devices.bluetooth import BluetoothLEDevice
    from winrt.windows.devices.enumeration import (
        DevicePairingKinds,
        DevicePairingProtectionLevel,
        DevicePairingResultStatus,
    )

    dev = await BluetoothLEDevice.from_bluetooth_address_async(int(addr.replace(":", ""), 16))
    if dev is None:
        raise SystemExit(f"{addr} not known to Windows; scan/advertise first")
    pairing = dev.device_information.pairing
    if pairing.is_paired:
        if not repair:
            print("Already paired (use --repair if SMP says Insufficient Authentication)")
            return
        await pairing.unpair_async()

    def on_request(_sender, args):
        args.accept_with_pin(f"{passkey:06d}")

    token = pairing.custom.add_pairing_requested(on_request)
    try:
        res = await pairing.custom.pair_with_protection_level_async(
            DevicePairingKinds.PROVIDE_PIN,
            DevicePairingProtectionLevel.ENCRYPTION_AND_AUTHENTICATION,
        )
    finally:
        pairing.custom.remove_pairing_requested(token)
    if res.status not in (DevicePairingResultStatus.PAIRED, DevicePairingResultStatus.ALREADY_PAIRED):
        raise SystemExit(f"Passkey pairing failed: {res.status}")
    print(f"Paired with passkey (protection level {res.protection_level_used})")


async def run(a: argparse.Namespace) -> int:
    from smpclient import SMPClient
    from smpclient.generics import error
    from smpclient.requests.shell_management import Execute
    from smpclient.transport.ble import SMPBLETransport

    key = load_key()
    if a.passkey is not None:
        if sys.platform != "win32":
            raise SystemExit("--passkey pairing is Windows-only; pair with bluetoothctl first")
        await pair_with_passkey(a.ble, a.passkey, a.repair)

    kw = {"winrt": {"use_cached_services": False}} if sys.platform == "win32" else {}
    client = SMPClient(SMPBLETransport(**kw), a.ble, timeout_s=15)
    await client.connect(connect_timeout_s=45)
    try:
        r = await client.request(Execute(argv=["devwall", "challenge"]))
        if error(r):
            raise SystemExit(f"challenge failed: {r}")
        nonce = bytes.fromhex(r.o.strip())
        mac = hmac.new(key, nonce, hashlib.sha256).hexdigest()
        r = await client.request(Execute(argv=["devwall", "unlock", mac]))
        out = "" if error(r) else r.o.strip()
        print(out or r)
        return 0 if not error(r) and r.ret == 0 else 1
    finally:
        await client.disconnect()


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--ble", help="device BLE address")
    ap.add_argument("--nonce", help="offline: print the unlock HMAC for this nonce (phone flow)")
    ap.add_argument("--passkey", type=int, help="pair first using this 6-digit passkey (Windows)")
    ap.add_argument("--repair", action="store_true", help="remove an existing bond before pairing")
    a = ap.parse_args()
    if a.nonce:
        # Phone ran "devwall challenge" (e.g. Device Manager shell); answer it here.
        print(hmac.new(load_key(), bytes.fromhex(a.nonce.strip()), hashlib.sha256).hexdigest())
        return 0
    if not a.ble:
        ap.error("--ble is required unless --nonce is given")
    return asyncio.run(run(a))


if __name__ == "__main__":
    sys.exit(main())
