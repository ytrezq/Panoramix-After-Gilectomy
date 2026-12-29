# Round 12, package 2 - words of memory at constant places, across joins and loops (T6, T11)

Branch r12-62, on top of cxx23 4b0503fe1 and of package 3's 6392f54c4 (its first commit, which mine contains).
Kept up to date as I go; what is marked (n13) was measured on an earlier state.

## State

| item | state |
|---|---|
| 1. joins: a word two arms leave different is a variable (T6) | done |
| 2. loops: a word a loop changes is a variable of the loop (T6) | done |
| 3. any constant word, not 64 alone (T11) | done; what is left is listed below |
| 4. measured again (memwhy) | to do on the final build |
| hand-in | waiting for the last wide check (see the end) |

## What was done, and why it is exact

(The full text: DESIGN.md "Round 12, the words the code keeps at constant places"; docs/alloc-floor.md
"The pointers as variables".)

- **Joins** (`join_const_names`). Each arm ends with `_v = what the word holds there`, or `_v = mem[64]` where
  the arm lost it; past the join the word is `_v`. Exact whatever the arms do: the assignment is the arm's
  last line and its value what the walk knows the word holds. No name for a word nothing reads later, none
  for a second name of one value, none at each level of a chain of ifs (the name a join inside an arm made
  goes on).
- **Loops** (`loop_words`). The word's value before the loop in the WHILE's setvars, its value at each
  CONTINUE in that CONTINUE's: by induction on the iterations the word is the variable at every head. The walk
  that verifies a loop's head (round 8) finds which words qualify.
- **Each arm's own buffer** (`join_places`): both arms end setting one variable to a place of their own; what each
  wrote at the same distance from its place is at that distance from the variable. Of two such variables as far
  apart in both arms (a struct and one of its words) the lowest is the place, the other that one plus the constant.
- **The floors of those variables** (`floor.cpp`): `x = y + a` gives `x >= y + a` with y kept; at a join what both
  arms' floors share (the calldata's lengths, and what earlier calls returned); at a loop's head the start where
  every CONTINUE sets no less; past a loop only its test leaves, the negated test.
- **The tests of the path** where the floors leave a pair of places open (`set_pair_facts`): the write and the
  piece, or the memory a piece's value, or a variable, was read from.
- **What a line that ran says** (`access_bounds`): past `mem[p len L] = v`, `L < 2^64`, and `p < 2^64` where L > 0
  (the gas of a run is below 2^64) - for the lengths nothing checked (compilers of 2018).
- **Names**: copies of one value have one name (`coalesce.cpp`), assignments both arms end with are once after the
  if (or before it, beside the check of their operands), a variable always set to one number is the number.
- **The folder**: the longest path goes on, a skip that sets its own variable is a guard, a short failure several
  nested checks end in is each one's, an end that is one short line is the guard's own from 21 nested lines on
  (64 before, and still for an end of two or three lines).
- **Storage, two rules my change needed**: a word read whole whose other reads are bits at no byte's place is a
  number, not a struct of one slot (`types.cpp`; c00997); a fixed array that only loops of a number of turns read
  has as many words (`turns.cpp`; c00159's strings: `stor4 is uint256[2]`).
- **tools/readability.py**: a function named inside the place of a call's raw selector (`address(_12).mem[_13 +
  ext_code.size(this.address) + 32 len 4]`) isn't a call of it (`called`, with its selftest): c00480's nine
  functions "lost" a call of `size`.

## Tests, and what fails without each part

`tests/r12_constant_words_test.cpp`, `r12_pointer_floors_test.cpp`, `r12_variable_names_test.cpp`,
`r12_storage_turns_test.cpp`, one case in `r5_storage_structs_test.cpp`, package 3's `r12_held_words_test.cpp` with one
more case; expectations in `tests/readability/expect/62_constant_words.txt`. Every trace is run before and after in the
trace machine. Each part was switched off in turn (a debug build, state n14) and the unit tests run: every part has a
test that fails without it, but these, which only the texts show: the variables' values told again at each round
(`retell`), the bytes a create, a log or a return reads named from the last walk, the loop's floors with the path's
tests, the loop hypothesis of `forget_loop` (pinned by c00005), and `Facts::relevant_to` (speed alone).

Tests of others changed: r11_returned_bytes (the word is a join's variable now), loops_rewrite (no loop left where the
bytes copied bound the word; one case more without the copy), r6_decoded_bytes (past another call too), r6_equal_names,
r8_join_names, simplify_floor, simplify_trace: the same facts, one name fewer or a variable where memory was. Expectations
of others changed: 03_events, 31_loops, 33_loop_ends, 37_artifacts, 37_named_chains, 42_decoded_bytes, 47_data_words: a variable
where the text had `mem[...]`.

## Measured (n13: the 815 + 455 texts of the quick lists)

| rule | npm base | npm | review base | review |
|---|---:|---:|---:|---:|
| raw_revert | 350 | 274 | 1,811 | 629 |
| raw_return | 290 | 96 | 338 | 139 |
| raw_args | 309 | 228 | 1,783 | 1,089 |
| raw_log | 106 | 79 | 906 | 594 |
| ptr_diff | 556 | 404 | 2,434 | 867 |
| raw_stor | 239 | 205 | 891 | 644 |
| copy_loops | 859 | 779 | 1,884 | 1,408 |
| join_ptr | 143 | 95 | 909 | 303 |
| mem_writes | 33,655 | 30,462 | 156,014 | 121,437 |
| mem_refs | 48,978 | 41,885 | 221,892 | 157,974 |

## Not done, and why

- **c00113** `withdraw` (twice), `unknownd81a09f6` still end `return memory from`: the array of strategies they copy from
  the storage is as long as its first word says, and the code bounds `32 * n + 63`, never n alone. It would take a
  bound of n from the bound of a sum that may wrap: the sum's check doesn't give it.
- **Time**: more is known at each line, so more is asked. c00012 `unknown44c3e085` takes about four times the base's
  processor time (5.8 s before), c00108 `withdrawToVault` three times (1.2 s). The memory pass's decisions about pairs of
  places under the path's facts are what costs (55% of it before this round too).

## For the others

- Package 1: the dead writes left before a line that changes a live range's length (c00159 `name()`: `mem[192]`,
  `mem[224]` kept because the length returned is read at 256) are yours; I didn't touch `Live::before`.
- Package 6: `while True: ... if i + 1 != 2: continue; break` (c00159, c01057's strings) runs at most twice.
- Package 8: `src/storage/turns.cpp` (the length of an array only loops read) and the rule in `type_of` are new here;
  they touch `analyse.cpp` in two places (`fixed_length`) and `types.cpp` in one.
- Package 4: what is still lost first is a pointer read from an array in memory (c00857), a length read back from
  memory.
