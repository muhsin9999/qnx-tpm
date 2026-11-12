#!/usr/bin/env bash
# Test codelab/README.md by running its own command blocks, verbatim, from
# scratch: a fresh clone of this repository (committed state), a fresh
# mkqnximage VM, then every QNX block on the booted VM. Only three things
# are substituted, and each is printed:
#   - `sudo apt-get install` becomes a check that the packages are installed
#   - the GitHub clone URL becomes this local repository (it is private
#     until submission)
#   - WORK points at a fresh directory under build/
# The interactive QEMU block is run headless with the same options, and the
# QNX blocks run as a boot-time script instead of being typed in.
set -euo pipefail
REPO=$(cd "$(dirname "$0")/.." && pwd)
GUIDE=$REPO/codelab/README.md
WORK=$REPO/build/codelab-run
rm -rf "$WORK"; mkdir -p "$WORK"
X() { python3 "$REPO/tools/codelab_extract.py" "$GUIDE" "$1"; }

echo "== substitutions"
HOST=$WORK/host.sh
{
  echo "set -euo pipefail"
  X host | sed -e "s|^sudo apt-get install -y \(.*\)$|dpkg -s \1 >/dev/null \&\& echo 'packages installed: \1'|" \
               -e "s|^export WORK=.*|export WORK=$WORK|" \
               -e "s|git clone https://github.com/muhsin9999/qnx-tpm.git|git clone -q $REPO|"
} > "$HOST"
grep -n -E "dpkg -s|export WORK|git clone" "$HOST" | sed 's/^/   /'

echo "== host blocks"
bash "$HOST" > "$WORK/host.log" 2>&1 || { tail -30 "$WORK/host.log"; echo "FAIL  host blocks"; exit 1; }
grep -E "tpm-tis|test_tis:|test_swtpm:" "$WORK/host.log" | sed 's/^/   /'

echo "== QNX blocks as a boot script"
VM=$WORK/vm
{
  echo '#!/bin/sh'
  echo 'echo "=== qnx-tpm autotest: codelab"'
  X qnx
  echo 'echo "=== qnx-tpm autotest done"'
} > "$WORK/codelab-qnx.sh"
chmod +x "$WORK/codelab-qnx.sh"
sed -i "s|^\[uid=0 gid=0 perms=755\] qnx-tpm/autorun.sh=.*|[uid=0 gid=0 perms=755] qnx-tpm/autorun.sh=$WORK/codelab-qnx.sh\n[uid=0 gid=0 perms=644] qnx-tpm/AUTOTEST=$WORK/codelab-qnx.sh|" \
    "$VM/local/snippets/data_files.custom"
cp "$REPO/tools/qnx/vm/post_start.custom" "$VM/local/snippets/post_start.custom"
( source ~/qnx800/qnxsdp-env.sh >/dev/null; cd "$VM" && mkqnximage --type=qemu --arch=x86_64 --cpu=2 --ram=512M \
    --hostname=qnxtpm --ssh-ident=none --build=all >/dev/null )

echo "== boot (the guide's QEMU command, headless)"
QEMU=$(X interactive | grep -v '^#' | sed -e 's/\\$//' | tr '\n' ' ' | sed -e 's/^ *cd [^ ]* *//')
QEMU=${QEMU//\$WORK/$WORK}
[ -w /dev/kvm ] || QEMU=${QEMU//--enable-kvm --cpu host/--cpu max}
QEMU=${QEMU//-nographic/-display none -monitor none -serial file:$WORK/console.log -no-reboot}
echo "   $QEMU"
cd "$VM"
eval "exec $QEMU" &   # exec: QPID is QEMU itself, so the kill below stops it
QPID=$!
for _ in $(seq 180); do
    grep -q "=== qnx-tpm autotest done" "$WORK/console.log" 2>/dev/null && break
    kill -0 $QPID 2>/dev/null || break
    sleep 1
done
kill $QPID 2>/dev/null || true; wait $QPID 2>/dev/null || true
for p in $(pgrep -x swtpm); do grep -q "$WORK" /proc/$p/cmdline 2>/dev/null && kill $p; done
tr -d '\r' < "$WORK/console.log" | sed -n '/=== qnx-tpm autotest: codelab/,/=== qnx-tpm autotest done/p' > "$WORK/qnx.log"
cat "$WORK/qnx.log"

echo "== checks"
fails=0
check() { if eval "$2"; then echo "PASS  $1"; else echo "FAIL  $1"; fails=$((fails+1)); fi; }
L=$WORK/qnx.log
check "driver serves /dev/tpm0"                       "grep -q 'serving /dev/tpm0' $L"
check "self-test passes"                              "grep -q 'SELFTEST PASSED' $L"
check "tabrm publishes /dev/tpmrm0"                   "grep -q '/dev/tpmrm0' $L && ! grep -q 'tpmrm0: No such file' $L"
check "tpm2_getcap reports the manufacturer"          "grep -q 'TPM2_PT_MANUFACTURER' $L"
check "secret unsealed for the genuine file (twice)"  "[ \$(grep -c '^unlock-code-4711' $L) -eq 2 ]"
check "TPM refused for the tampered file"             "grep -q 'policy check failed' $L"
[ $fails -eq 0 ] && echo "CODELAB CHECK PASSED" || { echo "CODELAB CHECK FAILED ($fails)"; exit 1; }
