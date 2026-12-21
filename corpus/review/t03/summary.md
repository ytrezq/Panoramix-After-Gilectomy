# The manual review, tranche 3: the 490 largest contracts not yet in the readability corpus

The user asked for 490 more contracts in the readability corpus, the largest
first, compared by hand with their sources by 20 agents - bugs, the semantics
against the source, improvements that assume no language, and the variables
the text shows as `mem[...]` - with a TODO report instead of fixes. The 490
largest contracts of `../contracts.jsonl` not in `tests/readability/review.txt`
(17.9 to 42.4 KB of bytecode, 88 programs: Aave 35, Harvest 35, Instadapp 26,
Olympus 20, Balancer 20, Silo 19, GMX 17, Lido 17, Lista 16, ether.fi 15...;
488 solc, 2 Vyper builds):

- 364 of c00001-c00600, which round 1 read with a much older decompiler
  (362 of them: `../t01/`; round 2 read 171 of them again: `../r2/`);
- c00991-c01116, the 126 largest no review had read.

With tranche 2's 390 they make the 880 contracts of the readability check's
review corpus (`tests/readability/review.txt`). Their baseline is the texts
the reviewers read (cxx23 at 8651a7bd6), so that a later change can't make
them worse without `make readability` saying so.

20 reviewers read them against their sources, a batch each (about 155,000
pack lines, 10 to 36 contracts, a program's contracts kept together). Their
`INSTRUCTIONS.md` is tranche 2's brought up to date, with a section on the
variables shown as memory (classes M1 to M7) and a new tool,
`../../tools/review_memrefs.py` (a function's references to raw memory, by
place and by kind of line); they also checked round 1's high and medium
findings against the current texts. All 20 batches were done in one pass.

**`TODO.md` is the report**: what to fix and improve, in order, each item
with its evidence, its general rule and its test.

## The execution checks (the same 490, at 8651a7bd6)

| check | calls | result |
|---|---|---|
| `make readability` | | npm: 861 texts, review: 880 texts compared with their baselines, 0 regressions; 1,190 expectations met |
| `stagecheck --stage folded` | 200,820 | 0 different, 0 bugs, at every stage; 769 inconclusive: 754 the EVM's own, 7 where the trace machine ran out of its limits (a call in each of 7 contracts), 8 of c00564's `execute()` (T5) |
| `text_check`, world seed 0 | 100,410 in each world | 4 different in each (c00564, T5), no line unparsed; 8 exhausted in the random world |
| `text_check`, world seed 6 | 100,430 in each world | 4 different in each (c00564, T5), no line unparsed; 3 exhausted in the random world |

The only calls that differ are those of the function c00564's text lacks
(T5): they fall to the text's fallback. The exhausted calls (c00073, c00110,
c00132, c00481, c00494, c00506, c00531 and c01032 with seed 0; c00032,
c00148 and c01085 with seed 6) are the default memory model's assumption
that a storage word used as a memory length is below 2^64 (BUILD.md,
`--exact-memory`): decompiled with `--exact-memory`, the 11 contracts run
every one of these calls as the contract does. The reviewers' reading found
what the samples miss (T1 above all).

## Bugs

One class of high findings, in 7 contracts (T1): **bytes an earlier call
returned are printed as the last call's** -
`ext_call.return_data[_33 + 32 len _34]` after another call or a create
replaced the return data (c00012, c01017: a version compared with itself;
c01108: `checkSignatures` given the wrong call's bytes; c00441, c00042,
c00484, c01054). The trace is right, the text isn't; the sampled worlds
never reach these paths. Bisected: introduced by af444bfbb (round 8's
verified loop heads made the decoder's copy loop known; the memory pass
resolves the later read to the first call's bytes, and the printer
snapshots only reads whose offset and length the call fixes).

Smaller: an event without a known signature decoded into a structure its
words don't have (c00567, c00572); a conditional call target printed without
parentheses (c00549); SafeMath helpers printed from one use's conditions
(c00024, c00469, c00166); and a function lost whole - c00564's `execute()`,
"a sum nested too deep" (round 1 had it up to an abort; already so on 9
December).

Round 1's other high findings are fixed (c00122; round 2's c00158 by
text_check: 898 calls the same).

## The variables shown as memory

681,805 references to raw memory in the 490 texts. The reviewers classified
the places (`INSTRUCTIONS.md`):

| class | what | places | contracts |
|---|---|---|---|
| M5 | dead writes kept | 86,456 | 396 |
| M2 | fields of structs, elements of arrays in memory | 41,178 | 414 |
| M3 | values calls returned | 11,409 | 356 |
| M4 | encodings left raw (calls, events, reverts, hashes) | 11,022 | 431 |
| M6 | the free-memory pointer | 5,211 | 400 |
| M7 | other | 1,249 | 99 |
| M1 | locals kept in memory | 488 | 49 |

The causes the reviewers' findings name (these and the others), by how many
contracts name them (a regular expression over the findings' text; a finding
may name several):

| cause | contracts | TODO |
|---|---|---|
| the free-memory pointer without its lower bound after loops and joins | 267 | T6 |
| memory at joins (a word or a struct per arm) | 250 | T10 |
| memory across loops | 211 | T9 |
| copies left as loops | 157 | T15 |
| storage: nested members, temporaries, packed slots | 151 | T28-T31 |
| the returned bytes' merge (96 or a buffer) | 96 | T7 |
| loops tested at their head as `while True`, rotated | 83 | T20 |
| arms never joined again | 78 | T16 |
| `min(N, return_data.size)` under the require that makes it N | 66 | T8 |
| products distributed | 63 | T21 |
| names from the signature database | 51 | T32 |
| checked arithmetic not folded | 27 | T22, T23 |
| dead arms kept (a value not carried to its read) | 23 | T18 |
| locals at constant words | 20 | T11 |

The mechanical counts over the texts (`TODO.md`, section 0) agree: 5,855
raw reverts in 261 texts, 5,014 raw call arguments in 257, 7,549 pointer
differences in 237, 3,985 returned-bytes merges left in 247.

## Round 1's findings

For the 364 contracts round 1 read, the reviewers checked its high and
medium findings (and round 2's) in the current texts: fixed 193, still 211,
changed 136. Worse: c00564 (the function lost) and c00058 (a creation code's
first bytes named after a database collision again, as before round 2's fix).

## The totals (tools/review_summary.py)

Contracts reviewed: 490 of 490.
ABI functions: 23661, reviewed: 23520.
Source loops: 2607; shown as aborted 0, copy_line 0, missing 0, unrolled 0, while 2607; spurious `while`: 1.

| kind | high | medium | low |
|---|---|---|---|
| artifact | 0 | 2 | 181 |
| coverage | 0 | 8 | 0 |
| loop | 0 | 75 | 34 |
| memory | 0 | 819 | 164 |
| naming | 0 | 23 | 60 |
| semantics | 7 | 2 | 3 |
| simplification | 0 | 164 | 354 |

References to raw memory in the texts: 681805 (490 results). The places the reviewers classified (M1 to M7, INSTRUCTIONS.md):

| class | places | contracts |
|---|---|---|
| M1 | 488 | 49 |
| M2 | 41178 | 414 |
| M3 | 11409 | 356 |
| M4 | 11022 | 431 |
| M5 | 86456 | 396 |
| M6 | 5211 | 400 |
| M7 | 1249 | 99 |

Round 1's high and medium findings, in the current texts (364 results): fixed 193, still 211, changed 136.

| known pattern | lines | contracts |
|---|---|---|
| P1 | 160 | 9 |
| P2 | 5081 | 268 |
| P3 | 867 | 111 |
| P4 | 438 | 56 |
| P5 | 23 | 2 |
| P7 | 9558 | 339 |
| P8 | 109340 | 373 |
| P9 | 4693 | 127 |
| P10 | 922 | 30 |
| P11 | 3418 | 193 |
| P12 | 3858 | 159 |
| P13 | 291 | 14 |
| P14 | 2598 | 50 |
| P15 | 868 | 89 |
| P16 | 737 | 22 |
| P17 | 2148 | 45 |
| P18 | 914 | 97 |
| P19 | 7264 | 218 |
| P20 | 1572 | 47 |
