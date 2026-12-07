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
| 25 | a run stopped by the nodes limit is retried with 2x, 4x, 8x the nodes: five cut functions whole (c00620, c00912, c00952, c00979, c00778) |
| 26 | `abs(x)` for the signed absolute value; bytes read one by one and or'ed print as a range read; long `args` lists wrapped |
| 27 | the join's free pointer kept as a relation (c00743) |
| 28 | `--exact-memory`: the memory model without the 2^64 assumption for the words of the state (c00144, c00157 `getActions`: the default text loops where the EVM returns for a wrapped array length); `corpus_exec` fails an `exhausted` text |

Also: `pancxx decompile --timeout FACTOR --max-memory MIB` (AGENTS.md rule 8), the assembly port removed
(history before 5dc074a9e), the repository root is the C++ project.

## Not delivered / open

- Package 11 (join floors): net negative as written, work kept on branch `r5-11-wip` (reports/11.md); package 27 delivers the
  loss-free part (the join pointer as a relation).
- c00144/c00157 (and c00825 seed 13, c00977 seed 2): the default text assumes a storage word is below 2^64 in a memory position
  (readable); exact texts need `--exact-memory` (~1000 more raw forms on the 99 legacy storage-array texts: reports/28.md).
- c00674 and the inlined functions' several returns, c00713 (recursion not detected), c00811/c00767 (the VM takes a loop of
  the IR code for a recursive call), loop heads without a sound test (c00747, c00950, c00788, c00831, ...): reports/25.md, 17.md.
- P19 snapshot names: still 22 regressions (reports/26.md, 26_snapshot_names.patch).
- raw_stor of c00986 and NFTDescriptor, c00904's variable floor evicted by the 24-variable cap, c00753's long lines, c00746's
  250-270 character items.
- Residues kept as allow lines (`tests/readability/{allow,review_allow}.txt`), each with its cause.
- Security (AGENTS.md rule 11): not audited on the user's instruction; one crash of our own code was fixed (`address(mem[q - 12])`
  on printer threads, `tests/printer_threads_test.cpp`).
