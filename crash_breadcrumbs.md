# Crash record and end-of-job breadcrumbs (diagnostics)

Find where a fault happens in the M2 / end-of-job path. No motion, spindle,
stream or settings behaviour changes.

## Files

- `Inc/crash_log.h` - backup SRAM word layout, step numbers, `CRASH_CRUMB` macro.
- `Src/stm32f4xx_it.c` - naked fault handlers, capture on a private stack.
- `Src/my_plugin.c` - `$I` report lines.
- `crash_breadcrumbs_grbl.patch` - submodule `grbl/`, `gcode.c`.
- `crash_breadcrumbs_sdcard.patch` - submodule `sdcard/`, `fs_stream.c`.

Both patches need `Inc/crash_log.h`. Every non-blank line they add carries the marker
`DIAG-CRASH-CRUMB`. They were generated against the patched working tree, so the
grbl one applies after `planner_jerk_profile6.patch`:

```bash
git -C grbl apply --check ../crash_breadcrumbs_grbl.patch
git -C grbl apply ../crash_breadcrumbs_grbl.patch
git -C sdcard apply --check ../crash_breadcrumbs_sdcard.patch
git -C sdcard apply ../crash_breadcrumbs_sdcard.patch
```

Remove with `git -C grbl apply -R ../crash_breadcrumbs_grbl.patch` and
`git -C sdcard apply -R ../crash_breadcrumbs_sdcard.patch`.

## `$I` lines (until `$CRASHCLR`)

```
[LAST CRASH:HardFault PC:0x08012345 LR:0x08012345 CFSR:0x00000000 HFSR:0x00000000 BFAR:0x00000000 after 123s]
[LAST CRASH REGS:R0:0x00000000 R1:0x00000000 R2:0x00000000 R3:0x00000000 R12:0x00000000 xPSR:0x00000000]
[LAST CRASH CTX:EXC:0xFFFFFFF9 SP:0x2001FF00 FRAME:ok STEP:13:fs_end_job AGE:12ms JOB:0x02000301]
```

- `FRAME:bad_sp`: SP was misaligned or outside RAM, so the frame was not read and PC, LR and
  the registers are 0. CFSR stacking bits (MSTKERR, STKERR) also make a frame untrustworthy.
- `STEP`: last step reached this boot, `0:none` if the path never ran. `m2_done` means
  the M2 block finished, so the fault came later.
- `AGE`: ms between that step and the fault, modulo 2^24 ms (about 4.66 h).
- `JOB` (noted at M2 entry): bit 0 stream has a file, bit 1 M98 prescan, bit 2 check mode,
  bit 3 tool change, bits 8-15 `hal.stream.type`, bits 24-31 program flow.

## Decode

```bash
arm-none-eabi-addr2line -f -i -e <the exact firmware.elf that was flashed> 0xPC 0xLR
```
