# Round 12, package 9 - the arithmetic, and four wrong or missing things

Branch r12-69, on top of cxx23 a8a10f5f4. (Kept up to date as I go; the numbers of the second half
are those of the last whole check, written when it ends.)

## State

| item | state | commit |
|---|---|---|
| T5 c00564's execute() lost whole | fixed, handed in | 7b9cc926b, 76692fdfa |
| T3 c00549: a conditional call target without parentheses; x ^ (y ^ x) | fixed, handed in | 1a1c8d38c |
| T2 c00567, c00572: a false structure of an unknown event | fixed, handed in | 1772fdde6 |
| T4 SafeMath helpers whose printed definition is false on its own | fixed | next commit |
| T22 guards not folded, signed operations | fixed; what is left is listed below | next commit |
| T26 factors zero under their test | fixed | after it |
| T21 distributed squares, 512-bit mulDiv | fixed | after it |
| T25 xor selects, sums steered by a flag | fixed | after it |
| T24, T27 long expressions repeated, members of calldata tuples | fixed | after it |

## Checks of the first four (handed in at 07:10)

- quick check (R12_OFF=507: everything after them switched off): 0 regressions in the 815 npm and 455
  review texts; 123 texts differ from the base's.
- the 7 contracts of T2 and T3 executed (text_check at seeds 0 and 6, stagecheck folded): 0 different,
  0 bugs, 0 unparsed; their 15 expectations met.
- c00564's execution case (tests/corpus_exec/69_deep_sums.txt, no time limit - the machine was too
  loaded for the limits of the clock): 0 failed. Without the fix: execute() missing, 4 of 60 calls of each world different.
- the same check again on the merged tree (`qa2`, 07:53): 0 regressions, 584 expectations met, 0 not met.
- the execution of the 124 changed texts (logs/xqa, ended 08:02): text_check at seeds 0 and 6, empty and
  random worlds, 95,728 calls: **different 0**, 0 unparsed, unsupported 59 (a storage bytes of an invalid
  encoding), exhausted 2; stagecheck folded: 47,864 calls, **different 0, bugs 0**.
