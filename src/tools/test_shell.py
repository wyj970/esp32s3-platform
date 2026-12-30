"""Shell regression test (paramiko exec + interactive checks)."""
import sys, time, socket
import paramiko

HOST = sys.argv[1] if len(sys.argv) > 1 else "192.168.1.50"
USER = "admin"
PASS = "esp32s3"

def ex(cmd):
    t = paramiko.Transport((HOST, 22)); t.connect(username=USER, password=PASS)
    ch = t.open_session(); ch.settimeout(5); ch.exec_command(cmd)
    out = b""
    while True:
        d = ch.recv(4096)
        if not d: break
        out += d
    rc = ch.recv_exit_status()
    t.close()
    return rc, out.decode(errors="replace")

CASES = [
    ("echo hi | grep hi", "hi"),
    ("export X=42;echo $X", "42"),
    ("wc -l /etc/passwd", "2 "),
    ("cat /etc/os-release", "Debian"),
    ("find /et* -name passwd", "/etc/passwd"),
    ("df -h", "storage"),
    ("free -h", "Mem:"),
    ("top", "%Cpu(s)"),
    ("ls --color=never -l --full-time -a /", "storage"),
]
ok = True
for cmd, needle in CASES:
    rc, out = ex(cmd)
    good = (rc == 0 and needle in out)
    print(("PASS" if good else "FAIL"), rc, cmd, "=>", out[:80].replace("\n", "\\n"))
    ok = ok and good
sys.exit(0 if ok else 1)
