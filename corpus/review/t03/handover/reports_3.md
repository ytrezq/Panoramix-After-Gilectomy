# Package 3 (worktree 63): buffers, structs and arrays across joins and loops

State: work in progress (this file is kept up to date as the work goes).

## Method

`join_bases` (round 11) instrumented with the first check that fails, over 28 contracts of T7
(`memwhy`, 33,887 reads left raw): the reads through merge variables were lost, by far, to one
cause - "the other arm unknown": the empty bytes' word at 96 no longer known zero (2,866 reads);
then the variable set behind a check inside the arm (603 + 112), the variable not read as a place
in the lines of the same list (267 + 164), two constants (62). A write after the join that may
overlap: 8.

## Fix 1: the low memory nothing wrote stays zero (T7, T9)

`mem/memory.{hpp,cpp}` (`MemState::low_`, `least_start`, `LowZeroes`, `key`), `simplify/mems.cpp`
(`verified_head`). DESIGN.md, Round 12. Tests: `tests/r12_low_zeroes_test.cpp`,
`tests/readability/expect/63_low_zeroes.txt`.

Quick part of the corpora (1,270 texts), base -> now: raw reverts 350 -> 340 (npm), 1,811 -> 1,439
(review); memory writes 156,014 -> 149,015; references to raw memory 221,892 -> 212,311; copies as
loops 1,884 -> 1,854; characters -400,000. One item lost (c00971: `Array(len=0, data='')` in a
dead write, now gone: pinned with a `lacks`). c00576: 2,309 -> 512 lines with `mem[`, 43 raw
reverts -> 0, 7,670 -> 5,761 lines.
Execution (light check on 14 of the changed texts, seeds 0 and 6): 0 different, 0 unparsed.

## Fix 2: what two paths leave at the places of their merge variables (T7, T10)

`simplify/joined.{hpp,cpp}` (`join_arms`), `MemState::place` / `placed` / `read_placed`,
`floor.cpp` (`merged_place`), `mems.cpp` `forget_loop` (places an earlier call's results say),
`snapshot` (a local computed from a slot, past a store of the slot), `conds.cpp` `sink_numbers`
(two checks' ends shared: each arm's revert says its own text). Rule `empty_place` in
tools/readability.py (T37). In work: built, being checked.

## Fix 3: small words that change, words of a call's answer (T9)

`simplify/path_checks.cpp`, `simplify.cpp` (`SingleCalls`, `renew_small_words`): the words checked
below 2^64 looked for on every path, a loop's own at each iteration, and again after each memory
pass. In work.

## Fix 4: copies read where their own words point; what a loop fills (T9, arrays)

`algebra/entail.{hpp,cpp}` (the path's tests as inequalities of integers), `simplify/in_copy.{hpp,cpp}`,
`filled.{hpp,cpp}`, `rows.{hpp,cpp}`. Needs package 5's T1 (merged into the branch). In work.
