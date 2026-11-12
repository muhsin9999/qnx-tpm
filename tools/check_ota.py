#!/usr/bin/env python3
"""Independent check of the ota-gate run on QNX, done on the host with
Python's hashlib only (no TPM, no TSS).

From the same update files it recomputes:
  - PCR16 after measuring each update:  SHA256(32 zero bytes || SHA256(file))
  - the PolicyPCR policy digest the install key is sealed to:
      SHA256(32 zero bytes || TPM_CC_PolicyPCR || TPML_PCR_SELECTION || SHA256(PCR16))
    (TPM 2.0 Library spec, part 3, PolicyPCR)
and compares them with what the TPM reported in the QNX console log.

usage: tools/check_ota.py <console.log> <dir with update files>
"""
import hashlib
import re
import struct
import sys

log = open(sys.argv[1], encoding="utf-8", errors="replace").read().replace("\r", "")
d = sys.argv[2] if len(sys.argv) > 2 else "build/ota"
sha = lambda b: hashlib.sha256(b).digest()

def pcr16_after(path):
    return sha(bytes(32) + sha(open(path, "rb").read()))

genuine = pcr16_after(f"{d}/update-v2.bin")
tampered = pcr16_after(f"{d}/update-v2-tampered.bin")
selection = struct.pack(">IHB3s", 1, 0x000B, 3, bytes([0, 0, 1]))   # sha256, PCR 16
policy = sha(bytes(32) + struct.pack(">I", 0x0000017F) + selection + sha(genuine))

def grab(label):
    return [bytes.fromhex(h) for h in re.findall(r"ota-gate: " + re.escape(label) + r"\s+([0-9a-f]{64})", log)]

checks = []
def check(name, ok):
    checks.append(ok)
    print(("PASS  " if ok else "FAIL  ") + name)

exp = grab("expected PCR16")
pol = grab("policy digest")
meas = grab("PCR16 after measuring")
check("expected PCR16 printed at provisioning equals SHA-256 computed here", exp == [genuine])
check("policy digest computed by the TPM equals the PolicyPCR formula computed here", pol == [policy])
check("genuine update measured on QNX gives the expected PCR16", len(meas) >= 1 and meas[0] == genuine)
check("tampered update measured on QNX gives a different PCR16, equal to the one computed here",
      len(meas) >= 2 and meas[1] == tampered and tampered != genuine)
check("genuine update installed, tampered one blocked, genuine installed again",
      [m for m in re.findall(r"ota-gate: (INSTALLED|BLOCKED)", log)] == ["INSTALLED", "BLOCKED", "INSTALLED"])
print(f"  genuine  PCR16 {genuine.hex()}\n  tampered PCR16 {tampered.hex()}\n  policy         {policy.hex()}")
sys.exit(0 if all(checks) else 1)
