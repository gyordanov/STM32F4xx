# Local FlexiHAL patches

Local stability and machine-behavior patches for this FlexiHAL configuration. They are tied to the checked-out upstream revisions; after updating any upstream checkout, run `git apply --check` before applying.

## Base revisions

Patches were regenerated on branch `upstream-2026-12b` against these submodule pins
(the pins recorded by grblHAL/STM32F4xx `master` 0de11d0, except `networking/`, which is held
at `dbcfead`, the pin of 85bd2e0). Applying the patches in the order below to clean checkouts
of these pins reproduces the working-tree files byte-for-byte.

| Submodule | Pin | Patches (apply order) |
|---|---|---|
| root (`Src/`) | driver tree at `master` 0de11d0 | `spi_timeout`, `usb_serial_txstate_deadlock`, `spi_contention_and_net_watchdog` (`Src/w5x00_ll_driver.c` part) |
| `grbl/` | `0d15751` (build 20261212) | `planner_jerk_rapids`, `probe_protect_toolchange_suppress_grbl`, `probe_protect_ignore_release_edge_grbl`, `toolchange_cycle_start_ack_grbl`, `wcs_rotation_core_grbl`, `wcs_rotation_storage_normalization`, then (after `planner_jerk_profile6`, `crash_breadcrumbs_grbl`) `stream_file_macro_survives_stream_change_grbl`, `stream_file_macro_line_number_grbl`, `tc_report_tool_state_grbl` |
| `networking/` | `dbcfead` | `websocket_pbuf_leak`, `websocket_mpg_infinite_loop`, `spi_contention_and_net_watchdog` (`networking/` part) |
| `sdcard/` | `5f26932` | `sdcard_job_survives_sender_disconnect`, then (after `crash_breadcrumbs_sdcard`, see below) `sdcard_eof_rewind_null_handle_sdcard`, `sdcard_no_auto_rerun_sdcard`, `sdcard_macro_survives_reconnect_sdcard`, `sdcard_macro_error_safe_stop_sdcard`, `tc_report_tool_state_sdcard`, `sdcard_line_number_hook_once_sdcard` |
| `keypad/` | `9d20a28` | `keypad_macro_survives_stream_change_keypad` |

Port notes for this base (2026-12, third round: driver `0de11d0`, grbl `0d15751`, plasma `a6d6d68`):

- Every grbl patch applies unchanged on `0d15751`; the regenerated files differ only in `index`/`@@` lines. No patch dropped: neither upstream commit (`ed377fe`, `0d15751`) touches a patched hunk.
- `usb_serial_txstate_deadlock`: upstream `416c083` gates the two `usb_write()` busy-waits on `usb_linestate.pin.dtr`. Ours is kept and replaces that gate: `is_connected()` also requires `USBD_STATE_CONFIGURED` (a detached cable leaves DTR latched), adds the 15 ms settle, and guards `usbPutC`/`usbWriteS`/`usbWrite`, which upstream leaves unguarded. Regenerated against `0de11d0`.
- `sdcard/` and `keypad/` pins are unchanged by `0de11d0`, so their patches are unchanged. `networking/` stays at `dbcfead` (upstream now pins `e853523`); the new core builds against it.
- `Src/my_plugin.c` still injects `M0` for the SD Pause.

Port notes for the previous base (2026-12, second round: grbl `977ba56`, sdcard `5f26932`):

- Every patch applies unchanged on top of the first-round port below; no re-port.
- `networking/` stays at `dbcfead`: ddefade pins `0b65072` (TLS/altcp refactor), where `spi_contention_and_net_watchdog` no longer applies to `wiznet/enet.c`.
- grbl `977ba56` changes the `$`-command dispatcher: a command runs bare only if it has the `noargs` flag, and runs with `=args` whatever its flags. sdcard `5f26932` adds `noargs` to `$F`/`$F+` for it.

Port notes for this base (2026-12, first round: grbl `82b0a15`, sdcard `120a935`):

- `fs_ram_reset_dangling_list_grbl`: dropped, upstream `62f25d4` (in `82b0a15`) clears the RAM file list head in `fs_reset()`.
- `gc_state.tool_change` is `gc_state.flags.tool_change` upstream: `probe_protect_toolchange_suppress_grbl`, `toolchange_cycle_start_ack_grbl`, `crash_breadcrumbs_grbl` and `tc_report_tool_state_grbl` use the new name; `crash_breadcrumbs_grbl` also uses `gc_parser_flags.check_mode`.
- `toolchange_cycle_start_ack_grbl`: upstream removed the `NO_SAFETY_DOOR_SUPPORT` guard around the door check; the ack call still runs first in the non-critical branch.
- `wcs_rotation_core_grbl`: upstream reworked its rotation block for incremental mode; our full XY transform replaces that block as before and handles G91 through the current work position.
- `planner_jerk_profile6`: `G187` now stages the profile in `gc_block.modal` and commits it at "Record data for planner use"; `jerk_off` follows the same path into `gc_state.modal` and `plan_data`. Jogs never use jerk, so the jog branch needs no `jerk_off`.
- `stream_file_macro_line_number_grbl`: the counter is `line.number` (per-redirect line state, upstream `904ba99`).
- `Src/my_plugin.c` (SD Pause): upstream `0a4cd79` (#1050) inverted M1: it now stops only when optional stop is enabled (`$O` / stop-enable input), default off. The SD job start pause is therefore injected as `M0`, same feed-hold path; M1 in user programs keeps upstream's behaviour. Unlike the old M1, `$O` cannot skip it, and `$G` shows `M0` during the pause.

Port notes for the previous base (2026-10):

- `toolchange_cycle_start_ack_grbl`: re-anchored after upstream's new `system_claim_axis()`/`system_axis_mask()` in `system.c`; no logic change.
- `wcs_rotation_core_grbl`: upstream PR #977/#984 (G53 ignores rotation, 2nd-axis double offset, `bit(idx)` typo) touched the same block; our full XY transform replaces it as before. G53 is still un-rotated; `$J` jogs are still rotated (upstream excludes jogs — not adopted).
- `websocket_mpg_infinite_loop`: `StreamType_MPG` was removed upstream; the guard now uses `hal.stream.state.is_mpg`.
- `sdcard_job_survives_sender_disconnect`: ported to the refactored stream API (`stream_changed(void)`, `hal.stream.type`, `stream_set_file()`); the WebUI-flag removal is unchanged.
- `spi_contention_and_net_watchdog`: the `enet.c` heartbeat watchdog was reworked into a W5500 `VERSIONR` liveness probe (see `spi_contention_and_net_watchdog.md`).
- `Src/my_plugin.c` (committed, not a patch): `on_stream_changed` is now `void (*)(void)`; the SD Pause is injected on a non-file -> file stream transition (`stream_is_file()`).

## Build

```bash
pio run -e flexi
```

Output: `.pio/build/flexi/firmware.bin` and `.pio/build/flexi/firmware.elf`

## Apply safely

Run the check command first; only run the matching apply command if it succeeds.

| Scope | Check | Apply |
|---|---|---|
| Root | `git apply --check spi_timeout.patch`<br>`git apply --check usb_serial_txstate_deadlock.patch` | `git apply spi_timeout.patch`<br>`git apply usb_serial_txstate_deadlock.patch` |
| `grbl/` | `git -C grbl apply --check ../planner_jerk_rapids.patch`<br>`git -C grbl apply --check ../probe_protect_toolchange_suppress_grbl.patch`<br>`git -C grbl apply --check ../probe_protect_ignore_release_edge_grbl.patch`<br>`git -C grbl apply --check ../toolchange_cycle_start_ack_grbl.patch`<br>`git -C grbl apply --check ../wcs_rotation_core_grbl.patch`<br>`git -C grbl apply --check ../wcs_rotation_storage_normalization.patch` | `git -C grbl apply ../planner_jerk_rapids.patch`<br>`git -C grbl apply ../probe_protect_toolchange_suppress_grbl.patch`<br>`git -C grbl apply ../probe_protect_ignore_release_edge_grbl.patch`<br>`git -C grbl apply ../toolchange_cycle_start_ack_grbl.patch`<br>`git -C grbl apply ../wcs_rotation_core_grbl.patch`<br>`git -C grbl apply ../wcs_rotation_storage_normalization.patch` |
| `networking/` | `git -C networking apply --check ../websocket_pbuf_leak.patch`<br>`git -C networking apply --check ../websocket_mpg_infinite_loop.patch` | `git -C networking apply ../websocket_pbuf_leak.patch`<br>`git -C networking apply ../websocket_mpg_infinite_loop.patch` |
| `sdcard/` | `git -C sdcard apply --check ../sdcard_job_survives_sender_disconnect.patch` | `git -C sdcard apply ../sdcard_job_survives_sender_disconnect.patch` |

Diagnostics, optional and removable, need `Inc/crash_log.h`; apply the grbl one after `planner_jerk_profile6.patch`:

```bash
git -C grbl apply --check ../crash_breadcrumbs_grbl.patch
git -C grbl apply ../crash_breadcrumbs_grbl.patch
git -C sdcard apply --check ../crash_breadcrumbs_sdcard.patch
git -C sdcard apply ../crash_breadcrumbs_sdcard.patch
```

SD end-of-file fix, generated on top of `crash_breadcrumbs_sdcard` (its context includes a crumb line), so apply it last in `sdcard/`:

```bash
git -C sdcard apply --check ../sdcard_eof_rewind_null_handle_sdcard.patch
git -C sdcard apply ../sdcard_eof_rewind_null_handle_sdcard.patch
```

SD no-auto-rerun fix, generated on top of `sdcard_eof_rewind_null_handle_sdcard`, so apply it after that one:

```bash
git -C sdcard apply --check ../sdcard_no_auto_rerun_sdcard.patch
git -C sdcard apply ../sdcard_no_auto_rerun_sdcard.patch
```

Macro-survives-stream-change fix, in three scopes. The grbl patch is generated on top of every other grbl patch (including `planner_jerk_profile6` and `crash_breadcrumbs_grbl`), the sdcard patch on top of `sdcard_no_auto_rerun_sdcard`; the sdcard patch calls the grbl API, so apply both:

```bash
git -C grbl apply --check ../stream_file_macro_survives_stream_change_grbl.patch
git -C grbl apply ../stream_file_macro_survives_stream_change_grbl.patch
git -C sdcard apply --check ../sdcard_macro_survives_reconnect_sdcard.patch
git -C sdcard apply ../sdcard_macro_survives_reconnect_sdcard.patch
git -C keypad apply --check ../keypad_macro_survives_stream_change_keypad.patch
git -C keypad apply ../keypad_macro_survives_stream_change_keypad.patch
```

Macro-error safe stop, generated on top of the macro-survives-stream-change patches; the sdcard patch calls the grbl accessor, so apply both:

```bash
git -C grbl apply --check ../stream_file_macro_line_number_grbl.patch
git -C grbl apply ../stream_file_macro_line_number_grbl.patch
git -C sdcard apply --check ../sdcard_macro_error_safe_stop_sdcard.patch
git -C sdcard apply ../sdcard_macro_error_safe_stop_sdcard.patch
```

Macro tool change reports `Tool`, generated on top of every patch above; the sdcard patch sets the grbl flag, so apply both:

```bash
git -C grbl apply --check ../tc_report_tool_state_grbl.patch
git -C grbl apply ../tc_report_tool_state_grbl.patch
git -C sdcard apply --check ../tc_report_tool_state_sdcard.patch
git -C sdcard apply ../tc_report_tool_state_sdcard.patch
```

SD line-number hook fix, generated on top of every sdcard patch above, so apply it last in `sdcard/`:

```bash
git -C sdcard apply --check ../sdcard_line_number_hook_once_sdcard.patch
git -C sdcard apply ../sdcard_line_number_hook_once_sdcard.patch
```

`spi_contention_and_net_watchdog.patch` spans the root and `networking/` scopes. From the repository root, check and apply each portion separately:

```bash
git apply --check --include=Src/w5x00_ll_driver.c spi_contention_and_net_watchdog.patch
git apply --include=Src/w5x00_ll_driver.c spi_contention_and_net_watchdog.patch

git apply --check --include=networking/wiznet/enet.c --include=networking/wiznet/port/w5x00_lwip.c spi_contention_and_net_watchdog.patch
git apply --include=networking/wiznet/enet.c --include=networking/wiznet/port/w5x00_lwip.c spi_contention_and_net_watchdog.patch
```

Direct W5500 frame transfers, generated on top of the `networking/` portion above:

```bash
git -C networking apply --check ../w5500_direct_pbuf_networking.patch
git -C networking apply ../w5500_direct_pbuf_networking.patch
git -C networking apply --check ../websocket_freeze_and_overflow.patch
git -C networking apply ../websocket_freeze_and_overflow.patch
```

Motion kept fed while the SD card is waited for, on top of the above (the root part is in `Src/diskio.c`, `Src/w5500_tcp.c` and `Src/my_plugin.c`):

```bash
git -C grbl apply --check ../motion_feed_grbl.patch
git -C grbl apply ../motion_feed_grbl.patch
git -C grbl apply --check ../aux_ctrl_bound_grbl.patch
git -C grbl apply ../aux_ctrl_bound_grbl.patch
git -C grbl apply --check ../jerk_ramps_grbl.patch
git -C grbl apply ../jerk_ramps_grbl.patch
git -C grbl apply --check ../jerk_rapids_on_grbl.patch
git -C grbl apply ../jerk_rapids_on_grbl.patch
git -C grbl apply --check ../jerk_jog_on_grbl.patch
git -C grbl apply ../jerk_jog_on_grbl.patch
git -C networking apply --check ../http_404_without_search_networking.patch
git -C networking apply ../http_404_without_search_networking.patch
```

## What the patches change

| Area | Summary |
|---|---|
| Probe protection | Avoids tool-change probe alarms on the shared probe/toolsetter input while a tool change is active. |
| Tool-change continuation | Lets cycle-start acknowledge/continue a protected M6 flow while preserving physical cycle-start behavior during tool change. |
| WCS rotation | Corrects XY transforms, G10 L20/G92/reporting behavior, XY rotated arcs, and stored-angle normalization. |
| Other stability | Adds SPI and USB safeguards, SD-job stream persistence, shared SPI/W5500 timeout/watchdog handling, WebSocket pbuf/MPG fixes, and smoother jerk-controlled G0 rapids. |
| Crash breadcrumbs | `crash_breadcrumbs_grbl` and `crash_breadcrumbs_sdcard`: diagnostics only, a step word in backup SRAM before each risky step of the M2 / end-of-job path, reported by `$I` with the crash record. See `crash_breadcrumbs.md`. |
| SD end of file | `sdcard_eof_rewind_null_handle_sdcard`: a file whose last line (`M2`) has no newline no longer HardFaults in `file_rewind()` on a closed handle. EOF defers `file_close()` to the next read so the last line runs with the file open; the rewind branch and `file_rewind()` also skip a NULL handle. |
| SD rerun | `sdcard_no_auto_rerun_sdcard`: `M2` no longer rewinds the file and arms a rerun for non-WebUI clients; it ends the job like `M30` (`Pgm End`). Only `$FR` arms a rerun (`SD:Pending`, wait for cycle start). A sender (re)connect while a rerun is armed keeps it waiting for cycle start instead of starting the file immediately. A (re)connect during a manual tool change (`M6`, input suspended) keeps the file reader suspended and moves the tool-change ack / cycle-start handler to the new stream, so the job resumes only on the ack. |
| Macro survives stream change | `stream_file_macro_survives_stream_change_grbl` + `sdcard_macro_survives_reconnect_sdcard` (+ `keypad_macro_survives_stream_change_keypad` for keypad/M-code button macros): a sender reload, WebSocket drop/reconnect or USB fallback no longer abandons a running file macro (`tc.macro`, `P<n>.macro`, named O-call subs). The macro runs to completion, then input returns to the stream active at that moment; inside an SD job the job continues after the macro as without a disconnect. Soft reset / stop still aborts the macro, and a macro launched from an SD job no longer reinstalls the closed SD handle after a reset. |
| Macro error safe stop | `stream_file_macro_line_number_grbl` + `sdcard_macro_error_safe_stop_sdcard`: when a file macro (`tc.macro`, `ts.macro`, `ps.macro`, `P<n>.macro`) fails with an error, queued motion is decelerated and discarded (no resumable hold), spindle and coolant are switched off with the parser modal state updated (`M5 M9` in `$G`), and the current tool is not changed. The warning names the failing line: `error N in macro P99.macro line L`, `L` being the macro line counter that `Ln:` reports. Inside an SD job the job is still aborted after. Successful macros are unchanged. |
| Tool-change status | `tc_report_tool_state_grbl` + `tc_report_tool_state_sdcard`: while an M6 is in progress the realtime report shows `Tool` instead of `Idle`/`Run`, for the built-in tool change (`gc_state.flags.tool_change`) and for `tc.macro` (new `sys.tool_change_macro`, set when the macro tool-change hook starts `tc.macro`, cleared when that macro leaves the stack: M99, EOF, error, reset/stop). During a `tc.macro` M6 the `$G` parser state also shows ` M6` and the realtime `|A:` field carries `T`, as for the built-in tool change. Report-only: the state machine, jogging, cycle-start and `0xA3` handling are unchanged, and Hold/Door/Alarm/Jog/Home keep their own text. `ts.macro`, `ps.macro` and plain `G65 P<n>` macros report normally. |
| No-jerk profile | `planner_jerk_profile6`: `G187 P6` = 100% acceleration without S-curve for feed/probe moves (tool-change plunges); P1..P5 unchanged, cleared by `G187 [P1..P5]`, M2/M30 and reset. See `planner_jerk_profile6.md`. |
| Jerk ramps | `jerk_ramps_grbl`: moves with limited jerk could creep over the last 0.01-0.1 mm for seconds, or reach the end too fast and stop dead (2 to 4 times the set acceleration). The planner sizes a ramp with an averaged acceleration, the segment generator followed the jerk limit without regard to that distance. Each ramp is now an S-curve that takes exactly the planned distance: the duration follows from it, the acceleration stays within the limit, and the jerk is the set value for a ramp to the full programmed speed and more for a smaller change of speed. Test: `sh test/jerk_stop/run.sh [scan \| trace <mm> <feed> \| gcode <file>]`. |
| Rapids with jerk | `jerk_rapids_on_grbl`: takes `planner_jerk_rapids` back, which was a workaround for the creep. Rapids start and stop on the S-curve, about 0.05 s longer each. Not while `G187 P6` is active. |
| Jogs with jerk | `jerk_jog_on_grbl`: jogs (`$J=`) start and stop on the S-curve too. After a jog cancel the machine goes on a little further: up to 24 mm instead of 22 at 6000 mm/min, 10 instead of 9 at 3000, most of it the 150 ms step buffer (simulated). |
| Keep-out zones | `Src/keepout.c` plugin (not a patch file; `-D KEEPOUT_ENABLE=1`): tower/probe-dock zones built from the RapidChange settings `$900`-`$947`, which also hold every `tc.macro` number; `M101 P0/P1` open/close, `M101 P2` tool-change body zones, `$KO` report. Moves Y behind the zones before X is homed. See `keepout_plugin.md`. |
| Motion feed | A web request for a missing file kept the main loop in SD directory searches for longer than the step buffer lasts (150 ms): the motors stopped at speed and an M6 or job hung with motion still queued. `Src/diskio.c` now calls `st_prep_buffer()` while it waits for the card. `http_404_without_search_networking`: a 404 no longer searches the card for `/404.html`, `.htm` and `.shtml`. `Src/w5500_tcp.c`: while the machine is busy one HTTP connection is served every 20 ms, telnet and websocket are not held back. `motion_feed_grbl`: if the buffer still runs dry at speed with motion left, Alarm 3 with a message instead of a silent hang. `$I` shows `[MOTION FEED:longest gap=N ms of 150 ran dry=N]`. Tests: `test/motion_feed/run.sh`, `busy` in `test/w5500_sockets`. |
| RAM file system reset | No local patch since the 2026-12 base: upstream `62f25d4` clears the RAM file list head in `fs_reset()`. |
| SD second job | `sdcard_line_number_hook_once_sdcard`: a second `$F=` in the same boot no longer hangs when the first file macro of the boot (`tc.macro`, `G65 P<n>`, O-call) ran inside an SD job. `stream_file()` tracked its `on_line_number_assigned` hook by a NULL saved pointer, which is also the legitimate saved value; once `grbl/stream_file.c` had chained on top, the next job installed the SD handler a second time and the chain became a cycle (endless loop on the first line-number call). A `line_number_hooked` flag now marks the hook, as `stream_changed_hooked` does for `on_stream_changed`: the SD handler stays chained as a pass-through and is installed only once. |
| Heap/stack bound | `Src/sysmem.c`, `Src/driver.c`, `Src/my_plugin.c`, `Src/main.c` (not a patch file): `_sbrk` never grows the heap past `_estack` - 4096 (`STACK_RESERVE`), besides the old current-SP check; `[FREE MEMORY:]` counts against that bound. `main()` paints the heap/stack gap once before `grbl_enter()`, and `$I` adds `[MEM:heap=<bytes above _end> stack=<deepest stack use> gap=<untouched bytes between them>]`. |
| Build identity | `flexi_version.py` (not a patch file): `$I` reports `[BUILD:<branch>@<commit> mods-<hash>]` and the build leaves a copy named `grblHAL-<branch>-<commit>-mods-<hash>.uf2`. `+` after the commit means uncommitted changes in the main repo; the hash covers the uncommitted submodule edits. |
| Library copies | `flexi_libdeps_sync.py` (not a patch file): PlatformIO compiles copies of the `lib_deps` path entries from `.pio/libdeps` and never refreshes them; this does, before every build. |
| Hardware FPU | `flexi_hardfloat.py` in `[env:flexi]` `extra_scripts` (not a patch file): `-mfpu=fpv4-sp-d16 -mfloat-abi=hard` for compiler and linker. PlatformIO passes neither, so all float maths was software before. |
| Start-up crash | `-fno-aggressive-loop-optimizations` in `[env:flexi]` `build_flags` (not a patch file): gcc 7.2.1 dropped the `idx < N` test in `aux_ctrl_remap_explicit()`, so `driver_init()` scanned past `aux_ctrl[]` until some later byte happened to be 0xFF. A build without one HardFaulted in a reboot loop. Recovery: hold cycle start and feed hold, tap RST, until the `FLEXI446` drive appears. |
| Aux input table | `aux_ctrl_bound_grbl`: `aux_ctrl_get_fn()` read `aux_ctrl[idx]` before testing `idx`, the kind of loop gcc 7.2.1 drops the bound from (see Start-up crash; the compiler flag stays). Found by bisonactual/flexihal-motion (`87ae895`), still in upstream core `bf39ad2`. |
| USB output | `Src/usb_serial.c` (not a patch file, changes the code from `usb_serial_txstate_deadlock`): lines written by the realtime hooks while another line waits for the port are held (512 bytes) and sent after it, instead of overwriting it. Idea from bisonactual/flexihal-motion (`9fdcceb`). Test: `sh test/usb_serial/run.sh [seeds]`. |
| SD card speed | `Src/diskio.c`, `FATFS_SPI_PRESCALER` in `[env:flexi]` (not a patch file): 22.5 MHz instead of 5.6. The card's checksums are used (CMD59), failed transfers are repeated one clock step slower (11.25, 5.6 MHz) and the full speed is back at the next mount; a card that refuses CMD59 stays at 5.6 MHz. Timeouts use the cycle counter: SysTick is masked while the card is selected, so they never ran out and a dead card hung the controller. `$I` has `[SD CARD:<clock> checked= errors= slowest read= busy=]`. Test: `sh test/sd_card/run.sh [rounds]`. |
| W5500 SPI DMA | `Src/w5x00_ll_driver.c` (not a patch file): transfers of `WIZCHIP_DMA_MIN_LEN` (32) bytes and up use DMA; shorter ones stay byte by byte. |
| W5500 frame buffers | `w5500_direct_pbuf_networking`: frames move directly between lwIP pbufs and the chip, no staging buffers (3.1K RAM), and the chip's receive buffer is 16K instead of 8K. |
| Websocket freeze | `websocket_freeze_and_overflow`: commands from a closing websocket no longer hang the controller, a full receive buffer no longer loses its content, and split control frames no longer overrun the heap. |

## Hardcoded assumptions

- STM32F446RET6 with 25 MHz HSE and the Flexi bootloader.
- Four axes; ganged, auto-squared Y.
- MPG mode 2 with stream 0; the Ethernet configuration is incompatible with MPG serial mode 1.
- Probe2/toolsetter enabled; default tool-change mode 3.
- Jerk, backlash, and WCS rotation enabled.
- Current planner/lwIP tuning: 128 planner blocks, `MEM_SIZE=12288`, `MEM_NUM_PBUF=16`, `MEM_NUM_TCP_PCB=10`, `PBUF_POOL_SIZE=8`, and WebSocket priority 64.
- W5500, WebSocket, HTTP, WebUI, and SD enabled; FTP disabled.
- PPI disabled; NGC expressions retained.
