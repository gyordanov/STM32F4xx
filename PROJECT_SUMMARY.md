# FlexiHAL Network Lockup Investigation — Project Summary

**Board:** Flexi-HAL (Expatria Technologies) — STM32F446RET6 + W5500 Ethernet
**Firmware:** grblHAL STM32F4xx (`[env:flexi]` in `platformio.ini`)
**Last update:** 2026-04-11

## Problem statement

Persistent network lockups during/after CNC operation. Symptoms:
- Total network unresponsiveness (no ping, no pendant, no websocket, no HTTP)
- Sometimes triggered by SD card toolchange jobs
- Sometimes triggered by jog → limit hit → opening sender
- Twice the controller "disappeared from network" during pendant testing
- Pendant LED buttons still blink on press (hardwired, MCU itself may be dead or in fault loop)

## Investigation timeline (high-level)

1. SPI bus contention between W5500 (Ethernet) and SD card was suspected → added DWT timeouts and a counter to detect SPI hangs.
2. WebSocket pbuf chain bug found in `networking/websocketd.c` → patched.
3. WebSocket MPG stream guard added (MPG_STREAM=2 build flag broke pendant — kept reverted).
4. USB serial TX state deadlock investigated → patch generated.
5. WebSocket TCP PCB eviction observed in stress tests → fixed by raising `WEBSOCKETD_TCP_PRIO=64` and `MEM_NUM_TCP_PCB=16`.
6. FTP found broken on second connection → FTP disabled entirely.
7. Crash diagnostics infrastructure built — backup SRAM crash log + auto-reboot fault handlers + `$I` reporting.
8. Memory pressure identified — only ~5KB free in lwIP heap → trimmed unused features → 7KB free.

## Status as of 2026-04-11

- **No lockups or crashes observed** since all patches were applied (multi-day uptime).
- `SPI TIMEOUTS:0` consistently → confirms SPI peripheral is not hanging.
- `FREE MEMORY: 7KB` (up from 5KB) after telnet + mDNS + PPI disabled.
- WebSocket stress tests + HTTP upload stress tests pass cleanly.
- Working hypothesis: the lockups were likely caused by memory pressure combined with the websocket pbuf bug and TCP PCB eviction. Multiple fixes applied simultaneously make root-cause isolation impossible, but the system is now stable.
- **Monitor uptime via `$I`**: if `UPTIME` ever resets unexpectedly, check `[LAST RESET:]` and `[LAST CRASH:]` to determine whether it was a silent fault handler reboot, brownout, or soft-reset.

---

## Patches applied (in working tree, NOT committed)

### 1. `Src/spi.c` — DWT timeout instrumentation
Adds bounded timeouts to all SPI primitives so a hung W5500 or SD card can never block forever. Increments `spi_timeout_count` on each timeout.

```c
volatile uint32_t spi_timeout_count = 0;
#define SPI_TIMEOUT_CYCLES (SystemCoreClock / 10)        // 100 ms
#define SPI_BYTE_TIMEOUT_CYCLES (SystemCoreClock / 1000) // 1 ms
```

Applied to: `spi_get_byte()`, `spi_put_byte()`, `spi_write()`, `spi_read()`. Uses DWT->CYCCNT (independent of SysTick — works while SysTick is masked by `spi_bus_lock`). On timeout: `HAL_SPI_Abort()` and return 0xFF.

### 2. `networking/websocketd.c` — pbuf chain fix + MPG guard
Two changes:
- **pbuf_cat fix** in `websocket_recv()`: when a previous packet is still pending, chain new data onto it instead of dropping.
- **MPG stream guard** in the frame parser: skip frame parsing when `hal.stream.type == StreamType_MPG` (prevents websocket from interpreting MPG keepalive bytes).

### 3. `Src/usb_serial.c` — USB CDC TX state deadlock fix
See `usb_serial_txstate_deadlock.md` and `.patch` for full details.

### 4. `Src/w5x00_ll_driver.c` — SPI bus mutex via SysTick masking
Implements `spi_bus_lock`/`spi_bus_unlock` shared with `Src/diskio.c`. Uses SysTick masking (NO_SYS=1, no RTOS) for mutual exclusion between W5500 and SD card SPI accesses.

### 5. `Src/diskio.c` — SD card uses shared SPI mutex
Modified to call `spi_bus_lock()` / `spi_bus_unlock()` around all SD card SPI operations.

### 6. `Src/my_plugin.c` (new file) — Diagnostics + crash log reader
Hooked into `grbl.on_report_options` to extend `$I` output with:
- `[SPI TIMEOUTS:N]`
- `[UPTIME:Xh Xm Xs]`
- `[LAST CRASH:type PC:0xXXXXXXXX LR:0xXXXXXXXX CFSR:0xXXXXXXXX after Ns]` (if fault occurred since last clear)

Hooked into `grbl.on_unknown_sys_command` to add `$CRASHCLR` command (clears the backup SRAM crash log).

Backup SRAM layout at `0x40024000`:
```
log[0] = CRASH_MAGIC (0xDEAD0FAU)
log[1] = fault_type (1=HardFault 2=MemManage 3=BusFault 4=UsageFault)
log[2] = PC (return address from stacked frame)
log[3] = LR (link register)
log[4] = uptime in ms at fault time
log[5] = SCB->CFSR (Configurable Fault Status Register)
log[6] = SCB->HFSR (Hard Fault Status Register)
log[7] = SCB->BFAR (Bus Fault Address Register)
log[8] = RCC->CSR snapshot (reset cause flags, captured at boot)
```

On every boot, `my_plugin_init()` enables backup SRAM, captures `RCC->CSR` → `log[8]`,
then clears the hardware flags with `__HAL_RCC_CLEAR_RESET_FLAGS()`.

Also hooks `grbl.on_stream_changed` to inject `M1` (optional stop) when an SD card stream begins.

### 7. `Src/stm32f4xx_it.c` — Auto-reboot fault handlers
Replaces all `while(1)` fault handlers with `save_crash_and_reset()`:
- Captures fault type, PC, LR, uptime, CFSR/HFSR/BFAR to backup SRAM
- Calls `NVIC_SystemReset()` so the controller comes back instead of staying dead
- Crash log persists across reset (battery-backed SRAM)
- After reboot, `$I` shows the crash details until `$CRASHCLR` is run

Handlers replaced: `HardFault_Handler`, `MemManage_Handler`, `BusFault_Handler`, `UsageFault_Handler`.

### 8. `platformio.ini` `[env:flexi]` — TCP PCB pool + WebSocket priority
```
-D MEM_NUM_TCP_PCB=16     # was 8 — fights PCB exhaustion
-D WEBSOCKETD_TCP_PRIO=64 # was unset (default TCP_PRIO_MIN=1)
                          # makes websocket immune to tcp_kill_prio() eviction
                          # by HTTP/other low-priority connections
;-D FTP_ENABLE=1          # disabled — FTP server bug after first connection
```

---

## Memory optimizations applied

Baseline: 95.3KB static RAM used of 128KB. lwIP heap had ~5KB free.

### Disabled (saves ~3.5KB total)
| Flag | Was | Now | Saving | Reason |
|------|-----|-----|--------|--------|
| `TELNET_ENABLE` | 1 | 0 | ~2KB | User does not use telnet |
| `LWIP_MDNS_RESPONDER` | 1 | 0 | ~1KB | User does not use mDNS |
| `PPI_ENABLE` | 2 | (commented) | ~0.5KB | PPI is a CO2 trick exploiting the DC tube startup spike. User has a diode laser (no startup transient) doing engraving — `M4` + laser mode (`$32=1`) is the correct mechanism. PPI would actively hurt raster engraving by gating per-pixel power into discrete dots. |

**Result:** `FREE MEMORY` went from 5KB → 7KB after telnet+mDNS (confirmed). PPI disabled in a later round, recheck after next flash.

### Kept on (cannot disable)
| Flag | Reason |
|------|--------|
| `NGC_EXPRESSIONS_ENABLE="On"` | **Required for RapidChanger ATC Solo.** Their TC.macro and P231.macro use named parameters (`#<_selected_tool>`, `#<_current_tool>`, `#<_metric>`, `#<rc_is_manual_unload>`), expressions (`[#<_selected_tool> LT 0]`, `[#5063 + #<z_offset>]`), and o-flow control (`o1000 if/elseif/endif`). Also, `sdcard/macros.c:231-362` wraps the entire `macro_tool_change` ATC infrastructure in `#if NGC_EXPRESSIONS_ENABLE` — without it, `tc.macro` is never even attempted. |
| `MPG_ENABLE=2` | SmartPendant via UART |
| `MODBUS_ENABLE=1` | VFD control |
| `SDCARD_ENABLE=2` | SD card macros (toolchange) |
| `WEBSOCKET_ENABLE=1` | Pendant + GUSender |
| `HTTP_ENABLE=1` + `WEBUI_ENABLE=3` | Web UI |
| `DEFAULT_PLANNER_BUFFER_BLOCKS=128` | Kept — machine getting 10mm pitch screws which will double max speed; high lookahead matters more then |

### Potentially trimmable later (not yet applied)
| Flag | Saving | Question to user |
|------|--------|------------------|
| `LWIP_IGMP=1` → 0 | ~0.5KB | mDNS already off; only needed for multicast |
| `LWIP_HTTPD_SUPPORT_WEBDAV=1` → 0 | ~1KB | Use WebDAV for SD file mgmt? Or WebUI upload? |
| `ROTATION_ENABLE=1` → 0 | ~0.5KB | Use G68/G69 coordinate rotation? |
| `N_MACROS=8` → 4 | ~0.5KB | Only 2 macro files in use (TC + P231) |
| `ENABLE_ACCELERATION_PROFILES=1` → 0 | ~0.5KB | Actively use profiles? |
| `MEM_NUM_TCP_PCB=16` → 8 | ~0.4KB | With WEBSOCKETD_TCP_PRIO fix, could revert |

---

## Diagnostic capabilities (use these on next crash)

### `$I` output now includes
```
[SPI TIMEOUTS:N]                              ← should be 0
[UPTIME:Xh Xm Xs]                             ← time since last reboot
[LAST RESET:SFT POR PIN BOR CSR:0xXXXXXXXX]  ← why the last boot happened (always present)
[LAST CRASH:HardFault PC:0xXXXX LR:0xXXXX CFSR:0xXXXX after Ns]  ← if fault since last clear
```

### Reset cause flags (from RCC->CSR)
| Flag | Meaning |
|------|---------|
| `POR` | Power-on reset (cold boot) |
| `PIN` | NRST pin (external reset button) |
| `BOR` | Brownout reset (power supply glitch) |
| `SFT` | Software reset (`NVIC_SystemReset()` — fault handler, `$reboot`, DFU/UF2 entry) |
| `IWDG` | Independent watchdog (not currently enabled) |
| `WWDG` | Window watchdog (not currently enabled) |
| `LPWR` | Low-power reset |

Typical patterns:
- Cold power-on: `POR PIN BOR` (all three fire during power-up ramp)
- NRST button only: `PIN`
- Fault handler caught a crash: `SFT` + `[LAST CRASH:...]` present
- User soft-reset (`$reboot`): `SFT` alone, no crash log
- Power supply glitch: `BOR` without `POR`
- Unexpected `SFT` without crash log: stack overflow or BKPSRAM loss corrupted the log

### `$CRASHCLR`
Clears the backup SRAM crash log. Run after investigating a crash.

### Decoding a crash PC
```bash
arm-none-eabi-addr2line -e .pio/build/flexi/firmware.elf 0x<PC>
arm-none-eabi-addr2line -e .pio/build/flexi/firmware.elf 0x<LR>
```
CFSR decoder: see ARMv7-M Architecture Reference Manual section B3.2.15.

### CFSR quick reference
- `0x00000400` MSTKERR — stacking from MemManage
- `0x00000080` MMARVALID — MMFAR holds valid address
- `0x00008200` PRECISERR + BFARVALID — precise data bus fault, BFAR valid
- `0x00010000` UNDEFINSTR — undefined instruction
- `0x00020000` INVSTATE — invalid EPSR state (e.g. ARM mode call)
- `0x01000000` DIVBYZERO

---

## Stress test scripts

### `test_pbuf_leak.py`
WebSocket connect/burst/disconnect cycles. Sends `$$`, `$#`, `$I`, `$G`, `?` per cycle. Optional `--sd-file` to add SPI contention. Monitors `SPI TIMEOUTS` counter via `$I` between cycles. Auto-responds to server pings with pongs.

```bash
python3 test_pbuf_leak.py 192.168.1.112 --raw
python3 test_pbuf_leak.py 192.168.1.112 --raw --sd-file /test.nc
python3 test_pbuf_leak.py 192.168.1.112 --raw --cycles 40 --pause 0.2
```

### `test_http_upload_crash.py`
Mimics GUSender (persistent websocket) + pendant (HTTP POST/GET/DELETE to `/sdfiles`) running concurrently. Uploads JSON with `\r\n` in values (SDP-like content), reads back, deletes, polls websocket. All `$I` health checks go through the persistent websocket.

```bash
python3 test_http_upload_crash.py 192.168.1.112
python3 test_http_upload_crash.py 192.168.1.112 --cycles 50 --poll-interval 1
```

Both scripts should pass cleanly with the current firmware. A failure indicates regression.

---

## Open questions / next steps

1. **Stability monitoring** — system currently stable with no observed lockups. Periodically check `$I` for unexpected uptime resets. If uptime resets but no `[LAST CRASH:]`, check `[LAST RESET:]` to distinguish soft-reset/brownout/power-cycle.
2. **If a lockup recurs** — `$I` will show `[LAST CRASH:...]` if the fault handler caught it. Decode the PC with `addr2line`. Check `[LAST RESET:SFT]` to confirm it was a software reset from the fault handler.
3. **If `[LAST RESET:BOR]` appears without `POR`** — that's a brownout, a power supply problem, not a firmware bug. Investigate PSU/wiring.
4. **Memory still tight (7KB free)** — if issues recur, apply the next round of trimmable features (WebDAV, IGMP, ROTATION). See "Potentially trimmable" table above.
5. **PPI savings not visible in `$I`** — `FREE MEMORY` reports lwIP heap only. PPI's memory is in static BSS. Use `arm-none-eabi-size .pio/build/flexi/firmware.elf` to see total BSS savings.

---

## Files in working tree (uncommitted)

```
Modified:
  Src/diskio.c                   - SPI mutex
  Src/usb_serial.c               - TX state deadlock fix
  Src/w5x00_ll_driver.c          - SPI mutex implementation
  Src/stm32f4xx_it.c             - auto-reboot fault handlers
  platformio.ini                 - TCP PCB, WS prio, memory trims

New:
  Src/my_plugin.c                - $I extensions, $CRASHCLR
  test_pbuf_leak.py              - websocket stress test
  test_http_upload_crash.py      - HTTP+WS stress test
  PROJECT_SUMMARY.md             - this file

Patch files (reference):
  spi_timeout.md / .patch
  spi_contention_and_net_watchdog.md / .patch
  usb_serial_txstate_deadlock.md / .patch
  websocket_mpg_infinite_loop.md / .patch
  websocket_pbuf_leak.md / .patch
```

## Reference: grblHAL architecture notes

- **No RTOS** (`NO_SYS=1`) — bare metal lwIP, all networking driven from main loop via `task_execute()`
- **SPI mutex** — implemented with SysTick masking, since there's no RTOS scheduler. SPI operations cannot use SysTick for timeouts → DWT cycle counter used instead.
- **TCP priority** — `tcp_kill_prio()` evicts the oldest PCB whose priority is less than the requested. WebSocket at default `TCP_PRIO_MIN=1` was vulnerable to HTTP eviction. Now at 64.
- **WebSocket ping/pong** — server sends pings, expects pong within `pingCount > 3` timeout, otherwise closes connection.
- **Crash recovery** — backup SRAM survives `NVIC_SystemReset()` and battery-backed across power loss too (provided VBAT is wired).
- **Reset cause logging** — `RCC->CSR` captured at boot into `log[8]` of backup SRAM. Shows which hardware/software reset source caused the last boot. Flags cleared after capture so they're clean for the next reset.

---

## Laser setup

**Hardware:** 40W (10W optical output) diode laser module — NOT CO2.

### Why PPI was disabled
PPI (Pulses Per Inch) exploits a DC discharge tube's startup transient where the ignition cap dumps ~2× rated power for ~1ms before settling. **Diode lasers have no such transient** — output tracks drive current linearly. PPI on a diode delivers exactly the duty-cycle-weighted average power, never more. For raster engraving, PPI would gate the per-pixel power modulation into discrete dots, destroying gradient rendering. The correct mechanism for a diode is `M4` + laser mode (`$32=1`), which scales PWM duty proportionally to instantaneous feed rate during accel/decel.

### grblHAL laser mode settings
```
$32=1     ; laser mode — enables M4 dynamic power scaling
$30=1000  ; max S value
$31=0     ; min S value
```
- **M4** = dynamic power: S-word value scaled by velocity ratio (slower = less power). Corners/accel/decel handled automatically. Use for vector engraving/cutting.
- **M3** = constant power: S-word held regardless of velocity. Use for raster engraving at constant scan speed.
- **G0 rapids** in laser mode = laser automatically off regardless of S value.

### RayForge (laser CAM software)
- **Platform:** Linux-only, installed via AUR (`rayforge-git`)
- **Source:** `/home/galin/.cache/yay/rayforge-git/test/rayforge/`
- **Dialect choice: `grbl_raster`** ("GRBL Raster") — best for this machine

Dialect comparison:
| Feature | Compat (`grbl.py`) | Dynamic (`grbl_dynamic.py`) | **Raster** (`grbl_raster.py`) |
|---------|-------|---------|--------|
| Power placement | `M4 S{power}` separate | inline `G1...S{power}` | inline `G1...S{power}` |
| M5 between paths | yes | yes | **no** (`continuous_laser_mode=True`) |
| Feed rate | repeated every move | repeated every move | **modal** (omit if unchanged) |
| G0 with speed | no | no | yes |

**Raster** is best for both raster AND vector engraving because:
- Continuous M4 mode avoids unnecessary M4/M5 toggles between paths (safe because grblHAL forces S=0 during G0 in laser mode)
- Modal feedrate dramatically reduces gcode file size for raster images (drops redundant F from every scan pixel)
- Inline S-word allows per-pixel power modulation for image rendering
- Works equally well for vector logos/line art (same as Dynamic, just more compact)
