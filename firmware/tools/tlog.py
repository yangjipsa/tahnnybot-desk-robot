#!/usr/bin/env python3
"""TahnnyBot console over Wi-Fi (no USB). Python 3 standard library only; same Wi-Fi as the robot.

    python3 tools/tlog.py                      # follow the log (Ctrl+C to stop)
    python3 tools/tlog.py -g expr              # only lines containing "expr"
    python3 tools/tlog.py -c "EXPR thr 0.5"    # send one command (same as "@EXPR thr 0.5" over USB), then follow
    python3 tools/tlog.py --host tahnnybot-7610

While following, type a command and press Enter to send it (e.g. SND beep, TRACK off, EXPR thr 0.6).
"""
import argparse
import os
import select
import sys
import time
import urllib.request

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from ota import addr, find_hosts, post  # noqa: E402


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--host")
    ap.add_argument("-c", "--cmd", action="append", default=[])
    ap.add_argument("-g", "--grep")
    a = ap.parse_args()
    host = a.host
    if not host:
        hosts = find_hosts()
        if len(hosts) != 1:
            sys.exit(f"robots found: {hosts or 'none'} - use --host tahnnybot-xxxx")
        host = hosts[0]
    host = host.removesuffix(".local")
    for c in a.cmd:
        post(host, "/cmd", c.encode())
    print(f"--- {addr(host)} log (type a command + Enter to send, Ctrl+C to quit) ---")
    nxt, first = None, True
    while True:
        try:
            url = f"http://{addr(host)}/log" + ("" if nxt is None else f"?from={nxt}")
            with urllib.request.urlopen(url, timeout=5) as r:
                text = r.read().decode(errors="replace")
                nxt = r.headers.get("X-Next")
            if first:  # start with the last ~40 lines
                text = "\n".join(text.splitlines()[-40:]) + "\n"
                first = False
            for line in text.splitlines():
                if not a.grep or a.grep in line:
                    print(line)
        except Exception as e:
            print(f"--- waiting for {host} ({type(e).__name__}) ---")
            time.sleep(2)
        if select.select([sys.stdin], [], [], 1.0)[0]:
            line = sys.stdin.readline().strip()
            if line:
                try:
                    post(host, "/cmd", line.lstrip("@").encode())
                except Exception as e:
                    print(f"--- send failed: {e} ---")


if __name__ == "__main__":
    try:
        main()
    except KeyboardInterrupt:
        pass
