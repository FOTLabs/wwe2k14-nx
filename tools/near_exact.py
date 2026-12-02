#!/usr/bin/env python3
"""wwe2k14 (2026-12-02), renut-ultimate port 140 (blur-nx's near-exact #19): the conditional divide-by-zero traps and twi
asserts of the generated code get the test `REX_NX_TRAPS_ON && (C)`.

  `if (C) ppc_trap(ctx, base, 0|22);`                       (app/generated/default/*_recomp.*.cpp)
  `if (C) { <sync>; ppc_trap(ctx, base, 0|22); <sync>; }`   (the localized copies, app/generated/hot/*.h)

On a hit ppc_trap only logs a warning and the game goes on, so with REX_NX_NO_TRAPS (CMake WWE_NX_NO_TRAPS,
REX_NX_TRAPS_ON 0 in rex/ppc/diet_ops.h) the compiler drops the test and nothing but the log line changes. Without it
REX_NX_TRAPS_ON is 1 and the code is what it was. Unconditional traps and the service traps (20, 26) are left alone.
WWE 2K14's PC census (2026-12-02, menus and two matches): 0 trap hits.

  python tools/near_exact.py --gen app/generated/default [--hot app/generated/hot] [--check]
Idempotent (a rewritten test no longer matches). Run it after every code generation, before the build.
"""
import argparse
import glob
import os
import re
import sys

TRAP = re.compile(r'ppc_trap\(ctx, base, (?:0|22)\);')


def rewrite_line(line):
    """`\\tif (C) ...ppc_trap...` -> `\\tif (REX_NX_TRAPS_ON && (C)) ...`, or None when the line is not such a trap."""
    if not line.startswith('\tif (') or 'REX_NX_TRAPS_ON' in line or not TRAP.search(line):
        return None
    start = len('\tif (')
    depth = 1
    i = start
    while i < len(line) and depth:
        c = line[i]
        if c == '(':
            depth += 1
        elif c == ')':
            depth -= 1
        i += 1
    if depth:
        return None
    cond = line[start:i - 1]
    rest = line[i:]
    # the trap must be the guarded statement itself, not something after it
    body = rest.lstrip()
    if not (body.startswith('ppc_trap(') or (body.startswith('{') and TRAP.search(body))):
        return None
    return '\tif (REX_NX_TRAPS_ON && (' + cond + '))' + rest


def process(paths, check):
    sites = changed = 0
    for path in paths:
        text = open(path, encoding='utf-8', newline='').read()
        out = []
        n = 0
        for line in text.splitlines(keepends=True):
            new = rewrite_line(line)
            if new is not None:
                n += 1
                line = new
            out.append(line)
        if n:
            sites += n
            changed += 1
            if not check:
                open(path, 'w', encoding='utf-8', newline='').write(''.join(out))
    return sites, changed


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--gen', required=True)
    ap.add_argument('--hot')
    ap.add_argument('--check', action='store_true', help='report only')
    args = ap.parse_args()
    gen = sorted(glob.glob(os.path.join(args.gen, '*_recomp.*.cpp')))
    if not gen:
        sys.exit('near_exact: no generated sources in %s' % args.gen)
    s1, c1 = process(gen, args.check)
    s2 = c2 = 0
    if args.hot:
        s2, c2 = process(sorted(glob.glob(os.path.join(args.hot, '*.h'))), args.check)
    print('near_exact: %d trap tests in %d generated files, %d in %d copies%s'
          % (s1, c1, s2, c2, ' (check only)' if args.check else ''))


if __name__ == '__main__':
    main()
