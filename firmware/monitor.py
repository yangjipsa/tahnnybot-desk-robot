#!/usr/bin/env python3
"""Non-interactive serial reader: python monitor.py [port] [seconds]  (for scripted/Claude use)."""
import sys, time, glob, serial  # pyserial ships with the ESP-IDF python env

port = sys.argv[1] if len(sys.argv) > 1 and sys.argv[1] else (glob.glob("/dev/cu.usbmodem*") or [None])[0]
secs = float(sys.argv[2]) if len(sys.argv) > 2 else 10
if not port:
    sys.exit("no /dev/cu.usbmodem* port found")
with serial.Serial(port, 115200, timeout=0.5) as s:
    end = time.time() + secs
    while time.time() < end:
        line = s.readline()
        if line:
            print(line.decode(errors="replace").rstrip(), flush=True)
