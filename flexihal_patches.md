# Flexi-HAL local patches

Local fixes carried on top of upstream grblHAL for the bcnc /
Flexi-HAL board.  Three classes:

1. **Main-repo patches** — committed in this repo's git history
   (`Src/spi.c`, `Src/diskio.c`, `Src/usb_serial.c`,
   `Src/stm32f4xx_it.c`, `Src/my_plugin.c`, `Src/w5x00_ll_driver.c`,
   `platformio.ini`).  Already in the firmware unless someone
   `git reset`s the branch.
2. **Submodule patches** — uncommitted modifications inside
   `grbl/` and `networking/` submodules.  These get wiped if the
   submodule is reset / re-checked-out.  Re-apply from the
   `.patch` files in this directory if that happens.
3. **Build config** — `platformio.ini` `[env:flexi]` flags
   (memory pool sizes, TCP priority, disabled features).
   Documented in `PROJECT_SUMMARY.md`.

## What's where

| Patch | File(s) touched | Status | Why |
|-------|-----------------|--------|-----|
| [`spi_timeout`](spi_timeout.md) | `Src/spi.c` | committed (`5b264af`) | Bound every SPI byte/DMA wait with a DWT cycle-counter timeout, so a hung W5500 or SD card can't lock the main loop forever. SysTick is masked during `spi_bus_lock`, so DWT is the only timer that still ticks. |
| [`spi_contention_and_net_watchdog`](spi_contention_and_net_watchdog.md) | `Src/diskio.c`, `Src/w5x00_ll_driver.c` (committed) + `networking/wiznet/enet.c`, `networking/wiznet/port/w5x00_lwip.c` (submodule) | mixed | Two related fixes packaged together: (a) shared SPI bus mutex so the SD card and W5500 can't collide on the bus (SysTick-masking mutex, since there's no RTOS), (b) W5500 network watchdog — `enet_process` increments a heartbeat, `link_check` resets the chip if the heartbeat stalls for ~3 s, plus a 200 ms send timeout so a stuck W5500 register state can't block lwIP. |
| [`usb_serial_txstate_deadlock`](usb_serial_txstate_deadlock.md) | `Src/usb_serial.c` | committed (`a818ad8`) | USB CDC TX state could remain `BUSY` after host disconnect, freezing all subsequent stream output. Added a guard that clears `TxState` when the device is detached. |
| [`websocket_pbuf_leak`](websocket_pbuf_leak.md) | `networking/websocketd.c` | submodule | When a previous packet was still pending, the new pbuf was dropped on the floor: `tcp_recved` never called, pbuf never freed, pool slowly exhausted until even TCP ACKs couldn't arrive. Fix: `pbuf_cat` the new packet onto the pending one so the stream handler processes them in order. Root cause of the multi-hour lockups. |
| [`websocket_mpg_infinite_loop`](websocket_mpg_infinite_loop.md) | `networking/websocketd.c` | submodule | When `MPG_STREAM=2` was enabled, websocket recv tried to interpret MPG keepalive bytes as websocket frames, looping forever. Guard skips frame parsing when `hal.stream.type == StreamType_MPG`. (The build flag itself is now reverted — see `feedback_mpg_stream.md` memory — but the guard stays in case it gets re-enabled.) |
| [`planner_jerk_rapids`](planner_jerk_rapids.md) | `grbl/planner.c` | submodule | Adds `rapid_motion` to the list of conditions that disable S-curve / jerk acceleration in the planner. With jerk enabled, G0 rapids visibly crawled at the end of every move (the third-derivative limit shed velocity over a long tail). Now G0 = trapezoidal (fast), G1/G2/G3 still get the S-curve. |
| [`probe_protect_toolchange_suppress`](probe_protect_toolchange_suppress.md) | `grbl/system.c` | submodule | Stock grblHAL probe protection false-trips Alarm 13 during a toolsetter touch-off: the slow pull-off edges the probe input while in `STATE_CYCLE` with probing off. Adds `!gc_state.tool_change` to the protection guard in `control_interrupt_handler` so the whole M6 window is exempt (mirrors the safety-door guard in the same ISR). Required on this board because the toolsetter and probe inputs are HW-XOR'd, ruling out "fast probe pull off". |

Plus crash diagnostics (`Src/stm32f4xx_it.c` auto-reboot fault
handlers + `Src/my_plugin.c` `$I` extensions and `$CRASHCLR`) — these
are committed and were never carried as patch files.  See
`PROJECT_SUMMARY.md` § "Diagnostic capabilities" for usage.

## How to verify the patches are still applied

```bash
# main repo — should show no diff for these files
git log --oneline | grep -E "SPI reliability|USB serial|Crash diag"

# grbl submodule — planner.c should be modified
git -C grbl status --short    # expect: " M planner.c"

# networking submodule — three files modified
git -C networking status --short
# expect:
#  M websocketd.c
#  M wiznet/enet.c
#  M wiznet/port/w5x00_lwip.c
```

## How to re-apply submodule patches after an upstream sync

If a submodule is updated (e.g. `git -C grbl pull` brings in new
upstream commits) the local working-tree edits will be wiped.
Re-apply the relevant patches:

```bash
# grbl
git -C grbl apply ../planner_jerk_rapids.patch

# networking — just the submodule portions
git -C networking apply ../websocket_pbuf_leak.patch
git -C networking apply ../spi_contention_and_net_watchdog.patch  # only the wiznet/* hunks apply here
```

The `.patch` files are documentary-style (rtk-formatted git diff,
not strict unified diff with `a/` `b/` prefixes).  If `git apply`
chokes, the `.md` for each patch has the full code shown
inline — paste the change in by hand.

## Patch generation

These patches were generated from the working tree with
`rtk git diff <file>`.  To regenerate after editing:

```bash
rtk git -C grbl diff planner.c > planner_jerk_rapids.patch
rtk git -C networking diff websocketd.c > websocket_pbuf_leak.patch
rtk git -C networking diff wiznet/enet.c wiznet/port/w5x00_lwip.c > spi_contention_and_net_watchdog.patch
```

(For full strict unified diff format use `rtk proxy git diff` instead.)

## Why these aren't upstream

- **`spi_timeout`, `spi_contention_and_net_watchdog`** — board-specific.
  Affect only Flexi-HAL's W5500+SD-on-shared-SPI configuration.
  Most STM32F4 boards don't have this contention.
- **`usb_serial_txstate_deadlock`** — likely a real bug; not yet
  proposed upstream.
- **`websocket_pbuf_leak`** — real bug, applies to all grblHAL
  websocket users.  Worth proposing upstream.
- **`websocket_mpg_infinite_loop`** — only triggers with the
  rare `MPG_STREAM=2` config.  The current workaround locally is
  to keep that flag off; the guard is defensive.
- **`planner_jerk_rapids`** — wiki already notes jerk work is in
  progress upstream, so this is a local stop-gap.

## Last verified

2026-05-09 — all six patches re-checked against current working
tree, no drift in code content.  Cosmetic difference: existing
patch files have shorter `@@` hunk headers (no function context)
than fresh `git diff` output, but the actual code changes are
byte-for-byte identical.
