#!/usr/bin/env python3
"""
Key pair for signed firmware updates.

  python tools/update_key.py            create the key pair (once) and write the public key to
                                        main/features/update/update_public_key.h
  python tools/update_key.py --show     the state: where the key is, whether the header file fits it
  python tools/update_key.py --header   write the header file again from the existing private key

The private key (ECDSA P-256, PEM, not encrypted) is written to ~/.espressynth/update-signing-key.pem,
or to the file named by the environment variable ESPRESSYNTH_UPDATE_KEY. It never belongs in the
repository. An existing key is never overwritten: whoever loses it can no longer sign updates that
devices in the field accept without the device password, so keep a copy in a safe place.

tools/deploy.py signs every update file with this key (main/features/update/update_signature.h has
the byte rule). A device accepts a signed file only if its own firmware was built with the matching
header file; firmware built without a key treats every file as not signed.
"""

import os
import re
import sys
from pathlib import Path

PROJECT_ROOT = Path(__file__).resolve().parent.parent
KEY_HEADER = PROJECT_ROOT / "main" / "features" / "update" / "update_public_key.h"
BLOCK_RE = re.compile(r"(// UPDATE-KEY-BEGIN\n)(.*?)(// UPDATE-KEY-END)", re.S)
POINT_LENGTH = 65  # 04 | X | Y


def key_path():
    return Path(os.environ.get("ESPRESSYNTH_UPDATE_KEY") or Path.home() / ".espressynth" / "update-signing-key.pem")


def load_private_key(path):
    from cryptography.hazmat.primitives import serialization
    from cryptography.hazmat.primitives.asymmetric import ec

    key = serialization.load_pem_private_key(path.read_bytes(), password=None)
    if not isinstance(key, ec.EllipticCurvePrivateKey) or key.curve.name != "secp256r1":
        raise ValueError(f"{path} is not an ECDSA P-256 key")
    return key


def public_point(key):
    """The public key as the firmware holds it: the uncompressed point, 65 bytes."""
    from cryptography.hazmat.primitives import serialization

    return key.public_key().public_bytes(serialization.Encoding.X962, serialization.PublicFormat.UncompressedPoint)


def sign(key, message):
    """ECDSA P-256 over SHA-256(message) as r | s, 64 bytes (what psa_verify_hash takes)."""
    from cryptography.hazmat.primitives import hashes
    from cryptography.hazmat.primitives.asymmetric import ec
    from cryptography.hazmat.primitives.asymmetric.utils import decode_dss_signature

    r, s = decode_dss_signature(key.sign(message, ec.ECDSA(hashes.SHA256())))
    return r.to_bytes(32, "big") + s.to_bytes(32, "big")


def header_point():
    """The public key in the header file, None if it holds none."""
    block = BLOCK_RE.search(KEY_HEADER.read_text(encoding="utf-8").replace("\r\n", "\n"))
    if not block:
        raise ValueError(f"{KEY_HEADER} has no UPDATE-KEY block")
    if not re.search(r"kHasPublicKey\s*=\s*true", block.group(2)):
        return None
    point = bytes(int(byte, 16) for byte in re.findall(r"0x([0-9a-fA-F]{2})", block.group(2)))
    if len(point) != POINT_LENGTH or point[0] != 4:
        raise ValueError(f"{KEY_HEADER} does not hold a P-256 public key")
    return point


def write_header(point):
    rows = [", ".join(f"0x{byte:02x}" for byte in point[i:i + 13]) for i in range(0, len(point), 13)]
    body = ("inline constexpr bool kHasPublicKey = true;\n"
            "inline constexpr uint8_t kPublicKey[65] = {\n" + "".join(f"    {row},\n" for row in rows) + "};\n")
    text = KEY_HEADER.read_bytes().decode("utf-8")
    newline = "\r\n" if "\r\n" in text else "\n"
    text, count = BLOCK_RE.subn(lambda m: m.group(1) + body + m.group(3), text.replace("\r\n", "\n"))
    if count != 1:
        raise ValueError(f"{KEY_HEADER} has no UPDATE-KEY block")
    KEY_HEADER.write_bytes(text.replace("\n", newline).encode("utf-8"))


def create(path):
    from cryptography.hazmat.primitives import serialization
    from cryptography.hazmat.primitives.asymmetric import ec

    key = ec.generate_private_key(ec.SECP256R1())
    pem = key.private_bytes(serialization.Encoding.PEM, serialization.PrivateFormat.PKCS8, serialization.NoEncryption())
    path.parent.mkdir(parents=True, exist_ok=True)
    # O_EXCL: fails if the file appeared meanwhile. Only the owner may read it (no effect on Windows).
    with open(os.open(path, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600), "wb") as file:
        file.write(pem)
    return key


def main():
    args = sys.argv[1:]
    if args not in ([], ["--show"], ["--header"]):
        print(__doc__)
        return 1
    path = key_path()
    try:
        if args == ["--show"]:
            in_header = header_point()
            print(f"Private key: {path} ({'there' if path.exists() else 'missing'})")
            print(f"Header file: {KEY_HEADER} ({'holds a key' if in_header else 'no key: nothing counts as signed'})")
            if path.exists() and in_header:
                print("They match." if public_point(load_private_key(path)) == in_header
                      else "They do NOT match: updates signed with this key are refused by firmware built from this header.")
            return 0
        if args == ["--header"]:
            if not path.exists():
                print(f"No private key at {path}. Run without --header to create one.")
                return 1
            key = load_private_key(path)
        elif path.exists():
            print(f"{path} exists and is not overwritten.\n"
                  "Use --header to write the header file from it, or move the file away to start with a new key\n"
                  "(devices in the field then refuse updates signed with the new key until they run firmware built with it).")
            return 1
        else:
            key = create(path)
            print(f"Private key written to {path}\nKeep a copy in a safe place and never commit it.")
        write_header(public_point(key))
        print(f"Public key written to {KEY_HEADER}\nBuild and publish firmware from it: only that firmware accepts files signed with this key.")
        return 0
    except ImportError:
        print("The Python package 'cryptography' is missing (it is part of the ESP-IDF Python environment).")
    except (OSError, ValueError) as error:
        print(f"Failed: {error}")
    return 1


if __name__ == "__main__":
    sys.exit(main())
