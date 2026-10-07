# Fix: SPI bus contention between SD card and W5500 + network watchdog

## Patch file

`spi_contention_and_net_watchdog.patch` contains changes across two repos:
- **Main repo**: `Src/w5x00_ll_driver.c`, `Src/diskio.c`
- **networking submodule**: `wiznet/enet.c`, `wiznet/port/w5x00_lwip.c`

To reapply after pulling upstream, apply the main-repo hunks with `git apply`
from the STM32F4xx root, and the networking hunks from inside `networking/`.

## The bug

The FlexiHAL randomly stops responding to all network traffic — can't even
ping its IP. The UART pendant usually still works, but occasionally even that
fails. The issue is intermittent and not tied to any specific operation.

## Root cause: SPI bus contention

The SD card (`diskio.c`) and W5500 Ethernet chip (`w5x00_ll_driver.c`) share
the **same SPI peripheral, same DMA streams, same `spi_read()`/`spi_write()`
functions**. They use separate CS pins but have **no mutual exclusion**.

The W5500 driver has a "critical section" spinlock:

```c
static volatile bool spin_lock = false;

static void wizchip_critical_section_lock(void) {
    while(spin_lock);      // busy-wait — no atomic ops, no IRQ disable
    spin_lock = true;
}
```

This lock is:
1. **Not atomic** — classic TOCTOU race on the check-then-set
2. **Not shared with SD** — `diskio.c` calls `spi_read()`/`spi_write()` with
   no awareness of this lock at all
3. **Not interrupt-safe** — doesn't disable IRQs, so a higher-priority
   context can preempt between check and set

When the SD card and W5500 access the SPI bus simultaneously:
- SPI data is interleaved/corrupted on both sides
- W5500 registers get garbage writes, entering a bad state
- The chip stops responding to commands and network packets
- Since the W5500 handles PHY+MAC+IP, even ICMP ping stops working

### Why the pendant sometimes fails too

When `send_lwip()` (called for every outgoing packet including TCP ACKs) tries
to talk to a corrupted W5500, it enters an infinite busy-wait:

```c
while (getSn_CR(sn))     // no timeout
    ;
while (1) {              // no timeout
    if (IRtemp & Sn_IR_SENDOK) break;
    else if (IRtemp & Sn_IR_TIMEOUT) return -1;
    // If W5500 signals neither → spin forever
}
```

This blocks the foreground task scheduler. The main loop can't process UART
commands either (pendant stops responding). Only the stepper ISR continues
running, keeping any active job alive.

## What the patch does

### 1. SPI bus mutex with SysTick masking (`w5x00_ll_driver.c`)

Replaces the broken spinlock with a mutex that masks only the SysTick
interrupt. This prevents `enet_poll()` (which runs from SysTick and can
trigger lwIP → TCP retransmit → `send_lwip()` → W5500 SPI) from firing
during SD card SPI operations.

```c
void spi_bus_lock (void) {
    SysTick->CTRL &= ~SysTick_CTRL_TICKINT_Msk;
    __DSB();
    spi_bus_locked = true;
}

void spi_bus_unlock (void) {
    spi_bus_locked = false;
    SysTick->CTRL |= SysTick_CTRL_TICKINT_Msk;
}
```

Only SysTick is masked — DMA completion interrupts, stepper timer, UART,
and USB all remain enabled. An earlier approach using `__disable_irq()`
deadlocked because `spi_read()`/`spi_write()` use DMA and busy-wait for
the DMA completion interrupt.

These functions are exported (`extern`) so both drivers can use them.
The W5500 critical section callbacks call `spi_bus_lock()`/`spi_bus_unlock()`.

### 2. SD card acquires the same lock (`diskio.c`)

The `SELECT()` function (called before every SD card SPI transaction) now
calls `spi_bus_lock()`. `DESELECT()` calls `spi_bus_unlock()`. This ensures
the SD card and W5500 never access the SPI bus simultaneously.

`send_initial_clock_train()` is also wrapped since it uses SPI directly
without going through SELECT/DESELECT.

### 3. Timeout on `send_lwip()` (`w5x00_lwip.c`)

Both busy-wait loops in `send_lwip()` now have a 200ms timeout using
`hal.get_elapsed_ticks()`:

```c
deadline = hal.get_elapsed_ticks() + WIZCHIP_SEND_TIMEOUT_MS;

while (getSn_CR(sn)) {
    if((int32_t)(hal.get_elapsed_ticks() - deadline) > 0)
        return -1;
}
```

If the W5500 is in a bad state and doesn't signal SENDOK or TIMEOUT,
`send_lwip()` returns `-1` instead of blocking forever. The TCP stack
handles this as a dropped packet and retransmits.

### 4. W5500 software watchdog (`enet.c`) — chip liveness probe

**Reworked for grblHAL 2026-10 (branch `upstream-2026-10`).** The original
watchdog counted `enet_process()` completions (`enet_heartbeat`). Upstream
`enet_poll()` now calls `enet_process()` unconditionally every 1 ms from the
systick task, so the heartbeat could never stall and the watchdog could never
fire. It has been replaced by a real chip liveness probe:

- The existing `link_check()` task (every `LINK_CHECK_INTERVAL`, 200 ms
  default) reads the W5500 common register `VERSIONR` (fixed value `0x04`)
  with `getVERSIONR()`, i.e. through the same `WIZCHIP_READ` path the driver
  uses for every register access: critical-section enter -> CS select ->
  `spi_bus_lock()` (SysTick masked) -> byte transfer -> unlock. `link_check`
  runs as a foreground task, so it cannot interleave with an SD transaction
  holding the bus.
- An SPI byte timeout makes `spi_get_byte()` return `0xFF`, so SPI timeouts
  count as bad reads too (no driver-specific symbol is needed in `enet.c`).
- The probe runs regardless of link state (a wedged chip can also read back
  as "link down", which the old link-up-only check would never catch).
- After `ENET_STALL_THRESHOLD` (15) consecutive bad reads — 15 x 200 ms = ~3 s
  — the counter is cleared and `enet_restart()` is scheduled; `link_check`
  returns without re-arming itself (enet_restart re-schedules it).
- `enet_restart()` is unchanged apart from dropping the heartbeat resets:
  1. Hardware-resets the W5500 via its RST pin (`wizchip_reset()`)
  2. Reinitializes registers and MACRAW socket
  3. Re-registers the IRQ handler
  4. Reports `[MSG:W5500 network watchdog — resetting Ethernet]` to the
     active stream (visible on pendant UART if network is dead)
  5. Restarts link monitoring — the link callback brings services back up

The job and stepper are **not affected** — only the W5500 chip is reset.

## Files modified

| File | Repo | Change |
|------|------|--------|
| `Src/w5x00_ll_driver.c` | main | Replace spinlock with SysTick-masking SPI bus mutex |
| `Src/diskio.c` | main | Acquire SPI mutex around SD card transactions |
| `networking/wiznet/port/w5x00_lwip.c` | submodule | Add 200ms timeout to send_lwip() |
| `networking/wiznet/enet.c` | submodule | W5500 VERSIONR liveness probe in link_check + watchdog reset |

## Tunable parameters

| Define | Default | Description |
|--------|---------|-------------|
| `WIZCHIP_SEND_TIMEOUT_MS` | 200 | Timeout for W5500 send completion (ms) |
| `ENET_STALL_THRESHOLD` | 15 | Consecutive bad VERSIONR reads (one per 200 ms link check) before reset (~3 s) |
| `W5500_VERSIONR_VALUE` | 0x04 | Expected W5500 VERSIONR value |

## Testing

1. Run an SD card job while streaming WebSocket/Telnet — network should
   remain responsive throughout (previously the most likely hang trigger)
2. FTP file transfer while connected via Telnet — both should work
3. Leave the controller running for an extended period with active network
   connections — should no longer randomly drop off the network
4. If the network does reset, check for `[MSG:W5500 network watchdog —
   resetting Ethernet]` on the pendant or in the console log
5. Verify stepper/spindle operation is unaffected during a W5500 reset

## Risk assessment

- **SPI mutex with SysTick masking**: SysTick is disabled for the duration
  of each SD card SPI transaction. This defers lwIP housekeeping (TCP
  timeouts, connection polling) by up to a few milliseconds. DMA, stepper
  timer, UART, and USB interrupts are NOT affected. In practice, SD card
  transactions are short (512-byte DMA at SPI clock/16 ≈ ~0.5ms) and the
  SysTick tick rate is 1ms, so at most one tick is deferred.
- **send_lwip timeout**: returning `-1` causes the packet to be dropped.
  lwIP/TCP handles this via retransmission. May cause brief glitches if
  the W5500 is genuinely slow (unlikely at SPI_BAUDRATEPRESCALER_4).
- **W5500 reset**: active TCP connections (Telnet, WebSocket) will drop
  and need to reconnect. This is better than the current behavior of
  permanent network death requiring a power cycle.
