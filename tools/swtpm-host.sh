#!/usr/bin/env bash
# Start or stop a software TPM 2.0 (swtpm) on this PC for the host tests.
#   tools/swtpm-host.sh start [port]   (control channel on port+1)
#   tools/swtpm-host.sh stop
# Its state lives in build/swtpm-host/ and is wiped on every start, so each
# test run begins with a factory-fresh TPM. No TPM2_Startup is sent: the
# tests send it themselves, exactly as the QNX bring-up must.
set -euo pipefail
cd "$(dirname "$0")/.."
DIR=build/swtpm-host
PORT=${2:-23310}
case "${1:-}" in
  start)
    "$0" stop >/dev/null 2>&1 || true
    rm -rf "$DIR"; mkdir -p "$DIR"
    swtpm socket --tpm2 --tpmstate dir="$DIR" \
      --server type=tcp,port="$PORT" --ctrl type=tcp,port=$((PORT + 1)) \
      --flags not-need-init --pid file="$DIR/pid" --log file="$DIR/log" -d
    for _ in $(seq 50); do [ -s "$DIR/pid" ] && break; sleep 0.1; done
    echo "swtpm running on 127.0.0.1:$PORT (pid $(cat "$DIR/pid"))" ;;
  stop)
    [ -s "$DIR/pid" ] && kill "$(cat "$DIR/pid")" 2>/dev/null || true
    rm -f "$DIR/pid" ;;
  *) echo "usage: $0 start [port] | stop" >&2; exit 1 ;;
esac
