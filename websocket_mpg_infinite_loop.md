# Fix: Infinite loop in WebSocket frame parser during MPG mode

> **Ported for grblHAL 2026-10:** `StreamType_MPG` no longer exists; MPG
> redirection is now flagged by `hal.stream.state.is_mpg`. The guard below is
> `!hal.stream.state.is_mpg` in the current patch (same behaviour), matching
> upstream's own port of the `websocketd_RxPutC()` guard.

## Patch file

`websocket_mpg_infinite_loop.patch` — apply inside the `networking/` submodule.

## The bug

When a WebSocket client (any sender — GUSender, ncSender, etc.) is connected
and the user toggles MPG mode on the pendant, the controller hangs completely:
network, USB, and pendant all become unresponsive. Only a power cycle recovers.

Telnet connections are not affected — only WebSocket.

## Root cause: infinite retry loop in `websocket_recv()`

When MPG mode activates, `hal.stream.type` is set to `StreamType_MPG`.
The WebSocket RX handler `websocketd_RxPutC()` already checks for this:

```c
// websocketd.c:313 — existing guard
if((ok = ... && hal.stream.type != StreamType_MPG)) {
    // process byte
}
return ok && !overflow;  // returns false during MPG
```

This correctly discards incoming bytes during MPG. However, the **caller** of
`websocketd_RxPutC` doesn't handle the `false` return correctly.

The WebSocket frame parser at line 769 processes payload bytes one at a time:

```c
while (payload_len--) {
    if(!websocketd_RxPutC(*payload++ ^ mask[i % 4]))
        break;       // breaks here during MPG — but plen is NOT decremented
    plen--;
    i++;
}
```

When `RxPutC` returns false, the loop breaks. But `plen` (remaining bytes to
process) was not decremented for the rejected byte. The frame is left in a
partially-consumed state.

Back in `websocket_recv()` (line 895):

```c
while(q) {
    processed = websocket_msg_parse(session, payload, len);
    payload += processed;
    taken += processed;
    len -= processed;
    // ...
}
```

Since the frame was only partially consumed, `processed < len`, so `len > 0`.
The loop retries `websocket_msg_parse` with the same remaining data. The
parser enters the payload loop again, `RxPutC` returns false again, same
break, `processed == 0`.

**Result: `len` never reaches 0. The `while(q)` loop spins forever.**

This runs in the lwIP TCP receive callback context (foreground task via
`enet_process`). The infinite loop blocks the task scheduler. Nothing else
can run — network, UART pendant, USB all become unresponsive.

### Why Telnet is not affected

Telnet has a proper `disable_rx` function that stops the TCP receive path
from delivering data. The WebSocket stream does not implement `disable_rx`
(it's NULL), so incoming TCP data continues to be processed through the
WebSocket frame parser even during MPG.

### Why it only triggers with an active client

Without an active WebSocket client, no TCP data arrives and the frame parser
is never called. The bug only manifests when a sender is connected and
actively polling (sending `?` or any other data over the WebSocket).

## The fix

One line change in `websocketd.c` at the frame parser's branch that pushes
bytes into the RX buffer. Add `hal.stream.type != StreamType_MPG` to the
condition, matching the existing MPG guard already used in `websocketd_RxPutC`:

```c
// BEFORE (line 763):
} else if(session == streambuffers.session && session->stream_state.connected) {

// AFTER:
} else if(session == streambuffers.session && session->stream_state.connected && hal.stream.type != StreamType_MPG) {
```

When MPG is active, the condition is false, so execution falls through to the
"No client, sink payload" branch (line 779):

```c
} else { // No client, sink payload
    plen = 0;
    frame_done = (session->header.payload_rem = session->header.payload_rem - payload_len) == 0;
}
```

This properly consumes the entire frame payload, `plen` reaches 0,
`processed == len`, and `websocket_recv` exits normally. The WebSocket
TCP connection stays alive (ACKs are sent, keepalives work), but frame
payloads are discarded until MPG mode is released.

## Related issue

`websocketd_RxPutC` (line 313) already has the same `StreamType_MPG`
check — it was intended to discard input during MPG. But without the
matching check at line 763, the frame parser's retry loop defeats the
discard by re-calling `RxPutC` in an infinite loop. The two guards must
be consistent.

## Testing

1. Connect any WebSocket sender (GUSender, ncSender, browser client)
2. Toggle MPG on pendant → controller should remain responsive
3. Pendant should have full control, sender shows MPG status
4. Toggle MPG off → sender regains control
5. Repeat several times to verify stability
6. Test with active polling (sender sending `?` continuously)
7. Test with auto-reporting enabled (`settings.report_interval > 0`)
