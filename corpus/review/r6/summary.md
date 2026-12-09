# Round 6 - the regressions round 5 let through, fixed in the decompiler

Round 5's merges accepted readability regressions in two ways: allow lines ("to look at again",
"cause not isolated", "to fix") and, unseen, items dropped from the baselines and counts raised there
by a script at each merge. Round 6 undid both (commit da663160d) and fixed the decompiler instead.

## The rules of the round

- **The baselines** (`tests/readability/{npm,review}.jsonl.xz`) were rebuilt as the best of every
  baseline committed since round 4 (`tools/readability.py best` over the 8 npm and 9 review versions):
  397 regressions showed again (110 in 48 npm texts, 287 in 127 review texts). Since then a baseline
  only moves forward with `make readability-baseline` (the ratchet: no item dropped, no count raised).
- **No allow file.** `allow.txt` / `review_allow.txt` became `proven.txt` / `review_proven.txt`: a line
  there accepts a change only when it is proven right (the old text was readable only because it was
  wrong, or it showed a path the code never runs) AND an expectation of `tests/readability/expect/`
  tests the new text (`tools/readability.py proof_of`; `make readability` passes the expect files to
  `compare --expect`). A proven line without its passing expectation accepts nothing.
- **AGENTS.md rule 10**: every change planned and evaluated on the texts it reaches before the tests,
  each with a unit test and an expectation or a pattern rule; nothing specific to a language.

## Result

`make readability` against the strict baselines: **396 of the 397 fixed** (`start 397, now 1: fixed
396, new 0, worse 0` - /home/claude/shared/strict/diffregs.py): npm 0 regressions, review 1. `make
check`: 737 unit cases, corpus_exec (every case also at -j 2), the python tests and the selftest pass;
1063 expectations on 327 texts, 0 not met. Every change was checked by execution on the texts it
changed (text_check seeds 0 and 6, stagecheck folded: 0 different).

How the 396 went:

- **Fixed in the decompiler** - packages 30, 32-49 and 50 (reports `r6_NN.md` here): the words of
  memory a variable holds, the free pointer's equalities (one name per value read again), floors of
  words at places proven jointly with a loop's, a loop's last write known after it, a join's arm
  decided by a later check, two mappings' slots told apart by their hashes' bytes, the names of sums
  and of wide hashes and keys, storage pointers given to a function (no phantom fixed arrays), a run
  stopped with a fork's arms at the same blocks retried (PoolTest whole), conditions of constant
  hashes decided, copies printed from their source, and more.
- **The tool's mis-measures fixed, each with its selftest**: a name and its selector are one item; a
  cast heading revert data is no error's name; `log Bytes(...)` is no event named Bytes; a GAS read, a
  raw call function and a pointer difference counted with the raw forms that held them before
  (COMBINED: inline_gas, raw_fn, ptr_diff); the empty string found as printed.
- **Proven, each with the expectation that tests it** (proven.txt: 56 lines, review_proven.txt: 249):
  paths the code never runs (an immutable that is 0 in the compiled artifact - StakedAaveV3's
  DISTRIBUTION_END, a strategy's token, cashModule; `_initializing` set on both arms before
  `onlyInitializing`; a flag the same function just set; a check repeating an earlier one on a slot no
  store between can reach - ERC721's `owner query for nonexistent token`), old forms that were wrong
  (the storage read with one hash order for a whole contract, a do-while's first iteration printed
  twice, a Failure event's data read as an empty array), and old counts that no text had (pairs of
  counts from different builds, `'0'` from one build that peeled toString's first iteration).

Totals, the strict baselines (the best ever shown, function by function) against the final texts -
review: raw_revert 5563 -> 4786, raw_args 7363 -> 6649, raw_stor 1940 -> 1030, copy_loops 7737 -> 6948,
ptr_diff 4723 -> 4265, raw_log 1057 -> 962, long 20778 -> 17631, rounded 5540 -> 847, lazy_safemath2
213 -> 2, chars -7.6M; npm: raw_args 1502 -> 1351, raw_stor 849 -> 684, copy_loops 4300 -> 3872, long
3269 -> 2769, rounded 1618 -> 534.

## Language-specific code (AGENTS.md rule 10)

Package 31: the metadata's language decides nothing any more (the order of a mapping's hash from the
contract's own hashes; one table of hashed constants keyed by the hash's order; no layout with a
language), and the text names none (`def storage (vyper):` gone - each mapping says its order; Panic
comments say what the check is; `# fails with Panic` for `# solidity >= 0.8`). A test gives the same
text for the same code with solc, old-solc, vyper or no metadata. The recognitions of what code
computes (a dispatcher's compare-and-jump, checked arithmetic, a bytes length encoding) stay: they
are about the bytecode, listed in r6_31.md.

## Left

- **review c00904 unknown818ee976 lost_calls unknowna8d8fff5** - `make readability` fails on it, on
  purpose: it is a real regression, not proven, so it is not written anywhere. The delegatecall's data
  `mem[mem[64] len _4048 - mem[64] + 68]` can't be decoded without a floor of mem[64] at the market
  loop's head, which the floors lose at writes through pointers read from pointers (about 40
  allocations an iteration); folding it without that floor would be inexact (with mem[64] < 96 the call
  sends other bytes). It needs the floors made from the memory pass's own resolution of the fields (the
  relative order of allocations), not syntactic keys (r6_36, r6_41, r6_45, r6_49, r6_50;
  docs/alloc-floor.md).
- Candidates measured and not merged (they gain but regress elsewhere), in /home/claude/shared/reports:
  r6_44_mem_snapshots_candidate.patch, r6_44_min_ifs_candidate.patch (superseded for its item),
  r6_45_equalities_experiments.patch (landed as r6-47), r6_36_*.patch (landed or superseded).
