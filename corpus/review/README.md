# The manual review of the decompiled contracts

Every contract of the corpus is compared by hand with its source, by reviewers
(agents), in tranches of 400. The review looks at three things:

- loop detection;
- the exactness of the semantics;
- simplification.

The fixes it leads to are not specific to a language or a compiler.

| File | What |
|---|---|
| `contracts.jsonl` | the contracts to review, in review order, with their tranche |
| `INSTRUCTIONS.md` | what a reviewer does, and the schema of its result file |
| `tNN/results/ID.json` | a tranche's results: one file per contract |
| `tNN/summary.md`, `tNN/findings.jsonl` | a tranche's results put together, by `tools/review_summary.py` |
| `r2/` | round 2 over the first tranche of 400, after the fixes round 1 led to: its instructions, one result per contract, `summary.md`, `regressions.jsonl`, `new_findings.jsonl` (by `tools/review_round2.py`) |

## The contracts

`tools/review_select.py` makes the list from the compiled corpus (`../compiled/`):

- **Which contracts:** a project's own contracts whose ABI has a function, a
  fallback or a receive. Contracts under `lib/`, `node_modules/`,
  `dependencies/`, `.deps/` or `vendor/` are left out, and so are tests, mocks,
  scripts and harnesses.
- **Which build:** a contract's builds count as one contract. The build
  reviewed is chosen in this order:
  - the newest compiler;
  - then the newest EVM version;
  - then the optimizer's build before `-noopt`;
  - then the legacy code generator before via-IR.
- **Duplicates:** contracts whose reviewed bytecode is the same are reviewed
  once.
- **Order:** first the contracts `compare_largest.py` compared (each project's
  largest own contract), then the others, the largest bytecode first.

The result is 9,859 contracts, of which 8,838 have distinct bytecode, in 23
tranches of 400. Round 1 cut them in tranches of 600, so its `t01` covers the
first 600 ids.

## Running a tranche

    tools/unpack_build.sh BUILD
    tools/review_select.py --build BUILD --compare results/full-2026-11-08/results.jsonl --out review/contracts.jsonl
    tools/review_pack.py --build BUILD --sources immunefi --contracts review/contracts.jsonl --tranche N \
        --pancxx .../pancxx --sigdb .../sigdb2.bin --out WORK --batches 20

`review_pack.py` writes three things into WORK:

- `dec/ID.txt` and `dec/ID.json`, the decompiled text and its JSON;
- `packs/ID.md`, the pack: function by function, the source beside the
  decompiled code;
- `batches/bNN.txt`, the ids split into batches balanced by the packs' lines.

Each reviewer reads `INSTRUCTIONS.md` and one batch, and writes
`WORK/results/ID.json`. Then:

    tools/review_summary.py --contracts review/contracts.jsonl --results WORK/results --out review/tNN --tranche N

The results are copied into `review/tNN/results/`. The packs and the texts can be
made again, so they aren't kept.

## Round 2: after the fixes

Round 1 (`t01`, 586 of its 600 contracts) led to fixes:

- GAS reads;
- the free-memory pointer;
- SafeMath's exact revert data and check order;
- ABI data with several dynamic arguments;
- unknown functions' parameters by place;
- hex in whole bytes and durations;
- dead lines after ending branches;
- rotations.

Round 2 runs on the first tranche of 400 with the decompiler after those
fixes (cxx23 at bc67cddf5c). It decompiles the 400 again. For each contract, a
reviewer reads the diff from round 1's text to the new one, beside the source
and round 1's findings. The reviewer checks every change, gives each round-1
finding a status (`fixed`, `still`, `partly`, `worse`, `gone`), and reports
regressions. The contracts round 1 hadn't reviewed are reviewed whole.

`r2/summary.md` has the result: the statuses, the regressions by kind and
severity, the causes the reviewers name, and the execution checks of the same
400.


## Round 3: the readability regressions fixed

Round 2's regressions are fixed before the review goes on to the next
tranche. `tools/readability.py` measures what the reviewers looked for and
compares two sets of texts function by function; `make readability` runs it
over the npm corpus against the committed baseline
`tests/readability/npm.jsonl.xz` (`BUILD.md`, "The readability check"), so a
change that makes texts less readable fails without a manual review.

`r3/summary.md` has the numbers (on the 400: 1,552 regressions against round
1's texts at the start, 381 at the end; on npm: 626 and 202), the causes
fixed, what round 3 accepts (`r3/allow.txt`) and what is left. The
`r3/regressions_*.jsonl` files list the regressions of the six comparisons
at the end.

## Round 4: the regressions left to fix

Round 3 left 204 regressions "to fix" in `tests/readability/allow.txt`.
Round 4 fixes as many as it can with exact changes that are not specific
to a language or a compiler - three agents on the decompiler (memory, the
decoded forms, the structure and the naming) - and corrects the yardstick
where it counted something that isn't a loss.

`r4/summary.md` has the numbers (`allow.txt`: 237 lines at the start, 160
at the end; the texts: 0 regressions against the start of the round, on
npm and on the 400), the causes fixed, what is left and the execution
checks. `r4/wip/` holds two exact changes not merged yet, with the reason
each waits: the mask readings and the pointer's loop floors.

## Tranche 2: the 390 largest contracts no review had read

The user chose the next contracts: the 390 largest that neither round 1
nor round 2 had read (c00601 to c00990, 19 to 23 KB of bytecode, 66
programs), reviewed whole with the current decompiler by 20 reviewers -
bugs, loops, simplification - with `t02/INSTRUCTIONS.md`. They are also the
second corpus of `make readability` (`../../tests/readability/review.txt`),
so that their texts can't get worse without the check saying so.

`t02/summary.md` has the result: the execution checks of the same 390 (0
calls different), the bugs found (a crash, fixed; a text that returns where
the contract reverts, confirmed by execution; event names on the wrong
bytes; paths cut without a mark), the causes by how many contracts show
them, and what to fix next. `t02/results/ID.json` are the reviewers'
results, `t02/findings.jsonl` every finding.

    tools/review_pack.py --build BUILD --sources immunefi --contracts review/contracts.jsonl \
        --ids IDS --pancxx .../pancxx --sigdb .../sigdb2.bin --out WORK --batches 20
    tools/review_summary.py --contracts review/contracts.jsonl --results review/t02/results \
        --out review/t02 --ids IDS

## Tranche 3: the 490 largest contracts not yet in the readability corpus

The user asked for 490 more contracts in the readability corpus, the largest
first, compared by hand with their sources by 20 agents, and a TODO report
instead of fixes. They are the 490 largest of `contracts.jsonl` that
`tests/readability/review.txt` didn't hold (17.9 to 42.4 KB, 88 programs): 364
of c00001-c00600, which round 1 had read with a much older decompiler, and
c00991-c01116. With tranche 2's 390 they make the 880 contracts of `make
readability`'s review corpus, their baseline the texts the reviewers read
(cxx23 at 8651a7bd6).

`t03/INSTRUCTIONS.md` is tranche 2's brought up to date, with a section on the
source's variables the text shows as `mem[...]` (classes M1 to M7) and a check
of round 1's findings; `tools/review_memrefs.py` lists a text's references to
raw memory by function, place and kind of line. `t03/TODO.md` is the report:
the bugs (bytes an earlier call returned printed as the last call's, from
round 8; a function lost whole), the causes of the variables shown as memory
(first the free-memory pointer's lower bound, lost after loops and joins),
the structure, the arithmetic, the storage, the names, the tools - each item
with its evidence, its general rule and its test. `t03/summary.md` has the
totals and the execution checks.

    tools/review_pack.py --build BUILD --sources immunefi --contracts review/contracts.jsonl \
        --ids review/t03/ids.txt --pancxx .../pancxx --sigdb .../sigdb2.bin --out WORK --batches 20
    tools/review_summary.py --contracts review/contracts.jsonl --results review/t03/results \
        --out WORK/summary --ids review/t03/ids.txt   # (t03/findings.jsonl; the totals end t03/summary.md)
