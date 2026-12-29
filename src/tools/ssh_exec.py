"""Run one or more shell commands over SSH (new connection per command).

Usage: python tools/ssh_exec.py <host> <user> <password> <cmd> [<cmd> ...]
"""
import sys

import paramiko

host, user, password = sys.argv[1], sys.argv[2], sys.argv[3]
for cmd in sys.argv[4:]:
    c = paramiko.SSHClient()
    c.set_missing_host_key_policy(paramiko.AutoAddPolicy())
    try:
        c.connect(host, 22, username=user, password=password, look_for_keys=False,
                  allow_agent=False, timeout=10, auth_timeout=10, banner_timeout=10)
        _, out, err = c.exec_command(cmd, timeout=60)
        o = out.read().decode("utf-8", "replace")
        e = err.read().decode("utf-8", "replace")
        rc = out.channel.recv_exit_status()
        print("$ %s   [rc=%d]" % (cmd, rc))
        if o.strip():
            print(o.rstrip())
        if e.strip():
            print("STDERR:", e.rstrip())
    finally:
        c.close()
