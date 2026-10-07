# Local FlexiHAL patches

Local stability and machine-behavior patches for this FlexiHAL configuration. They are tied to the checked-out upstream revisions; after updating any upstream checkout, run `git apply --check` before applying.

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
| `grbl/` | `git -C grbl apply --check ../planner_jerk_rapids.patch`<br>`git -C grbl apply --check ../probe_protect_toolchange_suppress_grbl.patch`<br>`git -C grbl apply --check ../toolchange_cycle_start_ack_grbl.patch`<br>`git -C grbl apply --check ../wcs_rotation_core_grbl.patch`<br>`git -C grbl apply --check ../wcs_rotation_storage_normalization.patch` | `git -C grbl apply ../planner_jerk_rapids.patch`<br>`git -C grbl apply ../probe_protect_toolchange_suppress_grbl.patch`<br>`git -C grbl apply ../toolchange_cycle_start_ack_grbl.patch`<br>`git -C grbl apply ../wcs_rotation_core_grbl.patch`<br>`git -C grbl apply ../wcs_rotation_storage_normalization.patch` |
| `networking/` | `git -C networking apply --check ../websocket_pbuf_leak.patch`<br>`git -C networking apply --check ../websocket_mpg_infinite_loop.patch` | `git -C networking apply ../websocket_pbuf_leak.patch`<br>`git -C networking apply ../websocket_mpg_infinite_loop.patch` |
| `sdcard/` | `git -C sdcard apply --check ../sdcard_job_survives_sender_disconnect.patch` | `git -C sdcard apply ../sdcard_job_survives_sender_disconnect.patch` |

`spi_contention_and_net_watchdog.patch` spans the root and `networking/` scopes. From the repository root, check and apply each portion separately:

```bash
git apply --check --include=Src/w5x00_ll_driver.c spi_contention_and_net_watchdog.patch
git apply --include=Src/w5x00_ll_driver.c spi_contention_and_net_watchdog.patch

git apply --check --include=networking/wiznet/enet.c --include=networking/wiznet/port/w5x00_lwip.c spi_contention_and_net_watchdog.patch
git apply --include=networking/wiznet/enet.c --include=networking/wiznet/port/w5x00_lwip.c spi_contention_and_net_watchdog.patch
```

## What the patches change

| Area | Summary |
|---|---|
| Probe protection | Avoids tool-change probe alarms on the shared probe/toolsetter input while a tool change is active. |
| Tool-change continuation | Lets cycle-start acknowledge/continue a protected M6 flow while preserving physical cycle-start behavior during tool change. |
| WCS rotation | Corrects XY transforms, G10 L20/G92/reporting behavior, XY rotated arcs, and stored-angle normalization. |
| Other stability | Adds SPI and USB safeguards, SD-job stream persistence, shared SPI/W5500 timeout/watchdog handling, WebSocket pbuf/MPG fixes, and smoother jerk-controlled G0 rapids. |

## Hardcoded assumptions

- STM32F446RET6 with 25 MHz HSE and the Flexi bootloader.
- Four axes; ganged, auto-squared Y.
- MPG mode 2 with stream 0; the Ethernet configuration is incompatible with MPG serial mode 1.
- Probe2/toolsetter enabled; default tool-change mode 3.
- Jerk, backlash, and WCS rotation enabled.
- Current planner/lwIP tuning: 128 planner blocks, `MEM_SIZE=12288`, `MEM_NUM_PBUF=16`, `MEM_NUM_TCP_PCB=10`, `PBUF_POOL_SIZE=8`, and WebSocket priority 64.
- W5500, WebSocket, HTTP, WebUI, and SD enabled; FTP disabled.
- PPI disabled; NGC expressions retained.
