#!/usr/bin/env bash
# Boot the test VM headless with a TPM attached, let autorun.sh run the
# on-target tests, and print the log. No networking and no sudo needed.
#   tools/qnx/vm-test.sh            (after tools/qnx/vm-image.sh --autotest)
#   NO_TPM=1 tools/qnx/vm-test.sh   boot without a TPM: the driver must refuse cleanly
set -euo pipefail
REPO=$(cd "$(dirname "$0")/../.." && pwd)
VM=${QNX_TPM_VM:-$HOME/qnxvm-tpm}
RUN=$REPO/build/vm-run
rm -rf "$RUN"; mkdir -p "$RUN/tpmstate"
TPM_ARGS=(-chardev socket,id=chrtpm,path="$RUN/swtpm.sock" -tpmdev emulator,id=tpm0,chardev=chrtpm -device tpm-tis,tpmdev=tpm0)
if [ -n "${NO_TPM:-}" ]; then TPM_ARGS=(); else "$REPO/tools/qnx/tpm-sock.sh" start "$RUN"; fi
KVM=(--cpu max); [ -w /dev/kvm ] && KVM=(--enable-kvm --cpu host)
cd "$VM"
qemu-system-x86_64 -smp 2 "${KVM[@]}" -m 512M \
    -drive file=output/disk-qemu.vmdk,if=ide,id=drv0 -kernel output/ifs.bin \
    -object rng-random,filename=/dev/urandom,id=rng0 -device virtio-rng-pci,rng=rng0 \
    "${TPM_ARGS[@]}" \
    -display none -monitor none -serial file:"$RUN/console.log" -no-reboot &
QEMU=$!
# Wait for autorun.sh to finish (or give up), then stop the VM.
for _ in $(seq "${VM_TIMEOUT:-180}"); do
    grep -q "=== qnx-tpm autotest done" "$RUN/console.log" 2>/dev/null && break
    kill -0 $QEMU 2>/dev/null || break
    sleep 1
done
kill $QEMU 2>/dev/null || true
wait $QEMU 2>/dev/null || true
"$REPO/tools/qnx/tpm-sock.sh" stop "$RUN"
sed -n '/=== qnx-tpm autotest:/,/=== qnx-tpm autotest done/p' "$RUN/console.log" | tr -d '\r'
if [ -n "${NO_TPM:-}" ]; then
    grep -q "no usable TPM at" "$RUN/console.log"
else
    grep -q "SELFTEST PASSED" "$RUN/console.log" && grep -q "STRESS PASSED" "$RUN/console.log" \
        && grep -q "PASS  heartbeat" "$RUN/console.log" \
        && python3 "$REPO/tools/check_ota.py" "$RUN/console.log" "$REPO/build/ota"
fi
