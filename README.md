# qnx-tpm: a TPM 2.0 driver for QNX 8.0

QNX SDP 8.0 comes with a full TPM 2.0 software stack: the `tpm2_*` tools, the
TSS 2.0 libraries, and `tabrm`, QNX's TPM access broker. What a free SDP install
does not include is anything that talks to an actual TPM chip. This project
writes that missing layer. It is a driver for TPMs with the standard TCG
**FIFO (TIS) interface**, plus the TSS module that lets `tabrm` use it, so
QNX's own TPM tools run unmodified on real TPM registers.

**Built for a real-time system, and measured as one:**

- **Security work never takes the controller's CPU.** The driver works at the
  priority of whoever asked (QNX message passing carries it), so a
  low-priority app hammering the TPM leaves a 1 kHz control loop alone. Pin the
  same driver to a fixed high priority, as many drivers are written, and the
  loop misses **about one cycle in three**. [Details below](#real-time-tpm-work-never-takes-the-controllers-cpu).
- **A crash costs one call, never a repeated command.** SLM restarts the
  driver; `tabrm`, its clients and their keys keep running, and a command that
  may already have run (like `PCR_Extend`) is never sent twice.
- **It found a bug in QNX's own TPM broker.** `tabrm` stalls with concurrent
  clients in 4 of 10 runs while the driver is idle. Evidence and a reproducer:
  [docs/FINDINGS.md](docs/FINDINGS.md).
- **A tested codelab:** [codelab/README.md](codelab/README.md) takes you from
  an emulated chip to a sealed secret on QNX, and is checked by running its
  own commands in a fresh clone and VM.

[![The qnx-tpm architecture page: the layers from the tpm2 tools down to the TPM chip, with the driver selected](docs/img/architecture.png)](https://qnx-tpm-architecture.vercel.app)

**Interactive architecture:** [qnx-tpm-architecture.vercel.app](https://qnx-tpm-architecture.vercel.app).
Click through the layers, follow a command, a driver crash and an update
check step by step, and play back every register access of a real TPM command
recorded on QNX. No QNX is needed to view it.

**Category:** Low-level Software. **Target:** QNX SDP 8.0 on QEMU x86_64,
with an emulated TPM (QEMU `tpm-tis` backed by `swtpm`). **Toolchain:** `qcc`
(`gcc_ntox86_64`), C99. **Tutorial:** [codelab/README.md](codelab/README.md).

---

## The problem

Cars, medical devices and industrial controllers increasingly need a
hardware root of trust. A TPM gives them keys that cannot be copied off the
device, measured boot, and secrets that unlock only while the software is
the expected software. QNX runs many of those devices and already ships the
TPM software. `tabrm` loads a hardware module named in its config, but the
free SDP has no module that reaches a TPM chip. The Software Center offers
only an empty driver framework for one.

## What it does

| Part | What it is |
|---|---|
| [`src/tis/`](src/tis) | The TCG FIFO protocol: localities, `burstCount`, `expect`, `dataAvail`, `responseRetry`, cancel, and the spec's timeouts. Plain C99 with no QNX calls, so it is tested on Linux first. |
| [`src/driver/`](src/driver) | `tpm-tis`, a QNX resource manager. It maps the chip's registers, owns locality 0, sends `TPM2_Startup` if no firmware did (`-S`), and publishes `/dev/tpm0`: write one command, read its answer. It allows one writer at a time; read-only opens can use `devctl()` for chip info, counters and cancel. It can drop root after setup (`-U`). |
| [`src/tcti/`](src/tcti) | `libtcti-tpmdev.so.1`, a standard TSS 2.0 TCTI module. `tabrm` loads it by name (`tcti_module_name` in [`tools/qnx/tabrm.cfg`](tools/qnx/tabrm.cfg)) to reach `/dev/tpm0`. After a driver crash it reconnects, and it never re-sends a command that may already have run. |
| [`src/demo/ota_gate.c`](src/demo/ota_gate.c) | The demo: a vehicle update gate. The TPM releases the install key only for the exact update it was provisioned for. |
| [`codelab/`](codelab/README.md) | A step-by-step tutorial, from an emulated chip to a sealed secret. It is tested by running its own commands in a fresh VM. |

## Architecture

```
tpm2_* tools / your app (ESAPI)
   │ libtcti_tabrm            (QNX)
   ▼
/dev/tpmrm0  tabrm            (QNX's TPM broker and resource manager)
   │ libtcti-tpmdev.so.1      (this project: TSS 2.0 TCTI module)
   ▼
/dev/tpm0    tpm-tis          (this project: QNX resource manager)
   │ FIFO registers at 0xFED40000
   ▼
TPM 2.0 chip   (here: QEMU's tpm-tis device -> swtpm on the host)
```

The driver is an ordinary QNX process. A `write()` on `/dev/tpm0` is a
message the microkernel carries from `tabrm` to `tpm-tis`. If the driver
crashes, nothing else does, and QNX's System Launch and Monitor (SLM)
restarts it.

## Where the QNX-specific code is

| What | Where |
|---|---|
| Resource manager publishing `/dev/tpm0`: `resmgr_attach`, `iofunc_*`, thread pool | [`src/driver/tpm_tis_drv.c`](src/driver/tpm_tis_drv.c), `main()` |
| One writer at a time (`EBUSY`); a command runs under the chip lock, and its answer goes only to the open that sent it | `tpm_open()`, `tpm_write()`, `tpm_read()` in `src/driver/tpm_tis_drv.c` |
| `devctl()`: chip identity and counters, cancel a running command (bypasses the lock) | `tpm_devctl()`, [`src/driver/tpm_dcmd.h`](src/driver/tpm_dcmd.h) |
| Register access: `mmap_device_memory` (uncached), `nanospin_ns` for short waits | [`src/driver/hw_mmio.c`](src/driver/hw_mmio.c) |
| Priority: works at the client's priority by default (QNX message passing); `-P` creates the channel with `_NTO_CHF_FIXED_PRIORITY` for comparison | `main()` in `src/driver/tpm_tis_drv.c`, [`src/tools/tpm_rtcheck.c`](src/tools/tpm_rtcheck.c) |
| Daemonising and dropping privileges (`procmgr_daemon`, `-U uid:gid`) | `main()` in `src/driver/tpm_tis_drv.c` |
| TSS 2.0 TCTI module that QNX's `tabrm` loads; reconnect after a driver crash | [`src/tcti/tcti_tpmdev.c`](src/tcti/tcti_tpmdev.c), `reconnect()`, `drop_connection()` |
| Supervision and restart with SLM | [`tools/qnx/slm-tpm.xml`](tools/qnx/slm-tpm.xml), [`tools/qnx/start-tabrm.sh`](tools/qnx/start-tabrm.sh) |
| Apps on QNX's TSS (ESAPI): stress, crash heartbeat, OTA gate | [`src/tools/tpm_stress.c`](src/tools/tpm_stress.c), [`src/tools/tpm_heartbeat.c`](src/tools/tpm_heartbeat.c), [`src/demo/ota_gate.c`](src/demo/ota_gate.c) |
| Register-level recorder (wraps the driver's MMIO functions) | [`src/tools/tpm_regtrace.c`](src/tools/tpm_regtrace.c) |
| QNX image with the driver, QNX's TCG stack and the tests (`mkqnximage` snippets) | [`tools/qnx/vm/`](tools/qnx/vm), [`tools/qnx/vm-image.sh`](tools/qnx/vm-image.sh) |
| QNX build | `make qnx` in [`Makefile`](Makefile) |

## Results

All results are from QNX 8.0 on QEMU x86_64 with an emulated TPM. Each one
links to its saved log.

| Test | Result | Log |
|---|---|---|
| First boot: 1,000 × `GetRandom(32)` through `/dev/tpm0` | 0 failed. PCR 16 extended on QNX equals SHA-256 computed on QNX | [first-boot](results/2026-11-12-first-boot.log) |
| QNX's stock tools through `tabrm` | `tpm2_getrandom`, `getcap` (family "2.0", manufacturer "IBM"), `pcrread` run unmodified | [tabrm-stack](results/2026-11-12-tabrm-stack.log) |
| Stress: ESAPI client with an ECC P-256 key, 300 rounds | 481 TPM calls, 0 failed; 60 signatures made and verified; tampered digests rejected; a second writer refused with `EBUSY`; 1,027 commands at the driver, 0 errors | [stress](results/2026-11-12-stress.log) |
| Driver killed (`SIGSEGV`) while an app signs every ~60 ms | 1 failed call, then the same key keeps signing; `tabrm` keeps its pid. 5 of 5 runs | [crash-restart](results/2026-11-12-crash-restart.log) |
| OTA gate: genuine update, one byte changed, genuine again | INSTALLED, BLOCKED, INSTALLED; host check of PCR values and policy digest passes | [ota-gate](results/2026-11-12-ota-gate.log) |
| Register recording of one `GetRandom(16)` | 21 register accesses in 0.89 ms; 160 µs from `tpmGo` to `dataAvail` | [regtrace](results/2026-11-12-regtrace.log) |
| No TPM fitted (`NO_TPM=1`) | driver reports `no usable TPM at 0xfed40000` and exits | [no-tpm](results/2026-12-09-no-tpm.log) |
| 1 kHz control loop beside a TPM-busy app (3 runs) | missed cycles: 33–1,102 with the driver at the client's priority; 6,122–7,541 at a fixed high priority | [rtcheck](results/2026-12-09-rtcheck.log) |
| Codelab, run verbatim in a fresh clone and VM | 6 of 6 checks pass | [codelab-check](results/2026-12-09-codelab-check.log) (`tools/codelab-check.sh`) |

### The demo: a car that refuses a tampered update

1. **Provision** (once, at the factory): the TPM generates a random install
   key and seals it under its storage key with a policy: *release only while
   PCR 16 holds the fingerprint of this exact update*. The sealed blob is
   useless on any other TPM.
2. **Install:** reset PCR 16, measure the update into it, and ask for the key
   inside a policy session.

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

[`tools/check_ota.py`](tools/check_ota.py) then checks the run on the host
using only Python's hashlib. Both PCR 16 values, and the policy digest from
the PolicyPCR formula in the TPM 2.0 spec, must match what the TPM reported.
The update files come from [`tools/make_update.py`](tools/make_update.py): a
64 KiB demo image and a copy with byte `0x9c40` flipped. They are not real
firmware. A real OTA system would also check the vendor's signature; the TPM
step makes sure the install secret only exists for the measured image.

### Crash and restart

The driver and `tabrm` run under SLM ([`tools/qnx/slm-tpm.xml`](tools/qnx/slm-tpm.xml)).
An app creates an ECC key and signs and verifies with it every ~60 ms. Then
`slay -s SEGV tpm-tis` kills the driver mid-use.

- SLM restarts only the driver. `tabrm` is deliberately not an SLM
  dependant, so it keeps running, and so do its clients and their keys.
- `libtcti-tpmdev` sees the dead connection and reopens `/dev/tpm0` on the
  next command. It never re-sends the command that was in flight: that
  command may have run, and something like `PCR_Extend` must not run twice.
- The app starts a fresh ESAPI context on the same `tabrm` connection and
  restores its key handle.

```
driver pid before:   475159 , tabrm pid:   475160
slm: Component 'tpm-tis' (pid 475159) terminated by uncaught signal 11
       3.025 s  call failed: tcti:IO failure
       3.086 s  service back: first good call after the failure
      134 calls in 8 s: 133 good, 1 failed; longest gap between good calls 129.1 ms
PASS  heartbeat: service recovered after the failure (83 good calls since, still signing with the key made before the crash)
driver pid after:    557079 , tabrm pid:   475160
```

On one earlier run the crash landed while `tabrm` was swapping the key out of
the TPM, and the key was lost. `tpm-heartbeat` now handles that case: it
re-derives the primary key and checks that the public key is identical. That
path is written but has not been hit in a test run since.

### Real time: TPM work never takes the controller's CPU

A car's controller (brakes, steering, a motor) runs a fixed-rate loop that
must never skip a cycle. The same ECU may also use the TPM to sign logs or
check an update. TPM commands take a while, and the driver polls the chip
while it waits. Does that work get in the controller's way?

[`src/tools/tpm_rtcheck.c`](src/tools/tpm_rtcheck.c) runs a 1 kHz loop at
`SCHED_FIFO` 50 next to an app at priority 10 that sends `TPM2_GetRandom` to
`/dev/tpm0` back to back. Everything is pinned to CPU 0, as on a single-core
controller. QNX 8.0's timer ticks every 1 ms, so the loop measures the gap
between its wake-ups: a gap over 1.5 ms is a missed cycle. Three runs of 20 s
(20,000 cycles each), [log](results/2026-12-09-rtcheck.log):

| | Missed cycles (of 20,000) |
|---|---|
| Loop alone (the VM's own noise) | 133, 494, 326 |
| Loop + TPM app, **driver at the client's priority** (default) | 631, 1,102, 33 |
| Loop + TPM app, driver at a fixed priority 60 (`-P 60`) | **6,831, 7,541, 6,122** |

**Why.** By default a QNX server thread runs at the priority of the client
whose message it is handling. So the driver's polling, done for a priority-10
app, runs at priority 10, and the loop at 50 simply pre-empts it. With `-P 60`
the channel is created with `_NTO_CHF_FIXED_PRIORITY` and the pool threads run
at 60, so every poll of the chip outranks the controller.

**Honest about the VM.** Even at the client's priority, the TPM app adds some
misses in two of the three runs. In this VM every TPM register access exits
from the virtual CPU to QEMU, which then talks to swtpm over a socket, and no
QNX priority can interrupt the virtual CPU while that happens. On real
hardware a register access takes about a microsecond. The fixed-priority
result is not VM noise: it repeats at 6,000 to 7,500 in every run.

Reproduce: `AUTOTEST_ENV="RTCHECK=1 RT_SECS=20" tools/qnx/vm-image.sh --autotest && tools/qnx/vm-test.sh`.

### Finding: tabrm stalls with concurrent clients

With two or more concurrent clients, QNX's `tabrm` sometimes stalls (4 of 10
runs) while our driver and TCTI are idle and every call they received was
answered. [docs/FINDINGS.md](docs/FINDINGS.md) has the evidence and how to
reproduce it. The standard test uses one client.

## Build and run on QNX 8.0 (QEMU)

Needs QNX SDP 8.0 with a free licence and its TCG package (installed by
default), plus `swtpm` and QEMU on the host.

```sh
sudo apt install swtpm swtpm-tools qemu-system-x86
source ~/qnx800/qnxsdp-env.sh
make qnx                            # build/qnx/: tpm-tis, libtcti-tpmdev.so.1, tools, ota-gate
tools/qnx/vm-image.sh --autotest    # QNX image in ~/qnxvm-tpm with our programs and QNX's TCG stack
tools/qnx/vm-test.sh                # boot it headless with tpm-tis + swtpm and run every on-target test
```

`vm-test.sh` passes only if the self-test, stress, crash and OTA checks
all pass. `AUTOTEST_ENV="REGTRACE_DUMP=1" tools/qnx/vm-image.sh --autotest`
also prints the full register recording, and
`tools/regtrace_export.py` turns it into the architecture page's data.

To do it by hand, step by step, follow the [codelab](codelab/README.md).

## Test on a Linux host

```sh
sudo apt install swtpm swtpm-tools
make check
```

- `test_tis` (96 checks) drives the protocol core against a simulated chip
  with a fake clock and fault injection: locality denied, `burstCount` stuck
  at 0, a command that never finishes, a garbled response size (recovered
  with `responseRetry`), a trailing byte, `expect` never clearing, an
  oversize response, cancel, and CRB and TPM 1.2 devices refused.
- `test_swtpm` (11 checks) puts a real software TPM behind the simulated
  registers: `TPM2_Startup`, 1,000 `GetRandom` calls with burst sizes from 1
  to 64 bytes, then PCR 16 reset, extend and read, checked against SHA-256
  computed independently.

## Limitations

- **Emulated TPM only so far.** Every result above uses QEMU's `tpm-tis`
  device backed by `swtpm`. The driver follows the TCG PC Client FIFO
  interface used by discrete TPMs on PCs, but it has not yet run on a
  physical chip. Timings are for emulation: every register access exits from
  the VM to QEMU, QEMU talks to swtpm over a socket, and the VM itself runs
  nested inside WSL2.
- **FIFO over memory-mapped I/O only.** CRB-interface TPMs (common for
  firmware TPMs) are refused, and SPI- or I²C-attached TPMs on embedded
  boards are not covered yet. The protocol core sits behind four functions
  (`tis_ops`), so an SPI back end would replace only `hw_mmio.c`.
- **Polling, not interrupts.** The driver polls `STS` (20 µs steps for the
  first 2 ms, then 1 ms). The spec allows this and it keeps the driver
  simple, but it costs some CPU during long commands.
- **Locality 0 only**, which is what applications use.

## Repository layout

```
src/tis/        FIFO protocol core (portable C99)
src/driver/     tpm-tis resource manager and MMIO access
src/tcti/       libtcti-tpmdev TSS 2.0 module
src/tools/      tpm0-selftest, tpm-stress, tpm-heartbeat, tpm-regtrace
src/demo/       ota-gate
tests/          host tests: simulated chip, swtpm link, hand-built TPM commands
tools/qnx/      QNX image snippets, boot tests, SLM config, tabrm config
tools/          host helpers: swtpm, update files, OTA check, codelab check, site build
codelab/        the tutorial
viewer/         the interactive architecture page
results/        saved logs from QNX runs
docs/           findings, images
```

## Licence

MIT. No QNX code or binaries are in this repository: the QNX image pulls
QNX's TPM stack from your own SDP install at build time.
