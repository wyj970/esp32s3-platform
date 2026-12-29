"""espman - Windows/LAN management CLI for esp32s3-platform.

Uses the device's HTTP API (port 80). Pure standard library.

Examples:
  python tools/espman.py --host 192.168.1.50 status
  python tools/espman.py --host 192.168.1.50 store
  python tools/espman.py --host 192.168.1.50 update
  python tools/espman.py --host 192.168.1.50 install webpanel
  python tools/espman.py --host 192.168.1.50 remove webpanel
  python tools/espman.py --host 192.168.1.50 wifi MyWiFi your-wifi-password
  python tools/espman.py --host 192.168.1.50 raw /api/status
"""
import argparse
import json
import os
import sys
import urllib.parse
import urllib.request

DEFAULT_HOST = os.environ.get("ESPMAN_HOST", "192.168.1.50")


def req(base, path, method="GET", body=None, ctype=None, timeout=40):
    url = base + path
    data = body.encode("utf-8") if isinstance(body, str) else body
    r = urllib.request.Request(url, data=data, method=method)
    if ctype:
        r.add_header("Content-Type", ctype)
    with urllib.request.urlopen(r, timeout=timeout) as resp:
        raw = resp.read()
    try:
        return json.loads(raw.decode("utf-8"))
    except Exception:
        return raw.decode("utf-8", "replace")


def print_status(j):
    w = j.get("wifi", {})
    print("firmware :", j.get("version"))
    print("uptime   :", j.get("uptime"), "s   heap:", j.get("heap", 0) // 1024, "KB   ota:", j.get("ota", "?"))
    print("wifi     :", w.get("status"), "ip:", w.get("ip") or "-", "ssid:", w.get("ssid") or "-",
          "ap:", w.get("ap"), w.get("ap_ssid") or "")
    print("services :", " ".join("%s=%s" % (s["name"], "on" if s["running"] else "off")
                                for s in j.get("services", [])))


def req_raw(base, path, method="GET", body=None, ctype=None, timeout=120):
    url = base + path
    r = urllib.request.Request(url, data=body, method=method)
    if ctype:
        r.add_header("Content-Type", ctype)
    with urllib.request.urlopen(r, timeout=timeout) as resp:
        return resp.read()


def cmd_ls(base, path):
    j = req(base, "/api/fs/list?path=" + urllib.parse.quote(path, safe=""))
    if not isinstance(j, dict) or not j.get("ok"):
        print("error:", j)
        return
    for e in j.get("entries", []):
        if e.get("dir"):
            print("  <DIR>        %s/" % e["name"])
        else:
            print("  %10d     %s" % (e.get("size", 0), e["name"]))


def cmd_get(base, remote, local):
    data = req_raw(base, "/api/fs/download?path=" + urllib.parse.quote(remote, safe=""))
    if not local:
        local = os.path.basename(remote)
    with open(local, "wb") as f:
        f.write(data)
    print("saved %s (%d bytes)" % (local, len(data)))


def cmd_put(base, local, remote):
    with open(local, "rb") as f:
        data = f.read()
    if not remote:
        remote = "/storage/" + os.path.basename(local)
    if remote.endswith("/"):
        remote += os.path.basename(local)
    url = base + "/api/fs/upload?path=" + urllib.parse.quote(remote, safe="")
    r = urllib.request.Request(url, data=data, method="POST")
    r.add_header("Content-Type", "application/octet-stream")
    with urllib.request.urlopen(r, timeout=120) as resp:
        raw = resp.read().decode("utf-8", "replace")
    try:
        j = json.loads(raw)
    except Exception:
        j = raw
    print(j if not isinstance(j, dict) or not j.get("ok") else "uploaded %s -> %s (%d bytes)" % (local, remote, len(data)))


def cmd_store(base):
    j = req(base, "/api/store")
    print("仓库包 (%d):" % len(j.get("packages", [])))
    for p in j.get("packages", []):
        state = "已装 " + p["installed"] if p.get("installed") else "未装"
        print("  %-14s %-8s %-8s %-8s %s" % (p["name"], p["version"], state,
                                             "web" if p.get("web") else "-", p.get("description", "")))
    print("已安装 (%d):" % len(j.get("installed", [])))
    for p in j.get("installed", []):
        print("  %-14s %-8s %s" % (p["name"], p["version"], p.get("description", "")))


def main():
    ap = argparse.ArgumentParser(description="esp32s3-platform manager")
    ap.add_argument("--host", default=DEFAULT_HOST, help="device IP (default %s)" % DEFAULT_HOST)
    ap.add_argument("--port", type=int, default=80)
    sub = ap.add_subparsers(dest="cmd", required=True)
    sub.add_parser("status")
    sub.add_parser("store")
    sub.add_parser("update")
    p = sub.add_parser("install"); p.add_argument("name")
    p = sub.add_parser("remove"); p.add_argument("name")
    p = sub.add_parser("wifi"); p.add_argument("ssid"); p.add_argument("password", nargs="?", default="")
    p = sub.add_parser("raw"); p.add_argument("path"); p.add_argument("-X", "--method", default="GET")
    p = sub.add_parser("ota"); p.add_argument("url")
    p = sub.add_parser("ssh"); p.add_argument("rest", nargs=argparse.REMAINDER)
    p = sub.add_parser("ls"); p.add_argument("path", nargs="?", default="/")
    p = sub.add_parser("get"); p.add_argument("remote"); p.add_argument("local", nargs="?", default="")
    p = sub.add_parser("put"); p.add_argument("local"); p.add_argument("remote", nargs="?", default="")
    p = sub.add_parser("mkdir"); p.add_argument("path")
    p = sub.add_parser("rm"); p.add_argument("path")
    args = ap.parse_args()
    base = "http://%s:%d" % (args.host, args.port)

    if args.cmd == "ls":
        cmd_ls(base, args.path)
    elif args.cmd == "get":
        cmd_get(base, args.remote, args.local)
    elif args.cmd == "put":
        cmd_put(base, args.local, args.remote)
    elif args.cmd == "mkdir":
        print(req(base, "/api/fs/mkdir?path=" + urllib.parse.quote(args.path, safe=""), "POST"))
    elif args.cmd == "rm":
        print(req(base, "/api/fs/remove?path=" + urllib.parse.quote(args.path, safe=""), "POST"))
    elif args.cmd == "status":
        print_status(req(base, "/api/status"))
    elif args.cmd == "store":
        cmd_store(base)
    elif args.cmd == "update":
        print(req(base, "/api/pkg/update", "POST"))
    elif args.cmd == "install":
        print(req(base, "/api/pkg/install?name=" + urllib.parse.quote(args.name), "POST"))
    elif args.cmd == "remove":
        print(req(base, "/api/pkg/remove?name=" + urllib.parse.quote(args.name), "POST"))
    elif args.cmd == "wifi":
        body = urllib.parse.urlencode({"ssid": args.ssid, "pass": args.password})
        print(req(base, "/api/wifi", "POST", body, "application/x-www-form-urlencoded"))
    elif args.cmd == "ota":
        print(req(base, "/api/ota?url=" + urllib.parse.quote(args.url, safe=""), "POST", timeout=180))
    elif args.cmd == "raw":
        print(req(base, args.path, args.method))
    elif args.cmd == "ssh":
        print("Use OpenSSH for shell commands, e.g.:")
        print("  ssh -p 22 admin@%s %s" % (args.host, " ".join(args.rest)))
        print("  ssh -p 22 admin@%s        # interactive shell (password auth, default 'esp32s3')" % args.host)


if __name__ == "__main__":
    try:
        main()
    except Exception as e:
        print("error:", e, file=sys.stderr)
        sys.exit(1)
