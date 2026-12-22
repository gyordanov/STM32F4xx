#!/usr/bin/env python3
"""
test_http_transfer.py -- time and verify HTTP transfers to the controller's SD card.

HTTP only: needs neither the sender nor a websocket, so it runs on both the
lwIP build (env:flexi) and the hardware sockets build (env:flexi_sockets).
Run it only while the machine is idle.

  1. uploads random data to /www, downloads it, compares every byte, deletes it
  2. loads the sender page over several connections at once, as a browser does

Usage:
    python3 test_http_transfer.py 192.168.1.112
    python3 test_http_transfer.py 192.168.1.112 --size-kb 2048 --rounds 5
"""

import argparse
import http.client
import os
import sys
import threading
import time


def request(args, method, path, body=None, headers=None):
    conn = http.client.HTTPConnection(args.host, args.port, timeout=args.timeout)
    try:
        conn.request(method, path, body, dict(headers or {}, Connection="close"))
        resp = conn.getresponse()
        return resp.status, resp.read()
    finally:
        conn.close()


def upload(args, name, data):
    boundary = "----transfer" + os.urandom(8).hex()
    body = (f'--{boundary}\r\nContent-Disposition: form-data; name="path"\r\n\r\n/www\r\n'
            f'--{boundary}\r\nContent-Disposition: form-data; name="file"; filename="{name}"\r\n'
            f'Content-Type: application/octet-stream\r\n\r\n').encode() + data + f'\r\n--{boundary}--\r\n'.encode()
    return request(args, "POST", "/sdfiles", body,
                   {"Content-Type": f"multipart/form-data; boundary={boundary}"})[0]


def round_trip(args, n):
    name = f"xfer-{os.urandom(3).hex()}.bin"
    data = os.urandom(args.size_kb * 1024)
    ok, up, down = False, 0.0, 0.0
    try:
        t = time.monotonic()
        status = upload(args, name, data)
        up = args.size_kb / (time.monotonic() - t)
        if status != 200:
            print(f"[{n}] upload: HTTP {status}")
        else:
            t = time.monotonic()
            status, got = request(args, "GET", "/" + name)
            down = args.size_kb / (time.monotonic() - t)
            ok = status == 200 and got == data
            if ok:
                print(f"[{n}] upload {up:7.1f} KB/s   download {down:7.1f} KB/s   identical")
            else:
                same = next((i for i, (a, b) in enumerate(zip(data, got)) if a != b), min(len(data), len(got)))
                print(f"[{n}] MISMATCH: HTTP {status}, {len(got)} of {len(data)} bytes, first difference at {same}")
    except (OSError, http.client.HTTPException) as e:
        print(f"[{n}] FAILED: {type(e).__name__}: {e}")
    finally:
        try:
            status = request(args, "GET", f"/sdfiles?action=delete&filename=/www/{name}")[0]
            if status != 200:
                print(f"    /www/{name} may still be on the card: delete gave HTTP {status}")
        except (OSError, http.client.HTTPException) as e:
            print(f"    /www/{name} may still be on the card: {e}")
    return ok, up, down


def parallel_page(args):
    status, page = request(args, "GET", args.page)
    if status != 200:
        print(f"page {args.page}: HTTP {status}")
        return False
    results, retries, lock = [], [0], threading.Lock()

    def load():
        good = False
        for _ in range(20):
            try:
                good = request(args, "GET", args.page) == (200, page)
                break
            except (OSError, http.client.HTTPException):
                with lock:
                    retries[0] += 1
                time.sleep(0.25)
        with lock:
            results.append(good)

    t = time.monotonic()
    threads = [threading.Thread(target=load) for _ in range(args.parallel)]
    for th in threads:
        th.start()
    for th in threads:
        th.join()
    print(f"page {args.page} ({len(page)} bytes) x {args.parallel} at once: {sum(results)} identical, "
          f"{retries[0]} retries, {time.monotonic() - t:.1f} s")
    return all(results)


def main():
    p = argparse.ArgumentParser(description="Time and verify HTTP transfers to the controller")
    p.add_argument("host")
    p.add_argument("--port", type=int, default=80)
    p.add_argument("--size-kb", type=int, default=1024)
    p.add_argument("--rounds", type=int, default=3)
    p.add_argument("--parallel", type=int, default=6, help="connections at once in the page test")
    p.add_argument("--page", default="/")
    p.add_argument("--timeout", type=float, default=60)
    args = p.parse_args()

    runs = [round_trip(args, n) for n in range(1, args.rounds + 1)]
    good = [r for r in runs if r[0]]
    if good:
        print(f"average: upload {sum(r[1] for r in good) / len(good):.1f} KB/s, "
              f"download {sum(r[2] for r in good) / len(good):.1f} KB/s")
    try:
        page_ok = parallel_page(args)
    except (OSError, http.client.HTTPException) as e:
        print(f"page test FAILED: {type(e).__name__}: {e}")
        page_ok = False
    passed = len(good) == len(runs) and page_ok
    print("PASS" if passed else "FAIL")
    sys.exit(0 if passed else 1)


if __name__ == "__main__":
    main()
