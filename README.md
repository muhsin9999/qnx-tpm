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
- *(next)* `src/driver/`: a QNX resource manager that owns the chip's
  registers and publishes `/dev/tpm0`.
- *(next)* `src/tcti/`: the module QNX's `tabrm` loads to reach `/dev/tpm0`,
  so the stock `tpm2_*` tools work.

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

## Licence

MIT. No QNX code or binaries are in this repository.
