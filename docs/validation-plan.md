# Validation plan: concurrent BLE services

Goal: prove that one nRF54LM20 can serve **two BLE links at once**, with no
regressions, under realistic load and with the security model in place:

| Link | Peer | Services |
|---|---|---|
| A | Phone | SMP OTA, SMP shell, MDS (Memfault), log-stream notify |
| B | Laptop | NUS interactive shell, unlocked through the developer wall |

The firmware is `src/ble/` (`ble.c` core, `ble_bas.c`), the `modules/ble_log` and `modules/devwall` Zephyr modules, plus `src/main.c`, configured in `prj.conf` and
`Kconfig`. Feasibility is proven when every **Must** test below passes on both
an Android and an iOS phone, with the laptop link up the whole time.

## 0. What is already proven (laptop only, 2026-12-08)

These ran on the DK with one Windows central. No test has yet used two links
from two different centrals.

| Check | Result |
|---|---|
| All four services discoverable; device keeps advertising with one link up | pass |
| SMP shell exec (`kernel uptime`) | pass |
| Log stream: `blelog ping` arrives as a notification | pass |
| NUS shell: wall off, first writer claims it; other links get *Insufficient Authorization* | pass |
| Signed wall: NUS locked → `devwall challenge`/`unlock <hmac>` → NUS shell bound → `lock` | pass |
| SMP refused with no bond **and** with a Just Works bond (needs passkey, L3) | pass |
| Bad HMAC and a reused nonce are both refused | pass |
| BLE OTA 924 kB, swap and reboot, services intact afterwards | pass |
| `just ble-stress`: OTA while logs flood | 15.8 KiB/s with no flood; 14.2–14.6 KiB/s with a log every 20 ms, 0 B dropped; 9–10.5 KiB/s with a log every 5 ms (logs ~20 KB/s), ≤24 B dropped |

### Phone session (iPhone, iOS nRF Connect Device Manager + nRF Connect, 2026-12-10)

Link A was the iPhone and link B was the Windows laptop, with both links up together (C1).

| Test | Result |
|---|---|
| A1 passkey pairing | pass: security level 4, bonded |
| A2 SMP shell | pass. iOS Device Manager has no Shell tab (Device/Echo, Image, Files, Diagnostics only); use the **MCUmgr shell in nRF Connect for iOS**, on the peripheral screen below the RSSI chart and device info. iOS auto-capitalisation (`Devwall`) causes "command not found": type commands in lowercase |
| A3 log stream | pass: `blelog ping` received as UTF-8 |
| W1 laptop NUS locked while the phone is connected | pass: *Insufficient Authorization* |
| W2/W3 signed unlock from the phone → laptop claims the shell | pass: laptop bound 2 s after the unlock; the phone's log stream showed `NUS shell bound to conn …` |
| A4/A6/L1 Device Manager OTA (Confirm only) of 924 kB, with `blelog flood 20` streaming to the phone and the laptop shell polled every 10 s | pass: swap to 1.0.4, logs kept streaming during the upload. **3.80 kB/s average** (the laptop alone reached 14–16 KiB/s). Laptop shell: 37/38 replies in 0.07–0.33 s, one 5 s timeout |
| C5 reconnect after reboot | Phone does not auto-reconnect (Device Manager behaviour); a manual reconnect needs no re-pairing |
| A5 MDS → Memfault | pass: 22 chunks / 5 kB uploaded through Device Manager Diagnostics, including two coredumps from the crash button (silkscreen "Button 3" = `DK_BTN4` = divide by zero) |
| Unexplained | Once, with both links up, one link dropped with reason **0x22** (LL response timeout); the log doesn't say which. Not reproduced during the OTA |

| Baseline OTA: phone only, no log subscription, no laptop link, Device Manager Confirm only | **13.01 kB/s** average |

The iPhone itself manages 13 kB/s, so the drop to 3.8 kB/s in A6 came from the log stream (`blelog flood 20`, ~5 KB/s on the same link) and/or the second link. Logs had no priority below SMP, so they took a large share of the airtime.

**Fix (2026-12-13):** `src/ble/ble_log.c` now pauses the log stream while an image upload runs. It listens for MCUmgr image status events (`CONFIG_MCUMGR_GRP_IMG_STATUS_HOOKS`) and resumes when the upload finishes, fails, or sees no chunk for 5 s. Lines logged during the upload are dropped and counted in `blelog status` as `paused_msgs`. Laptop re-run (`just ble-stress --period 20`): **15.6 KiB/s** against the 15.8 KiB/s no-log baseline (14.2–14.6 KiB/s before the fix), 2,863 lines paused, and the stream resumed after the upload. Still to do: repeat A6 on the phone with the laptop link up, to check that the second link costs little on its own.

Two findings from the laptop run need checking on phones:
- Windows used a 45 ms connection interval. Throughput was limited by the
  interval, not by the TX buffers (raising them from 3 to 10 changed nothing).
  Phones usually pick 15–30 ms.
- Just Works pairing from Windows failed once the device had the passkey
  callbacks. This is harmless for phones, which use passkey entry. Laptops
  must pair with the passkey: `just devwall-unlock --passkey`, or Windows
  Settings, which prompts for it.

## 1. Equipment and apps

| Role | Tool | Used for |
|---|---|---|
| Phone A (Android) and Phone B (iOS) | **nRF Connect Device Manager** (Nordic) | SMP DFU (Image tab), SMP shell (Shell tab), MDS → Memfault upload (Diagnostics / Logs and Stats tab) |
| Same phones | **nRF Connect for Mobile** | Generic GATT (log characteristic notify, service list, MTU/PHY). On iOS it also has the **MCUmgr shell** (peripheral screen, below the RSSI chart) |
| Optional | nRF Toolbox (UART profile) | Second NUS client, for negative tests |
| Laptop | `just nus`, `just devwall-unlock`, `just ble-stress` | NUS shell, signed unlock, laptop-side stress |
| Board | nRF54LM20 DK, PPK2 optional | DUT, plus current for idle vs two links |
| Sniffer (optional) | nRF Sniffer for Bluetooth LE + Wireshark | Connection interval, PHY, data length and supervision timeouts per link |

The old **nRF Memfault** app is deprecated. Nordic and Memfault docs point to
nRF Connect Device Manager (or nRF Toolbox) for MDS forwarding.

UUIDs used by the tests:
- SMP service `8d53dc1d-1db7-4cd3-868b-8a527460aa84`, characteristic `da2e7828-fbce-4e01-ae9e-261174997c48`
- MDS `54220000-f6a5-4007-a371-722f4ebd8436`
- NUS `6e400001-b5a3-f393-e0a9-e50e24dcca9e`: RX `…0002`, TX `…0003`
- Log stream service `8e7f1a50-087a-44c9-b292-a2c628fdd9b0`, notify characteristic `8e7f1a51-087a-44c9-b292-a2c628fdd9b0` (encryption needed to subscribe)

## 2. Builds under test

| ID | Build | Purpose |
|---|---|---|
| B1 | `just build` (default `prj.conf`: wall on and signed, SMP needs a passkey) | Main build under test |
| B2 | `just build v3.4.0 -Dzephyr-ipc-multi-endpoint-mds-flpr_CONFIG_DEVWALL_LOCKED=n` | Open developer mode |
| B3 | B1 with `VERSION` bumped | OTA target image (`build/dfu/app_update.bin`) |
| B4 | B1 with `secrets.conf` (production-style keys) | Proves the secrets override works (section 6) |

Flash with `JLINK_SN=<probe SN> just flash`. Use `nrfutil device list` to find the probe.

## 3. Test cases

Record for every test: phone model and OS, app versions, the connection
interval/PHY/MTU from nRF Connect, the pass/fail result, and the
`blelog status` output.

### 3.1 Connection management (Must)

| # | Steps | Pass criteria |
|---|---|---|
| C1 | Phone connects, then the laptop connects (`just nus`) | Both links up; the connection LED stays on |
| C2 | Same as C1, laptop first | Same |
| C3 | Third central tries to connect | Not seen, or refused; links A and B unaffected |
| C4 | Disconnect A, then reconnect A; repeat with B; 20 cycles in total | Each reconnect works within 5 s; the other link stays up; the NUS binding is dropped when B disconnects |
| C5 | Reboot the DK with both peers bonded | Both reconnect with no re-pairing; MDS works on the phone again |
| C6 | Walk the phone out of range until the supervision timeout | B unaffected; A recovers when back in range |

### 3.2 Phone link A (Must)

| # | App | Steps | Pass criteria |
|---|---|---|---|
| A1 | Device Manager | Connect, enter passkey `123456` (dev key) | Bond created, security level 4 (check on CDC0: `Security changed … level 4`) |
| A2 | Device Manager → Shell (Android) / nRF Connect → MCUmgr shell (iOS) | `kernel uptime`, `devwall status` | Output shown in the app |
| A3 | nRF Connect for Mobile | Enable notify on `8e7f1a51…`, then send `blelog ping` from the Device Manager shell | A `<inf> ble_log: blelog ping` line arrives |
| A4 | Device Manager → Image | Upload `build/dfu/app_update.bin` (B3), Test then Confirm | Swap and reboot; new version reported; bond kept |
| A5 | Device Manager → Diagnostics | Press DK Button 3 and Button 2 (metrics and trace), wait | "Uploaded: N chunk(s)"; device visible in the Memfault UI with the B3 version (upload `zephyr.elf` symbols) |
| A6 | Both apps at once | Run A4 while A3 is streaming and `blelog flood 20` runs (from the Device Manager shell, before starting the upload) | OTA completes; `blelog status` shows `dropped_bytes` near 0; time ≤ 1.5× baseline |

### 3.3 Laptop link B and the developer wall (Must)

| # | Steps | Pass criteria |
|---|---|---|
| W1 | B1 build, phone A connected. Laptop: `just nus`, type `help` | Write rejected (*Insufficient Authorization*) |
| W2 | Phone, SMP shell (see A2): `devwall challenge` → nonce. Laptop: `python scripts/devwall_unlock.py --nonce <nonce>` → MAC. Phone shell: `devwall unlock <mac>` | "NUS shell claim open for 60 s" |
| W3 | Within 60 s, press Enter in `just nus` | `bt_nus:~$` prompt; `devwall status` shows `bound:yes claim:closed` |
| W4 | nRF Toolbox UART on a second phone (or the same phone) writes NUS | Rejected; the laptop shell keeps working |
| W5 | Laptop-only flow: `just devwall-unlock v3.4.0 --ble <addr> --passkey 123456`, then `just nus` | Same as W3 without a phone |
| W6 | `devwall lock` (phone), or the laptop disconnects | Laptop writes rejected again; reconnecting needs a new unlock |
| W7 | Wrong MAC, reused nonce, unlock after 60 s with no write | All refused or expired |

### 3.4 Concurrency and load (Must)

| # | Steps | Pass criteria |
|---|---|---|
| L1 | A: OTA (A4) + log stream + `blelog flood 20`. B: run `kernel threads` in a loop in the NUS shell | All succeed; NUS responds within 1 s during OTA |
| L2 | Same with `blelog flood 5` (overload) | OTA still completes; logs may drop; no disconnects, asserts or resets |
| L3 | MDS forwarding active during L1 | Chunks still upload after the OTA finishes |
| L4 | `just ble-stress` from the laptop while the phone streams logs | Laptop OTA completes; phone stream keeps going |

### 3.5 Security (Must)

| # | Steps | Pass criteria |
|---|---|---|
| S1 | Unbonded phone opens SMP (Device Manager) | Pairing prompt; cancelling it means no SMP access |
| S2 | Just Works-only central (nRF Connect "bond" on a phone with IO caps forced off, or the laptop without a passkey) | SMP refused (*Insufficient Encryption* or *Authentication*) |
| S3 | Wrong passkey | Pairing fails; no bond stored |
| S4 | Log CCC write without encryption | Refused |
| S5 | B4 build: dev passkey `123456` and the dev HMAC key | Both fail; the production values work |

### 3.6 Soak (Should)

| # | Steps | Pass criteria |
|---|---|---|
| K1 | 8 h with both links up, `blelog flood 200`, an NUS command every 10 s, MDS on | No resets (`hwinfo`/reset cause), no leak (`kernel heap` stable), both links up |
| K2 | 50 OTA cycles (scripted from the laptop with `just ble-stress` + test/confirm), phone streaming | 50/50; no stuck slot (`ensure_ab_slot_ready` never needs an erase) |
| K3 | PPK2: current idle, with one link, with two links at 45 ms and 15 ms intervals | Recorded for the power budget (no pass/fail) |

## 4. Exit criteria for "feasible"

1. Every **Must** test passes on one Android and one iOS phone.
2. L1 and L2 pass with no disconnects or resets.
3. Security S1–S5 pass on B1 and B4.
4. RAM and flash headroom recorded from the build (now: app RAM 31%, flash 38%).
5. Open items (section 5) each have an owner and a decision.

## 5. Open items and risks

| Item | Notes / proposal |
|---|---|
| Connection interval | Throughput is limited by the interval (45 ms from Windows). Option: request 15–30 ms from the peripheral (`bt_conn_le_param_update`) on link A during OTA. |
| Log vs OTA priority | At extreme log rates, logs take about half the link. Option: pause the log stream or raise its level while an image upload is in progress (MCUmgr image callbacks). |
| SMP shell = full shell | Any passkey-bonded phone can run every shell command (`poweroff`, `spiflash` erase…). For production, turn off `MCUMGR_GRP_SHELL` or filter commands with MCUmgr command hooks (`MGMT_EVT_OP_CMD_RECV`). |
| UART SMP on USB CDC2 | Needs no authentication (physical access). Turn it off in production builds or accept the risk. |
| Just Works from Windows | Fails with the passkey callbacks registered; laptops use passkey pairing. Look into this only if Just Works is needed. |
| `bt` shell output | `bt` connection events print to the NUS shell instance. Cosmetic. |
| TX buffers | Defaults (3) were enough for one link; re-measure L1 with two links before raising them. |

## 6. Secrets: what is private and where it lives

| Secret | Where it lives now | Committed? | Production handling |
|---|---|---|---|
| BLE passkey `CONFIG_APP_BLE_PASSKEY` | `prj.conf` (dev value `123456`) | Dev value only | `secrets.conf` (git-ignored) or CI secret. Better: a random passkey per device, printed on its label |
| Devwall HMAC key `CONFIG_DEVWALL_KEY` | `prj.conf` (dev key `00 01 … 1f`) | Dev value only | `secrets.conf` or CI secret. Better: per-device key = HMAC(master, device ID), stored in the KMU/PSA persistent key store at the factory, so one dumped device can't unlock others. Keep the master key in an HSM or vault, never in the firmware |
| MCUboot signing key | `bootloader/mcuboot/root-ed25519.pem` (NCS default, public) | It's the SDK's public dev key | `SB_CONFIG_BOOT_SIGNATURE_KEY_FILE` pointing at a private key from CI secrets / HSM |
| Memfault project key `CONFIG_MEMFAULT_NCS_PROJECT_KEY` | `prj.conf` | Yes | It's an ingestion (write-only) key, and MDS hands it to any bonded client by design. Rotate it if abused; it can move to `secrets.conf` too |

**Rules**
- Never commit `secrets.conf` or `*.key` files (`.gitignore` covers both).
- Any value in `prj.conf` is assumed public. Builds that use it are development builds.
- Kconfig strings end up in the firmware image and in `build/**/.config`. Treat
  build directories and `.elf`/`.hex` artifacts from production builds as sensitive.

**Local production build**
```
cp secrets.conf.example secrets.conf   # fill in real values
just build v3.4.0 -Dzephyr-ipc-multi-endpoint-mds-flpr_EXTRA_CONF_FILE=secrets.conf
```

**GitHub Actions** (store `BLE_PASSKEY` and `DEVWALL_KEY` as repository or environment secrets):
```yaml
- name: Write secrets.conf
  env:
    BLE_PASSKEY: ${{ secrets.BLE_PASSKEY }}
    DEVWALL_KEY: ${{ secrets.DEVWALL_KEY }}
  run: |
    printf 'CONFIG_APP_BLE_PASSKEY=%s\nCONFIG_DEVWALL_KEY="%s"\n' \
      "$BLE_PASSKEY" "$DEVWALL_KEY" > secrets.conf
- run: just build v3.4.0 -Dzephyr-ipc-multi-endpoint-mds-flpr_EXTRA_CONF_FILE=secrets.conf
- name: Remove secrets
  if: always()
  run: rm -f secrets.conf
```
Don't upload `build/` as an artifact from these jobs (it holds `.config` with
the values). Publish only the signed `app_update.bin` / `merged.hex`, and use
a protected GitHub Environment with required reviewers for release jobs.

Host side: `scripts/devwall_unlock.py` reads the key from `DEVWALL_KEY` or
from the build's `.config`. Developers export `DEVWALL_KEY` from a password
manager. They never paste it into chat or a commit.
