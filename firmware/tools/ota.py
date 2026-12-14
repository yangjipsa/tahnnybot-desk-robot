#!/usr/bin/env python3
"""Send the TahnnyBot main app over Wi-Fi (no USB). Python 3 standard library only; the computer must be on the
same Wi-Fi as the robot.

    python3 tools/ota.py                        # newest build/xiao_face.bin, finds the robot by mDNS
    python3 tools/ota.py path/to/xiao_face.bin  # a given file
    python3 tools/ota.py --gh                   # download xiao_face.bin from the GitHub release "fw-latest" (needs gh)
    python3 tools/ota.py --host tahnnybot-xxxx  # pick the robot when several are on the network

Flow: main app (/status app=main) -> POST /updater -> the robot reboots into the updater (factory partition)
-> POST /ota with the file -> the updater writes ota_0 and boots it -> wait for the new version.
If the new app resets within 30 s of booting, the bootloader rolls back to the updater: run this again with a fix.
"""
import argparse
import json
import os
import re
import subprocess
import sys
import tempfile
import time
import urllib.request

HERE = os.path.dirname(os.path.abspath(__file__))
DEFAULT_BIN = os.path.join(HERE, "..", "build", "xiao_face.bin")


def find_hosts(seconds=4):
    """mDNS browse for _tahnny._tcp (macOS dns-sd). Returns instance names = host names."""
    try:
        p = subprocess.Popen(["dns-sd", "-B", "_tahnny._tcp", "local"], stdout=subprocess.PIPE, text=True)
    except FileNotFoundError:
        return []
    time.sleep(seconds)
    p.terminate()
    out = p.communicate()[0]
    return sorted(set(re.findall(r"_tahnny\._tcp\.\s+(tahnnybot-[0-9a-f]{4})", out)))


def addr(host):
    """tahnnybot-xxxx -> tahnnybot-xxxx.local ; an IPv4 address is used as it is (--host 192.168.x.y: for networks
    whose DNS answers every .local name with a public address, seen 2026-11-21)."""
    return host if re.fullmatch(r"\d+\.\d+\.\d+\.\d+", host) else host + ".local"


def status(host, timeout=3):
    try:
        with urllib.request.urlopen(f"http://{addr(host)}/status", timeout=timeout) as r:
            return json.loads(r.read().decode())
    except Exception:
        return None


def post(host, path, data=b"", timeout=10):
    req = urllib.request.Request(f"http://{addr(host)}{path}", data=data, method="POST",
                                 headers={"Content-Type": "application/octet-stream"})
    with urllib.request.urlopen(req, timeout=timeout) as r:
        return r.read().decode(errors="replace")


def wait_for(host, app, seconds):
    t0 = time.time()
    while time.time() - t0 < seconds:
        s = status(host)
        if s and s.get("app") == app:
            return s
        time.sleep(1.5)
    return None


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("bin", nargs="?", default=DEFAULT_BIN)
    ap.add_argument("--host", help="tahnnybot-xxxx (without .local)")
    ap.add_argument("--gh", action="store_true", help="download xiao_face.bin from GitHub release fw-latest")
    a = ap.parse_args()

    path = a.bin
    if a.gh:
        d = tempfile.mkdtemp(prefix="tahnny_ota_")
        subprocess.run(["gh", "release", "download", "fw-latest", "-R", os.environ.get("TAHNNY_REPO", "yangjipsa/tahnnybot-desk-robot"),
                        "-p", "xiao_face.bin", "-D", d], check=True)
        path = os.path.join(d, "xiao_face.bin")
    data = open(path, "rb").read()
    print(f"file: {path} ({len(data) / 1048576:.2f} MB)")

    host = a.host
    if not host:
        hosts = find_hosts()
        if not hosts:
            sys.exit("no TahnnyBot found on this Wi-Fi (same network? robot on?). Try --host tahnnybot-xxxx")
        if len(hosts) > 1:
            sys.exit(f"several robots: {', '.join(hosts)} - choose one with --host")
        host = hosts[0]
    host = host.removesuffix(".local")

    s = status(host)
    if not s:
        sys.exit(f"{addr(host)} does not answer")
    print(f"{host}: {s.get('app')} {s.get('version') or s.get('main_version', '')}")
    if s.get("app") == "main":
        print("asking the robot to enter the updater...")
        post(host, "/updater")
        time.sleep(3)
        s = wait_for(host, "updater", 60)
        if not s:
            sys.exit("the updater did not come up within 60 s")
        print(f"updater ready ({s.get('reason')})")

    print("uploading (about 30-90 s)...")
    t0 = time.time()
    try:
        print(" ", post(host, "/ota", data, timeout=300))
    except urllib.error.HTTPError as e:
        sys.exit(f"upload refused: {e.read().decode(errors='replace')}")
    print(f"sent in {time.time() - t0:.0f} s, waiting for the new app...")
    time.sleep(5)
    s = wait_for(host, "main", 90)
    if not s:
        sys.exit("the main app did not answer within 90 s (if it keeps resetting it rolls back to the updater)")
    print(f"done: {host} runs {s.get('version')} (built {s.get('built')})")


if __name__ == "__main__":
    main()
