#!/usr/bin/env python3
"""The review corpus of `make readability`: the contracts of LIST (by default
tests/readability/review.txt: `ID ARTIFACT` per line, an id of
corpus/review/contracts.jsonl and its reviewed build) taken from the
repository's compiled corpus (corpus/compiled/PROGRAM.tar.xz), each as
OUT/ID.hex, and OUT/all_hex.txt listing them. Nothing is fetched: the
bytecodes are the repository's own.

    tools/review_corpus.py OUT [--list LIST]
"""
import argparse
import collections
import os
import sys
import tarfile

HERE = os.path.dirname(os.path.abspath(__file__))
CXX = os.path.dirname(HERE)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('out')
    ap.add_argument('--list', default=os.path.join(CXX, 'tests', 'readability', 'review.txt'))
    ap.add_argument('--compiled', default=os.path.join(CXX, 'corpus', 'compiled'))
    a = ap.parse_args()
    want = collections.defaultdict(dict)   # program -> member -> id
    order = []
    for line in open(a.list):
        line = line.split('#', 1)[0].strip()
        if not line:
            continue
        cid, artifact = line.split(None, 1)
        want[artifact.split('/', 1)[0]][artifact + '.hex'] = cid
        order.append(cid)
    os.makedirs(a.out, exist_ok=True)
    out = os.path.abspath(a.out)
    got = set()
    for program, members in sorted(want.items()):
        with tarfile.open(os.path.join(a.compiled, program + '.tar.xz')) as t:
            for m in t:
                cid = members.get(m.name)
                if cid is None or not m.isfile():
                    continue
                data = t.extractfile(m).read()
                p = os.path.join(out, cid + '.hex')
                open(p + '.part', 'wb').write(data)
                os.replace(p + '.part', p)
                got.add(cid)
    missing = [c for c in order if c not in got]
    if missing:
        print('not in the compiled corpus: %s' % ' '.join(missing), file=sys.stderr)
        return 1
    with open(os.path.join(out, 'all_hex.txt'), 'w') as f:
        f.write(''.join(os.path.join(out, c + '.hex') + '\n' for c in order))
    print('%d contracts in %s' % (len(order), os.path.join(out, 'all_hex.txt')))
    return 0


if __name__ == '__main__':
    sys.exit(main())
