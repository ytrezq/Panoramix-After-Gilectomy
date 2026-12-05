#!/usr/bin/env python3
"""A decompiled function's skeleton, for a reviewer: its control flow and its
effects - conditions, loops and their labels, requires, reverts, asserts,
returns, calls, events, storage writes - with the text's line numbers and
indentation. Memory writes and temporaries are left out and counted; read the
full lines of the text where a check needs them.

    review_skeleton.py TEXT              (the list of the text's defs: line, lines, name)
    review_skeleton.py TEXT NAME...      (the skeleton of each def whose name starts with NAME;
                                          a selector 0x12345678 finds its unknown12345678)
    review_skeleton.py TEXT NAME --width N   (lines cut at N characters; 200 by default)
"""
import argparse
import re
import sys

DEF = re.compile(r'^def (\w+)')
FLOW = re.compile(r'^\s*(if |elif |else:|while |for |loop\w*:|require |revert|assert |return|stop\b|log |call |'
                  r'static call|delegate|create|selfdestruct|continue|break|goto |invalid|Decompilation aborted)')
CALL = re.compile(r'\bcall\b(?!\.)|\bdelegate\b|\bcreate2?\(|selfdestruct')   # (not call.data)
ASSIGN = re.compile(r'^\s*([A-Za-z_][\w.]*)(\[|\.|\s*=[^=])')
TEMP = re.compile(r'^_\d+$|^_param\d+$|^(idx|s|t|u|i|j|k|copied|x|y)$')


def defs(lines):
    out = []
    for n, l in enumerate(lines, 1):
        m = DEF.match(l)
        if m:
            out.append([m.group(1), n, None, l])
    for i, d in enumerate(out):
        d[2] = (out[i + 1][1] - 1) if i + 1 < len(out) else len(lines)
    return out


def storage_names(lines):
    names, on = set(), False
    for l in lines:
        if l.startswith('def storage:'):
            on = True
            continue
        if on:
            if not l.startswith('  '):
                break
            names.add(l.split()[0])
    return names


def skeleton(lines, start, end, stor, width):
    mem = temps = 0
    out = []
    for n in range(start, end + 1):
        l = lines[n - 1]
        s = l.strip()
        if not s:
            continue
        keep = n == start or FLOW.match(l) or CALL.search(l)
        if not keep:
            if s.startswith('mem['):
                mem += 1
                continue
            m = ASSIGN.match(l)
            if m:
                base = m.group(1).split('.')[0]
                if base in stor or base.startswith('stor'):
                    keep = True
                elif TEMP.match(base):
                    temps += 1
                    continue
                else:
                    keep = True   # a name of the text's own: shown, it may be storage
        if keep:
            t = l if len(l) <= width else l[:width] + ' ...[%d chars]' % len(l)
            out.append('%6d  %s' % (n, t))
    return out, mem, temps


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('text')
    ap.add_argument('names', nargs='*')
    ap.add_argument('--width', type=int, default=200)
    a = ap.parse_args()
    lines = open(a.text, errors='replace').read().split('\n')
    ds = defs(lines)
    if not a.names:
        for name, start, end, _ in ds:
            print('%6d  %5d lines  %s' % (start, end - start + 1, name))
        return 0
    stor = storage_names(lines)
    found = 0
    for want in a.names:
        if re.fullmatch(r'0x[0-9a-fA-F]{8}', want):
            want = 'unknown' + want[2:].lower()
        for name, start, end, head in ds:
            if not name.startswith(want):
                continue
            found += 1
            out, mem, temps = skeleton(lines, start, end, stor, a.width)
            print('# %s: lines %d-%d (%d), %d shown; %d memory writes and %d temporaries left out' % (
                name, start, end, end - start + 1, len(out), mem, temps))
            print('\n'.join(out))
            print()
    if not found:
        print('no def named %s' % ' or '.join(a.names), file=sys.stderr)
        return 1
    return 0


if __name__ == '__main__':
    sys.exit(main())
