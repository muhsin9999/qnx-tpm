# Findings

## tabrm stalls with two or more concurrent clients (QNX SDP 8.0, tcg 0.3.0)

**What we saw.** `tpm-stress` runs N processes, each using the TSS 2.0 ESAPI
through `libtcti_tabrm` → `/dev/tpmrm0`. Each creates an ECC key, then loops
GetRandom, Sign and VerifySignature. That makes tabrm load, save and flush
contexts constantly.

| Clients | Runs | Stalled |
|---|---|---|
| 1 × 300 rounds | 5 (plus every standard run since) | 0 |
| 2 × 150 rounds | 6, later 4 more | 3, then 1 |
| 4 × 50 rounds | 5 | 2 |

A stalled run never recovers: the clients wait forever. The watchdog in
`tools/qnx/autorun.sh` captures the system state after 45–60 s.

**State at a stall** (`results/2026-11-12-tabrm-concurrency-stall.log`):

- `tpm-tis` (our driver): every thread idle in `RECEIVE`. No command in
  progress; nobody blocked on it.
- `tabrm`: two threads in `CONDVAR`, one in `RECEIVE`, one in `SIGWAITINFO`.
- The clients: `REPLY`-blocked on tabrm.
- The `libtcti-tpmdev` call trace (`TCTI_TPMDEV_TRACE`) shows tabrm calling
  our module from a single thread. **Every call returned.** The last entries
  are a complete transmit/receive cycle (ContextLoad, the client's command,
  ContextSave, FlushContext), and then tabrm makes no further calls.

**Reading.** The TPM, the driver and the TCTI module are all idle and have
answered everything they were asked. The work stops inside tabrm, between
receiving client requests and dispatching them: this looks like a lost
condition-variable wake-up under concurrency. We can't see tabrm's source,
so this is our best reading of the evidence, not a proven root cause.

**What we do about it.** The standard tests use one client through tabrm,
which passes every time. Concurrency is still tested where we own the code:
a second writer on `/dev/tpm0` is refused with `EBUSY`, read-only `devctl`
opens work while tabrm holds the device, and the TIS core's fault tests run
on the host.

**Reproduce.**
```sh
AUTOTEST_ENV="STRESS_CLIENTS=2 STRESS_ROUNDS=150 STRESS_WATCHDOG=45 TCTI_TRACE=/dev/shmem/tcti.trace" \
  tools/qnx/vm-image.sh --autotest
tools/qnx/vm-test.sh     # repeat; about half the runs stall
```
