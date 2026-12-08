#!/bin/sh
# Check that every C snippet in the codelab is copied verbatim from
# counter/counter.c, the program that is compiled with qcc and run in the VM.
# Exit 0 if all match. SPDX-License-Identifier: Apache-2.0
d=$(cd "$(dirname "$0")" && pwd)
python3 - "$d/live-upgrade-a-resource-manager.md" "$d/counter/counter.c" <<'PY'
import re, sys
md = open(sys.argv[1]).read(); src = open(sys.argv[2]).read()
blocks = re.findall(r"```c\n(.*?)\n```", md, re.S)
bad = [b for b in blocks if b not in src]
for b in bad:
    print("not in counter.c:\n" + b.splitlines()[0])
print(f"codelab: {len(blocks) - len(bad)} of {len(blocks)} C snippets match counter.c")
sys.exit(1 if bad or not blocks else 0)
PY
