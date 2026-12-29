"""Reliable full-flash backup over USB-Serial/JTAG.

Reads the whole flash in small, individually MD5-verified chunks and
reconnects whenever a chunk fails. Usage:
    python tools/backup_flash.py <port> <size_hex> <out_file> [baud]
"""
import os
import sys
import time

import esptool.cmds as cmds

port = sys.argv[1] if len(sys.argv) > 1 else "COMx"
size = int(sys.argv[2], 0) if len(sys.argv) > 2 else 0x1000000
out_path = sys.argv[3] if len(sys.argv) > 3 else "backups/flash.bin"
baud = int(sys.argv[4]) if len(sys.argv) > 4 else 460800
chunk = 0x8000


def connect(attempts=12):
    esp = cmds.detect_chip(
        port=port, baud=baud, connect_mode="default_reset", connect_attempts=attempts
    )
    if not esp.IS_STUB:
        esp = esp.run_stub()
    return esp


def main():
    os.makedirs(os.path.dirname(os.path.abspath(out_path)), exist_ok=True)
    off = 0
    if os.path.exists(out_path):
        cur = os.path.getsize(out_path)
        off = (cur // chunk) * chunk
        if cur != off:
            with open(out_path, "r+b") as rf:
                rf.truncate(off)
        print("resume at 0x%06x" % off, flush=True)
    esp = connect()
    with open(out_path, "ab" if off else "wb") as f:
        while off < size:
            n = min(chunk, size - off)
            for attempt in range(1, 9):
                try:
                    data = esp.read_flash(off, n)
                    if len(data) != n:
                        raise RuntimeError("short read %d/%d" % (len(data), n))
                    break
                except Exception as exc:  # reconnect and retry this chunk
                    print(
                        "chunk 0x%06x attempt %d failed: %s" % (off, attempt, exc),
                        flush=True,
                    )
                    time.sleep(1.0)
                    try:
                        esp._port.close()
                    except Exception:
                        pass
                    time.sleep(0.5)
                    esp = connect()
            else:
                raise SystemExit("giving up at 0x%06x" % off)
            f.write(data)
            f.flush()
            off += n
            if (off % (256 * 1024)) == 0 or off == size:
                print(
                    "progress %d/%d (%.1f%%)"
                    % (off, size, off * 100.0 / size),
                    flush=True,
                )
    print("done: %s (%d bytes)" % (out_path, os.path.getsize(out_path)))


if __name__ == "__main__":
    main()
