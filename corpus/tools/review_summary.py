#!/usr/bin/env python3
"""The manual review's results put together.

    review_summary.py --contracts contracts.jsonl --results DIR --out OUT [--tranche N | --ids FILE]
    review_summary.py --selftest        (sums two small results, old and new schema; 0 when right)

DIR holds the reviewers' ID.json files (INSTRUCTIONS.md's schema). OUT gets
summary.md (the totals, the findings by kind and severity, every high one)
and findings.jsonl (every finding, with its contract's id and artifact). From
tranche 3 on, a result may say how much raw memory its text keeps and which
variables of the source it shows as memory (`memory`: the references, the
places by class M1 to M7, and findings of kind `memory`), and how round 1's
findings fare in the current text (`old_findings`): both summed up too.
"""
import argparse
import collections
import glob
import json
import os
import sys


def main(argv=None):
    ap = argparse.ArgumentParser()
    ap.add_argument('--contracts', required=True)
    ap.add_argument('--results', required=True)
    ap.add_argument('--out', required=True)
    ap.add_argument('--tranche', type=int, default=0)
    ap.add_argument('--ids', default='', help='a file of ids, one per line (instead of --tranche)')
    a = ap.parse_args(argv)
    keep = set(open(a.ids).read().split()) if a.ids else None
    rows = {}
    for line in open(a.contracts):
        r = json.loads(line)
        if (r['id'] in keep) if keep is not None else (not a.tranche or r['tranche'] == a.tranche):
            rows[r['id']] = r
    res, bad = {}, []
    for p in sorted(glob.glob(os.path.join(a.results, 'c*.json'))):
        i = os.path.basename(p)[:-5]
        try:
            res[i] = json.load(open(p))
        except Exception as e:
            bad.append((i, repr(e)))
    os.makedirs(a.out, exist_ok=True)
    tot = collections.Counter()
    loops = collections.Counter()
    kinds = collections.Counter()
    pats, pat_contracts = collections.Counter(), collections.Counter()
    mem_refs, mem_cls, mem_cls_contracts = 0, collections.Counter(), collections.Counter()
    old = collections.Counter()
    flat = []
    for i, r in sorted(res.items()):
        tot['contracts'] += 1
        for k in ('abi_functions', 'reviewed', 'source_loops', 'spurious_while'):
            v = r.get(k)
            tot[k] += v if isinstance(v, int) else 0
        for k, v in (r.get('loops_shown') or {}).items():
            loops[k] += v if isinstance(v, int) else 0
        for k, v in (r.get('patterns') or {}).items():
            if isinstance(v, int) and v > 0:
                pats[k] += v
                pat_contracts[k] += 1
        m = r.get('memory') or {}
        if isinstance(m.get('refs'), int):
            mem_refs += m['refs']
            tot['memory_results'] += 1
        for k, v in (m.get('classes') or {}).items():
            if isinstance(v, int) and v > 0:
                mem_cls[k] += v
                mem_cls_contracts[k] += 1
        o = r.get('old_findings') or {}
        for k in ('fixed', 'still', 'changed'):
            if isinstance(o.get(k), int):
                old[k] += o[k]
        if o:
            tot['old_results'] += 1
        for f in r.get('findings') or []:
            kinds[(f.get('kind', '?'), f.get('severity', '?'))] += 1
            flat.append(dict(f, id=i, artifact=rows.get(i, {}).get('artifact', '')))
    with open(os.path.join(a.out, 'findings.jsonl'), 'w') as f:
        for x in flat:
            f.write(json.dumps(x) + '\n')
    sev = ['high', 'medium', 'low']
    ks = sorted({k for k, _ in kinds})
    out = ['# The manual review%s' % (' - tranche %d' % a.tranche if a.tranche else ''), '',
           'Contracts reviewed: %d of %d.%s' % (tot['contracts'], len(rows),
                                                ' Unreadable results: %s.' % ', '.join(b[0] for b in bad) if bad
                                                else ''),
           'ABI functions: %d, reviewed: %d.' % (tot['abi_functions'], tot['reviewed']),
           'Source loops: %d; shown as %s; spurious `while`: %d.' % (
               tot['source_loops'], ', '.join('%s %d' % kv for kv in sorted(loops.items())), tot['spurious_while']),
           '', '| kind | ' + ' | '.join(sev) + ' |', '|---|' + '---|' * len(sev)]
    for k in ks:
        out.append('| %s | %s |' % (k, ' | '.join(str(kinds[(k, s)]) for s in sev)))
    if tot['memory_results']:
        out += ['', 'References to raw memory in the texts: %d (%d results). The places the reviewers '
                'classified (M1 to M7, INSTRUCTIONS.md):' % (mem_refs, tot['memory_results']), '',
                '| class | places | contracts |', '|---|---|---|']
        for k in sorted(mem_cls):
            out.append('| %s | %d | %d |' % (k, mem_cls[k], mem_cls_contracts[k]))
    if tot['old_results']:
        out += ['', "Round 1's high and medium findings, in the current texts (%d results): fixed %d, still %d, "
                'changed %d.' % (tot['old_results'], old['fixed'], old['still'], old['changed'])]
    if pats:
        out += ['', '| known pattern | lines | contracts |', '|---|---|---|']
        for k in sorted(pats, key=lambda k: int(k[1:]) if k[1:].isdigit() else 999):
            out.append('| %s | %d | %d |' % (k, pats[k], pat_contracts[k]))
    out += ['', '## The high findings', '']
    for x in flat:
        if x.get('severity') == 'high':
            out.append('- **%s** `%s` %s (%s): %s *Rule:* %s *Verified:* %s' % (
                x['id'], x.get('function', ''), x.get('kind', ''), x['artifact'].split('/')[-1],
                x.get('issue', ''), x.get('rule', ''), x.get('verified', '')))
    open(os.path.join(a.out, 'summary.md'), 'w').write('\n'.join(out) + '\n')
    print('\n'.join(out[:12]))


def selftest():
    import contextlib
    import io
    import tempfile
    fails = []
    old = {'id': 'c00001', 'abi_functions': 3, 'reviewed': 3, 'source_loops': 1, 'loops_shown': {'while': 1},
           'spurious_while': 0, 'patterns': {'P2': 4, 'P7': 0},
           'findings': [{'kind': 'loop', 'severity': 'medium', 'function': 'f()', 'issue': 'i'}]}
    new = {'id': 'c00002', 'abi_functions': 2, 'reviewed': 1, 'source_loops': 0, 'loops_shown': {},
           'spurious_while': 1, 'patterns': {'P2': 1}, 'memory': {'refs': 100, 'classes': {'M2': 5, 'M6': 0}},
           'old_findings': {'fixed': 1, 'still': 2, 'changed': 0},
           'findings': [{'kind': 'semantics', 'severity': 'high', 'function': 'g()', 'issue': 'wrong.',
                         'rule': 'r.', 'verified': 'v'}]}
    with tempfile.TemporaryDirectory() as d:
        open(os.path.join(d, 'contracts.jsonl'), 'w').write(
            ''.join(json.dumps({'id': r['id'], 'tranche': 1, 'artifact': 'p/x.sol:X' + r['id']}) + '\n'
                    for r in (old, new)))
        for case, results, want, lacks in (
                ('old schema', [old], ['Contracts reviewed: 1 of 2.', 'ABI functions: 3, reviewed: 3.',
                                       'Source loops: 1; shown as while 1; spurious `while`: 0.',
                                       '| loop | 0 | 1 | 0 |', '| P2 | 4 | 1 |'],
                 ['References to raw memory', "Round 1's", '| P7 |']),
                ('both', [old, new], ['Contracts reviewed: 2 of 2.', 'ABI functions: 5, reviewed: 4.',
                                      '| semantics | 1 | 0 | 0 |', '| P2 | 5 | 2 |',
                                      'References to raw memory in the texts: 100 (1 results). The places the '
                                      'reviewers classified (M1 to M7, INSTRUCTIONS.md):', '| M2 | 5 | 1 |',
                                      "Round 1's high and medium findings, in the current texts (1 results): "
                                      'fixed 1, still 2, changed 0.',
                                      '- **c00002** `g()` semantics (x.sol:Xc00002): wrong. *Rule:* r. *Verified:* v'],
                 ['| M6 |'])):
            res, out = os.path.join(d, case.replace(' ', '_')), os.path.join(d, 'out_' + case.replace(' ', '_'))
            os.makedirs(res)
            for r in results:
                json.dump(r, open(os.path.join(res, r['id'] + '.json'), 'w'))
            with contextlib.redirect_stdout(io.StringIO()):
                main(['--contracts', os.path.join(d, 'contracts.jsonl'), '--results', res, '--out', out])
            text = open(os.path.join(out, 'summary.md')).read().split('\n')
            for w in want:
                if w not in text:
                    fails.append('%s: no line %r' % (case, w))
            for w in lacks:
                if any(l.startswith(w) for l in text):
                    fails.append('%s: a line %r' % (case, w))
            flat = [json.loads(l) for l in open(os.path.join(out, 'findings.jsonl'))]
            if [(f['id'], f['kind']) for f in flat] != [(r['id'], r['findings'][0]['kind']) for r in results]:
                fails.append('%s: findings.jsonl %r' % (case, flat))
    for f in fails:
        print('FAIL', f)
    print('review_summary selftest: %d failed' % len(fails))
    return 1 if fails else 0


if __name__ == '__main__':
    sys.exit(selftest() if sys.argv[1:] == ['--selftest'] else main())
