#!/usr/bin/env bash
# Start/stop the software TPM that QEMU's tpm-tis device talks to.
#   tools/qnx/tpm-sock.sh start <dir>   -> <dir>/swtpm.sock, state in <dir>/tpmstate
#   tools/qnx/tpm-sock.sh stop <dir>
# QEMU powers the TPM on through the control socket; TPM2_Startup is then
# sent by our driver (tpm-tis -S), as no firmware runs before QNX here.
set -euo pipefail
DIR=$2
case "$1" in
  start)
    mkdir -p "$DIR/tpmstate"
    swtpm socket --tpm2 --tpmstate dir="$DIR/tpmstate" \
      --ctrl type=unixio,path="$DIR/swtpm.sock" \
      --pid file="$DIR/swtpm.pid" --log file="$DIR/swtpm.log",level=1 -d
    for _ in $(seq 50); do [ -S "$DIR/swtpm.sock" ] && break; sleep 0.1; done ;;
  stop)
    [ -s "$DIR/swtpm.pid" ] && kill "$(cat "$DIR/swtpm.pid")" 2>/dev/null || true ;;
esac
