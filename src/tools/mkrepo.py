"""Generate store/index.json from .espkg files.

Usage: python tools/mkrepo.py <store_dir>
Scans <store_dir>/packages/*.espkg and writes <store_dir>/index.json.
"""
import datetime
import hashlib
import json
import os
import struct
import sys

HEADER = struct.Struct("<4sHHII32s16s")


def main(store_dir):
    pkg_dir = os.path.join(store_dir, "packages")
    pkgs = []
    for fn in sorted(os.listdir(pkg_dir)):
        if not fn.endswith(".espkg"):
            continue
        path = os.path.join(pkg_dir, fn)
        with open(path, "rb") as f:
            data = f.read()
        magic, ver, flags, mlen, plen, sha, _ = HEADER.unpack_from(data, 0)
        assert magic == b"ESPK" and ver == 1
        manifest = json.loads(data[64 : 64 + mlen].decode("utf-8-sig"))
        entry = {
            "name": manifest["name"],
            "version": manifest["version"],
            "description": manifest.get("description", ""),
            "author": manifest.get("author", ""),
            "file": "packages/" + fn,
            "sha256": hashlib.sha256(data).hexdigest(),
            "size": len(data),
            "permissions": manifest.get("permissions", []),
            "autostart": bool(manifest.get("autostart", False)),
            "web": bool(manifest.get("web", False)),
            "entry": manifest.get("entry", ""),
            "signed": bool(flags & 1),
        }
        pkgs.append(entry)
    index = {
        "name": "ESP32-S3 Store",
        "updated": datetime.date.today().isoformat(),
        "packages": pkgs,
    }
    out = os.path.join(store_dir, "index.json")
    with open(out, "w", encoding="utf-8") as f:
        json.dump(index, f, ensure_ascii=False, indent=2)
    print("wrote %s with %d package(s)" % (out, len(pkgs)))


if __name__ == "__main__":
    main(sys.argv[1] if len(sys.argv) > 1 else "store")
