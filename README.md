# qnx-tpm: a TPM 2.0 driver for QNX 8.0

> Work in progress for the QNX hackathon (Low-level Software).

QNX SDP 8.0 ships a TPM 2.0 software stack: the `tpm2_*` tools, the TSS
libraries and `tabrm`, QNX's TPM access broker and resource manager. What a
free SDP install does not include is anything that talks to an actual TPM
chip. `tabrm` expects a hardware module, and the Software Center offers only
an empty driver framework for one.

This project writes that missing piece for TPMs with the standard **FIFO
(TIS) interface** from the TCG *PC Client Platform TPM Profile* specification:

- `src/tis/`: the FIFO protocol (localities, burstCount, expect, dataAvail,
  responseRetry, cancel, spec timeouts). Hardware-independent C99.
- `src/driver/`: `tpm-tis`, a QNX resource manager that maps the chip's
  registers, takes a locality, sends `TPM2_Startup` if no firmware did (`-S`)
  and publishes `/dev/tpm0`: write one command, read its response. It allows
  one writer at a time, and read-only opens for `devctl()` (chip identity and
  counters; cancel the running command). It can drop root once set up (`-U`).
- `src/tcti/`: `libtcti-tpmdev.so.1`, a standard TSS 2.0 TCTI module. QNX's
  `tabrm` loads it (`tcti_module_name` in `tools/qnx/tabrm.cfg`) to reach
  `/dev/tpm0`, so QNX's stock `tpm2_*` tools work through `/dev/tpmrm0`.

```
tpm2_* tools / your app (ESAPI)
   │ libtcti_tabrm            (QNX)
   ▼
/dev/tpmrm0  tabrm            (QNX's TPM broker and resource manager)
   │ libtcti-tpmdev.so.1      (this project)
   ▼
/dev/tpm0    tpm-tis          (this project: QNX resource manager)
   │ FIFO registers at 0xFED40000
   ▼
TPM 2.0 chip   (in QEMU: tpm-tis device -> swtpm on the host)
```

## Testing on a Linux host

```sh
sudo apt install swtpm swtpm-tools   # software TPM 2.0
make check
```

- `test_tis` drives the protocol core against a simulated chip with a fake
  clock and fault injection: locality denied, burstCount stuck at 0, a
  command that never finishes, a garbled response size (recovered with
  responseRetry), a trailing byte, expect never clearing, an oversize
  response, cancel, CRB and TPM 1.2 devices refused.
- `test_swtpm` puts a real software TPM (swtpm) behind the simulated
  registers. It runs TPM2_Startup, 1,000 GetRandom calls with burst sizes of
  1–64 bytes, then resets, extends and reads PCR 16, checking the result
  against SHA-256 computed independently.

## Running on QNX 8.0 (QEMU)

```sh
source ~/qnx800/qnxsdp-env.sh
make qnx                            # build/qnx/: tpm-tis, libtcti-tpmdev.so.1, tools, ota-gate
tools/qnx/vm-image.sh --autotest    # test VM in ~/qnxvm-tpm with our programs
tools/qnx/vm-test.sh                # boot it headless with a tpm-tis + swtpm, run every on-target test
```

First on-target run (12 Nov 2026, `results/2026-11-12-first-boot.log`):

```
tpm-tis: TPM 2.0 at 0xfed40000, vendor 1014 device 0001 rev 1, FIFO, locality 0
PASS  1000 x GetRandom(32): 0 failed, mean 5865 us, worst 79069 us
PASS  PCR16 from the TPM equals SHA-256 computed on QNX
INFO  driver: 1006 commands, 0 errors, 0 timeouts, 0 retries
```

With QNX's stack on top (`results/2026-11-12-tabrm-stack.log`), the stock
tools run unmodified:

```
$ tpm2_getrandom --hex 16
fac9e9d9667d8dd7343da66e3cafe0f9
$ tpm2_getcap properties-fixed      # TPM2_PT_FAMILY_INDICATOR "2.0", TPM2_PT_MANUFACTURER "IBM"
$ tpm2_pcrread sha256:16
  sha256:
    16: 0x657127CE750F19C86F90961395A1A7F428F502362A05EB62231DAB5D2F4C5F96
```

**Stress** (`results/2026-11-12-stress.log`): a client using QNX's TSS
(ESAPI) through tabrm creates an ECC P-256 key in the TPM, then runs 300
rounds of GetRandom plus 60 sign-and-verify cycles. A tampered digest must be
rejected every time.

```
PASS  second writer on /dev/tpm0 refused with EBUSY
PASS  1 clients x 300 rounds: 481 TPM calls, 0 failed, 60 signatures made and verified, tampered digests rejected
PASS  driver: 1027 commands reached the chip (incl. tabrm's context swaps), 0 errors, 0 timeouts, 0 retries
```

**No TPM fitted:** `NO_TPM=1 tools/qnx/vm-test.sh` boots without the device.
The driver reports `no usable TPM at 0xfed40000` and exits.

**The demo: a car that refuses a tampered update** (`src/demo/ota_gate.c`,
`results/2026-11-12-ota-gate.log`).

1. *Provision* (once, at the factory): the TPM generates a random install
   key and seals it under its storage key with a PolicyPCR policy: *release
   only while PCR 16 holds the fingerprint of this exact update*. The sealed
   blob is useless on any other TPM.
2. *Install*: reset PCR 16, measure the update into it, ask for the key
   under a policy session.

```
--- 6a. genuine update
ota-gate: PCR16 after measuring  f46e22b22f4dcc0aa7128ee8b9192f6211be43940f220f516af1e2cddc8f02db
ota-gate: INSTALLED: TPM released the install key for this exact update
--- 6b. same update with one byte changed
ota-gate: PCR16 after measuring  38db72120f3e51b1213dc75a1f3bce655bd10d9fac8416d49ee0cb505ad595af
ota-gate: TPM refused to release the install key: tpm:session(1):a policy check failed
ota-gate: BLOCKED: this is not the update the TPM was provisioned for; nothing installed
--- 6c. genuine update again
ota-gate: INSTALLED: TPM released the install key for this exact update
```

`tools/check_ota.py` then checks the run on the host with Python's hashlib
alone: both PCR 16 values and the policy digest (from the PolicyPCR formula in
the TPM 2.0 spec) must match what the TPM reported. The update files come from
`tools/make_update.py`: a 64 KiB demo image and a copy with byte `0x9c40`
flipped. They are not real firmware. A real OTA system would also check the
vendor's signature on the update. The TPM step shown here makes sure the
install secret only exists for the measured image.

**Crash and restart** (`results/2026-11-12-crash-restart.log`): the driver and
tabrm run under QNX's System Launch and Monitor (`tools/qnx/slm-tpm.xml`).
An application creates an ECC key and signs and verifies with it every
~60 ms. Then `slay -s SEGV tpm-tis` kills the driver mid-use.

- SLM sees the crash and restarts only the driver. tabrm is deliberately
  not an SLM dependant, so it keeps running, along with its clients and
  their keys.
- `libtcti-tpmdev` sees the dead connection and reopens `/dev/tpm0` on the
  next command. It never re-sends the command that was in flight: that
  command may have run, and something like `PCR_Extend` must not run twice.
- The application starts a fresh ESAPI context on the same tabrm connection
  and restores its key handle.

Result over 5 consecutive runs: **1 failed call per crash, then the same key
keeps signing**; tabrm keeps the same pid. On one earlier run the crash
landed while tabrm was swapping the key out of the TPM, and the key was lost.
`tpm-heartbeat` now handles that case by re-deriving the primary key and
checking its public key is identical. That path is written but has not yet
been hit in a test run.

```
driver pid before:   475159 , tabrm pid:   475160
slm: Component 'tpm-tis' (pid 475159) terminated by uncaught signal 11
       3.025 s  call failed: tcti:IO failure
       3.086 s  service back: first good call after the failure
      134 calls in 8 s: 133 good, 1 failed; longest gap between good calls 129.1 ms
PASS  heartbeat: service recovered after the failure (83 good calls since, still signing with the key made before the crash)
driver pid after:    557079 , tabrm pid:   475160
```

**Finding:** with two or more concurrent clients, QNX's tabrm sometimes stalls
while our driver and TCTI are idle with every call answered. See
[docs/FINDINGS.md](docs/FINDINGS.md) for the evidence and how to reproduce
it.

The timings are for an emulated TPM: every register access exits from the
VM to QEMU, and QEMU talks to swtpm over a socket. The VM itself runs nested
inside WSL2. A real chip will differ.

## Licence

MIT. No QNX code or binaries are in this repository.
