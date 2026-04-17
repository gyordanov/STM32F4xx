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

### 4. W5500 software watchdog (`enet.c`)

A heartbeat counter (`enet_heartbeat`) is incremented every time
`enet_process()` successfully completes. The existing `link_check()` task
(runs every 200ms) monitors this counter:

- If link is up but `enet_heartbeat` hasn't changed for `ENET_STALL_THRESHOLD`
  consecutive checks (~3 seconds), the W5500 is considered stuck
- `enet_restart()` is called, which:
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
| `networking/wiznet/enet.c` | submodule | Add heartbeat counter + W5500 watchdog reset |

## Tunable parameters

| Define | Default | Description |
|--------|---------|-------------|
| `WIZCHIP_SEND_TIMEOUT_MS` | 200 | Timeout for W5500 send completion (ms) |
| `ENET_STALL_THRESHOLD` | 15 | Link checks with no heartbeat before reset (~3s) |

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
