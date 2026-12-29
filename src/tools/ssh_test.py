"""SSH-2 server smoke test using paramiko.

Usage: python tools/ssh_test.py <host> <user> <password> [expected_fp_b64]
"""
import base64
import hashlib
import sys
import time

import paramiko

host = sys.argv[1]
user = sys.argv[2]
password = sys.argv[3]
expected_fp = sys.argv[4] if len(sys.argv) > 4 else None


def make_client():
    c = paramiko.SSHClient()
    c.set_missing_host_key_policy(paramiko.AutoAddPolicy())
    c.connect(
        host,
        port=22,
        username=user,
        password=password,
        look_for_keys=False,
        allow_agent=False,
        timeout=10,
        auth_timeout=10,
        banner_timeout=10,
    )
    return c


client = make_client()
t = client.get_transport()
print("remote_version:", t.remote_version)
print("host key type :", t.get_remote_server_key().get_name())
key = t.get_remote_server_key()
fp = "SHA256:" + base64.b64encode(hashlib.sha256(key.asbytes()).digest()).decode().rstrip("=")
print("server fp     :", fp)
if expected_fp:
    print("fingerprint match:", fp == expected_fp)
client.close()

for cmd in ["version", "svc list", "ssh status", "free", "df", "ls /storage"]:
    c = make_client()
    stdin, stdout, stderr = c.exec_command(cmd, timeout=10)
    out = stdout.read().decode("utf-8", "replace")
    err = stderr.read().decode("utf-8", "replace")
    rc = stdout.channel.recv_exit_status()
    print("\n### exec:", cmd, "rc=", rc)
    print((out + err).rstrip())
    c.close()

# interactive shell
client = make_client()
chan = client.invoke_shell(term="xterm", width=80, height=24)
time.sleep(0.8)


def read_all(wait=1.2):
    end = time.time() + wait
    buf = b""
    while time.time() < end:
        if chan.recv_ready():
            buf += chan.recv(65535)
        else:
            time.sleep(0.05)
    return buf.decode("utf-8", "replace")


print("\n### shell banner:")
print(read_all(1.0).rstrip())
for c in ["help", "version", "wifi status", "uptime"]:
    chan.send((c + "\r").encode())
    time.sleep(0.2)
    print("\n### shell >", c)
    print(read_all(1.0).rstrip())
chan.send(b"\x04")
print("\n### shell after Ctrl-D:")
print(read_all(1.0).rstrip())
print("exit_status_ready:", chan.exit_status_ready(), "exit status:", chan.recv_exit_status() if chan.exit_status_ready() else None)
client.close()
print("\nSSH TEST DONE")
