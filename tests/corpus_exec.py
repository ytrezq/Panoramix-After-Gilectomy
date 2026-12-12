#!/usr/bin/env python3
"""Execution regression tests on contracts of the repository's compiled corpus,
run by `make check` (`python3 tests/corpus_exec.py BUILD`): the cases of
tests/corpus_exec/*.txt, each contract decompiled by BUILD/pancxx and checked
by execution, so that a bug the manual review found and a fix removed can't
come back unseen.

    tests/corpus_exec.py BUILD [CASES.txt...] [-j N] [--show N]

A case file's lines are `ID CHECK [ARGS...]`, with comment lines before each
case saying why (the finding, the fix). ID is an id of
corpus/review/contracts.jsonl: its reviewed build, taken from
corpus/compiled/PROGRAM.tar.xz - or `corpus:NAME`, tests/corpus/NAME.hex (a
bytecode of no source in the corpus: the user's). CHECK is one of:

  decompile        pancxx decompiles it: exit status 0 and a text with defs
                   (a crash, a hang, an error fails); every case also needs the
                   same text at -j 2 (the printers' worker threads)
  text ARGS...     text_check run ARGS on that text, with the side information
                   of pancxx's JSON (where unknown functions' params are) and
                   the signature database: no call different, no call where the
                   text runs out of its limits (`exhausted`) while the EVM ended,
                   no line unparsed, in each world run
  stage ARGS...    stagecheck --quiet ARGS on the contract: no call different,
                   no bug, at every stage checked

An ARGS word `pancxx:--option` is not given to the check but to the decompilation
of the case (`c00144 text pancxx:--exact-memory --seed 3 ...`): the contract is
decompiled with that option for the case.

The signature database is BUILD/sigdb2.bin, else $PANORAMIX_SIGDB; without one
the cases run with the functions unnamed. The contracts and texts are kept in
BUILD/corpus_exec/.
"""
import argparse
import concurrent.futures
import glob
import importlib.util
import json
import os
import re
import subprocess
import sys
import tarfile

HERE = os.path.dirname(os.path.abspath(__file__))
CXX = os.path.dirname(HERE)
CONTRACTS = os.path.join(CXX, 'corpus', 'review', 'contracts.jsonl')
COMPILED = os.path.join(CXX, 'corpus', 'compiled')
CHECKS = ('decompile', 'text', 'stage')
TIMEOUT = 900


def pancxx_options(args):
    """([the options of the decompilation], [the other args]): `pancxx:--option` words are the first"""
    opts = [a[len('pancxx:'):] for a in args if a.startswith('pancxx:')]
    return opts, [a for a in args if not a.startswith('pancxx:')]


def read_cases(paths):
    """[(file, line, id, check, args, why)]"""
    cases = []
    for path in paths:
        why = []
        for no, line in enumerate(open(path), 1):
            s = line.strip()
            if not s:
                why = []
                continue
            if s.startswith('#'):
                why.append(s.lstrip('#').strip())
                continue
            parts = s.split()
            if len(parts) < 2 or parts[1] not in CHECKS or not re.fullmatch(r'c\d{5}|corpus:\w+', parts[0]):
                raise SystemExit('%s:%d: not `ID CHECK [ARGS...]` (CHECK: %s): %s' % (path, no, ', '.join(CHECKS), s))
            cases.append((os.path.relpath(path, CXX), no, parts[0], parts[1], parts[2:], ' '.join(why)))
    return cases


def file_id(cid):
    """the name of a contract's files in OUT (`corpus:NAME`: corpus_NAME)"""
    return cid.replace(':', '_')


def extract(ids, out):
    """OUT/ID.hex for each id (the reviewed build of contracts.jsonl; tests/corpus/NAME.hex for
    `corpus:NAME`), made once"""
    os.makedirs(out, exist_ok=True)
    for cid in [i for i in ids if i.startswith('corpus:')]:
        src = os.path.join(HERE, 'corpus', cid.split(':', 1)[1] + '.hex')
        if not os.path.exists(src):
            raise SystemExit('no %s' % src)
        code = open(src).read().strip()
        p = os.path.join(out, file_id(cid) + '.hex')
        open(p + '.part', 'w').write(code[2:] if code.startswith('0x') else code)
        os.replace(p + '.part', p)
    ids = [i for i in ids if not i.startswith('corpus:')]
    artifacts = {}
    for line in open(CONTRACTS):
        r = json.loads(line)
        if r['id'] in ids:
            artifacts[r['id']] = r['artifact']
    missing = sorted(set(ids) - set(artifacts))
    if missing:
        raise SystemExit('not in %s: %s' % (CONTRACTS, ' '.join(missing)))
    os.makedirs(out, exist_ok=True)
    want = {}
    for cid, art in artifacts.items():
        if not os.path.exists(os.path.join(out, cid + '.hex')):
            want.setdefault(art.split('/', 1)[0], {})[art + '.hex'] = cid
    for program, members in sorted(want.items()):
        with tarfile.open(os.path.join(COMPILED, program + '.tar.xz')) as t:
            for m in t:
                cid = members.pop(m.name, None)
                if cid is None or not m.isfile():
                    continue
                p = os.path.join(out, cid + '.hex')
                open(p + '.part', 'wb').write(t.extractfile(m).read())
                os.replace(p + '.part', p)
                if not members:
                    break
        if members:
            raise SystemExit('not in %s.tar.xz: %s' % (program, ' '.join(sorted(members))))


def sideinfo_of(dec):
    """the side information text_check reads (corpus/tools/compare_source.py's)"""
    spec = importlib.util.spec_from_file_location('compare_source',
                                                  os.path.join(CXX, 'corpus', 'tools', 'compare_source.py'))
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod.sideinfo(dec)


def run(cmd, env=None):
    try:
        r = subprocess.run(cmd, env=env, capture_output=True, text=True, timeout=TIMEOUT)
        return r.returncode, r.stdout, r.stderr
    except subprocess.TimeoutExpired:
        return -1, '', 'timeout after %ds' % TIMEOUT


class Contract:
    """a contract's text and side information, made once for all its cases"""

    def __init__(self, build, out, cid, sigdb, options=()):
        # (a decompilation with options: files of its own, NAME@options)
        name = file_id(cid) + ''.join('@' + o.lstrip('-') for o in options)
        self.hex = os.path.join(out, file_id(cid) + '.hex')
        self.txt = os.path.join(out, name + '.txt')
        self.params = os.path.join(out, 'params')
        options = list(options)
        env = dict(os.environ, PANORAMIX_LOG='error')
        env['PANORAMIX_SIGDB'] = sigdb or os.path.join(out, 'no-signature-database')
        pancxx = os.path.join(build, 'pancxx')
        self.rc, text, self.err = run([pancxx, 'decompile', self.hex, '--no-color', '-j', '1'] + options, env)
        open(self.txt, 'w').write(text)
        self.ok = self.rc == 0 and re.search(r'^def ', text, re.M) is not None
        # the same at two threads: the printers' worker threads have no context (a node made
        # there is a crash, round 5's `address(mem[p])` crashed the decompiler on the review corpus)
        self.threaded = ''
        if self.ok:
            rc2, text2, err2 = run([pancxx, 'decompile', self.hex, '--no-color', '-j', '2'] + options, env)
            if rc2 != 0:
                self.threaded = 'pancxx decompile -j 2: status %d %s' % (rc2, err2.strip()[-300:])
            elif text2 != text:
                self.threaded = 'pancxx decompile -j 2: a text different from -j 1\'s'
        if self.ok:
            rc, js, err = run([pancxx, 'decompile', self.hex, '--no-color', '-j', '1', '--json'] + options, env)
            os.makedirs(self.params, exist_ok=True)
            try:
                side = sideinfo_of(json.loads(js)) if rc == 0 else ''
            except ValueError:
                side = ''
            open(os.path.join(self.params, name + '.txt'), 'w').write(side)


def check(build, sigdb, contract, case):
    """(ok, what): one case"""
    _, _, cid, kind, args, _ = case
    if not contract.ok:
        return False, 'pancxx decompile: status %d %s' % (contract.rc, contract.err.strip()[-300:])
    if contract.threaded:
        return False, contract.threaded
    if kind == 'decompile':
        return True, 'decompiled'
    db = ['--sigdb', sigdb] if sigdb else []
    _, args = pancxx_options(args)
    if kind == 'text':
        rc, out, err = run([os.path.join(build, 'text_check'), 'run', '--quiet', '--params', contract.params] + db +
                           args + [contract.hex, contract.txt])
        worlds = re.findall(r'^(\w+) world: .*?\((\d+) with unparsed lines.*?different (\d+)', out, re.M)
        if rc != 0 or not worlds:
            return False, 'text_check: status %d %s' % (rc, (err or out).strip()[-300:])
        # (`exhausted`: the text ran out of its limits where the EVM ended - a text that loops where the
        # contract returns, which `different` doesn't count; the calls the EVM itself couldn't end are
        # `evm inconclusive`, apart)
        exhausted = {w: sum(int(x) for x in re.findall(r'exhausted (\d+)', line))
                     for w, line in re.findall(r'^(\w+) world: (.*)$', out, re.M)}
        bad = ['%s world: %s different, %s with unparsed lines, %d exhausted' % (w, d, u, exhausted.get(w, 0))
               for w, u, d in worlds if int(d) or int(u) or exhausted.get(w, 0)]
        return not bad, '; '.join(bad) or ', '.join('%s world: 0 different, 0 exhausted' % w for w, _, _ in worlds)
    rc, out, err = run([os.path.join(build, 'stagecheck'), '--quiet'] + db + args + [contract.hex])
    stages = re.findall(r'^stage (\w+): .*?different (\d+) .*?bugs (\d+)', out, re.M)
    if rc not in (0, 2) or not stages:
        return False, 'stagecheck: status %d %s' % (rc, (err or out).strip()[-300:])
    bad = ['stage %s: %s different, %s bugs' % s for s in stages if int(s[1]) or int(s[2])]
    return not bad and rc == 0, '; '.join(bad) or 'stages %s: 0 different' % ', '.join(s[0] for s in stages)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('build')
    ap.add_argument('cases', nargs='*')
    ap.add_argument('-j', type=int, default=2)
    a = ap.parse_args()
    build = os.path.abspath(a.build)
    paths = a.cases or sorted(glob.glob(os.path.join(HERE, 'corpus_exec', '*.txt')))
    cases = read_cases(paths)
    if not cases:
        print('corpus_exec: no case')
        return 0
    for tool in ['pancxx'] + (['text_check'] if any(c[3] == 'text' for c in cases) else []) + (
            ['stagecheck'] if any(c[3] == 'stage' for c in cases) else []):
        if not os.access(os.path.join(build, tool), os.X_OK):
            print('corpus_exec: no %s in %s (make validate builds the checks)' % (tool, build), file=sys.stderr)
            return 1
    sigdb = os.path.join(build, 'sigdb2.bin')
    if not os.path.exists(sigdb):
        sigdb = os.environ.get('PANORAMIX_SIGDB', '')
        sigdb = sigdb if sigdb and os.path.exists(sigdb) else ''
    out = os.path.join(build, 'corpus_exec')
    ids = sorted({c[2] for c in cases})
    extract(ids, out)
    # (a contract decompiled once for each set of options its cases name)
    keys = sorted({(c[2], tuple(pancxx_options(c[4])[0])) for c in cases})
    with concurrent.futures.ThreadPoolExecutor(a.j) as ex:
        contracts = dict(zip(keys, ex.map(lambda k: Contract(build, out, k[0], sigdb, k[1]), keys)))
        results = list(ex.map(lambda c: check(build, sigdb, contracts[(c[2], tuple(pancxx_options(c[4])[0]))], c), cases))
    failed = 0
    for case, (ok, what) in zip(cases, results):
        path, no, cid, kind, args, why = case
        if not ok:
            failed += 1
            print('FAIL %s:%d %s %s %s: %s\n     (%s)' % (path, no, cid, kind, ' '.join(args), what, why))
    print('corpus_exec: %d cases on %d contracts, %d failed%s' % (
        len(cases), len(ids), failed, '' if sigdb else ' (no signature database)'))
    return 1 if failed else 0


if __name__ == '__main__':
    sys.exit(main())
