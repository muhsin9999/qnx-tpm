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
    echo "--- 0. register trace: one TPM2_Startup and one GetRandom, every register access"
    $D/tpm-regtrace > /tmp/regtrace.txt; grep INFO /tmp/regtrace.txt
    [ -n "${REGTRACE_DUMP:-}" ] && grep "^REG " /tmp/regtrace.txt
    echo "--- 1. driver"
    if ! $D/tpm-tis -S ${TPM_TIS_ARGS:-}; then
        echo "driver did not start"
        echo "=== qnx-tpm autotest done"
        exit 0
    fi
    sleep 1
    ls -l /dev/tpm0
    if [ -n "${RTCHECK:-}" ]; then
        T=${RT_SECS:-20}
        echo "--- 7. real-time check: a 1 kHz loop at FIFO 50 and a TPM-busy app at priority 10, both on CPU 0"
        echo "--- 7a. loop alone"
        $D/tpm-rtcheck loop -k -p 50 -t $T
        echo "--- 7b. loop + TPM load, driver at the client's priority (default)"
        slay -f tpm-tis >/dev/null 2>&1; sleep 1; on -C 0 $D/tpm-tis ${TPM_TIS_ARGS:-}; sleep 1
        on -p 10 $D/tpm-rtcheck load -t $((T+2)) & L=$!; sleep 1
        $D/tpm-rtcheck loop -k -p 50 -t $T; wait $L
        echo "--- 7c. loop + TPM load, driver at fixed priority 60 (no inheritance)"
        slay -f tpm-tis >/dev/null 2>&1; sleep 1; on -C 0 $D/tpm-tis -P 60 ${TPM_TIS_ARGS:-}; sleep 1
        on -p 10 $D/tpm-rtcheck load -t $((T+2)) & L=$!; sleep 1
        $D/tpm-rtcheck loop -k -p 50 -t $T; wait $L
        slay -f tpm-tis >/dev/null 2>&1
        echo "=== qnx-tpm autotest done"
        exit 0
    fi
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
    echo "--- 6. OTA gate: install only the update the TPM was provisioned for"
    O=$D/ota
    rm -rf /tmp/ota-state
    TSS2_LOG=all+none $D/ota-gate provision $O/update-v2.bin /tmp/ota-state
    echo "--- 6a. genuine update"
    TSS2_LOG=all+none $D/ota-gate install $O/update-v2.bin /tmp/ota-state
    echo "--- 6b. same update with one byte changed"
    TSS2_LOG=all+none $D/ota-gate install $O/update-v2-tampered.bin /tmp/ota-state
    echo "--- 6c. genuine update again"
    TSS2_LOG=all+none $D/ota-gate install $O/update-v2.bin /tmp/ota-state
    echo "--- 5. crash: kill the driver under SLM while an app is using the TPM"
    slay -f tpm-tis tabrm >/dev/null 2>&1
    sleep 1
    TCTI_TPMDEV_TRACE=${TCTI_TRACE:-} $D/bin/slm $D/slm-tpm.xml &
    n=0; while [ ! -e /dev/tpmrm0 -a $n -lt 50 ]; do sleep 0.1; n=$((n+1)); done
    echo "driver pid before: $(pidin -p tpm-tis -f a 2>/dev/null | tail -1), tabrm pid: $(pidin -p tabrm -f a 2>/dev/null | tail -1)"
    TSS2_LOG=all+none $D/tpm-heartbeat -k -t 8 -i 20 &
    HB=$!
    sleep 3
    echo "      killing tpm-tis with SIGSEGV at $(date +%T)"
    slay -s SEGV tpm-tis
    wait $HB
    [ -n "${TCTI_TRACE:-}" ] && grep -E "connection lost|reopened" $TCTI_TRACE
    echo "driver pid after:  $(pidin -p tpm-tis -f a 2>/dev/null | tail -1), tabrm pid: $(pidin -p tabrm -f a 2>/dev/null | tail -1)"
    $D/tpm0-selftest -n 0 >/dev/null 2>&1; true
    echo "=== pidin"
    pidin -p tpm-tis -p tabrm -f anp 2>/dev/null || pidin | grep -E "tpm-tis|tabrm"
    echo "=== slog2"
    slog2info 2>/dev/null | grep -i -E "tabrm|tcti" | tail -15
    echo "=== qnx-tpm autotest done"
) 2>&1 | tee $D/autotest.log
