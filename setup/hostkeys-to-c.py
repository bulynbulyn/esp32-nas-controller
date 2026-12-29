#!/usr/bin/env python3
"""Convert ssh-keyscan output into C SHA-256 host-key arrays.

Usage:
    ssh-keyscan -p <NAS_SSH_PORT> <NAS_IP> > hostkeys.txt
    python3 setup/hostkeys-to-c.py hostkeys.txt

The printed #define blocks can be pasted into firmware/main/secrets.h.
"""

import base64
import hashlib
import sys

TYPES = {
    "ssh-ed25519": "ED25519",
    "ecdsa-sha2-nistp256": "ECDSA",
    "ssh-rsa": "RSA",
}


def format_bytes(data: bytes) -> str:
    lines = []
    for offset in range(0, len(data), 8):
        chunk = data[offset:offset + 8]
        lines.append("    " + ", ".join(f"0x{byte:02x}" for byte in chunk))
    return " \\\n".join(lines)


def main() -> int:
    if len(sys.argv) != 2:
        print(f"usage: {sys.argv[0]} <ssh-keyscan-output-file>", file=sys.stderr)
        return 2

    found = {}
    try:
        with open(sys.argv[1], "r", encoding="utf-8", errors="replace") as handle:
            for raw in handle:
                line = raw.strip()
                if not line or line.startswith("#"):
                    continue
                parts = line.split()
                if len(parts) < 3:
                    continue
                kind = parts[1]
                name = TYPES.get(kind)
                if name is None or name in found:
                    continue
                try:
                    blob = base64.b64decode(parts[2], validate=True)
                except Exception:
                    continue
                found[name] = hashlib.sha256(blob).digest()
    except OSError as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 1

    if not found:
        print("error: no supported host key found (ssh-ed25519 / ecdsa-sha2-nistp256 / ssh-rsa)", file=sys.stderr)
        return 1

    for name in ("ED25519", "ECDSA", "RSA"):
        if name in found:
            print(f"#define NAS_HOSTKEY_SHA256_{name} {{ \\")
            print(format_bytes(found[name]) + " }")

    missing = [name for name in ("ED25519", "ECDSA", "RSA") if name not in found]
    if missing:
        print(
            "note: not found in input: " + ", ".join(missing)
            + " (leave those macros at their zero defaults)",
            file=sys.stderr,
        )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
