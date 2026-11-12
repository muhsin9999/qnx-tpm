#!/usr/bin/env bash
# Build (or rebuild) the QNX 8.0 test VM in ~/qnxvm-tpm with our programs.
#   tools/qnx/vm-image.sh [--autotest]
# Needs: source ~/qnx800/qnxsdp-env.sh, and `make qnx` done.
set -euo pipefail
REPO=$(cd "$(dirname "$0")/../.." && pwd)
VM=${QNX_TPM_VM:-$HOME/qnxvm-tpm}
AUTOTEST=""
[ "${1:-}" = --autotest ] && AUTOTEST="[uid=0 gid=0 perms=644] qnx-tpm/AUTOTEST=$REPO/tools/qnx/vm/data_files.custom"
# Optional test settings for autorun.sh, e.g. AUTOTEST_ENV="SELFTEST_N=100 TPM_TIS_ARGS=-v"
AUTOENV=""
if [ -n "${AUTOTEST_ENV:-}" ]; then
    mkdir -p "$REPO/build"; printf '%s\n' $AUTOTEST_ENV > "$REPO/build/autotest.env"
    AUTOENV="[uid=0 gid=0 perms=644] qnx-tpm/autotest.env=$REPO/build/autotest.env"
fi
mkdir -p "$VM/local/snippets"
python3 "$REPO/tools/make_update.py" "$REPO/build/ota" >/dev/null
sed -e "s|@BUILD@|$REPO/build|g" -e "s|@OUT@|$REPO/build/qnx|g" -e "s|@TOOLS@|$REPO/tools/qnx|g" -e "s|@AUTOTEST@|$AUTOTEST|" -e "s|@AUTOENV@|$AUTOENV|" \
    "$REPO/tools/qnx/vm/data_files.custom" > "$VM/local/snippets/data_files.custom"
cp "$REPO/tools/qnx/vm/post_start.custom" "$VM/local/snippets/post_start.custom"
cd "$VM"
mkqnximage --type=qemu --arch=x86_64 --cpu=2 --ram=512M --hostname=qnxtpm --ssh-ident=none \
    --macaddr=52:54:00:23:65:44 --build="${QNX_TPM_BUILD:-all}" | grep -v "^ *$" | tail -2
echo "VM image ready in $VM"
