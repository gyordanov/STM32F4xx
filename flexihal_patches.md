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
| [`planner_jerk_profile6`](planner_jerk_profile6.md) | `grbl/gcode.c`, `grbl/gcode.h`, `grbl/planner.c`, `grbl/planner.h` | submodule | Adds acceleration profile `G187 P6` = 100% acceleration with jerk / S-curve off, so G1/G2/G3/G38 moves planned while it is active use the trapezoidal path like rapids and jogs. Fixes the ~2.7 s end-of-move crawl on short G1 plunges in `tc.macro`. P1..P5 unchanged; `G187`, `G187 P1..P5`, M2/M30 and reset clear it. Needs `planner_jerk_rapids` applied first. |
| [`probe_protect_toolchange_suppress`](probe_protect_toolchange_suppress.md) | `grbl/system.c` | submodule | Stock grblHAL probe protection false-trips Alarm 13 during a toolsetter touch-off: the slow pull-off edges the probe input while in `STATE_CYCLE` with probing off. Adds `!gc_state.flags.tool_change` to the protection guard in `control_interrupt_handler` so the whole M6 window is exempt (mirrors the safety-door guard in the same ISR). Required on this board because the toolsetter and probe inputs are HW-XOR'd, ruling out "fast probe pull off". |
| [`keepout`](keepout_plugin.md) | `Src/keepout.c`, `Src/keepout_geom.h` (new), `Src/my_plugin.c` (init hook), `platformio.ini` (`-D KEEPOUT_ENABLE=1`) | main repo | Keep-out zones for the tool towers and probe dock: program moves/arcs entering a zone raise the soft-limit alarm, jogs are clipped at the zone edge. `M101 P0`/`P1` opens/closes them for `tc.macro`, `M101 P2` shrinks them to the physical bodies (`$946`/`$947`) during a change; reset, alarm, macro end and M2/M30 force them closed. `$KO` reports. Homing moves Y behind the zones before X (`Src/keepout_home.h`). Zones and every `tc.macro` number are persisted settings `$900`-`$947`, group RapidChange. No core changes. |
| [`crash_breadcrumbs`](crash_breadcrumbs.md) | `grbl/gcode.c`, `sdcard/fs_stream.c` (`crash_breadcrumbs_grbl.patch`, `crash_breadcrumbs_sdcard.patch`), needs `Inc/crash_log.h` | submodule | Diagnostics only: a step word in backup SRAM before each risky step of the M2 / end-of-job path, so the crash record shows the last step reached. Lines marked `DIAG-CRASH-CRUMB`; remove with `git apply -R`. |
| `sdcard_eof_rewind_null_handle_sdcard` | `sdcard/fs_stream.c` | submodule | SD file ending in `M2` without a trailing newline HardFaulted: EOF closed the file before M2 ran, then the M2 rewind called `vfs_seek(NULL)`. EOF now defers the close to the next read; rewind skips a NULL handle. Apply after `crash_breadcrumbs_sdcard`. |
| `sdcard_no_auto_rerun_sdcard` | `sdcard/fs_stream.c` | submodule | SAFETY: `M2` from a raw-WebSocket sender rewound the file and armed a rerun, and the next sender (re)connect rebound the stream to the file reader, so the job restarted (spindle on) with no cycle start. `M2` now ends the job like `M30`; only `$FR` arms a rerun, and `stream_changed` keeps an armed rerun waiting for cycle start. The same rebind also ran the file during a suspended manual tool change; `stream_changed` now keeps the reader suspended and moves the tool-change ack / cycle-start trap to the new stream. Apply after `sdcard_eof_rewind_null_handle_sdcard`. |
| `stream_file_macro_survives_stream_change_grbl` | `grbl/stream_file.c`, `grbl/stream_file.h` | submodule | SAFETY: a stream switch (sender reload, WS drop/reconnect, USB fallback) memcpy'd the new stream over `hal.stream.file`/`read` and silently abandoned a running file macro, e.g. `tc.macro` halfway through a tool change. A chained `on_stream_changed` handler re-points input to the top macro after the rest of the chain ran; a sender/MDI-launched macro now returns to the stream active when it ends. New `stream_redirect_active(parent)` and `stream_redirect_detach(file, read)`. Apply after every other grbl patch (incl. `planner_jerk_profile6`, `crash_breadcrumbs_grbl`). |
| `sdcard_macro_survives_reconnect_sdcard` | `sdcard/fs_stream.c` | submodule | SD half of the above: on a stream change while a macro launched from the job is running, save the new stream and rebind its realtime handler but leave input on the macro; the macro stack returns to the SD file when it ends. `stream_end_job` detaches such macros from the SD handle before closing it, so a reset/stop mid-macro no longer reinstalls the closed handle; it also stays chained (pass-through) when `stream_file.c` chained on top of it. Needs the grbl patch. Apply after `sdcard_no_auto_rerun_sdcard`. |
| `keypad_macro_survives_stream_change_keypad` | `keypad/macros.c` | submodule | Keypad / M-code button macros (`MACROS_ENABLE=2`) survive a stream switch the same way: the remainder runs, then input returns to the new stream. A `$F=` job started by the macro is left alone. |
| `stream_file_macro_line_number_grbl` | `grbl/stream_file.c`, `grbl/stream_file.h` | submodule | New `stream_redirect_line_number()`: the line counter of the file macro being read (the value `Ln:` reports). Used by the macro error message. Apply after `stream_file_macro_survives_stream_change_grbl`. |
| `sdcard_macro_error_safe_stop_sdcard` | `sdcard/macros.c` | submodule | SAFETY: a failed file macro (`onG65MacroError`, failure branch of `onG65MacroEOF`) only closed the macro, so e.g. `tc.macro` failing after `M3` left the spindle running. Now queued motion is decelerated and discarded the way `EXEC_STOP` does it, then `gc_spindle_off()` / `gc_coolant(0)` switch spindle and coolant off and update the modal state. Unlike `EXEC_STOP` there is no `gc_init`: the parser keeps its last error (so lines a sender queued behind `M6` stay rejected), tool, offsets and modes, and `ts.macro` is not re-run. The tool change stays incomplete. Message is `error N in macro P<id>.macro line L`. Needs `stream_file_macro_line_number_grbl`. Apply after `sdcard_macro_survives_reconnect_sdcard`. |
| `tc_report_tool_state_grbl` + `tc_report_tool_state_sdcard` | `grbl/report.c`, `grbl/system.h`, `sdcard/macros.c` | submodule | Mid-`tc.macro` (spindle spin-up, planner empty) the status report said `Idle`, so a sender reconnecting during an ATC tool change unlocked jogging and sent setup commands. The realtime report now prints `Tool` when the real state is Idle/Run and either `gc_state.flags.tool_change` (built-in M6) or the new `sys.tool_change_macro` is set. `macros.c` sets that flag when `macro_tool_change` starts `tc.macro` and clears it when the tc.macro stack entry pops in `end_macro` (M99, EOF, error incl. `macro_failed_stop`, soft reset / stop unwind via `plugin_reset`); `sys` is also zeroed on reset. Report-only: no `state_set(STATE_TOOL_CHANGE)`, so jogging / cycle-start / `0xA3` semantics during the macro are unchanged. Apply after `sdcard_macro_error_safe_stop_sdcard` / `stream_file_macro_line_number_grbl`. |
| `sdcard_line_number_hook_once_sdcard` | `sdcard/fs_stream.c` | submodule | A second `$F=` in one boot hung the controller (no `ok`, no fault, no reboot) when the first file macro of the boot ran inside an SD job. `stream_file()` used its NULL saved `on_line_number_assigned` pointer as "not hooked", but NULL is also the legitimate saved value; after `grbl/stream_file.c` chained on top, the next job installed the SD handler again and the chain looped forever. A `line_number_hooked` flag (same idiom as `stream_changed_hooked`) now marks the hook: set at install, cleared only when `stream_end_job` unhooks from the top of the chain, so the handler stays a pass-through and is never installed twice. Apply after `tc_report_tool_state_sdcard`. |
| `w5500_direct_pbuf_networking` | `networking/wiznet/enet.c`, `networking/wiznet/port/w5x00_lwip.c`, `.h` | submodule | Frames go straight between lwIP's pbufs and the W5500 instead of through a 1.5K transmit and a 1.6K receive staging buffer: 3.1K RAM and one copy per frame less. A frame that finds no free pbuf now waits in the chip. The W5500 gives its one socket 16K of receive buffer instead of 8K; `Src/w5x00_ll_driver.c` (committed) sets the same at start-up. Apply after `spi_contention_and_net_watchdog`. |
| `websocket_freeze_and_overflow` | `networking/websocketd.c` | submodule | SAFETY: a text frame parsed after its session entered `WsState_Closing` (four unanswered pings, or behind the client's close frame) was never consumed and `while(q)` looped forever: foreground dead, spindle left running. Empty text frames and stray or split final fragments did the same. Also: a completely full RX buffer wrapped and lost all 1023 characters, now the rest waits in the packet; split ping/close frames and split webui-v3 text frames wrote past their heap buffer; a client without control lost the second of two frames in one segment. Regression tests `bug_*` in `test/w5500_sockets` (branch `w5500-sockets`). Apply after `websocket_pbuf_leak` and `websocket_mpg_infinite_loop`. |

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

# networking submodule — four files modified
git -C networking status --short
# expect:
#  M websocketd.c
#  M wiznet/enet.c
#  M wiznet/port/w5x00_lwip.c
#  M wiznet/port/w5x00_lwip.h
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
git -C networking apply ../w5500_direct_pbuf_networking.patch
git -C networking apply ../websocket_freeze_and_overflow.patch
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

2026-12-05 — synced to upstream STM32F4xx `ddefade` pins (grbl `977ba56`,
sdcard `5f26932`, keypad `9d20a28`), networking held at `dbcfead`. Every patch
listed in `PATCH.md` replays onto `git archive` of these pins and
equals the working tree. `fs_ram_reset_dangling_list_grbl` is dropped
(upstream `62f25d4`). Pins and port notes: `PATCH.md`.

2026-05-09 — all six patches re-checked against current working
tree, no drift in code content.  Cosmetic difference: existing
patch files have shorter `@@` hunk headers (no function context)
than fresh `git diff` output, but the actual code changes are
byte-for-byte identical.
