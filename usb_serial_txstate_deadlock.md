# Fix: USB CDC TxState deadlock when no host is connected

## Patch file

`usb_serial_txstate_deadlock.patch` — apply with `git apply` from the STM32F4xx root.

## The bug

When a FlexiHAL (STM32F446) is powered via a USB cable from a power-only source
(PSU with a cut 2-wire cable — no D+/D- lines at all) and the user connects via
Telnet or WebSocket:

1. The welcome message appears on Telnet
2. The controller stops responding to all commands
3. Sending `0x18` (Ctrl+X / soft reset) over Telnet unsticks it
4. After that, everything works normally

When powered from a laptop (real USB host), the problem never occurs.

## Root cause: USB TX functions have no connection guard

The core problem is that **none of the USB TX functions check `is_connected()`
before calling `CDC_Transmit_FS()`**. The `is_connected()` function exists and
is registered as `stream.is_connected` for external callers, but the internal
write functions (`usbWriteS`, `usb_write`, `usbPutC`, `usbWrite`) do not use
it. They blindly call into the CDC stack regardless of USB state.

### What happens with no USB host

With a 2-wire power-only cable (no D+/D-):

1. USB peripheral initializes (`MX_USB_DEVICE_Init()`) but never enumerates
2. Device never reaches `USBD_STATE_CONFIGURED`
3. **`USBD_CDC_Init()` never runs** — the CDC class initialization only
   happens when a host sends SET_CONFIGURATION during enumeration
4. `hUsbDeviceFS.pClassData` is NULL (or uninitialized)

### The deadlock path

USB is the default stream on boot (`stream_connect(usbInit())`). Any output
to `hal.stream.write()` before Telnet connects goes through `usbWriteS()`:

```
Any write to hal.stream.write()
  └─ usbWriteS() — does NOT check is_connected(), buffers data
      └─ usb_write() — does NOT check is_connected()
          └─ CDC_Transmit_FS()
              └─ hcdc = (...)hUsbDeviceFS.pClassData  — NULL or uninitialized
              └─ hcdc->TxState != 0 ?
                  ├─ NULL deref: reads memory at address 0+offset
                  │   On Cortex-M4 this reads whatever is mapped at addr 0
                  │   (flash vector table on most STM32F4 configs)
                  │   If the byte reads non-zero → returns USBD_BUSY
                  │
                  └─ USBD_BUSY → while loop in usb_write():
                      while(CDC_Transmit_FS(...) == USBD_BUSY) {
                          if(!hal.stream_blocking_callback())
                              return false;
                      }
                      // stream_blocking_callback() only returns false
                      // on EXEC_RESET — loop runs forever
```

Alternatively, if `TxState` happens to read as 0, the first transmit
"succeeds" (sets TxState=1, pushes data to FIFO via `USBD_LL_Transmit`),
but with no host the TX-complete callback (`USBD_CDC_DataIn`) never fires,
so TxState stays 1 permanently and the *next* write hits the BUSY loop.

Either way: **main loop is stuck**.

### What triggers the write

Even though the welcome message is gated on DTR (which is never set without
a host), the controller is set up with `MPG_ENABLE=2` and multiple plugins.
Any startup output from plugins, warning messages, or status information that
goes through `hal.stream.write()` while USB is still the active stream will
trigger the deadlock. Only one write with a newline is needed.

### Why Telnet connects but commands don't work

The networking stack (W5500 via SPI + lwIP) runs via interrupt-driven tasks.
When Telnet connects:

1. Stream switches to Telnet (`stream_connect(&telnet_stream)`)
2. Welcome message sent via Telnet handlers (works)
3. But `protocol_main_loop()` is stuck in the `usb_write()` busy loop
4. No Telnet commands are read or processed from the main loop

### Why Ctrl+X fixes it

Inside the busy loop, `stream_blocking_callback()` → `stream_tx_blocking()`
processes realtime commands:

```c
bool stream_tx_blocking (void) {
    grbl.on_execute_realtime(state_get());
    return !(sys.rt_exec_state & EXEC_RESET);   // only false on reset
}
```

`0x18` (CMD_RESET) arrives via Telnet interrupt, is processed as a realtime
command during `on_execute_realtime()`, sets `EXEC_RESET`, and
`stream_tx_blocking()` returns false — breaking the while loop.

## What the patch does

### 1. Add `is_connected()` guards to ALL TX functions

This is the essential fix. The original TX functions have no connection check:

```c
// ORIGINAL — no guard
static void usbWriteS (const char *s) {
    size_t length = strlen(s);
    if(length == 0)          // only checks empty string!
        return;
    // ... proceeds to buffer + usb_write() + CDC_Transmit_FS()
}
```

The patch adds `!is_connected()` checks to every TX entry point:

```c
// PATCHED
if(length == 0 || !is_connected())
    return;
```

With no USB host: DTR is never set → `is_connected()` returns false →
all writes bail immediately. The CDC stack is never touched.

### 2. Strengthen `is_connected()` with dev_state check

Belt-and-suspenders: also check `hUsbDeviceFS.dev_state == USBD_STATE_CONFIGURED`
so the guard works even if DTR were spuriously set:

```c
static bool is_connected (void)
{
    return hUsbDeviceFS.dev_state == USBD_STATE_CONFIGURED
        && usb_linestate.pin.dtr
        && hal.get_elapsed_ticks() - usb_linestate.timestamp >= 15;
}
```

### 3. Drain txbuf when not connected

In `usb_write()`, if not connected, clear the buffer instead of letting
stale data accumulate:

```c
if(!is_connected()) {
    txbuf.length = 0;
    txbuf.s = txbuf.use_tx2data ? txbuf.data2 : txbuf.data;
    return true;
}
```

### 4. Protect against mid-session disconnect

Even with the entry guards, a host could disconnect **during** an active
write (cable pulled, host crash). The busy-wait loops now also check
`is_connected()`:

```c
while(CDC_Transmit_FS(txbuf.s, txbuf.length) == USBD_BUSY) {
    if(!hal.stream_blocking_callback() || !is_connected())
        return false;
}
```

When the host disconnects mid-write, `dev_state` transitions away from
CONFIGURED (via USB disconnect/reset interrupt), `is_connected()` returns
false, and the loop exits cleanly without requiring a soft reset.

## Summary of changes

| Location | Change | Purpose |
|----------|--------|---------|
| `is_connected()` | Add `dev_state == USBD_STATE_CONFIGURED` | Extra guard against uninitialized CDC |
| `usb_write()` entry | Early return + drain txbuf if not connected | Never touch CDC when no host |
| `usb_write()` while loops (x2) | Add `\|\| !is_connected()` | Break on mid-session disconnect |
| `usbWriteS()` entry | Add `\|\| !is_connected()` | Never touch CDC when no host |
| `usbPutC()` entry | Early return if not connected | Never touch CDC when no host |
| `usbPutC()` while loop | Add `\|\| !is_connected()` | Break on mid-session disconnect |
| `usbWrite()` entry | Add `\|\| !is_connected()` | Never touch CDC when no host |

## Testing

1. Power controller via USB PSU (no data host), connect via Telnet → should
   respond immediately without requiring Ctrl+X
2. Power via laptop USB, connect via USB serial → should work as before
3. While connected via USB serial, unplug the USB cable → controller should
   not hang, Telnet connection should work immediately
4. Verify auto-reporting (if enabled) does not cause issues when USB is
   disconnected mid-report
