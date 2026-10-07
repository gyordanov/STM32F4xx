#!/usr/bin/env python3
"""
test_http_upload_crash.py — Reproduce FlexiHAL crash during HTTP file
uploads while websocket is connected.

Mimics:
  - GUSender connected via WebSocket (persistent, single connection)
  - Pendant signaling via HTTP POST/GET/DELETE to /sdfiles
  - All $I health checks go through the SAME persistent websocket

Usage:
    python3 test_http_upload_crash.py 192.168.1.112
    python3 test_http_upload_crash.py 192.168.1.112 --cycles 50 --poll-interval 1
"""

import argparse
import base64
import json
import os
import socket
import struct
import subprocess
import sys
import time
import re
import urllib.request
import urllib.error


# ---------------------------------------------------------------------------
# Raw WebSocket helpers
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
    frame = bytearray([0x81])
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
            # Scan for ping frames (opcode 0x89) and respond with pong
            # Simple scan: ping from server is unmasked, 2+ byte header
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
                        ping_payload = data[payload_start:payload_start + plen]
                        try:
                            sock.setblocking(True)
                            sock.sendall(ws_pong_frame(ping_payload))
                            sock.setblocking(False)
                        except OSError:
                            pass
                    pos = payload_start + plen
                else:
                    # Skip frame — estimate length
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
                        break  # safety
        except BlockingIOError:
            time.sleep(0.01)
    sock.setblocking(True)
    return collected


def ws_query(sock, command, collect_time=2.0):
    """Send a command on an existing websocket and collect the response."""
    try:
        # Drain any stale data first
        drain_rx(sock, 0.05)
        sock.sendall(ws_frame(command))
        raw = drain_rx(sock, collect_time)
        return raw.decode("utf-8", errors="replace")
    except Exception:
        return None


def parse_diagnostics(text):
    """Extract SPI TIMEOUTS and FREE MEMORY from $I output."""
    spi = None
    mem = None
    uptime = None
    if text:
        m = re.search(r"SPI TIMEOUTS:(\d+)", text)
        if m:
            spi = int(m.group(1))
        m = re.search(r"FREE MEMORY:(\d+)K", text)
        if m:
            mem = int(m.group(1))
        m = re.search(r"UPTIME:(.+?)\]", text)
        if m:
            uptime = m.group(1).strip()
    return spi, mem, uptime


# ---------------------------------------------------------------------------
# HTTP helpers
# ---------------------------------------------------------------------------

def http_get(host, path, timeout=5):
    try:
        url = f"http://{host}{path}"
        req = urllib.request.Request(url)
        req.add_header("Accept", "application/octet-stream")
        with urllib.request.urlopen(req, timeout=timeout) as resp:
            return resp.status, resp.read()
    except urllib.error.HTTPError as e:
        return e.code, e.read()
    except Exception as e:
        return None, str(e)


def http_post_multipart(host, path, form_fields, file_name, file_content,
                        timeout=5):
    boundary = f"----WebKitFormBoundary{os.urandom(8).hex()}"
    body = b""
    for name, value in form_fields.items():
        body += f"--{boundary}\r\n".encode()
        body += f'Content-Disposition: form-data; name="{name}"\r\n\r\n'.encode()
        body += f"{value}\r\n".encode()
    body += f"--{boundary}\r\n".encode()
    body += (f'Content-Disposition: form-data; name="file"; '
             f'filename="{file_name}"\r\n').encode()
    body += b"Content-Type: application/octet-stream\r\n\r\n"
    if isinstance(file_content, str):
        body += file_content.encode()
    else:
        body += file_content
    body += b"\r\n"
    body += f"--{boundary}--\r\n".encode()

    try:
        url = f"http://{host}{path}"
        req = urllib.request.Request(url, data=body, method="POST")
        req.add_header("Content-Type",
                        f"multipart/form-data; boundary={boundary}")
        with urllib.request.urlopen(req, timeout=timeout) as resp:
            return resp.status, resp.read()
    except urllib.error.HTTPError as e:
        return e.code, e.read()
    except Exception as e:
        return None, str(e)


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


# ---------------------------------------------------------------------------
# Main
# ---------------------------------------------------------------------------

def make_sdp_json(cycle):
    """JSON payload with \\r\\n in values (like pendant SDP answer)."""
    sdp = (
        f"v=0\r\n"
        f"o=- {cycle} 2 IN IP4 127.0.0.1\r\n"
        f"s=-\r\n"
        f"t=0 0\r\n"
        f"a=group:BUNDLE 0\r\n"
        f"a=extmap-allow-mixed\r\n"
        f"a=msid-semantic: WMS\r\n"
        f"m=application 9 UDP/DTLS/SCTP webrtc-datachannel\r\n"
        f"c=IN IP4 0.0.0.0\r\n"
        f"a=ice-ufrag:test{cycle}\r\n"
        f"a=ice-pwd:testpassword{cycle}\r\n"
        f"a=setup:active\r\n"
        f"a=mid:0\r\n"
        f"a=sctp-port:5000\r\n"
    )
    return json.dumps({"sdp-answer": sdp, "ts": int(time.time() * 1000)})


def main():
    parser = argparse.ArgumentParser(
        description="Reproduce FlexiHAL crash during HTTP upload + websocket"
    )
    parser.add_argument("host", help="Controller IP address")
    parser.add_argument("--ws-port", type=int, default=81)
    parser.add_argument("--cycles", type=int, default=30,
                        help="Number of upload+poll cycles (default: 30)")
    parser.add_argument("--poll-interval", type=float, default=2.0,
                        help="Seconds between cycles (default: 2.0)")
    parser.add_argument("--check-every", type=int, default=5)
    args = parser.parse_args()

    print(f"Target: {args.host} (ws port {args.ws_port})")
    print(f"Cycles: {args.cycles}")
    print(f"Pattern: POST upload + GET read + GET delete + WS status poll")
    print(f"         (all $I checks go through the SAME websocket)")
    print()

    if not ping_ok(args.host):
        print(f"ERROR: Cannot ping {args.host}")
        sys.exit(1)
    print("Ping OK")

    # Single persistent websocket (simulates GUSender)
    print("Opening persistent websocket (GUSender) ...")
    try:
        ws = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        ws.settimeout(5)
        ws.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        ws.connect((args.host, args.ws_port))
        if not ws_handshake(ws, args.host, args.ws_port):
            print("WebSocket handshake failed!")
            sys.exit(1)
        # Initial commands like GUSender
        for cmd in ["$$\n", "$G\n", "?\n"]:
            ws.sendall(ws_frame(cmd))
        drain_rx(ws, 1.0)
        print("WebSocket connected")
    except Exception as e:
        print(f"WebSocket failed: {e}")
        sys.exit(1)

    # Baseline diagnostics via the persistent websocket
    text = ws_query(ws, "$I\n")
    spi, mem, uptime = parse_diagnostics(text)
    print(f"Baseline: SPI={spi} MEM={mem}K UPTIME={uptime}")
    print()

    dead = False
    ws_dead = False
    test_file = "gusender-pendant-test.json"
    baseline_mem = mem

    for cycle in range(1, args.cycles + 1):
        print(f"[{cycle}/{args.cycles}] ", end="", flush=True)

        # 1. POST upload — JSON with \r\n in values
        payload = make_sdp_json(cycle)
        status, body = http_post_multipart(
            args.host, "/sdfiles",
            {"path": "/www"},
            test_file, payload
        )
        if status == 200:
            print(f"POST:ok ", end="", flush=True)
        elif status is None:
            print(f"POST:TIMEOUT ", end="", flush=True)
            dead = True
            break
        else:
            print(f"POST:{status} ", end="", flush=True)

        time.sleep(0.2)

        # 2. GET read back
        status, body = http_get(args.host, f"/{test_file}")
        if status == 200:
            print(f"GET:ok({len(body)}b) ", end="", flush=True)
        elif status is None:
            print(f"GET:TIMEOUT ", end="", flush=True)
            dead = True
            break
        else:
            print(f"GET:{status} ", end="", flush=True)

        # 3. GET delete
        status, body = http_get(
            args.host,
            f"/sdfiles?action=delete&filename=/www/{test_file}"
        )
        if status == 200:
            print(f"DEL:ok ", end="", flush=True)
        else:
            print(f"DEL:{status} ", end="", flush=True)

        # 4. Status poll over the persistent websocket
        if not ws_dead:
            try:
                ws.sendall(ws_frame("?\n"))
                resp = drain_rx(ws, 0.1)
                if resp:
                    print("WS:ok")
                else:
                    print("WS:ok(empty)")
            except Exception as e:
                print(f"WS:DEAD({e})")
                ws_dead = True
        else:
            print("WS:dead")

        # Periodic diagnostics via persistent websocket
        if cycle % args.check_every == 0:
            if not ping_ok(args.host):
                print(f"\n*** PING FAILED after {cycle} cycles ***")
                dead = True
                break

            if not ws_dead:
                text = ws_query(ws, "$I\n")
                spi, mem, uptime = parse_diagnostics(text)
                parts = [f"ping:alive"]
                if spi is not None:
                    parts.append(f"SPI:{spi}")
                if mem is not None:
                    parts.append(f"MEM:{mem}K")
                    if baseline_mem and mem < baseline_mem:
                        parts.append(f"(lost {baseline_mem - mem}K)")
                if uptime:
                    parts.append(f"UP:{uptime}")
                print(f"  {' | '.join(parts)}")
            else:
                print(f"  ping:alive | WS dead — cannot read diagnostics")

        time.sleep(args.poll_interval)

    # Cleanup
    try:
        ws.close()
    except Exception:
        pass

    # Final check
    print()
    if not dead:
        print("All cycles complete -- final check ...")
        time.sleep(1)
        if not ping_ok(args.host):
            dead = True
            print("Controller died!")
        else:
            # Open fresh websocket for final $I + $$
            try:
                s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
                s.settimeout(5)
                s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
                s.connect((args.host, args.ws_port))
                if ws_handshake(s, args.host, args.ws_port):
                    text = ws_query(s, "$I\n")
                    spi, mem, uptime = parse_diagnostics(text)
                    print(f"  SPI={spi} MEM={mem}K UPTIME={uptime}")

                    text = ws_query(s, "$$\n", collect_time=3.0)
                    if text and "$" in text:
                        lines = [l for l in text.split("\n") if "$" in l]
                        print(f"  $$: {len(lines)} settings")
                    else:
                        print("  $$: no response")
                        dead = True
                    s.close()
                else:
                    print("  Final websocket handshake failed")
                    s.close()
            except Exception as e:
                print(f"  Final check failed: {e}")

    print()
    print("=" * 60)
    if dead:
        print("FAIL -- controller network died")
    elif ws_dead:
        print("PARTIAL -- persistent websocket was killed but controller")
        print("           survived (TCP PCB eviction under pressure)")
    else:
        print("PASS -- controller and websocket survived all cycles")

    if baseline_mem and mem is not None and mem < baseline_mem:
        print(f"  Memory: {baseline_mem}K -> {mem}K "
              f"(leaked {baseline_mem - mem}K)")

    print("=" * 60)
    sys.exit(1 if dead else 0)


if __name__ == "__main__":
    main()
