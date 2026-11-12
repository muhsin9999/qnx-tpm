# Give QNX 8.0 a TPM: from an emulated chip to a sealed secret

**What you'll build.** A QNX 8.0 virtual machine with a TPM 2.0 chip,
emulated by QEMU and the `swtpm` software TPM. You'll drive it with QNX's own
TPM stack, and finish by sealing a secret that the TPM releases only while a
file you measured is unchanged.

**What you'll learn**

- how a TPM is wired to an x86 system (memory-mapped FIFO registers at
  `0xFED40000`) and how QEMU emulates that
- how to add your own files and startup steps to a QNX image with
  `mkqnximage` snippets
- how QNX's TPM stack fits together: `tpm2_*` tools → `tabrm` (QNX's TPM
  access broker) → a TCTI module → a driver → the chip
- how to start a QNX resource manager that publishes a device (`/dev/tpm0`)
- how to seal data to a PCR with a policy session, then watch the TPM refuse
  once the measurement changes

**Time:** about 45 minutes, most of it builds.

**You need**

- Linux on x86_64 (Ubuntu 24.04 tested, natively or in WSL2) with KVM. The
  guide also runs without KVM, only slower.
- QNX SDP 8.0 installed with a free QNX licence (qnx.com/getqnx), including
  the *Security – Trusted Computing Group (TCG)* package. It's installed by
  default; check with `ls ~/qnx800/target/qnx/x86_64/sbin/tabrm`.
- About 2 GB of disk space.

Why a guide is needed at all: a free SDP 8.0 install has the TPM software
stack but nothing that talks to a TPM chip. `tabrm` needs a hardware module,
and the Software Center offers only an empty driver framework for one. The
[qnx-tpm](https://github.com/muhsin9999/qnx-tpm) project provides that
missing piece (a driver and a TCTI module), and this guide uses it.

---

## 1. Install QEMU and a software TPM (5 min)

`swtpm` is a full TPM 2.0 implemented in software (libtpms). QEMU's
`tpm-tis` device puts it behind the same registers a real chip has.

<!-- run:host -->
```sh
sudo apt-get install -y qemu-system-x86 swtpm swtpm-tools git make gcc python3
qemu-system-x86_64 -device help | grep tpm
```

You should see `tpm-tis` (the FIFO interface we'll use) and `tpm-crb`.

To run QEMU with KVM without being root, your user needs to be in the `kvm`
group (`sudo adduser $USER kvm`, then log in again). `groups | grep kvm`
shows whether you are.

## 2. Get the code and test it on Linux first (5 min)

Pick a working directory. Everything in this guide goes inside it.

<!-- run:host -->
```sh
export WORK=~/qnx-tpm-codelab
mkdir -p $WORK && cd $WORK
git clone https://github.com/muhsin9999/qnx-tpm.git
cd qnx-tpm
make check
```

`make check` exercises the driver's protocol code on Linux, with no QNX
involved. First comes a simulated chip that misbehaves on purpose (it times
out, garbles responses, refuses access). Then comes a real `swtpm` behind
simulated registers. You should finish with:

```
test_tis: 96 checks, 0 failed
test_swtpm: 11 checks, 0 failed (1005 commands, 0 retries)
```

How the driver talks to the chip, in one paragraph: the TPM exposes a few
registers (`TPM_ACCESS`, `TPM_STS`, `TPM_DATA_FIFO`). To send a command you
claim a *locality*, wait for `commandReady`, write the command into the FIFO
no more than `burstCount` bytes at a time, and set `tpmGo`. You then wait for
`dataAvail` and read the response back the same way. It's all in
[`src/tis/tis.c`](../src/tis/tis.c), about 300 lines that follow the TCG PC
Client Platform TPM Profile specification.

## 3. Build for QNX (2 min)

<!-- run:host -->
```sh
source ~/qnx800/qnxsdp-env.sh
cd $WORK/qnx-tpm
make qnx
ls build/qnx
```

| File | What it is |
|---|---|
| `tpm-tis` | the driver: a QNX resource manager that maps the TPM registers and publishes `/dev/tpm0` |
| `libtcti-tpmdev.so.1` | a standard TSS 2.0 *TCTI* module; QNX's `tabrm` loads it to reach `/dev/tpm0` |
| `tpm0-selftest` | talks to `/dev/tpm0` directly, with no TSS involved |
| `ota-gate`, `tpm-stress`, `tpm-heartbeat` | demo and test programs (not needed here) |

## 4. Build a QNX image with your files in it (5 min)

`mkqnximage` builds a bootable QEMU image from your SDP. Run it once in an
empty directory and it also creates `local/snippets/`, where you add your own
pieces:

<!-- run:host -->
```sh
mkdir -p $WORK/vm && cd $WORK/vm
mkqnximage --type=qemu --arch=x86_64 --cpu=2 --ram=512M --hostname=qnxtpm --ssh-ident=none
ls local/snippets
```

`data_files.custom` lists extra files for the `/data` partition. Each line
reads `[attributes] path-on-target=path-on-host`, and a host path that isn't
absolute is looked up in your SDP. The project ships a template. Fill in its
paths and have a look:

<!-- run:host -->
```sh
cd $WORK/vm
python3 $WORK/qnx-tpm/tools/make_update.py $WORK/qnx-tpm/build/ota
sed -e "s|@BUILD@|$WORK/qnx-tpm/build|g" -e "s|@OUT@|$WORK/qnx-tpm/build/qnx|g" \
    -e "s|@TOOLS@|$WORK/qnx-tpm/tools/qnx|g" -e "s|@AUTOTEST@||" -e "s|@AUTOENV@||" \
    $WORK/qnx-tpm/tools/qnx/vm/data_files.custom > local/snippets/data_files.custom
grep -E "tpm-tis|tabrm|libtcti|tpm2_unseal" local/snippets/data_files.custom
```

That puts our driver and TCTI module in `/data/qnx-tpm`, next to QNX's own
`tabrm`, the TSS libraries and the `tpm2_*` tools from your SDP. Now rebuild:

<!-- run:host -->
```sh
cd $WORK/vm
mkqnximage --type=qemu --arch=x86_64 --cpu=2 --ram=512M --hostname=qnxtpm --ssh-ident=none --build=all
ls -l output/ifs.bin output/disk-qemu.vmdk
```

(`--build=all` is needed because `mkqnximage` doesn't notice changes inside
snippet files.)

## 5. Boot QNX with a TPM attached (2 min)

First start the software TPM. QEMU talks to it over a Unix socket and powers
it on itself:

<!-- run:host -->
```sh
mkdir -p $WORK/tpm
swtpm socket --tpm2 --tpmstate dir=$WORK/tpm --ctrl type=unixio,path=$WORK/tpm/swtpm.sock -d
ls -l $WORK/tpm/swtpm.sock
```

Then boot. The last three options attach the TPM: a socket to swtpm, a TPM
backend that uses it, and a `tpm-tis` device on the machine's bus. No network
is configured, and the console is your terminal.

<!-- run:interactive -->
```sh
cd $WORK/vm
qemu-system-x86_64 -smp 2 --enable-kvm --cpu host -m 512M \
    -drive file=output/disk-qemu.vmdk,if=ide -kernel output/ifs.bin -nographic \
    -chardev socket,id=chrtpm,path=$WORK/tpm/swtpm.sock \
    -tpmdev emulator,id=tpm0,chardev=chrtpm \
    -device tpm-tis,tpmdev=tpm0
```

Without KVM, use `--cpu max` instead of `--enable-kvm --cpu host`. When the
boot messages stop, log in as `root` (password `root`). To leave QEMU later,
press `Ctrl-a` then `x`.

From here on, commands run **on QNX**.

## 6. Start the driver (3 min)

<!-- run:qnx -->
```sh
cd /data/qnx-tpm
./tpm-tis -S
ls -l /dev/tpm0
```

```
tpm-tis: TPM 2.0 at 0xfed40000, vendor 1014 device 0001 rev 1, FIFO, locality 0
tpm-tis: serving /dev/tpm0
```

What just happened:

- `mmap_device_memory()` mapped the 20 KiB of TPM registers at
  `0xFED40000` into the driver.
- The driver read the chip's ID (vendor `0x1014` is IBM, the vendor id swtpm
  reports) and claimed locality 0.
- No firmware ran before QNX here, so nothing had powered up the TPM's
  command interface. `-S` sent `TPM2_Startup(CLEAR)`. On a board whose
  firmware does that already, leave `-S` out.
- `resmgr_attach()` registered `/dev/tpm0`, and the driver went into the
  background. Each `write()` on `/dev/tpm0` is one TPM command; the next
  `read()` returns its response.

Check it without any TPM software stack in between:

<!-- run:qnx -->
```sh
./tpm0-selftest -n 100
```

You should see the PCR 16 extend checked against SHA-256 computed on QNX,
and `SELFTEST PASSED`.

## 7. Put QNX's TPM broker on top (3 min)

Many programs may want the TPM at once, but a TPM holds only a few objects
and sessions. QNX's `tabrm` is the *access broker and resource manager*: it
owns `/dev/tpm0` and gives each client its own view through `/dev/tpmrm0`,
swapping objects in and out of the chip. It reaches the chip through a TCTI
module, and our config points it at ours:

<!-- run:qnx -->
```sh
cat /data/qnx-tpm/tabrm.cfg
export LD_LIBRARY_PATH=/data/qnx-tpm/lib:$LD_LIBRARY_PATH
export PATH=/data/qnx-tpm/bin:$PATH
tabrm -C /data/qnx-tpm/tabrm.cfg
sleep 1
ls -l /dev/tpmrm0
```

The `tpm2_*` tools pick their TCTI from an environment variable. Point them
at QNX's client-side module for `/dev/tpmrm0`:

<!-- run:qnx -->
```sh
export TPM2TOOLS_TCTI=/data/qnx-tpm/lib/libtcti_tabrm.so.1:/dev/tpmrm0
tpm2_getrandom --hex 16; echo
tpm2_getcap properties-fixed | grep -A2 -E "TPM2_PT_FAMILY_INDICATOR|TPM2_PT_MANUFACTURER"
```

The chip reports family `2.0` (`0x322E3000`) and manufacturer `IBM`
(`0x49424D00`).

## 8. Measure a file into a PCR (3 min)

A *PCR* (Platform Configuration Register) can't be written, only
*extended*: `new = SHA-256(old || measurement)`. So its value records
everything that was measured into it, in order. PCR 16 is the debug PCR,
the one PCR you may reset at any time, which makes it ideal for
experiments.

The image contains a 64 KiB demo "firmware update", plus a copy with one
byte changed. Measure the genuine one:

<!-- run:qnx -->
```sh
cd /tmp
tpm2_pcrreset 16
tpm2_pcrevent 16 /data/qnx-tpm/ota/update-v2.bin
tpm2_pcrread sha256:16
```

`tpm2_pcrevent` hashes the file (it prints the SHA-1, SHA-256, SHA-384 and
SHA-512 digests) and extends PCR 16 with it:

```
  sha256:
    16: 0xF46E22B22F4DCC0AA7128EE8B9192F6211BE43940F220F516AF1E2CDDC8F02DB
```

You can check that value on Linux with nothing but Python:
`SHA-256(32 zero bytes || SHA-256(file))`. See `tools/check_ota.py`.

## 9. Seal a secret to that PCR value (5 min)

Now create a secret that the TPM will hand out only while PCR 16 has
exactly this value.

1. A *trial* policy session computes the policy digest for "PCR 16 equals
   its current value".
2. `tpm2_create` seals the secret under the TPM's storage key, using that
   policy as its only way in.

<!-- run:qnx -->
```sh
echo "unlock-code-4711" > secret.txt
tpm2_createprimary -C o -c primary.ctx
tpm2_startauthsession -S session.ctx
tpm2_policypcr -S session.ctx -l sha256:16 -L pcr16.policy
tpm2_flushcontext session.ctx
tpm2_create -C primary.ctx -L pcr16.policy -i secret.txt -u seal.pub -r seal.priv
tpm2_load -C primary.ctx -u seal.pub -r seal.priv -c seal.ctx
rm secret.txt
```

`tpm2_policypcr` prints the policy digest:
`1169001617d17ba91ebb66efea85e8c93dd20f5569980f659bb1dae4d4955271`. It's
the same value the project's C program `ota-gate` computes for the same
file, because the policy depends only on the PCR selection and value.

`seal.priv` is encrypted by the TPM's storage key. It's safe to store
anywhere, and useless on any other TPM.

Unseal it. A real policy session replays the same check against the PCR as
it is *now*:

<!-- run:qnx -->
```sh
tpm2_startauthsession --policy-session -S session.ctx
tpm2_policypcr -S session.ctx -l sha256:16
tpm2_unseal -c seal.ctx -p session:session.ctx
tpm2_flushcontext session.ctx
```

```
unlock-code-4711
```

## 10. Change one byte and watch the TPM refuse (2 min)

Start the measurement again, this time with the tampered copy:

<!-- run:qnx -->
```sh
tpm2_pcrreset 16
tpm2_pcrevent 16 /data/qnx-tpm/ota/update-v2-tampered.bin
tpm2_pcrread sha256:16
tpm2_startauthsession --policy-session -S session.ctx
tpm2_policypcr -S session.ctx -l sha256:16
tpm2_unseal -c seal.ctx -p session:session.ctx
tpm2_flushcontext session.ctx
```

One changed byte gives a completely different PCR 16, so the policy
doesn't match and the TPM refuses:

```
  sha256:
    16: 0x38DB72120F3E51B1213DC75A1F3BCE655BD10D9FAC8416D49EE0CB505AD595AF
ERROR: Esys_Unseal(0x99D) - tpm:session(1):a policy check failed
ERROR: Unable to run tpm2_unseal
```

Measure the genuine file again and the secret comes back:

<!-- run:qnx -->
```sh
tpm2_pcrreset 16
tpm2_pcrevent 16 /data/qnx-tpm/ota/update-v2.bin
tpm2_startauthsession --policy-session -S session.ctx
tpm2_policypcr -S session.ctx -l sha256:16
tpm2_unseal -c seal.ctx -p session:session.ctx
tpm2_flushcontext session.ctx
```

This is the core of measured boot and of protecting update keys: secrets
bound to *what software is running*, not just to *who asks*. The repository's
`ota-gate` program does the same thing in C with the ESAPI, as a vehicle
update agent.

## 11. Clean up

Leave QEMU with `Ctrl-a` then `x`, then stop the software TPM on Linux:

<!-- run:host-cleanup -->
```sh
pkill -x swtpm
```

## Where to go next

- **Supervision:** `tools/qnx/slm-tpm.xml` runs the driver and `tabrm`
  under QNX's System Launch and Monitor. Kill the driver with
  `slay -s SEGV tpm-tis` while an application uses the TPM: SLM restarts
  it, and the application loses one call (see the README).
- **Read the driver:** `src/driver/tpm_tis_drv.c` (resource manager,
  `devctl`, privilege drop with `-U`), `src/tis/tis.c` (the FIFO protocol).
- **Real hardware:** discrete TPMs on PCs and many boards use this same FIFO
  register interface. Pass `-a <address>` to `tpm-tis` if yours isn't at
  `0xFED40000`. Note that this driver has only been tested against QEMU's
  emulated device.

---

*This guide is tested by `tools/codelab-check.sh`. It runs every command
block marked for Linux or QNX, verbatim, in a fresh clone and a fresh VM, and
checks the results.*
