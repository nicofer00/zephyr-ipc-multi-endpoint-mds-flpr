# Changelog

All notable changes to this firmware. Versions are the MCUboot image versions
from the `VERSION` file. Format based on [Keep a Changelog](https://keepachangelog.com/en/1.1.0/).

## [Unreleased]

### Added
- `app,ipc-channel` devicetree driver (`modules/ipc_channel`, an in-repo Zephyr module used by
  the app and FLPR images). Each channel node (`ipc = <&ipc0>`, `ept-name`, optional
  `log-bound`) is opened and registered right after boot by a short-lived driver thread (the
  icmsg-me initiator blocks in `register_endpoint()` until the link is up, which hangs boot if
  done in POST_KERNEL init). App code attaches a receive
  handler with `IPC_CHANNEL_RX_DEFINE(<label>, fn)` and uses `ipc_channel_send()` /
  `ipc_channel_is_bound()`. Two handlers for one channel fail at link time.
- `flpr_log` / `flpr_ctrl` channel nodes in the nRF54LM20 app and FLPR overlays.
- `modules/ble_log` and `modules/devwall`: the BLE log stream and the NUS shell developer
  wall as standalone in-repo Zephyr modules. Each folder can be copied into another app with
  one `ZEPHYR_EXTRA_MODULES` line. Both start themselves at boot (`SYS_INIT`, before
  `bt_enable()`, which is safe because their init only stores callbacks).
  - `CONFIG_BLE_LOG`, `BLE_LOG_RING_SIZE`, `BLE_LOG_DFU_PAUSE` (selects the MCUmgr image
    status hooks), `BLE_LOG_DFU_IDLE_TIMEOUT_MS`, `BLE_LOG_SHELL`.
  - `CONFIG_DEVWALL`, `DEVWALL_LOCKED`, `DEVWALL_SIGNED`, `DEVWALL_KEY`,
    `DEVWALL_CLAIM_WINDOW_MS`. The module holds no key; the dev key stays in `prj.conf`.

### Changed
- `src/flpr_ipc.c` and `remote/src/main.c` only define receive handlers; no `ipc_service_*`
  setup remains in app code. Bound lines now read `IPC: <name> bound` on both cores.
- Boot no longer blocks main for up to 6 s waiting for the FLPR endpoints to bind.
- Devwall Kconfig renamed: `CONFIG_APP_DEVWALL` → `CONFIG_DEVWALL_LOCKED`,
  `CONFIG_APP_DEVWALL_SIGNED` → `CONFIG_DEVWALL_SIGNED`, `CONFIG_APP_DEVWALL_KEY` →
  `CONFIG_DEVWALL_KEY`. Update any `secrets.conf` or CI secret that sets the key.
- `prj.conf` no longer sets `BT_GATT_AUTHORIZATION_CUSTOM` or the MCUmgr hook options; the
  modules select them.

### Removed
- `flpr_ipc_init()` and its call in `main()`.
- `ble_log_init()` / `devwall_init()` calls in `ble_init()`, and `src/ble/ble_log.c` /
  `src/ble/devwall.c` (moved into the modules).

## [1.1.0] - 2026-12-13

Board: nRF54LM20 DK (`nrf54lm20dk/nrf54lm20b/cpuapp` + FLPR), NCS v3.4.0.

### Added
- **Concurrent BLE services, up to 2 links** (`CONFIG_BT_MAX_CONN=2`): a phone and a laptop
  at the same time. Advertising continues while a link slot is free.
  - **SMP shell** (MCUmgr shell group) alongside SMP OTA.
  - **Log stream:** custom GATT notify service (`8e7f1a50-…` / TX `8e7f1a51-…`) fed by a
    non-blocking log backend (INF and up, `bt_*` sources filtered out).
  - **NUS interactive shell**, bound to one connection at a time.
  - **Developer wall:** the NUS shell stays locked until `devwall unlock` (run over the SMP
    shell) opens a 60 s claim window. Commands: `devwall challenge|unlock|lock|status`.
  - `blelog ping|status|flood|reset` shell commands for testing the log stream.
- Log stream pauses during an MCUmgr image upload and resumes when it ends (or after 5 s
  without chunks). Laptop OTA with a 20 ms log flood: 15.6 KiB/s, against 14.2–14.6 before.
- Sleep shell commands for System ON idle (CDC / button wake) and System OFF (GPIO / GRTC
  wake) tests.
- Dual RTT (app + FLPR) build overlays and `just build-rtt` / `just rtt`.
- SBOM pipeline: `just sbom` (per-domain SPDX via ncs-sbom, merged with syft) and
  `just grype-sbom`.
- USB and BLE A/B DFU helpers: `just usb-dfu`, `just ble-dfu`, `scripts/dfu_common.py`,
  plus `pytest/test_ota_ble.py`.
- Laptop tools: `just nus` (NUS terminal), `just ble-stress` (OTA while the logs flood),
  `just devwall-unlock` (passkey pairing + signed unlock).
- `docs/validation-plan.md`: test matrix for phone (nRF Connect / Device Manager) and
  laptop, with results from the iPhone session.
- `secrets.conf.example`, for keeping production secrets out of the repo.

### Changed
- BLE code moved out of `main.c` into `src/ble/` behind `include/ble.h`: `ble.c` (stack,
  pairing, advertising, MDS access), `ble_log.c`, `devwall.c`, `ble_bas.c`. Memfault demo
  buttons moved to `src/buttons.c`.
- Connection LED now follows `ble_link_count()` (updated once per second) and stays on while
  any link is up.
- Advertising uses the identity address, so phones see the same MAC after reconnecting.
- BT shell runs on CDC0 with blocking CDC TX and an ACM workqueue, so the shell no longer hangs.
- MCUmgr transport workqueue stack raised to 4096 (`devwall challenge` overflowed it).

### Security
- SMP requires an authenticated link (`CONFIG_MCUMGR_TRANSPORT_BT_PERM_RW_AUTHEN`). Pairing
  uses a static passkey (`CONFIG_APP_BLE_PASSKEY`); Just Works bonds are refused for SMP.
- Signed unlock (`CONFIG_APP_DEVWALL_SIGNED`): `devwall unlock` needs HMAC-SHA256 over a
  single-use nonce from `devwall challenge`.
- Only an encrypted link can claim the NUS shell, and log stream subscription needs encryption.
- **Dev secrets are published in `prj.conf`** (passkey `123456`, HMAC key `00 01 … 1f`).
  Override both for production; see the secrets table in `docs/validation-plan.md`.

### Fixed
- Sleep idle CDC wake: return after arming the shell bypass.
- Dual RTT fixes.

### Removed
- `src/ble_multi.c` and `include/ble_multi.h`, split into the `src/ble/` modules above.

### Known issues
- One unexplained disconnect (reason 0x22) with both links up during the phone session.
- Device Manager on iOS does not reconnect on its own after an OTA reset (no re-pair needed).
- Log lines emitted during an image upload are dropped, not buffered.

## [1.0.3]

Baseline on `main`.
