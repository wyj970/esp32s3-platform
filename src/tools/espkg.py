"""ESP32-S3 .espkg packer / verifier / keygen.

Usage:
  python tools/espkg.py keygen <priv_hex_file>
  python tools/espkg.py pack <src_dir> <out.espkg> [--key <priv_hex_file>]
  python tools/espkg.py verify <file.espkg> [pubkey_hex]
  python tools/espkg.py inspect <file.espkg>

.espkg layout:
  [64-byte header][manifest.json][payload archive][optional 64-byte ed25519 sig]
  header: "ESPK" u16 version=1 u16 flags(bit0=signed) u32 manifest_len u32 payload_len
          u8 payload_sha256[32] u8 reserved[16]
  payload: repeated [u16 type(0=file,1=dir)][u16 path_len][u32 data_len][path][data]
  signature: ed25519 over header||manifest||payload (all bytes before signature)
"""
import hashlib
import json
import os
import struct
import sys

from cryptography.hazmat.primitives import serialization
from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PrivateKey, Ed25519PublicKey

HEADER = struct.Struct("<4sHHII32s16s")
assert HEADER.size == 64


def keygen(path):
    os.makedirs(os.path.dirname(os.path.abspath(path)), exist_ok=True)
    seed = os.urandom(32)
    with open(path, "w", encoding="utf-8") as f:
        f.write(seed.hex())
    priv = Ed25519PrivateKey.from_private_bytes(seed)
    pub = priv.public_key().public_bytes(serialization.Encoding.Raw, serialization.PublicFormat.Raw)
    print("private seed file:", path)
    print("public key hex   :", pub.hex())


def load_priv(path):
    with open(path, "r", encoding="utf-8") as f:
        seed = bytes.fromhex(f.read().strip())
    if len(seed) != 32:
        raise SystemExit("private key must be 32-byte hex")
    return Ed25519PrivateKey.from_private_bytes(seed)


def build_payload(src_dir):
    entries = []
    for root, dirs, files in os.walk(src_dir):
        dirs.sort()
        rel_root = os.path.relpath(root, src_dir).replace("\\", "/")
        if rel_root != ".":
            entries.append((1, rel_root, b""))
        for fn in sorted(files):
            if fn.startswith("."):
                continue
            full = os.path.join(root, fn)
            rel = os.path.relpath(full, src_dir).replace("\\", "/")
            if rel == "manifest.json" and os.path.dirname(rel) == "":
                continue  # manifest is stored separately in the package
            with open(full, "rb") as f:
                data = f.read()
            entries.append((0, rel, data))
    out = bytearray()
    for typ, rel, data in entries:
        rb = rel.encode("utf-8")
        if len(rb) > 120:
            raise SystemExit("path too long: " + rel)
        out += struct.pack("<HHI", typ, len(rb), len(data)) + rb + data
    return bytes(out)


def pack(src_dir, out_path, key_path=None):
    manifest_path = os.path.join(src_dir, "manifest.json")
    with open(manifest_path, "rb") as f:
        manifest = f.read()
    if manifest.startswith(b"\xef\xbb\xbf"):
        manifest = manifest[3:]  # strip UTF-8 BOM (Windows editors may add it)
    json.loads(manifest.decode("utf-8"))  # validate
    payload = build_payload(src_dir)
    payload_sha = hashlib.sha256(payload).digest()
    flags = 1 if key_path else 0
    header = HEADER.pack(b"ESPK", 1, flags, len(manifest), len(payload), payload_sha, b"\x00" * 16)
    body = header + manifest + payload
    if key_path:
        sig = load_priv(key_path).sign(body)
        pkg = body + sig
    else:
        pkg = body
    with open(out_path, "wb") as f:
        f.write(pkg)
    print("wrote %s (%d bytes, %s)" % (out_path, len(pkg), "signed" if key_path else "unsigned"))


def verify(path, pub_hex=None):
    with open(path, "rb") as f:
        data = f.read()
    magic, ver, flags, mlen, plen, sha, _ = HEADER.unpack_from(data, 0)
    assert magic == b"ESPK", "bad magic"
    assert ver == 1, "bad version"
    signed = bool(flags & 1)
    need = 64 + mlen + plen + (64 if signed else 0)
    assert need == len(data), "size mismatch %d != %d" % (need, len(data))
    payload = data[64 + mlen : 64 + mlen + plen]
    assert hashlib.sha256(payload).digest() == sha, "payload sha256 mismatch"
    if signed and pub_hex:
        sig = data[-64:]
        Ed25519PublicKey.from_public_bytes(bytes.fromhex(pub_hex)).verify(sig, data[:-64])
    print("OK: version=%d signed=%s manifest=%d payload=%d" % (ver, signed, mlen, plen))


def inspect(path):
    with open(path, "rb") as f:
        data = f.read()
    magic, ver, flags, mlen, plen, sha, _ = HEADER.unpack_from(data, 0)
    manifest = json.loads(data[64 : 64 + mlen].decode("utf-8"))
    print("magic:", magic.decode(), "version:", ver, "flags:", flags, "file sha256:", hashlib.sha256(data).hexdigest())
    print("manifest:", json.dumps(manifest, ensure_ascii=False))
    p = 64 + mlen
    end = p + plen
    while p + 8 <= end:
        typ, path_len, data_len = struct.unpack_from("<HHI", data, p)
        p += 8
        rel = data[p : p + path_len].decode()
        p += path_len + data_len
        print("  %s %s (%d bytes)" % ("dir " if typ == 1 else "file", rel, data_len))


if __name__ == "__main__":
    if len(sys.argv) < 2:
        print(__doc__)
        raise SystemExit(1)
    cmd = sys.argv[1]
    if cmd == "keygen":
        keygen(sys.argv[2])
    elif cmd == "pack":
        key = None
        args = sys.argv[2:]
        if "--key" in args:
            i = args.index("--key")
            key = args[i + 1]
            args = args[:i] + args[i + 2 :]
        pack(args[0], args[1], key)
    elif cmd == "verify":
        verify(sys.argv[2], sys.argv[3] if len(sys.argv) > 3 else None)
    elif cmd == "inspect":
        inspect(sys.argv[2])
    else:
        print(__doc__)
        raise SystemExit(1)
