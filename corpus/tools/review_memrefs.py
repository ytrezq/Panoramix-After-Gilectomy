#!/usr/bin/env python3
"""The references to raw memory a decompiled text keeps, for a reviewer
looking for the source's variables the text shows as `mem[...]`.

    review_memrefs.py TEXT              (per def: line, lines, references to raw memory, the
                                         lines holding them: writes, names set, effects, other)
    review_memrefs.py TEXT NAME...      (each def whose name starts with NAME - a selector
                                         0x12345678 finds its unknown12345678: the places read
                                         or written, most frequent first, then every line
                                         holding one, with its kind)
    review_memrefs.py TEXT NAME --width N   (lines cut at N characters; 200 by default)
    review_memrefs.py --tsv TEXT...     (one line per text: name, defs, lines, references,
                                         writes, names, effects)
    review_memrefs.py --selftest        (checks the parsing on a small text; 0 when right)

A line's kind: W a write of memory (`mem[...] = ...`), N a name set from memory
(`_8 = mem[_5 + 32]`), E an effect or a test reading memory (a call's
arguments, an event, a revert, a return, a require, an if or a while, a
storage write), O any other line. A place is the text of what is inside
`mem[...]`, as printed. Memory the text says by its object's variable
(`_5[idx]`, `_5[0 len _8]`, `_5.length`, `_5.data[4 len 32]`, `_7.field_256`, `mem128[idx]`: DESIGN.md) is not raw:
not counted, its number given beside a def's; a line that writes such a place
is a write of memory all the same.
"""
import argparse
import collections
import os
import re
import sys

DEF = re.compile(r'^def (\w+)')
EFFECT = re.compile(r'^\s*(args |log |revert|return|require |assert |if |elif |while |call |static call|delegate|'
                    r'create|selfdestruct|code:|value |gas )')
NAME = re.compile(r'^\s*_\w+ = ')
# a place of an object of memory, from a variable that holds where it is; one
# that holds the bytes a call returned (`_2[k len n]` are some of those)
OBJECT = re.compile(r'(?<![\w.])(_\d+|[a-z]|idx|mem\d+)(?=\.length\b|\.field_\d|\.data\[|\[)')
HOLDS_BYTES = re.compile(r'^\s*(_\d+) = ext_call\.return_data\[all\]$')
OBJECT_WRITE = re.compile(r'^(?:_\d+|[a-z]|idx|mem\d+)(?:\.length|\.field_\d+|(?:\.data)?\[.*\])+(?: [-+]?= |\+\+$|--$)')
STORE = re.compile(r'^\s*(stor\w*|[A-Za-z]\w*)(\[[^=]*\]|\.field_\d+)*(\.\w+)* = ')


def places(line):
    """the places of the `mem[...]` in line, brackets matched"""
    out = []
    i = 0
    while True:
        i = line.find('mem[', i)
        if i < 0:
            return out
        if i > 0 and (line[i - 1].isalnum() or line[i - 1] == '_'):
            i += 4
            continue
        depth, j = 1, i + 4
        while j < len(line) and depth:
            if line[j] == '[':
                depth += 1
            elif line[j] == ']':
                depth -= 1
            j += 1
        out.append(line[i + 4:j - 1])
        i = j


def kind(line):
    s = line.strip()
    if (s.startswith('mem[') and ' = ' in s) or OBJECT_WRITE.match(s):
        return 'W'
    if NAME.match(line):
        return 'N'
    if EFFECT.match(line) or STORE.match(line):
        return 'E'
    return 'O'


def defs(lines):
    out = []
    for n, l in enumerate(lines, 1):
        m = DEF.match(l)
        if m:
            out.append([m.group(1), n, None])
    for i, d in enumerate(out):
        d[2] = (out[i + 1][1] - 1) if i + 1 < len(out) else len(lines)
    return out


def count(lines, start, end):
    refs, kinds = 0, collections.Counter()
    for n in range(start, end + 1):
        p = places(lines[n - 1])
        if p:
            refs += len(p)
            kinds[kind(lines[n - 1])] += 1
    return refs, kinds


def objects(body):
    """how many places a def's lines say by their object's variable"""
    held = {m.group(1) for m in map(HOLDS_BYTES.match, body) if m}
    return sum(x not in held for l in body for x in OBJECT.findall(l))


def main(argv=None):
    ap = argparse.ArgumentParser()
    ap.add_argument('text', nargs='+')
    ap.add_argument('--width', type=int, default=200)
    ap.add_argument('--tsv', action='store_true')
    a = ap.parse_args(argv)
    if a.tsv:
        for t in a.text:
            lines = open(t, errors='replace').read().split('\n')
            refs, kinds = count(lines, 1, len(lines))
            print('\t'.join(str(x) for x in (os.path.basename(t).rsplit('.', 1)[0], len(defs(lines)), len(lines),
                                             refs, kinds['W'], kinds['N'], kinds['E'])))
        return 0
    lines = open(a.text[0], errors='replace').read().split('\n')
    ds = defs(lines)
    names = a.text[1:]
    if not names:
        rows = []
        for name, start, end in ds:
            refs, kinds = count(lines, start, end)
            rows.append((refs, name, start, end, kinds))
        tr = sum(r[0] for r in rows)
        print('# %d references to raw memory in %d defs; by def, most first' % (tr, len(ds)))
        print('#   line  lines   refs  in lines: W writes  N names  E effects  O other   def')
        for refs, name, start, end, k in sorted(rows, key=lambda r: (-r[0], r[2])):
            print('%8d %6d %6d  %5d %5d %5d %5d   %s' % (start, end - start + 1, refs, k['W'], k['N'], k['E'], k['O'],
                                                        name))
        return 0
    found = 0
    for want in names:
        if re.fullmatch(r'0x[0-9a-fA-F]{8}', want):
            want = 'unknown' + want[2:].lower()
        for name, start, end in ds:
            if not name.startswith(want):
                continue
            found += 1
            refs, kinds = count(lines, start, end)
            said = objects(lines[start:end])
            print('# %s: lines %d-%d (%d); %d references to raw memory in %d lines: %d writes (W), %d names (N), '
                  '%d effects (E), %d other (O)%s' % (
                      name, start, end, end - start + 1, refs, sum(kinds.values()), kinds['W'], kinds['N'], kinds['E'],
                      kinds['O'], '; %d by their object\'s variable' % said if said else ''))
            at = collections.defaultdict(list)
            shown = []
            for n in range(start, end + 1):
                l = lines[n - 1]
                p = places(l)
                if not p:
                    continue
                for x in p:
                    at[x].append(n)
                t = l if len(l) <= a.width else l[:a.width] + ' ...[%d chars]' % len(l)
                shown.append('%6d %s  %s' % (n, kind(l), t))
            print('## the places, most frequent first: count, lines')
            for x, ns in sorted(at.items(), key=lambda kv: (-len(kv[1]), kv[1][0])):
                more = ' ...' if len(ns) > 12 else ''
                px = x if len(x) <= 80 else x[:80] + '...'
                print('%5d  mem[%s]  %s%s' % (len(ns), px, ' '.join(str(n) for n in ns[:12]), more))
            print('## the lines')
            print('\n'.join(shown))
            print()
    if not found:
        print('no def named %s' % ' or '.join(names), file=sys.stderr)
        return 1
    return 0


SAMPLE = '''def f(_param1) payable:
  _5 = mem[64]
  mem[_5] = 0x1234 << 224
  mem[_5 + 4] = mem[mem[64] + 32] + stor_mem[3]
  call _param1.mem[_5 len 4] with:
       args mem[_5 + 4]
  revert with memory
    from mem[64]
     len _5 - mem[64] + 4

def g():
  stor3[caller] = mem[0]
  return 1
'''


def selftest():
    import contextlib
    import io
    import tempfile
    fails = []

    def check(what, got, want):
        if got != want:
            fails.append('%s: %r, not %r' % (what, got, want))

    check('places nested', places('mem[_5 + 4] = mem[mem[64] + 32] + 1'), ['_5 + 4', 'mem[64] + 32'])
    check('places in a name', places('x = stor_mem[3] + summem[1]'), [])
    check('places after a call', places('call _p.mem[_5 len 4]'), ['_5 len 4'])
    for line, want in (('  mem[_5] = 1', 'W'), ('  _8 = mem[_5 + 32]', 'N'), ('  revert with memory', 'E'),
                       ('       args mem[_5 + 4]', 'E'), ('  stor3[caller] = mem[0]', 'E'),
                       ('  if mem[0] == 1:', 'E'), ('    from mem[64]', 'O'),
                       ('  _5[idx] = mem[_7 + s]', 'W'), ('  _7.field_256 += mem[0]', 'W'), ('  mem128.length = mem[0]', 'W'),
                       ('  _8 = _5[idx] + mem[0]', 'N'), ('  if idx >= _5.length and mem[0]:', 'E')):
        check('kind of %r' % line, kind(line), want)
    for line, want in (('_5[idx] = _7.field_256', 2), ('x = _2[_33 + 32 len _34]', 0), ('stor5[_5.length] = 1', 1),
                       ('_5[0 len _8] = _7[1 len 2]', 2), ('balances[_5] = _param1[0]', 0), ('while idx < mem128.length:', 1),
                       ('_5.data[0 len _8] = call.data[4 len _8]', 1)):
        check('objects of %r' % line, objects(['  _2 = ext_call.return_data[all]', line]), want)
    lines = SAMPLE.split('\n')
    check('defs', [tuple(d) for d in defs(lines)], [('f', 1, 10), ('g', 11, len(lines))])
    refs, kinds = count(lines, 1, 10)
    check('refs of f', refs, 8)
    check('kinds of f', dict(kinds), {'N': 1, 'W': 2, 'E': 2, 'O': 2})
    with tempfile.TemporaryDirectory() as d:
        t = os.path.join(d, 'c1.txt')
        open(t, 'w').write(SAMPLE)
        for argv, want in ((['--tsv', t], 'c1\t2\t%d\t9\t2\t1\t3' % len(lines)),
                           ([t], '# 9 references to raw memory in 2 defs; by def, most first'),
                           ([t, 'f'], '# f: lines 1-10 (10); 8 references to raw memory in 7 lines: 2 writes (W), '
                                      '1 names (N), 2 effects (E), 2 other (O)')):
            o = io.StringIO()
            with contextlib.redirect_stdout(o):
                rc = main(argv)
            check('exit of %s' % argv[:-1], rc, 0)
            check('first line of %s' % argv[:-1], o.getvalue().split('\n')[0], want)
    for f in fails:
        print('FAIL', f)
    print('review_memrefs selftest: %d failed' % len(fails))
    return 1 if fails else 0


if __name__ == '__main__':
    sys.exit(selftest() if sys.argv[1:] == ['--selftest'] else main())
