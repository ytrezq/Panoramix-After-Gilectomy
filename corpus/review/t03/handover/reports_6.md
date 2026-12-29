# Package 6: loops (worktree 66, branch r12-66)

Handed in: **T23** 3cbf809b7 (pushed by main: whole check 0 regressions); **T19** a16f7e664, **T15** 4e5829383, **T20**
c4a723f92, to be taken together (built and checked together, on 4b0503fe1); **a3566f213**, what main's whole check showed
of the three (to_66.md). T23's rest: see its section.

Every rule is a statement about the loop's own steps, its proof in the source file named and in DESIGN.md ("Loops
and whiles", round 12). None knows a compiler, a library or a contract. What changes how a loop *reads* but not what
is known of memory runs once every pass has run (`Driver::finish`): it can't take knowledge away from the memory pass.

## T23 - checked powers by squaring: fixed, handed in (3cbf809b7)

- `src/loops/powers.cpp`: one iteration read symbolically; where it squares b, halves n and multiplies a by b when n
  is odd, `a * b**n = A * B**E` holds at every head (mod 2^256): the loop is the power. Its checks become one bound
  (`e >= 78` for base 10), found by running the recurrence's numbers for every exponent (or base) that can leave the
  loop. Any base, start or check; no constant start or no bound: it stays a loop.
- `src/simplify/arms.cpp`: an if one of whose arms gives what the other computes where it runs is that arm.
  `exp.cpp` one_bound; `vars.cpp` names of powers; `output/fold.cpp` end_guard (pages no longer nested in an `if`
  for a three-line end shared with an early failure).
- Checked: `r12_loops_powers`, `r12_loops_names`; quick: 0 regressions in both corpora (also with the commit's own
  tool and expectations: 576 met of 576); 43 contracts executed, text and trace: 0 different, 0 bugs. (One call of
  c00521 is `unsupported` at seed 6: the same on the base's text.)
- Numbers: 235 such loops -> 0 in quick's texts, 464,025 -> 459,044 lines in the 172 texts changed; c00003 39,851 ->
  33,763 lines (334 loops -> 35), c00413 39,033 -> 32,945.

## T19 - loops of a few trips: fixed (a16f7e664)

- `src/loops/unroll.cpp` + `Driver::unrolled`: a loop of 0 or 1 trip is its lines, whatever its paths; one of 2 to 8
  is run through, the rounds are run on both forms, and the second kept only if it has no more lines nor references
  to raw memory, and fewer of one. So nothing guesses which reads better.
- c01015 5,032 -> 3,991 lines (83 loops -> 29: its calls have their function and arguments again), c00464 1,680 ->
  1,187 (38 -> 6), c00438 30 loops -> 18. Tests: `r12_loops_unroll`.
- It also shows what the loops hid: four functions of c00428 schedule one call whose selector is known, 682 lines -> 57
  each; c00959 compares a hash with itself. The branches gone can't run: the proof is above their lines in
  expect/66_loops.txt, and both contracts were executed (0 different).

## T15 - copies left as loops: fixed but for those below (4e5829383)

- Why each stayed a loop: `PANORAMIX_MEMWHY=1` reports the loops of one write with the first proof that failed
  (`corpus/tools/memwhy.py sum`).
- Elements through a mask: `address[](mem[p len 32 * n])` (c01020, c01088, c01047, c01063). Packed arrays:
  `uint32[](packed stor[base len n])` (`packed.cpp`: c00041, c00486, c00539, c00545, c00077, c01035, c00090, c01064).
  First element or last partial word apart, copies counted by places, counts down (`joins.cpp`, `analysis.cpp`).
- Any width of 1 to 32 bytes a turn (package 4's change and its test, taken here by agreement: c00825 23 loops -> 13).
- Nothing tells source from destination: one line that says what the loop does, `... # word by word` (WORDWISE).
- A call's input read in two parts while its copy was still a loop is what the buffer holds (`mems.cpp` one_buffer:
  c00905's `checkUpkeep(bytes)`); a word copied in two parts, 28 + 4 bytes, is one copy (`joins.cpp` cut_word).
- The word that a loop's last iteration wrote was placed without the test that there is one, and took the array's length
  with it (`mems.cpp` last_piece, older than this round: c00035's two returned arrays).
- c01017 178 loops -> 14, stETH 73 -> 2, c01100 1,239 -> 866 (three builds before the last: it is no text of `wide`).

## T20 - loops tested at their head: fixed but for those below (c4a723f92)

- Tests held in a flag (`flags.cpp`), values copied at each exit, checks no iteration changes put before the loop,
  nested loops merged into one split again (c00425, c00459, c00595), the test made for the next iteration
  (`turned.cpp`), variables equal at every head (`twins.cpp`), exits that repeat the lines after the loop.
- `while True` 8 -> 0 in c00001, c00040, c00015, c00443, c00462, c00474, c01027; c00069 20 -> 15 (three builds before
  the last).
- c00069 has 44 lines more: names for sums that printed twice in lines of over 240 characters. No count of the tool
  goes up.

## The three together, measured (build f5, `wide`: 1,585 texts, against main's newest baselines)

- **0 regressions in both corpora, 1,033 expectations met.** 25 test programs pass.
- Before the round -> now, npm / review: copies left as loops 2,001 -> 232 / 5,965 -> 791; references to raw memory
  104,976 -> 100,723 / 692,222 -> 672,024; writes to raw memory 67,304 -> 64,885 / 466,287 -> 454,135; raw reverts 937 ->
  804 / 5,849 -> 5,627; long lines 1,463 -> 1,407 / 14,894 -> 14,435; characters 15.5M -> 15.1M / 117.5M -> 114.0M.
- 56 contracts executed over the last three builds, the text and the trace: 0 different, 0 bugs. Six calls (c00139,
  c00557, c00606) stop in my text where the EVM reverts and the old text did too: a random storage word as an array's
  length. It is the documented premise (lengths below 2^64), which the copies now use in more places: with
  --exact-memory the three give the old figures again.
- **Not run by me**: the 156 slow texts, and make check on the whole (main's check has both).
- `quick` was not enough for this package: it showed 5 regressions, `wide` 17 more in 6 other texts.

## What main's whole check showed of the three: settled (a3566f213)

Six regressions in four of the 156 slow texts, one older expectation:
- uniswa410_StateLibraryTest (three lines of four rounded lengths): a copied string's place and length keep their
  variables (`mems.cpp` copied_from), as they did in the bytes of a call's data. 915 lines, as before the round.
- 0x013_DevUtils decodeERC20BridgeAssetData (a return in two parts): a bytes4 decoded from memory keeps its variable
  (`vars.cpp` data_word). 54 lines before the round, 45 now.
- c00966: the tool took a string of 28 characters for a store after a selector. Rule corrected, with a self-test.
- c01116: 'Vector: out of bounds' can't be reverted with any more, the loop's own test says so: a `lacks` with its proof.
- c00880: the pinned copy is said to be of what the call returned.
- Checked: `quick` and the five texts, 0 regressions, 628 expectations met; 12 of the 106 texts it changed executed (the
  text, not the trace): 0 different.
- **I had handed T20 in without running the unit tests of rounds 5 to 9.** One older case (r5_loop_heads) held the form
  T20 changes: see "Unit tests" below.

## Changes that others will meet

- `tools/readability.py`: a copy left as a loop is one the loop repeats, at a place it moves (not a search's answer
  before its return, not the scratch behind an array); groups `ptr_diff2` + `copy_loops`, `mem_writes` + the other
  references. Each has its selftest. The copy rule counts less than the baselines did: until they are moved, a
  function whose baseline holds such a false count could gain one true copy loop unseen.
- Expectations of earlier rounds that I edited, each because the text got better and the pinned line followed the old
  wording: 09 (c00683: the array has its getter's name), 17 (c00758), 20 (uniswa211 getAmountsOut: the variable's name;
  its `lacks` line too, which would have held for the wrong reason), 22 (c00679), 26 (c00825), 28 (c00898, c00905,
  c00683), 31 (TimelockController), 32 (FlashLoanLogic), 48 (TickTest), 56 (c00989: that line pinned the rule
  ReadInline, which keeps its tests in r10_causes_test.cpp but no line of a text any more).
- `tests/loops_rewrite_test.cpp`: two older expectations changed (a 160-bit field copied is one line now).
- New bytes ops WORDS and WORDWISE, known to `mem::`, the machine, the text's parser and interpreter.
- `storage/getters.cpp`: the worlds of the check have an address, a caller, a block (c00606's name() had passed for a
  getter only because they were 0).

## Not done, and why

- c00006, c00467, c00468: loops entered at several places; no single head to test at.
- c00069 (15), c00992, c00998, c01010, c01110: the source's own `while (true)` with its test at the end, or a
  do-while (c00003, c00062).
- Copies whose bound is a word of memory read again each time, which the copy itself may write (c00041's `while s <
  mem[_7]`): not provably a copy; package 4's bounds on loaded pointers could settle them.
- Copies whose end is a sum that may wrap (c00730, Wyvern, one each in c01034 and c01035): one line would need
  `max(end, start)`, worse than the loop. Tried for c01034: a write before the loop as a bound of its place, its
  length bounded by the path. Exact, but it changed no loop of c01034, c00090, c00041 or Wyvern: taken out again. So
  was a rule merging zeroes with a word's low bytes in data (no effect on the 6 texts that show the shape).
- `stor[s] = mem[idx + 12 len 20]` (c00090, c01071, c00072): the store of a cleaned word, not a range.
- Storage clears' `max(...)`; c00100; c00506's exits; c00030, c00059, c00119, c00134 (a first iteration that does more
  than copy, printed whole: moving it would print an effect twice).
