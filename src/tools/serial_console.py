"""Interactive serial console helper.

Usage: python tools/serial_console.py <port> <boot_wait_s> <cmd> [<cmd> ...]
Opens the port (resets the chip on USB-Serial/JTAG), waits, sends each command
followed by CR, waits a bit, prints everything received.
"""
import sys
import time

import serial

port = sys.argv[1] if len(sys.argv) > 1 else "COMx"
wait_s = float(sys.argv[2]) if len(sys.argv) > 2 else 5.0
cmds = sys.argv[3:]

s = serial.Serial(port, 115200, timeout=0.1)
start = time.time()


def pump(duration, label=""):
    end = time.time() + duration
    buf = b""
    while time.time() < end:
        try:
            chunk = s.read(4096)
        except Exception as exc:  # noqa
            print("read error:", exc)
            break
        if chunk:
            buf += chunk
    if label:
        print("\n===== %s ===== " % label, flush=True)
    sys.stdout.write(buf.decode("utf-8", "replace"))
    sys.stdout.flush()
    return buf


pump(wait_s, "boot")
for c in cmds:
    s.write(c.encode() + b"\r")
    time.sleep(0.2)
    pump(1.5, "> " + c)
s.close()
