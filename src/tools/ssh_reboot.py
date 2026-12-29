"""Send 'reboot' over SSH (connection is expected to drop)."""
import sys
import time

import paramiko

host, user, password = sys.argv[1], sys.argv[2], sys.argv[3]
try:
    c = paramiko.SSHClient()
    c.set_missing_host_key_policy(paramiko.AutoAddPolicy())
    c.connect(host, 22, username=user, password=password, look_for_keys=False, allow_agent=False,
              timeout=10, auth_timeout=10, banner_timeout=10)
    ch = c.get_transport().open_session()
    ch.exec_command("reboot")
    time.sleep(1.5)
    c.close()
except Exception as e:
    print("reboot request sent (connection closed: %s)" % type(e).__name__)
print("reboot requested")
