#!/bin/sh
# Runs on the QNX VM at boot in test images: start the driver, run the
# self-test, save the log, power off (QEMU then exits).
D=/data/qnx-tpm
{
    echo "=== qnx-tpm autotest: $(uname -a)"
    $D/tpm-tis -S
    sleep 1
    ls -l /dev/tpm0
    $D/tpm0-selftest -n 1000
    echo "=== pidin"
    pidin -p tpm-tis
    echo "=== qnx-tpm autotest done"
} > $D/autotest.log 2>&1
cat $D/autotest.log
# vm-test.sh stops QEMU once it sees the line above.
