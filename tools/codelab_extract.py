#!/usr/bin/env python3
"""Pull the command blocks out of codelab/README.md by their markers
(<!-- run:host -->, <!-- run:qnx -->, <!-- run:interactive -->,
<!-- run:host-cleanup -->) so tools/codelab-check.sh can run the guide's
own text.  usage: codelab_extract.py <README.md> <kind>"""
import re
import sys

text = open(sys.argv[1], encoding="utf-8").read()
kind = sys.argv[2]
blocks = re.findall(r"<!-- run:([a-z-]+) -->\s*```sh\n(.*?)```", text, re.S)
out = [b for k, b in blocks if k == kind]
if not out:
    sys.exit(f"no '{kind}' blocks found")
for i, b in enumerate(out, 1):
    print(f"# ---- {kind} block {i}")
    print(b.rstrip())
