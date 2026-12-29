#!/usr/bin/env python3
"""Why the texts of a corpus still read memory raw, counted: the reads the
memory pass left, by what took from its state what it knew of those bytes,
and the writes it kept, by what reads them after - or by what made it give up;
and the loops left whose body is one write of memory (a copy, a fill), by what
first keeps them from being one line (src/mem/why.hpp, PANORAMIX_MEMWHY=1).

    memwhy.py run PANCXX SIGDB LIST OUT [-j N]   decompiles the .hex files LIST
        names (a file of paths, a directory, .hex files), a report each:
        OUT/NAME.why; then prints `sum OUT`
    memwhy.py sum OUT [OUT2]                     the counts by cause (OUT2: after
        a change, beside OUT's)
    memwhy.py show OUT CAUSE [-n N]              the shapes of the places of the
        reads left or the writes kept for CAUSE (a part of its name), the most
        frequent first, an example each: the contract, the place, what did it
    memwhy.py heads OUT [-n N]                   the lines of the loops' bodies past
        which what is known before the loop doesn't hold any more, their shapes,
        the most frequent first, an example each: the contract, what is lost
    memwhy.py selftest
"""
import argparse
import collections
import concurrent.futures
import os
import re
import subprocess
import sys


def paths_of(spec):
    out = []
    for s in spec:
        if os.path.isdir(s):
            out += [os.path.join(s, f) for f in sorted(os.listdir(s)) if f.endswith('.hex')]
        elif s.endswith('.hex'):
            out.append(s)
        else:
            with open(s) as f:
                out += [line.strip() for line in f if line.strip()]
    return out


def run(pancxx, sigdb, spec, out, jobs):
    os.makedirs(out, exist_ok=True)
    env = dict(os.environ, PANORAMIX_MEMWHY='1', PANORAMIX_LOG='error', PANORAMIX_SIGDB=sigdb)

    def one(p):
        with open(os.path.join(out, os.path.basename(p)[:-4] + '.why'), 'wb') as f:
            return p, subprocess.run([pancxx, 'decompile', p, '--no-color', '-j', '1'], env=env, stderr=f,
                                     stdout=subprocess.DEVNULL).returncode
    with concurrent.futures.ThreadPoolExecutor(jobs) as ex:
        bad = [p for p, rc in ex.map(one, paths_of(spec)) if rc]
    for p in bad:
        print('failed: ' + p, file=sys.stderr)
    return 1 if bad else 0


def records(out, kinds=('read', 'write', 'loop')):
    """(name, fields) of each MEMWHY line of those kinds in the reports of the directory
    out, those of the trace each function has in the text"""
    for f in sorted(os.listdir(out)):
        if f.endswith('.why'):
            first, second, now = [], [], None
            with open(os.path.join(out, f), errors='replace') as h:
                for line in h:
                    x = line.rstrip('\n').split('\t')
                    if x[0] != 'MEMWHY' or len(x) < 2:
                        continue
                    if x[1] == 'trace':
                        yield from first
                        first, second = [], []
                        now = first
                    elif x[1] == 'second':
                        now = second = []
                    elif x[1] == 'taken':
                        first = second
                    elif now is not None and len(x) > 2 and x[1] in kinds:
                        now.append((f[:-4], x[1:]))
            yield from first


def place(rng):
    """the word at 64 apart from the others: most code keeps in it where its
    next buffer goes, and what is placed through it is lost with it"""
    return 'mem[64]' if rng == '(range 64 32)' else 'other'


def count(out):
    n, texts = collections.Counter(), collections.defaultdict(set)
    for name, x in records(out):
        k = ('writes kept', x[1]) if x[0] == 'write' else ('loops of one write', x[1]) if x[0] == 'loop' else (
            'reads left', '%s: %s' % (place(x[3]), x[2]))
        n[k] += 1
        texts[k].add(name)
    return n, texts


def summary(out, after=None):
    n, texts = count(out)
    n2, texts2 = count(after) if after else (collections.Counter(), {})
    lines = []
    for what in ('writes kept', 'reads left', 'loops of one write'):
        keys = [k for k in set(n) | set(n2) if k[0] == what]
        tot, tot2 = sum(n[k] for k in keys), sum(n2[k] for k in keys)
        if not keys:
            continue
        lines.append('%s: %d%s' % (what, tot, ' -> %d' % tot2 if after else ''))
        for k in sorted(keys, key=lambda k: (-n[k], -n2[k], k)):
            lines.append('  %8d%s %5.1f%% %4d texts  %s' % (
                n[k], ' -> %8d' % n2[k] if after else '', 100.0 * n[k] / max(tot, 1), len(texts.get(k, ())), k[1]))
    return lines


def shape(rng):
    """a place's shape: the names and most numbers left out"""
    s = re.sub(r'\btmp\d+', 'tmp', rng)
    s = re.sub(r'\bloop\d+', 'loop', s)
    s = re.sub(r'\breturndatasize \d+', 'rds', s)
    return re.sub(r'(?<![\w-])\d+(?![\w-])', lambda m: m.group(0) if m.group(0) in ('0', '1', '4', '20', '32', '64') else 'k', s)


def show(out, cause, top):
    n, texts, ex = collections.Counter(), collections.defaultdict(set), {}
    for name, x in records(out):
        if x[0] == 'write':
            what, rng, why = x[1], x[2], x[3:]
        elif x[0] == 'loop':
            what, rng, why = x[1], x[2] + ' <- ' + x[3], x[4:]
        else:
            what, rng, why = '%s: %s' % (place(x[3]), x[2]), x[3], x[4:]
        if cause not in what:
            continue
        k = (what, x[1] if x[0] == 'read' else '-', shape(rng)[:160])
        n[k] += 1
        texts[k].add(name)
        ex.setdefault(k, (name, rng, why))
    for k, c in n.most_common(top):
        print('%7d %4d texts  %s %s %s' % (c, len(texts[k]), k[0], k[1], k[2]))
        name, rng, why = ex[k]
        print('            %s: %s' % (name, ' | '.join([rng] + list(why))))


def heads(out, top):
    n, texts, ex = collections.Counter(), collections.defaultdict(set), {}
    for name, x in records(out, ('head',)):
        what, value, line, now = (x[1:] + ['-'] * 4)[:4]
        k = shape(line)[:200]
        n[k] += 1
        texts[k].add(name)
        ex.setdefault(k, (name, what, value, line, now))
    for k, c in n.most_common(top):
        print('%7d %4d texts  %s' % (c, len(texts[k]), k))
        name, what, value, line, now = ex[k]
        print('            %s: %s = %s | %s | %s' % (name, what, value, line, now))


SAMPLE = '''MEMWHY\ttrace
MEMWHY\tread\tN\tnever known\t(range 64 32)\t-\t-
MEMWHY\tread\tW\tloop a write may overlap\t(range (add 32 tmp12) 32)\t(range tmp7 32)\t(sized 32 5)
MEMWHY\twrite\tread\t(range tmp3 32)\t-\t(range tmp3 32)
MEMWHY\twrite\tloop\t(range 128 32)\t(continue 1)\t(range tmp4 32)
MEMWHY\thead\t64\t128\t(setmem (range tmp7 32) (sized 32 5))\t-
MEMWHY\tloop\tsource and destination may overlap\t(range tmp3 tmp4)\t(range tmp5 tmp4)\t(while 1)
a line of the log
'''


def selftest():
    import contextlib
    import io
    import tempfile
    with tempfile.TemporaryDirectory() as d:
        a, b = os.path.join(d, 'a'), os.path.join(d, 'b')
        for x, text in ((a, SAMPLE), (b, SAMPLE.replace('MEMWHY\twrite\tloop', 'MEMWHY\tother\tloop'))):
            os.makedirs(x)
            with open(os.path.join(x, 'c1.why'), 'w') as f:
                f.write(text)
        got = [' '.join(x.split()) for x in summary(a)]
        want = ['writes kept: 2', '1 50.0% 1 texts loop', '1 50.0% 1 texts read', 'reads left: 2',
                '1 50.0% 1 texts mem[64]: never known', '1 50.0% 1 texts other: loop a write may overlap',
                'loops of one write: 1', '1 100.0% 1 texts source and destination may overlap']
        assert got == want, got
        got = [' '.join(x.split()) for x in summary(a, b)]
        assert got[0] == 'writes kept: 2 -> 1' and '1 -> 0 50.0% 1 texts loop' in got, got
        o = io.StringIO()
        with contextlib.redirect_stdout(o):
            show(a, 'loop a write may overlap', 5)
        assert o.getvalue().split('\n')[0].split() == '1 1 texts other: loop a write may overlap W (range (add 32 tmp) 32)'.split(), o.getvalue()
        o = io.StringIO()
        with contextlib.redirect_stdout(o):
            heads(a, 5)
        assert o.getvalue().split('\n')[0].split() == '1 1 texts (setmem (range tmp 32) (sized 32 k))'.split(), o.getvalue()
        # (a function's second trace: the first's lines where it isn't taken)
        for end, n in (('', 2), ('MEMWHY\ttaken\n', 1)):
            with open(os.path.join(a, 'c1.why'), 'w') as f:
                f.write(SAMPLE + 'MEMWHY\tsecond\nMEMWHY\twrite\tread\t(range tmp3 32)\t-\t(range tmp3 32)\n' + end + SAMPLE)
            got = [' '.join(x.split()) for x in summary(a)]
            assert got[0] == 'writes kept: %d' % (2 + n), got
        assert shape('(range (add 580 (mask_shl 251 5 0 (returndatasize 12))) 32)') == '(range (add k (mask_shl k k 0 (rds))) 32)'
    print('memwhy selftest: ok')
    return 0


def main(argv=None):
    if (sys.argv[1:] if argv is None else argv) == ['selftest']:
        return selftest()
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest='cmd', required=True)
    r = sub.add_parser('run')
    r.add_argument('pancxx')
    r.add_argument('sigdb')
    r.add_argument('list', nargs='+')
    r.add_argument('out')
    r.add_argument('-j', type=int, default=2)
    s = sub.add_parser('sum')
    s.add_argument('out')
    s.add_argument('after', nargs='?')
    w = sub.add_parser('show')
    w.add_argument('out')
    w.add_argument('cause')
    w.add_argument('-n', type=int, default=20)
    h = sub.add_parser('heads')
    h.add_argument('out')
    h.add_argument('-n', type=int, default=20)
    a = ap.parse_args(argv)
    if a.cmd == 'run':
        rc = run(a.pancxx, a.sigdb, a.list, a.out, a.j)
        print('\n'.join(summary(a.out)))
        return rc
    if a.cmd == 'sum':
        print('\n'.join(summary(a.out, a.after)))
        return 0
    if a.cmd == 'heads':
        heads(a.out, a.n)
        return 0
    show(a.out, a.cause, a.n)
    return 0


if __name__ == '__main__':
    try:
        sys.exit(main())
    except BrokenPipeError:   # (`show ... | head`)
        os.dup2(os.open(os.devnull, os.O_WRONLY), sys.stdout.fileno())
