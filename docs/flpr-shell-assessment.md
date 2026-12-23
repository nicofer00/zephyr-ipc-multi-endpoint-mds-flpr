# FLPR Zephyr shell over IPC: memory assessment

Date: 2026-12-22. Board: nRF54LM20 DK, NCS v3.4.0. Branch: `spike/flpr-shell` (prototype, not for merge as is).

## Summary

A full Zephyr shell on the FLPR, reached from a USB CDC port through the app, works with stock
NCS parts and the existing `ipc_channel` driver. FLPR code can register commands with the usual
`SHELL_CMD_REGISTER()`.

- **App cost is negligible:** +252 B flash, +48 B RAM (one channel node and a 50-line CDC bridge).
- **FLPR cost is what matters:** the FLPR runs from one 96 KB SRAM region (no XIP), which holds
  code, data, bss and stacks. Today it uses 53.4 KB.
- A shell with Zephyr's defaults adds **+41.6 KB** (97% full). The recommended
  trim gives tab completion, history, help, meta-keys, the built-in commands and the kernel commands
  for **+25.6 KB** (80%, ~19 KB free).

## How it fits together

```
PC terminal ── USB CDC1 (COM8) ── app: src/flpr_shell_bridge.c
                                     │  CDC RX -> ipc_channel_send(flpr_shell)
                                     │  IPC_CHANNEL_RX_DEFINE(flpr_shell) -> CDC TX
                                     ▼
                       ipc0 (icmsg-me), endpoint "remote shell"
                                     ▼
                       FLPR: NCS CONFIG_SHELL_IPC backend
                             (nrf/subsys/shell/shell_ipc.c)
                             + any SHELL_CMD_REGISTER() in FLPR code
```

- FLPR side: `CONFIG_SHELL_IPC` registers its own endpoint (`CONFIG_SHELL_IPC_ENDPOINT_NAME`,
  default `"remote shell"`) on the instance named by `chosen { zephyr,shell-ipc = &ipc0; }`.
  It shares `ipc0` with the `ipc_channel` nodes (`open_instance` tolerates `-EALREADY`).
- App side: one `app,ipc-channel` node with `ept-name = "remote shell"`.
- `CONFIG_IPC_SERVICE_BACKEND_ICMSG_ME_NUM_EP` must go from 2 to 3 **on both cores** (+38 B).
- The shell's log backend sends FLPR `LOG_*` output to the same port.

Verified on the DK:
- All three endpoints bind at boot.
- On COM8: prompt, `help`, the FLPR-registered `hb` command and its `-h` help,
  `kernel uptime`, and `kernel thread stacks`.

## Measurements (FLPR image, text + data + bss)

Budget: 98,304 B. Baseline today: 53,370 B (54%). Standalone builds of `remote/` (same config as
sysbuild, checked byte-for-byte on the baseline).

| Variant | Total (B) | Δ vs today | Used |
|---|---:|---:|---:|
| Today (no shell) | 53,370 | – | 54% |
| 3 endpoints only | 53,408 | +38 | 54% |
| Shell, Zephyr defaults | 94,994 | +41,624 | 97% |
| Defaults minus kernel/device cmds | 88,172 | +34,802 | 90% |
| `SHELL_MINIMAL` | 65,340 | +11,970 | 66% |
| `SHELL_MINIMAL`, no shell log backend | 63,726 | +10,356 | 65% |
| **Rec**: minimal + tab, autocomplete, history, help, meta-keys | 71,216 | +17,846 | 72% |
| Rec + built-in cmds (`help clear history shell retval`) | 73,486 | +20,116 | 75% |
| Rec + built-in + kernel cmds | 81,706 | +28,336 | 83% |
| ...without `thread unwind` (`ARCH_STACKWALK=n`), as in the spike | 80,514 | +27,144 | 82% |
| ...plus stack trims (shell 1536, ISR 1024) | 78,980 | +25,610 | 80% |
| ...plus `LOG_CMDS` (runtime `log` control) | 83,708 | +30,338 | 85% |

Where the bytes go (rec + built-in + kernel, map file diff; ~27.5 KB ROM, ~4.1 KB RAM):
- Shell core (`shell.c`, `shell_ops.c`, `shell_utils.c`, `shell_help.c`): ~9.6 KB.
- Built-in commands: ~2.2 KB.
- Command names and help text, merged string literals: ~3.7 KB. The map attributes these to the
  first object, `main.c`.
- Kernel commands, plus the thread monitor and stack-info support they pull in: ~8 KB. This
  includes 64-bit division helpers (`__divdi3` / `__moddi3`, ~1.8 KB), since RV32 has no hardware
  64-bit divide.
- `shell_ipc`: ~0.7 KB code, plus 3.6 KB RAM. That RAM is the 2 KB shell stack, a 512 B log queue,
  the RX ring and the shell context.
- Shell log backend: ~1.7 KB.

Already in the image and reused by the shell: logging, `log_output`, cbprintf, ipc_service, ring
buffer.

Runtime stack use (`kernel thread stacks` on the DK, after running that command):

| Thread | Used / size |
|---|---|
| `shell_ipc` | 884 / 2048 |
| `hb_tid` | 336 / 2048 |
| `icmsg_workq` | 328 / 1280 |
| `sysworkq` | 168 / 1024 |
| `logging` | 168 / 768 |
| IRQ stack | 124 / 2048 |

## Recommendations

1. **Ship the shell as a dev-only overlay** (`remote/overlay-shell.conf` plus the app node), not
   in `prj.conf`. Production keeps today's 53 KB FLPR.
2. **Dev overlay contents:** rec + built-in + kernel commands without unwind, with these stacks:
   - `CONFIG_SHELL_STACK_SIZE=1536` (884 B measured; 1024 is too tight).
   - `CONFIG_ISR_STACK_SIZE=1024` (124 B measured).
   - The heartbeat thread's `STACKSIZE` from 2048 to 1024 (336 B measured). This needs a code
     change and saves another 1 KB.
   - Expected total: ~78 KB of 96 KB, with ~19–20 KB left for FLPR features.
3. **`LOG_CMDS` (+3.2 KB):** add it only if you need to change FLPR log levels at runtime.
4. **If the kernel commands are too big:** one small custom `threads` command
   (`k_thread_foreach()` + `k_thread_stack_space_get()`) replaces the parts that matter for
   ~0.3–0.5 KB instead of ~8 KB. This estimate wasn't built. Zephyr can't drop
   `suspend/resume/kill` on their own: they have no prompt and come with `THREAD_MONITOR`.
5. **Merge the log path:** the shell log backend already carries FLPR logs to the same CDC port,
   so the `flpr_log` channel and `remote/src/flpr_log_backend.c` could go.
   - Endpoints stay at 2, and app code gets smaller.
   - The FLPR memory saving is small (~0.3 KB).
   - The cost is the app console's `[FLPR LOG]` echo.

## Risks and open items

- **CDC TX blocking:** the bridge writes shell output with `uart_poll_out()` from the icmsg
  workqueue, the same path the log forward uses today. If CDC TX blocks (host port closed, buffer
  full), it stalls all IPC receive on the app, including `flpr_ctrl`. A real version should queue
  into a ring buffer and send with interrupt-driven TX. That matters more once FLPR logs stream
  through the shell.
- **Long pasted lines can drop:** `CONFIG_SHELL_IPC_BACKEND_RX_RING_BUFFER_SIZE` is 64 B, so
  pasting long lines can lose bytes. 128 B costs 64 B of RAM.
- **OTA size:** the coupled OTA image grows by the FLPR text + data increase (~+24 KB), about
  +1.5 s per upload at 16 KiB/s. The 96 KB FLPR RRAM slot has room.
- **Not verified:**
  - FLPR `LOG_*` output on the shell port (no FLPR log line fired during the test).
  - Tab completion and history interactively (they're enabled, but the probe sent whole lines).
  - Behaviour with COM8 closed while output is pending.
