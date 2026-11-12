#!/bin/sh
# Runs on the QNX VM at boot in test images: start the driver and QNX's
# TPM broker, run the tests, save the log. vm-test.sh stops QEMU when it
# sees the last line.
D=/data/qnx-tpm
[ -f $D/autotest.env ] && . $D/autotest.env
export LD_LIBRARY_PATH=$D/lib:$LD_LIBRARY_PATH
export PATH=$D/bin:$PATH
export TPM2TOOLS_TCTI="$D/lib/libtcti_tabrm.so.1:/dev/tpmrm0"
(
    echo "=== qnx-tpm autotest: $(uname -a)"
    echo "--- 1. driver"
    if ! $D/tpm-tis -S ${TPM_TIS_ARGS:-}; then
        echo "driver did not start"
        echo "=== qnx-tpm autotest done"
        exit 0
    fi
    sleep 1
    ls -l /dev/tpm0
    $D/tpm0-selftest -n ${SELFTEST_N:-1000}
    echo "--- 2. QNX tabrm on top of the driver"
    TCTI_TPMDEV_TRACE=${TCTI_TRACE:-} tabrm -C $D/tabrm.cfg
    sleep 1
    ls -l /dev/tpmrm0
    echo "--- 3. stock tpm2 tools through tabrm"
    tpm2_getrandom --hex 16; echo " (rc=$?)"
    tpm2_getcap properties-fixed 2>&1 | grep -A1 -E "TPM2_PT_MANUFACTURER|TPM2_PT_FAMILY_INDICATOR" | grep -E "PT_|value|raw" | head -6
    tpm2_pcrread sha256:16; echo "(rc=$?)"
    echo "--- 4. stress: several clients at once through tabrm"
    TSS2_LOG=all+none $D/tpm-stress -c ${STRESS_CLIENTS:-1} -n ${STRESS_ROUNDS:-300} &
    SP=$!
    n=0
    while kill -0 $SP 2>/dev/null && [ $n -lt ${STRESS_WATCHDOG:-60} ]; do sleep 1; n=$((n+1)); done
    if kill -0 $SP 2>/dev/null; then
        echo "!!! stress still running after $n s; thread states:"
        pidin | grep -E "tpm-tis|tabrm|tpm-stress|pid tid"
        [ -n "${TCTI_TRACE:-}" ] && { echo "--- last TCTI calls from tabrm"; tail -25 $TCTI_TRACE; }
        kill $SP
    fi
    wait $SP
    echo "=== pidin"
    pidin -p tpm-tis -p tabrm -f anp 2>/dev/null || pidin | grep -E "tpm-tis|tabrm"
    echo "=== slog2"
    slog2info 2>/dev/null | grep -i -E "tabrm|tcti" | tail -15
    echo "=== qnx-tpm autotest done"
) 2>&1 | tee $D/autotest.log
