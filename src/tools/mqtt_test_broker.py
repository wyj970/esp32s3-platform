"""Minimal MQTT 3.1.1 test broker (QoS0/1 publish, ping, connect) for lab testing.

Usage: python tools/mqtt_test_broker.py [port] [logfile]
Logs CONNECT / PUBLISH / SUBSCRIBE to logfile and stdout.
"""
import datetime
import socket
import struct
import sys
import threading

PORT = int(sys.argv[1]) if len(sys.argv) > 1 else 1883
LOGFILE = sys.argv[2] if len(sys.argv) > 2 else "mqtt_broker.log"


def log(msg):
    line = "%s %s" % (datetime.datetime.now().strftime("%H:%M:%S"), msg)
    print(line, flush=True)
    try:
        with open(LOGFILE, "a", encoding="utf-8") as f:
            f.write(line + "\n")
    except Exception:
        pass


def recv_exact(c, n):
    buf = b""
    while len(buf) < n:
        chunk = c.recv(n - len(buf))
        if not chunk:
            return None
        buf += chunk
    return buf


def handle(c, addr):
    try:
        while True:
            b0 = recv_exact(c, 1)
            if not b0:
                break
            ptype = b0[0] >> 4
            mult = 1
            rl = 0
            while True:
                b = recv_exact(c, 1)
                if not b:
                    return
                rl += (b[0] & 0x7F) * mult
                if not (b[0] & 0x80):
                    break
                mult *= 128
            payload = recv_exact(c, rl) if rl else b""
            if payload is None:
                break
            if ptype == 1:  # CONNECT
                try:
                    i = 2 + struct.unpack(">H", payload[:2])[0] + 1 + 1 + 2
                    clen = struct.unpack(">H", payload[i : i + 2])[0]
                    cid = payload[i + 2 : i + 2 + clen].decode("utf-8", "replace")
                except Exception:
                    cid = "?"
                log("CONNECT from %s client=%s" % (addr[0], cid))
                c.sendall(b"\x20\x02\x00\x00")  # CONNACK ok
            elif ptype == 3:  # PUBLISH
                qos = (b0[0] >> 1) & 3
                tlen = struct.unpack(">H", payload[:2])[0]
                topic = payload[2 : 2 + tlen].decode("utf-8", "replace")
                rest = payload[2 + tlen :]
                if qos > 0:
                    pid = rest[:2]
                    data = rest[2:]
                    if qos == 1:
                        c.sendall(b"\x40\x02" + pid)  # PUBACK
                else:
                    data = rest
                log("PUBLISH topic=%s payload=%r qos=%d" % (topic, data.decode("utf-8", "replace"), qos))
            elif ptype == 6:  # PUBREL -> PUBCOMP
                c.sendall(b"\x70\x02" + payload[:2])
            elif ptype == 8:  # SUBSCRIBE -> SUBACK
                pid = payload[:2]
                c.sendall(b"\x90\x03" + pid + b"\x00")
                log("SUBSCRIBE")
            elif ptype == 12:  # PINGREQ -> PINGRESP
                c.sendall(b"\xD0\x00")
            elif ptype == 14:  # DISCONNECT
                break
    except Exception as e:
        log("client %s error: %s" % (addr[0], e))
    finally:
        try:
            c.close()
        except Exception:
            pass


def main():
    s = socket.socket()
    s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    s.bind(("0.0.0.0", PORT))
    s.listen(8)
    log("MQTT test broker listening on 0.0.0.0:%d" % PORT)
    while True:
        c, addr = s.accept()
        threading.Thread(target=handle, args=(c, addr), daemon=True).start()


if __name__ == "__main__":
    main()
