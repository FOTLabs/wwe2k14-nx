#!/usr/bin/env python3
"""Compare final cumulative WWE stage buckets from two controlled console runs.

Use the same match, camera, clocks, resolution and warm caches in both runs.
Draw-count buckets alone do not make unrelated scenes comparable.
"""
import argparse
import json
import re
from pathlib import Path


def read(path):
    buckets = {}
    for line in path.read_text(errors="replace").splitlines():
        match = re.search(r"\[stages\]   phase (.*?) (\d+) frames: (.*)", line)
        if not match or "menu (<300)" in match[1]:
            continue
        fields = {"frames": int(match[2])}
        for field in match[3].split(", "):
            value = re.fullmatch(r"(.+?) (-?[\d.]+)", field)
            if value:
                fields[value[1]] = float(value[2])
        buckets[match[1]] = fields
    return buckets


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("control", type=Path)
    parser.add_argument("candidate", type=Path)
    args = parser.parse_args()
    control, candidate = read(args.control), read(args.candidate)
    result = {}
    for bucket in sorted(control.keys() & candidate.keys()):
        a, b = control[bucket], candidate[bucket]
        result[bucket] = {
            "control": a,
            "candidate": b,
            "delta_ms": {k: round(b[k] - a[k], 3) for k in
                         ("frame", "main cpu", "render cpu", "render busy", "gpu")
                         if k in a and k in b},
        }
    print(json.dumps(result, indent=2))
    if not result:
        parser.error("no common gameplay buckets; capture comparable match play first")


if __name__ == "__main__":
    main()
