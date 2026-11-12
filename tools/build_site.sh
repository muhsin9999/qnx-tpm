#!/usr/bin/env bash
# Builds the public copy of the architecture page (hosted on Vercel; every
# push to master rebuilds it). The page is static: its register recording
# comes from results/2026-11-12-regtrace.log via tools/regtrace_export.py.
#   tools/build_site.sh   -> build/qnx-tpm-architecture/
set -euo pipefail
cd "$(dirname "$0")/.."
OUT=build/qnx-tpm-architecture
mkdir -p "$OUT"
cp viewer/architecture.html "$OUT/index.html"
cp viewer/arch-regtrace.js "$OUT/"
echo "built $OUT:"; ls -l "$OUT"
