# Round 5 - what the manual review of tranche 2 (c00601-c00990) led to

Each package has its report (`NN.md` in this directory; packages 05 and 19 reported in their commits and
tests only). Every fix has a unit test (`tests/r5_*_test.cpp`) and/or an expectation (`tests/readability/expect/NN_*.txt`)
and/or a rule in `tools/readability.py` (PATTERN_RULES, STRUCT_RULES, RAW_FORMS), so that a rebuild
(`make check`, `make readability`) catches a regression or a lost improvement.

## Merged into cxx23

| package | what |
|---|---|
| 01 | a reverting check folded only where the text runs it on every path (c00902) |
| 02 | decoding by place: `Failure(9, 64, 0)`, getActions' ABI offset |
| 03 | event data: names only on whole words, labels from the right layout |
| 04 | aborted and cut paths: a cut path ends with its abort where it is cut |
| 05 | memory, small forms (address words, a few-iterations copy; c00626 finished in 06b) |
| 06 | a mapping's hash order read per access (`slot_first`) |
| 07 | slots hashed in advance read as the elements they are |
| 08 | struct members behind a base held in a temporary |
| 09 | storage, packed slots |
| 10 | the free-memory pointer: loop floors across loops |
| 12 | `p - mem[64]` unfolded, errors at the pointer |
| 13 | a call's selector and arguments at the free-memory pointer |
| 14 | products distributed over sums are factored back by the printer |
| 15 | expression forms: selects, selectors in text, range checks |
| 16 | arms that copy the same code |
| 17 | loops with a test at their head printed as `while True` |
| 18 | names from the signature database |
| 19 | helpers: dead-path elimination by fact propagation |
| 20 | tests for the bugs of rounds 1-4 and tranche 2 |
| 22 | package 10's interplay: text after its length word is text, address words |
| 23 | the rules and expectations after the merge of 13 and 14 |

Also: `pancxx decompile --timeout FACTOR --max-memory MIB` (AGENTS.md rule 8), the assembly port removed
(history before 5dc074a9e), the repository root is the C++ project.

## Not delivered / open

- Package 11 (join floors): net negative, work kept on branch `r5-11-wip` (reports/11.md).
- Residues kept as allow lines (`tests/readability/{allow,review_allow}.txt`, each with its cause): raw_stor of
  c00986 and NFTDescriptor (a hash of scratch words kept past writes the floors prove disjoint), a few
  `long` call-args lines (package 13 types them; an over-long `args` list), lost strings/calls of functions
  that were cut before and are whole now.
- Signed abs printed as an xor of its sign (446 review lines, 1976 npm lines), c00746's 250-270 character lines,
  c00144/c00157 getActions, c00778/c00713 cut functions (reports/04.md, 23.md).
- `floor_join` keeps the floor before an IF in preference to the least bound of the arms' floors (package 10's code).
- Rule 11 (security): a first audit is running; its report will be `24.md`.
