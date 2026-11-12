#!/usr/bin/env python3
"""Make the demo's update files: a genuine 64 KiB "firmware" image and a copy
with exactly one byte changed. Deterministic, so every run uses the same
bytes.  usage: tools/make_update.py <out-dir>"""
import hashlib
import os
import sys

out = sys.argv[1] if len(sys.argv) > 1 else "build/ota"
os.makedirs(out, exist_ok=True)
header = b"ECU-FW 2.0.0 brake-controller (demo image, not real firmware)\n"
body = bytearray()
i = 0
while len(header) + len(body) < 65536:
    body += hashlib.sha256(b"qnx-tpm demo firmware block %d" % i).digest()
    i += 1
genuine = (header + body)[:65536]
tampered = bytearray(genuine)
OFFSET = 0x9C40                      # one byte in the middle of the "code"
tampered[OFFSET] ^= 0x01
open(os.path.join(out, "update-v2.bin"), "wb").write(genuine)
open(os.path.join(out, "update-v2-tampered.bin"), "wb").write(bytes(tampered))
print(f"wrote {out}/update-v2.bin and update-v2-tampered.bin (byte {OFFSET:#x} differs)")
