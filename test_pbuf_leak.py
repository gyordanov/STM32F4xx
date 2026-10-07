#!/usr/bin/env python3
"""
test_pbuf_leak.py — Stress test for grblHAL / FlexiHAL network stability.

Rapidly connects/disconnects websocket, sends command bursts, optionally
kicks off SD card jobs, and monitors the SPI timeout counter via $I.

Usage:
    # Basic websocket stress with SPI timeout monitoring
    python3 test_pbuf_leak.py <controller-ip> --raw

    # With SD card job to add SPI contention
    python3 test_pbuf_leak.py <controller-ip> --raw --sd-file /nomodal_nowait_tc_test_2.nc

    # More cycles, faster
    python3 test_pbuf_leak.py <controller-ip> --raw --cycles 40 --pause 0.2
"""

import argparse
import asyncio
import base64
import os
import socket
import struct
import subprocess
import sys
import time
import re


# ---------------------------------------------------------------------------
# Raw WebSocket client
# ---------------------------------------------------------------------------

def ws_handshake(sock, host, port):
    key = base64.b64encode(os.urandom(16)).decode()
    req = (
        f"GET / HTTP/1.1\r\n"
        f"Host: {host}:{port}\r\n"
        f"Upgrade: websocket\r\n"
        f"Connection: Upgrade\r\n"
        f"Sec-WebSocket-Key: {key}\r\n"
        f"Sec-WebSocket-Version: 13\r\n"
        f"\r\n"
    )
    sock.sendall(req.encode())
    resp = b""
    while b"\r\n\r\n" not in resp:
        chunk = sock.recv(1024)
        if not chunk:
            return False
        resp += chunk
    return b"101" in resp.split(b"\r\n")[0]


def ws_frame(payload):
    data = payload.encode() if isinstance(payload, str) else payload
    mask_key = os.urandom(4)
    masked = bytes(b ^ mask_key[i % 4] for i, b in enumerate(data))
    frame = bytearray()
    frame.append(0x81)
    length = len(data)
    if length < 126:
        frame.append(0x80 | length)
    elif length < 65536:
        frame.append(0x80 | 126)
        frame.extend(struct.pack(">H", length))
    else:
        frame.append(0x80 | 127)
        frame.extend(struct.pack(">Q", length))
    frame.extend(mask_key)
    frame.extend(masked)
    return bytes(frame)


def ws_close_frame():
    mask_key = os.urandom(4)
    payload = struct.pack(">H", 1000)
    masked = bytes(b ^ mask_key[i % 4] for i, b in enumerate(payload))
    frame = bytearray([0x88, 0x80 | len(payload)])
    frame.extend(mask_key)
    frame.extend(masked)
    return bytes(frame)


def ws_pong_frame(payload_data):
    """Build a masked pong frame echoing the ping payload."""
    mask_key = os.urandom(4)
    masked = bytes(b ^ mask_key[i % 4] for i, b in enumerate(payload_data))
    frame = bytearray([0x8A])  # FIN + pong opcode
    length = len(payload_data)
    if length < 126:
        frame.append(0x80 | length)
    else:
        frame.append(0x80 | 126)
        frame.extend(struct.pack(">H", length))
    frame.extend(mask_key)
    frame.extend(masked)
    return bytes(frame)


def drain_rx(sock, duration=0.3):
    """Read data, auto-respond to websocket pings with pongs."""
    sock.setblocking(False)
    collected = b""
    deadline = time.monotonic() + duration
    while time.monotonic() < deadline:
        try:
            data = sock.recv(4096)
            if not data:
                break
            collected += data
            # Respond to ping frames (opcode 0x9)
            pos = 0
            while pos < len(data) - 1:
                opcode = data[pos] & 0x0F
                if opcode == 0x9:  # ping
                    plen = data[pos + 1] & 0x7F
                    payload_start = pos + 2
                    if plen == 126 and pos + 4 <= len(data):
                        plen = struct.unpack(">H", data[pos+2:pos+4])[0]
                        payload_start = pos + 4
                    if payload_start + plen <= len(data):
                        try:
                            sock.setblocking(True)
                            sock.sendall(ws_pong_frame(
                                data[payload_start:payload_start + plen]))
                            sock.setblocking(False)
                        except OSError:
                            pass
                    pos = payload_start + plen
                else:
                    flen = data[pos + 1] & 0x7F if pos + 1 < len(data) else 0
                    hdr = 2
                    if flen == 126:
                        hdr = 4
                    elif flen == 127:
                        hdr = 10
                    if flen >= 126 and pos + hdr <= len(data):
                        if flen == 126:
                            flen = struct.unpack(">H", data[pos+2:pos+4])[0]
                    pos += hdr + flen
                    if pos <= 0:
                        break
        except BlockingIOError:
            time.sleep(0.01)
    sock.setblocking(True)
    return collected


def ws_send_and_collect(host, port, command, collect_time=3.0, timeout=5.0):
    """Open a fresh websocket, send one command, collect response text."""
    try:
        sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        sock.settimeout(timeout)
        sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        sock.connect((host, port))

        if not ws_handshake(sock, host, port):
            sock.close()
            return None

        sock.sendall(ws_frame(command))
        raw = drain_rx(sock, collect_time)

        try:
            sock.sendall(ws_close_frame())
            drain_rx(sock, 0.2)
        except OSError:
            pass
        sock.close()

        # Extract text from websocket frames (skip frame headers)
        # Simple approach: decode as UTF-8, ignore framing bytes
        text = raw.decode("utf-8", errors="replace")
        return text

    except Exception as e:
        try:
            sock.close()
        except Exception:
            pass
        return None


def get_spi_timeouts(host, port):
    """Query $I and parse [SPI TIMEOUTS:N]."""
    text = ws_send_and_collect(host, port, "$I\n", collect_time=2.0)
    if text is None:
        return None

    m = re.search(r"SPI TIMEOUTS:(\d+)", text)
    if m:
        return int(m.group(1))
    return None


# ---------------------------------------------------------------------------
# Burst cycle
# ---------------------------------------------------------------------------

def raw_burst_cycle(host, port, cycle, sd_file=None, timeout=5.0):
    try:
        sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        sock.settimeout(timeout)
        sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        sock.connect((host, port))

        if not ws_handshake(sock, host, port):
            sock.close()
            return False

        commands = ["$$\n", "$#\n", "$I\n", "$G\n", "?\n",
                    "$$\n", "$#\n", "?\n"]

        if sd_file:
            # $F<=file reads from SD card and streams content over
            # network — exercises SPI (SD read) + websocket TX
            # simultaneously without executing any gcode.
            commands.append(f"$F<={sd_file}\n")

        for cmd in commands:
            sock.sendall(ws_frame(cmd))
            time.sleep(0.002)

        # Longer drain if reading SD file (more data coming back)
        drain_rx(sock, 2.0 if sd_file else 1.0)

        try:
            sock.sendall(ws_close_frame())
            drain_rx(sock, 0.2)
        except OSError:
            pass

        sock.close()
        return True

    except (OSError, socket.timeout) as e:
        try:
            sock.close()
        except Exception:
            pass
        return False


# ---------------------------------------------------------------------------
# Health checks
# ---------------------------------------------------------------------------

def ping_ok(host, timeout=2.0):
    try:
        r = subprocess.run(
            ["ping", "-c", "1", "-W", str(int(timeout)), host],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
            timeout=timeout + 1,
        )
        return r.returncode == 0
    except (subprocess.TimeoutExpired, FileNotFoundError):
        return False


def health_check(host, port, cycle):
    """Ping + SPI timeout counter.  Returns (alive, spi_count)."""
    time.sleep(0.3)

    if not ping_ok(host):
        print(f"\n*** PING FAILED after {cycle} cycles ***")
        return False, None

    spi = get_spi_timeouts(host, port)
    status = "ping: alive"
    if spi is not None:
        status += f" | SPI TIMEOUTS: {spi}"
        if spi > 0:
            status += " !!!"
    else:
        status += " | SPI TIMEOUTS: (read failed)"

    print(f"  {status}")
    return True, spi


# ---------------------------------------------------------------------------
# Main
# ---------------------------------------------------------------------------

def main():
    parser = argparse.ArgumentParser(
        description="grblHAL network stress test with SPI timeout monitoring"
    )
    parser.add_argument("host", help="Controller IP address")
    parser.add_argument("--port", type=int, default=81,
                        help="WebSocket port (default: 81)")
    parser.add_argument("--cycles", type=int, default=30,
                        help="Number of connect/burst/disconnect cycles")
    parser.add_argument("--pause", type=float, default=0.5,
                        help="Seconds between cycles (default: 0.5)")
    parser.add_argument("--check-every", type=int, default=5,
                        help="Health check every N cycles (default: 5)")
    parser.add_argument("--sd-file", type=str, default=None,
                        help="SD card file to start+abort each cycle")
    parser.add_argument("--raw", action="store_true",
                        help="Use raw TCP with TCP_NODELAY (recommended)")
    args = parser.parse_args()

    print(f"Target:   ws://{args.host}:{args.port}/")
    print(f"Mode:     {'raw TCP (TCP_NODELAY)' if args.raw else 'raw TCP'}")
    print(f"Cycles:   {args.cycles}")
    if args.sd_file:
        print(f"SD file:  {args.sd_file}")
    print()

    # Pre-flight
    if not ping_ok(args.host):
        print(f"ERROR: Cannot ping {args.host}")
        sys.exit(1)
    print("Ping OK")

    # Baseline SPI timeout counter
    baseline_spi = get_spi_timeouts(args.host, args.port)
    if baseline_spi is not None:
        print(f"SPI TIMEOUTS baseline: {baseline_spi}")
        if baseline_spi > 0:
            print(f"  WARNING: already non-zero before test!")
    else:
        print("SPI TIMEOUTS: could not read (is firmware updated?)")
    print()

    dead = False
    max_spi = baseline_spi or 0
    spi_first_nonzero = None

    for cycle in range(1, args.cycles + 1):
        label = "raw" if args.raw else "ws"
        if args.sd_file:
            label += "+SD"
        print(f"[{cycle}/{args.cycles}] {label}: burst ...",
              end="", flush=True)

        ok = raw_burst_cycle(args.host, args.port, cycle,
                             sd_file=args.sd_file)
        if ok:
            print(" ok")
        else:
            print(" FAIL")

        if cycle % args.check_every == 0 or not ok:
            alive, spi = health_check(args.host, args.port, cycle)
            if not alive:
                dead = True
                break
            if spi is not None:
                if spi > max_spi:
                    max_spi = spi
                if spi > 0 and spi_first_nonzero is None:
                    spi_first_nonzero = cycle

        time.sleep(args.pause)

    # Final check
    print()
    if not dead:
        print("All cycles complete -- final verification ...")
        time.sleep(1)

        if not ping_ok(args.host):
            print("Controller died after all cycles!")
            dead = True
        else:
            final_spi = get_spi_timeouts(args.host, args.port)
            if final_spi is not None:
                print(f"  SPI TIMEOUTS: {final_spi}")
                if final_spi > max_spi:
                    max_spi = final_spi

            # Final $$ test
            text = ws_send_and_collect(args.host, args.port, "$$\n",
                                       collect_time=5.0)
            if text and "$" in text:
                lines = [l for l in text.split("\n")
                         if l.strip() and "$" in l]
                print(f"  $$: got ~{len(lines)} settings")
            elif text:
                print(f"  $$: got response ({len(text)} bytes)")
            else:
                print("  $$: NO RESPONSE")
                dead = True

    # Summary
    print()
    print("=" * 60)
    if dead:
        print("FAIL -- controller is dead or degraded")
    else:
        print("PASS -- controller survived all cycles")

    print(f"  SPI TIMEOUTS: baseline={baseline_spi} max={max_spi}", end="")
    if spi_first_nonzero:
        print(f" (first non-zero at cycle {spi_first_nonzero})")
    elif max_spi == 0:
        print(" (always zero -- SPI is clean)")
    else:
        print()

    print("=" * 60)
    sys.exit(1 if dead else 0)


if __name__ == "__main__":
    main()
