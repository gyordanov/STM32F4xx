# Fix: pbuf leak in websocket TCP receive callback

## Patch file

`websocket_pbuf_leak.patch` — apply inside the `networking/` submodule.

## The bug

When a websocket client sends data faster than the controller can
process it, `websocket_recv()` leaks lwIP pbufs — one per dropped
TCP segment.  Over time the pbuf pool (24 entries by default)
exhausts, and the controller can no longer receive ANY network
traffic including TCP ACKs and ICMP pings.

### How it happens

`enet_process()` reads ALL available packets from the W5500 in a
`while(true)` loop.  Each packet goes through lwIP → `tcp_input()` →
`websocket_recv()`.  When a GCode sender connects, it typically sends
a burst of commands (`$$`, `$#`, `$I`, `$G`, `?`) that can arrive as
multiple TCP segments in one `enet_process` cycle.

In `websocket_recv()`:

```c
if(err != ERR_OK || p == NULL || session == NULL) {
    // error path — frees p, closes connection
} else if(session->packet.p == NULL) {
    // normal path — processes data, may save to session->packet.p
    // if RX buffer fills up
} // ← NO else clause — if session->packet.p != NULL,
  //   the new pbuf 'p' is silently leaked!
```

The sequence:

1. Segment A arrives → `websocket_recv()` → processes, RX buffer
   fills → saves remainder to `session->packet.p = p`
2. Segment B arrives (same `enet_process` loop) → `websocket_recv()`
   → `session->packet.p != NULL` → **falls through** → `return ERR_OK`
3. pbuf `p` from segment B is **never freed**
4. `tcp_recved()` is **never called** for segment B's bytes

### Consequences

Each leaked pbuf permanently reduces the pool.  After enough leaks:

1. `enet_process()` → `pbuf_alloc(PBUF_RAW, ...)` fails → can't
   receive ANY incoming packets
2. TCP ACKs from the remote end can't be processed by lwIP
3. `tcp_sndbuf()` returns 0 (send buffer never freed)
4. `websocket_stream_handler()` can't drain the TX buffer
5. `streamPutC()` busy-wait becomes permanent
6. Main loop stuck → pendant protocol unresponsive
7. No ICMP processing → "can't even ping"
8. W5500 watchdog resets the chip, but the leaked pbufs are in
   lwIP RAM — W5500 reset doesn't recover them
9. **Permanent lockup** until power cycle

### Rate of leaking

Each time a sender connects and sends a burst of commands, 1-3 pbufs
leak (depending on how many segments the burst is split into and
whether the RX buffer overflows).  With `PBUF_POOL_SIZE = 24`, it
takes ~8-24 connect/disconnect cycles to exhaust the pool.

Within a single power-on session with a few sender connections, the
pool might not fully exhaust — but it narrows the margin.  Combined
with any other stress (heavy traffic, W5500 hiccup requiring extra
pbufs for retransmission), the depleted pool makes recovery from
transient issues impossible.

## The fix

Add an `else` clause to `websocket_recv()` that chains the new pbuf
onto the pending one using `pbuf_cat()`:

```c
} else {
    // Previous packet still pending — chain new data onto it so
    // websocket_stream_handler() processes it in order.
    pbuf_cat(session->packet.p, p);
}
```

`pbuf_cat()` appends `p` to the tail of the `session->packet.p`
chain by setting `->next`.  When `websocket_stream_handler()` later
processes the pending packet, it naturally follows the chain:

```c
if(len == 0 && (q = q->next)) {  // follows into chained data
    len = q->len;
    payload = q->payload;
}
```

And `pbuf_free(session->packet.p)` frees the entire chain.
`tcp_recved()` is called as bytes are consumed during processing,
correctly opening the TCP receive window.

## Why not just free the new pbuf?

If we freed the pbuf without calling `tcp_recved()`, the data would
be lost.  lwIP's TCP considers data delivered once the recv callback
returns `ERR_OK` — it won't retransmit.  Chaining preserves the data
and processes it in the correct order.

## Testing

1. Connect a GCode sender that sends a burst of commands on connect
   (most senders do: $$, $#, $I, $G, ?)
2. Connect and disconnect the sender 20+ times
3. The controller should remain responsive throughout
4. Verify with `$$` over websocket after many reconnection cycles
5. Ping should remain responsive at all times

## Risk assessment

- **`pbuf_cat` is zero-copy**: It only sets a pointer, no data is
  moved.  No performance impact.
- **Chain length**: In the worst case (rapid burst), the chain might
  have 3-5 pbufs.  `websocket_stream_handler()` processes them on
  the next poll cycle (~1 ms), so the chain is short-lived.
- **Memory**: The chained pbufs are the same ones that were being
  leaked before.  Total memory usage is the same — it's just
  properly tracked now.

## Files modified

| File | Repo | Change |
|------|------|--------|
| `networking/websocketd.c` | submodule | Add `else` clause with `pbuf_cat` to `websocket_recv()` |
