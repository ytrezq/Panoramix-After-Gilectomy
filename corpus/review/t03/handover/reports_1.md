# Package 1: the writes nothing reads (worktree 61, branch r12-61)

T14, class M5; the traces of T6 and T7 in the text. Handed in: 1464a4008 (tool), 38e41c1aa (the package), 4d59b61e3
(the entry's writes), and their merge with main's tree (packages 6 and 8). INTERIM: the merged build is being checked;
the numbers below are those of 38e41c1aa on 4b0503fe1.

Memory writes in the texts: 252,600 -> 158,700 (npm 33,639 -> 22,864, review 155,978 -> 96,101, the 33 slow texts that
ever regressed 62,910 -> 39,751). References to raw memory: 48,964 -> 36,399 and 221,815 -> 150,336. Lines: 201,966 ->
193,560 and 903,525 -> 841,701.

## The brief's items

1. **Words written: fixed.** `src/simplify/live.{hpp,cpp}` (new) says what is read later as ranges, each made of what
   the trace has at that point, and says it again before each line: a word written - or some of its bytes - is read as
   the value it gets, a variable set as its value.
2. **A bound where a range can't be followed: fixed.** A start is what it is at least (floors, constants, minimums,
   multiples of 32), an end what it is at most, or open. Each bound is proven by the comparison of the two, or term by
   term where neither sum wraps. Past 64 ranges, neighbours are joined, then bounded. A range that may be anywhere
   leaves out the low bytes that a line between writes for sure (`LiveRange::but`).
3. **Loops: fixed.** The body is walked to a fixpoint from what follows the loop (ten walks at most, a budget per
   trace, then bounds). A read that moves by a constant each iteration is one range, to where the last one reads. A
   `while True` is left by its BREAKs alone.
4. **Lines that read "anywhere": fixed.** The places are taken from the line where its summary is cut at 32. What is
   left does read anywhere (an internal call, its return).
5. **What keeps the other writes**: see "What is left". The text-level view brings nothing: of the 433,126 writes the
   slow lists' texts keep, 29 are in functions whose text never reads memory.
6. **Values for no one: added.** What is read into a variable for a dropped write alone isn't read (`LiveNames`): all
   the moves of a pointer nothing uses go together, in a loop too.

**Why it is exact.** The invariant, with its proof, is at the head of `live.hpp`: the trace without the writes is in
the same state as the trace with them, but for bytes no line reads and variables no line that stays reads. So every
floor, value and condition known of the trace as it is given may serve. Where msize is read, the former rule stays.

**When.** Once the rounds are done, then the rounds again with the exact walk (`simplify.cpp` unread_dropped). In the
first rounds, a dead write of the free pointer is what keeps a buffer's variable apart from the pointer's next value.
