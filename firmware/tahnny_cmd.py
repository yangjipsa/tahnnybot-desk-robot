"""Send one host command to the TahnnyBot firmware over USB and print its log for a few seconds.

    python tahnny_cmd.py COM5 "@TRACK"            (Windows)    status of the servo face tracking
    python3 tahnny_cmd.py /dev/cu.usbmodemXXXX "@TRACK yaw -1"  (Mac)
Thonny: set PORT and CMD below, press F5. Needs pyserial. Lines starting with "@JPG"/"@PHOTO" (preview images) are hidden.
Commands: @TRACK on | off | center | yaw -1 | yaw 1 | pitch -1 | pitch 1 | gain 0.25
"""
import sys
import time

PORT = "COM5"
CMD = "@TRACK"
SECONDS = 4


def main():
    import serial
    port = sys.argv[1] if len(sys.argv) > 1 else PORT
    cmd = sys.argv[2] if len(sys.argv) > 2 else CMD
    with serial.Serial(port, 115200, timeout=0.2) as s:
        time.sleep(0.5)
        if cmd:
            s.write((cmd.strip() + "\n").encode())
        end = time.time() + SECONDS
        buf = b""
        while time.time() < end:
            buf += s.read(4096)
            *lines, buf = buf.split(b"\n")
            for raw in lines:
                line = raw.decode(errors="replace").rstrip()
                if line and not line.startswith(("@JPG", "@PHOTO")) and len(line) < 300:
                    print(line)


if __name__ == "__main__":
    main()
