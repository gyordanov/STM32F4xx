# Fix: SPI DMA and byte-transfer timeout protection

## Patch file

`spi_timeout.patch` — apply with `git apply` from the STM32F4xx root.

## The bug

All four SPI transfer functions (`spi_get_byte`, `spi_put_byte`,
`spi_read`, `spi_write`) have infinite busy-wait loops with no timeout:

```c
while(!__HAL_SPI_GET_FLAG(&spi_port, SPI_FLAG_RXNE));  // byte ops
while(spi_port.State != HAL_SPI_STATE_READY);           // DMA ops
```

These functions are called from inside `spi_bus_lock()`, which masks
the SysTick interrupt.  If the SPI peripheral or DMA gets stuck for
any reason:

1. The busy-wait spins forever
2. SysTick is masked → `uwTick` stops incrementing
3. `hal.get_elapsed_ticks()` returns a frozen value
4. Every timeout in the system that uses `hal.get_elapsed_ticks()`
   becomes infinite — including the `send_lwip()` 200ms timeout
5. The watchdog in `link_check()` depends on the task scheduler
   which also depends on tick progression
6. **Complete permanent lockup** — no recovery short of power cycle

## What can cause the SPI to hang

- Power supply droop when VFD/spindle starts (brief undervoltage)
- DMA FIFO error or stream conflict (STM32F4 DMA has known errata)
- W5500 chip not responding to SPI (bad register state)
- Marginal signal integrity on the SPI bus under load
- EMI from stepper motors or VFD (less likely with ferrites, but
  not impossible)

The key insight: these don't need to happen during the lockup event.
A transient that corrupts the W5500 register state can happen hours
earlier (e.g. during a CNC job).  The W5500 limps along until the
next heavy SPI burst (like sending a large `$$` response over
websocket) hits the corrupted state.

## What the patch does

Adds DWT cycle counter (`DWT->CYCCNT`) based timeouts to all four
SPI functions.  DWT runs on the CPU core clock, independent of
SysTick, so it works even when SysTick is masked by `spi_bus_lock()`.

### Single-byte functions (`spi_get_byte`, `spi_put_byte`)

```c
uint32_t start = DWT->CYCCNT;
while(!__HAL_SPI_GET_FLAG(&spi_port, SPI_FLAG_RXNE)) {
    if((DWT->CYCCNT - start) > SPI_BYTE_TIMEOUT_CYCLES) {
        __HAL_SPI_CLEAR_OVRFLAG(&spi_port);
        return 0xFF;    // Return dummy data
    }
}
```

On timeout, clears the overrun flag and returns 0xFF (dummy data).
The caller (W5500 register read/write) gets garbage, which is handled
gracefully — the W5500 watchdog detects the communication failure and
resets the chip.

### DMA functions (`spi_read`, `spi_write`)

```c
uint32_t start = DWT->CYCCNT;
while(spi_port.State != HAL_SPI_STATE_READY) {
    if((DWT->CYCCNT - start) > SPI_TIMEOUT_CYCLES) {
        HAL_SPI_Abort(&spi_port);   // Abort DMA + reset SPI state
        break;
    }
}
```

On timeout, calls `HAL_SPI_Abort()` which:
- Disables the SPI peripheral
- Aborts both TX and RX DMA streams
- Resets the HAL SPI state machine to READY
- Re-enables the SPI peripheral

The caller gets truncated/garbage data.  For SD card reads this
returns an error to FatFS which retries.  For W5500 access the
watchdog handles recovery.

## Timeout values

| Define | Default | Description |
|--------|---------|-------------|
| `SPI_TIMEOUT_CYCLES` | `SystemCoreClock / 10` (100 ms) | DMA transfer timeout. A 512-byte DMA at the slowest prescaler (256) takes well under 1 ms; 100 ms is 100× margin. |
| `SPI_BYTE_TIMEOUT_CYCLES` | `SystemCoreClock / 1000` (1 ms) | Single-byte flag wait. One SPI byte at prescaler-256 takes ~3 µs; 1 ms is 300× margin. |

Both use `DWT->CYCCNT` which is already enabled at startup in
`main.c:53-56` for cycle counting.  The 32-bit counter wraps at
~24 seconds at 180 MHz — well beyond the timeout values.

## Risk assessment

- **On timeout, data is corrupted**: The caller receives garbage
  (0xFF for byte ops, truncated buffer for DMA ops).  This is
  intentional — the alternative is a permanent lockup.  Both the
  SD card (FatFS retry) and W5500 (watchdog reset) have existing
  recovery paths for corrupted data.
- **`HAL_SPI_Abort` side effects**: Resets the SPI peripheral and
  both DMA streams.  Subsequent SPI transfers reinitialize cleanly
  because `spi_set_speed()` + `HAL_SPI_Transmit/Receive_DMA()`
  reconfigure the peripheral on each use.
- **Normal operation**: The timeouts are 100-1000× larger than actual
  transfer times.  They will never fire during normal operation.

## Files modified

| File | Change |
|------|--------|
| `Src/spi.c` | Add DWT-based timeouts to all SPI byte and DMA functions |
