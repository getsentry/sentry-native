"""Spike helper: print a flamegraph.json tree with symbols, and the inline expansion factor.

Usage: python3 fgtree.py fg.json frames.txt
frames.txt has one "<module> 0x<offset>" line per frame id (SPIKE_DUMP_FRAMES).
Symbolizes with llvm-symbolizer --inlining and reports how many nodes the
backend's inline expansion would produce.
"""

import json
import subprocess
import sys

LLVM = "/usr/lib/llvm-18/bin/llvm-symbolizer"

fg = json.load(open(sys.argv[1]))
lines = open(sys.argv[2]).read().splitlines()

# One query per frame: inline chains come back as several function/location
# pairs followed by an empty line.
names: list[list[str]] = []
for line in lines:
    module, addr = line.rsplit(" ", 1)
    if module == "unknown":
        names.append([f"?? {addr}"])
        continue
    out = subprocess.run(
        [LLVM, "--inlining", "--functions=short", "--obj", module, addr],
        capture_output=True,
        text=True,
    ).stdout.strip().splitlines()
    chain = [out[i] for i in range(0, len(out), 2)]
    names.append(chain or ["??"])

nodes = fg["nodes"]


def show(i: int, depth: int) -> None:
    node = nodes[i]
    chain = names[node["frame_id"]]
    label = chain[-1] + (f"  [+{len(chain) - 1} inlined: {', '.join(chain[:-1])}]" if len(chain) > 1 else "")
    print(f"{'  ' * depth}{node['sample_count']:4d}  {label}")
    for c in node.get("children", []):
        show(c, depth + 1)


for tree in fg["trees"]:
    for r in tree["roots"]:
        show(r, 0)

expanded = sum(len(names[n["frame_id"]]) for n in nodes)
print(
    f"\nnodes={len(nodes)} frames={len(fg['frames'])} "
    f"expanded_nodes={expanded} factor={expanded / len(nodes):.2f}"
)
