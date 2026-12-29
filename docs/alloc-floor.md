# The free-memory floor: copies proven disjoint, no assumption about the compiler

## The question, and the answer

On 20 October one question was left to the user: should the decompiler assume
solc's allocation discipline ("memory is only ever allocated upwards from
`mem[64]`, and a pointer designates an object allocated earlier"), so that
the memory copies still printed as loops are converted, as the asm and python
convert them? The copies left were 1,055 printed loop lines in 92 contracts,
against the asm's 242. On the corpus rebuilt on 7 November
(`tools/fetch_corpus.sh`, 861 contracts), `tools/loop_lines.py` counts 5,262
while loops with a plain copy line in their body, in 241 contracts, out of
8,997 while loops.

The user's answer (7 November): **assume nothing about the compiler**; the
bytecode is not necessarily solidity's. It may come from Vyper, from Yul or
inline assembly, from Huff, Fe, LLL, or be written by hand, and hostile code
may imitate a compiler's idioms to mislead a reader. So:

1. Nothing is converted on the strength of a compiler's conventions. A copy
   becomes a memory range only when the trace itself proves the conversion
   exact. The option designed on 7 November (`--assume-alloc`, solc's
   allocation stated as an assumption) is **dropped**.
2. What the conventions gave is recovered by **proofs** from the facts the
   trace holds: a lower bound of the words the code keeps at constant
   addresses (the *floor*, part 1), and where a pointer came from (its
   *provenance*, part 2).
3. The assumptions about solidity the decompiler inherited from python are
   **removed** (part 3) and replaced by the same proofs.

`mem[64]` has no special status anywhere below. It is the word solc keeps its
free memory pointer in, so it is the word the floor helps most on the corpus,
but the floor is computed for whatever constant-address word the code reads
and writes, from the code's own writes; for code that keeps no such word
(Vyper's static allocation) it is simply unknown and changes nothing.

## What the remaining copies look like

`tools/loop_lines.py` and a shape count on the 861 contracts (destination,
source):

| destination | source | loops | example |
|---|---|---|---|
| `mem[64] + k` | an expression of the contract's words | 1,479 | `mem[idx + mem[64] + 160] = mem[idx + ceil32(return_data.size) + ceil32(assetData.length) + 192]` |
| an expression | an expression with a decoded offset | 1,240 | `mem[idx + ceil32(rds) + ceil32(a.length) + 192] = mem[_9 + idx + ceil32(a.length) + 192]` |
| an expression | a pointer read from memory | 158 | `mem[u] = mem[mem[t]]` |
| constant / other | constant / other | about 380 | `mem[idx + mem[64] + 64] = mem[idx + 160]` |

**First shape: the destination reads `mem[64]`.** The forward pass of
`cleanup_mems` lost `mem[64]`'s value, typically at the join of an IF
whose branches set it to different values. OpenZeppelin 4.9's TokenTimelock
is an example: `_callOptionalReturn` copies the return data only when there
is some. After the join, `mem[mem[64]] = 0x08c379a0...` writes at an
unknown place, and every piece known below it is forgotten, among them the
length word of the revert string at `ceil32(_1) + 228`. So the length isn't
forwarded, the loop's trip count isn't known, and the destination can't be
compared with the source. Both branches left `mem[64] >= ceil32(_1) + 292`,
above that piece: a floor carried through the join keeps the piece, the loop
runs once on known bytes, and the destination, at or above the floor, is
apart from the source below it.

**Second shape: a decoded offset.** An offset decoded from data (return data,
calldata) places the source inside a buffer the trace copied earlier, and the
destination lies past it. The decoder's checks (`require _9 + 32 + len <=
return_data.size`...) are path facts bounding the source's end by the
buffer's end; the buffer's end is proven at most the floor when the buffer
was written below it; the destination is at or above the floor. That is a
comparison chained through a relational fact, not a constant bound.

**Third shape: a pointer stored in memory.** Proven only when the trace
shows where the stored pointer came from (part 2). Otherwise it stays a loop.

## Part 1: the floor

### Definition

For a constant address `A` (a word `MEM(RANGE(A, 32))` the code reads; `A =
64` in practice), at a point p of a function's trace, the floor `F_A(p)` is an
expression made of values available at p (never of `mem[A]` itself) such that
on every run reaching p:

    word(mem[A]) >= word(F_A(p))      (unsigned; F_A(p) itself doesn't wrap)

A floor is NIL when nothing is known. Nothing in the definition presumes what
the word is used for.

### Transfer

- **Start of a function.** The entry lines (the dispatcher's own writes, e.g.
  `mem[64] = 128` when the code wrote that) set it. For an internal function,
  what every call of it has ("Internal functions" below); for a trace without
  entry lines, every floor is NIL.
- **`SETMEM(RANGE(A, 32), v)`.** `F_A = v`: exact, needs no monotonicity (the
  floor bounds the word, not the allocations). A write that may lower the
  word (inline assembly restoring a saved pointer) is just another value. A
  value made of the word itself keeps the old floor where the facts say it is
  at least the word - the old one plus the size for `mem[A] + s`; a sum checked
  not to be below `mem[A]`, or (round 12) not below `mem[A] + 64`: the
  allocation of a struct before it, a write nothing reads any more, folded into
  the check. The comparison takes `mem[A]` for a position (`Top::Memory`), as
  every floor does: a word less than 64 below 2^256 is none.
- **Any other memory write** (a SETMEM, a call's or a copy's output, a loop's
  writes as lot 6's `LoopSummary::mem_writes` summarizes them) leaves `F_A`
  when its range provably misses `[A, A + 32)` (`mem::overlaps(range,
  RANGE(A, 32), facts) == Tri::False`); otherwise `F_A` becomes NIL. A write
  that may go anywhere (`writes_any & S_MEM`, an INTERNAL, an UNDEFINED) makes
  every floor NIL - but those every return of the internal function called
  has.
- **A line that sets a variable F reads** (a SETVAR, setvars, a call's
  results), **other state changes** (storage, calls, transient storage) and a
  write over memory F reads: F keeps what the line leaves of it (`weaker`:
  the terms the line may change dropped, when what's left is proven at most
  F, `Top::Memory`: `160 + mem[128]` is `160` once `mem[128]` is written);
  otherwise NIL.
- **A variable's floor** (`FactKind::Floor` keyed by a TMP or a loop
  variable): `x = v` where `floored(v)` is a sum in which each `d` is a term
  of its own gives `x >= v` without the `d`'s (`_12 = mem[64]`: `_12 >= F`;
  `_17 = _12 + 64`: `_17 >= F + 64`); `x` set to exactly a word's floor (the
  value the forward pass resolved) gets that, and so does (round 12) an `x` set
  to a sum of whole words and 32 bytes or more that reads nothing floored:
  `_23 = ceil32(size) + 416` (`place_past`): the free pointer's word was given
  the same value, but that write goes where nothing reads the word
  (`deadwrites.cpp`), and with it went the floor of every buffer's variable.
  Kept while `x` isn't set again and what its floor
  reads isn't changed; at most 64 at once, of the variables the trace reads
  as places (or as parts of them) alone.
- **A compound line** (an IF's summary, a loop's), decided at once: the
  floors none of its writes may change, each write decided with the floors
  that stay - a floor one of them may change dropped (or weakened) and the
  others decided again without it, to a fixpoint (`stable_floors`). One pass
  was unsound: an IF that sets the word at 96 to 64 and then writes at
  `mem[96]` kept the floor of 64, decided with the floor of 96 it changed.
- **IF / MERGED_IF.** Each branch starts from F. After the IF, a branch that
  ends (halts, jumps away) is ignored. When both go on, the join is the first
  candidate among `F_then`, `F_else` and `F_before` proven `<=` both
  branches' floors (`alg::le`, `Top::Memory`, the facts), else NIL.
  `F_before` qualifies only when `le(F_before, F_then)` and `le(F_before,
  F_else)` are proven: a branch may have lowered the word.
- **WHILE (a loop's head).** By induction over the iterations
  (`loop_floors`): the candidates are the floors before the loop, but those
  of the variables it sets (dropped; a rising variable's made anew) and those
  reading what it changes but memory (weakened or dropped); the body is
  walked from them, with the path's conditions (an IF's in its branches, a
  require's after it: a length checked before a copy bounds it), each
  candidate kept when it stays what it was at every point of a path that
  goes on - an iteration that reverts never gets back to the head nor past
  the loop (`LoopSummary::cont_effects`) - and the walk done again without
  the ones that don't, until none goes. They hold at the head, throughout
  those paths and after the loop. A word the body writes only by
  allocations, `mem[A] = mem[A] + s` with `s` in `[0, 2^255)` where it is,
  never goes down: it stays while it has a floor. A loop variable set only by
  the CONTINUEs, each to itself plus such an amount, is at least its start
  value. The variables the body sets get their floors too (`inside`, made of
  what the loop doesn't change, for the decisions about the loop's own lines
  - its summary - not past it). `floor_loop_all`: the same over every path,
  for the backward pass, whose head holds the reverting paths' reads.
- **LABEL / LOOP_PATH (a raw loop).** NIL.

### Uses

A decision that involves the current `mem[A]` gets the floor through a
substitution: where an expression reads `MEM(RANGE(A, 32))`, the question sees
`F_A + δ` instead, δ one fresh atom per point, non-negative and bounded as the
memory model bounds an address the run accesses (`Top::Memory`). The existing
decisions (`mem::overlaps`, `alg::le` with `Top::Memory` and the path facts)
then decide `mem[64] + 4 >= ceil32(_1) + 260` from `F = ceil32(_1) + 292`
with no new algebra. The substitution is only for deciding: the trace keeps
`mem[A]`.

`floored` substitutes through the arithmetic of positions only (sums,
products, masks, minimums, maximums, ranges): a read's address or a calldata
word's offset stays as it is - an atom the path's conditions may bound
(`require cd[s] <= 2^64 - 1` with `s` a rising variable: `cd[s]` must stay
`cd[s]` for the bound to apply).

1. **Forwarding** (`simplify/mems.cpp`, the forward pass): MemState's overlap
   decisions for a write, and the pieces a read is made of, see the floor; a
   write at `mem[64] + k` keeps the pieces below the floor. At a loop's head,
   what its lines write (`forget_loop`) is decided with the loop's inside
   floors.
2. **Copy proofs** (`loops/rewrite.cpp`, `to_setmem`, called from
   `SetmemWalk`): the same substitution in the `apart` / `ahead` proofs and in
   `misses`; `SetmemWalk` carries the floors next to its path facts.
3. **Conditions** (what part 3 removes from the ranges): the decisions of the
   simplifier that read `mem[A]` (`cleanup_conds` and the others that decide
   with the path facts) get `mem[A] >= F_A` as a path fact at that point.
   (Not needed on the npm corpus: what `cleanup_conds` decided with the old
   range was keeping a condition past a write - use 5 -, no condition about
   `mem[64]` itself.)
4. **Relational facts** (the second shape): the copy proof chains `src_end <=
   buffer_end <= F <= dst_start` through the decoder's requires; where
   `alg::le` can't chain a relational fact with `ceil32` and sums, the
   decision procedure gets the missing step (an `int_le` through one fact `a
   <= b` with offsets, sound under the no-wrap conditions it already proves).
   Only what the corpus needs.
5. **The other walks that decide about memory**: `cleanup_vars`' forward walk
   (a variable's value kept past a write the floors place apart from what it
   reads: `changes(w, r, facts)`), `cleanup_conds` (a condition kept past such
   a write), the backward memory pass (a forward walk first, `FloorsAt`, keeps
   the floors before each line by its place). The quick walk of the rounds
   decides with them in `QuickLive`'s `read`, `overwrite` and `before` - a live
   range is read after the line, but when the line may change what that
   range's address reads, it may write a range that is live too, the read's
   summary having it, so a dead write's decision never rests on a floor the
   line changes. The exact walk after them (`live.hpp`, round 12) says every
   range before the line first, then decides with the floors before it; a
   range a line moves in a way not known is bounded from below by what its
   parts are at least - their floors after the line, where the range is read.
   It also reads a pointer taken from a floored word as at least that word's
   floor as it is, the variables in it kept (`floor_pointer`: `_196 = mem[64]`
   at least `_61 + 288`, the relation of a buffer to the one before it), which
   `floor_transfer` lowers to what those variables are at least: other walks'
   comparisons read the lower one. A compound line's summary is decided with
   `floors_through`.

One small module, `simplify/floor.{hpp,cpp}`, computes the floors for every
walk, so the walks can't disagree. The floors are path facts
(`alg::FactKind::Floor`: the address A, the expression F), carried by the
`alg::Facts` the walks already keep: `floor_transfer(facts, line)` after each
line, `floor_join(into, before, then, else)` where two paths meet,
`floor_loop(facts, while_line)` at a loop's head (its body walked from the
floors before it, to a fixpoint; `floor_loop_inside` with the body's
variables' floors, `floor_loop_all` over every path), `floors_through(facts,
line)` for the decisions about a compound line's summary, `floor_walk(facts,
v)` over a block. The substitution is `alg::floored(v, facts)`, applied by
the decisions about positions only (`Top::Memory`): `alg::int_lt`, `int_le`,
`decide_cmp` (`algebra/compare.cpp`), `alg::range` (`algebra/ranges.cpp`)
and `mem::pos_le` / `pos_lt` (`mem/memory.cpp`, where facts made only of
floors are decided by substituting and deciding without facts, memoized).

What it costs: read by every walk, the floors first made decompiling up to
seven times slower (ENS' TestRRUtils, whose functions nest a loop in the
exit of the one before, 16 deep). So a loop's floors are memoized by the
floors they depend on - those of the words, and of the variables the loop
reads up to `floored()`'s depth of four floors; a floor that only passes
through the loop is kept when the loop doesn't set its variable nor write
what it reads, decided with the loop's inside floors -, an IF's floors in
the copy walk by the floors before it, `floored()` by the facts' identity;
and a floor of 0, or of 2^63 and more, is never kept: it says nothing, and
`floored()` would read its variable as a fresh atom, the conditions about
the variable lost. Then (8 November): a pass makes floors only of the words its trace
reads at a constant address, or gives a value that isn't a constant
(`FloorScope`: `floored()` reads a word's floor only where an expression
reads the word, and a variable set to a word's floor gets it - a
selector, revert data, a string's words written at constant places get
none); and a comparison of positions with floors is decided without them
first (`mem::pos_le`, memoized: what holds whatever the words are holds
with them - and reading a variable as its floor plus d may lose what the
ranges know of its value). What is left of the cost is mostly the forward
memory pass's comparisons of each write with the pieces it keeps, now
that the floors keep more of them and the variables' floors make the
positions compared larger. Measured on the 861 texts in one run, the
builds interleaved: 85e7ce3123 (before the floors) 51.2 s of user time,
cxx23 at 33930c6935 (the floors, and the bytes getter's boundary worlds)
84.6 s, with these two changes 78.3 s (0x032_Exchange 16.4, 28.8, 23.0 s);
the 834 contracts under 0.3 s each 17.3, 29.3, 29.1 s.

Then the walks remember what they decide - nothing decided differently (the
861 texts byte-identical to cxx23 0d986fed75's). The profiles (a sampling
profiler on a frame-pointer build) showed three costs: `floor_transfer`'s
overlap decisions (31% of aave311_BorrowLogic: 72% of its calls are the
same line with the same facts, met again by the other walks and the next
rounds - but a Facts list rebuilt the same was new cells, so nothing could
be remembered); the fresh decisions about positions (51% of 0x032_Exchange:
3.3 million pairs, each expanding both sides into their linear readings,
though the pairs are made of a few thousand values - BorrowLogic's 262,504
of 7,039); and the bytes getter's check (73% of openze300_ERC721, 91% of
uniswa410_MockHooks: its worlds of up to 16,320 words, a virtual sload, two
GMP calls and an append per word). So: the path facts are hash-consed (a
fact on a given list is one cell: a list rebuilt the same is the same
cells, its identity a key); `floor_transfer` is memoized by (line, facts,
scope), `kept_conditions` by (line, facts), a scope's id names its words
exactly; `loop_info`'s two walks over every path are one; the decisions
without facts read each value's linear readings once (`SideState` in
`algebra/ranges.cpp`, cleared with the variables), XInt's products by 1 and
-1 are the other factor; the trace machine copies a run of storage words
the host has at hand at once (`exec::Host::sload_run`, the same checks in
the same order). Measured on the 861 texts in one run, the builds
interleaved, one contract at a time: 85e7ce3123 56.7 s, cxx23 0d986fed75
84.1 s (1.48 times), these changes 61.2 s (1.08 times); 0x032_Exchange
18.1, 22.9, 14.3 s; the 831 contracts under 0.3 s 18.6, 32.1, 23.6 s (what
is left there is mostly the bytes getter's check), the 30 others 38.1,
52.0, 37.6 s.

### Soundness

By induction on the trace: a floor is only made equal to a value the word was
given; it is kept only across lines that provably don't change the word; it is
rewritten through the assignments of the variables it reads; at a join it is
lowered to a value proven at most both branches'. The substitution reads the
question as "for some δ >= 0", which is exactly what the invariant gives.
Every rewrite keeps its own checks (`apart`, `ahead`, `misses`, the
induction's trips); the floor only adds facts.

The floors live under the memory model's premise (`Top::Memory`, lot 4: the
words an address is made of are below 2^64, as python's `MEMORY_TOP`): an
allocation `mem[A] + s` is taken not to wrap, and a join's `c <= F` is
decided with the words of `c` and `F` below 2^64. A contract that stores a
word of 2^64 or more in the free word and later compares positions with what
it became is outside the model - as it is for every decision about positions
(`a + b >= b` with `a` a word of the address). The walks use only facts that
hold where they decide: a walk through an IF's branches has the floors alone,
a loop's floors are decided with what holds in every iteration.

## Part 2: provenance (the third shape, exact)

A source address read from memory, `mem[t]`, is placed below the floor only
when the forward pass knows the value stored at `t` (a piece of MemState) and
that value is itself an earlier floor value `F_A(q)` of a point q where the
word was then advanced past the object: the trace wrote `mem[A] = F_A(q) + s`
with `s` proven at least the object's extent the copy reads. Then
`src + n <= F_A(q) + s <= F_A(p) <= dst`. Every link is a fact of the trace;
when one is missing (the pointer came through a merge, a call, a loop, or
data the contract was given), the copy stays a loop. No convention of any
compiler is used: a hand-written allocator that bumps another word gets the
same proof through its own `F_A`.

## Part 3: the assumptions inherited from python, removed

1. **`mem[64] >= 0x60` everywhere** (`algebra/ranges.cpp`, the range of
   `MEM(RANGE(64, 32))` is `[0x60, 2^256)` when `ContractShared::
   free_memory_pointer`, i.e. when the code's first instructions write
   `mem[0x40]`, and by default; python's `variants.FREE_MEMORY_POINTER`). The
   code may later write any value there (solady and other inline assembly do).
   Removed; the floor gives the proven bound where there is one (use 3).
2. **`mem[0x40] = 0x60` before a function whose entry state isn't known**
   (`vm/vm.cpp`, "as the old compilers set it"). Removed: an unknown entry
   leaves memory unknown, and the function's trace is made from what the code
   does (when that leaves the validation's machine without the dispatcher's
   writes, the function is decompiled from where the dispatcher starts
   instead).
3. **The others found by the audit** (the dispatcher's idioms, the storage
   layouts, SafeMath's and the traits' patterns, the loops' shapes...) are
   listed with their status in `DESIGN.md`: a pattern of one compiler may be
   *recognized* (that is reading, and every rewrite it leads to is checked
   exact), never *assumed*.

## Validation

1. **Unit tests (doctest)**, `simplify_floor_test.cpp` and the loops/simplify
   tests: the transfer rules (a write of the word, a write missing it, an
   unknown write, a variable of F set again, the joins: each candidate and
   none, a loop that writes or doesn't write the word); forwarding through a
   join (the TokenTimelock shape) and the copy shapes converted; the negative
   cases run in the trace machine against the loop, as `loops_rewrite_test`
   does: the word lowered in a branch, a write over the word at an unknown
   place, an in-place move, a stored pointer of unknown provenance; and
   part 3: a trace that lowers `mem[64]` below 0x60, decided as the machine
   runs it.
2. **The corpora**, every stage and the printed text, **0 different**:
   - the 861 contracts of `tools/fetch_corpus.sh` (solidity);
   - a corpus of code not from solc's high-level output, built reproducibly
     the same way (pinned packages): Vyper contracts compiled by pinned Vyper
     versions, solidity whose assembly ignores the allocation discipline,
     Yul objects;
   - copy loops and while loops before and after (`tools/loop_lines.py`), and
     what part 3's removal costs before the floor recovers it;
   - CPU time before and after.
3. **The existing suites**: release and ASan/UBSan, and the python tests.

## What the old range decided (8 November)

An experiment build (not committed) put python's range of `MEM(RANGE(64,
32))`, `[0x60, 2^256)`, back behind a mask of the pipeline's phases
(`PAN_OLDFMP`: the VM, the whiles, each pass of the simplifier, the cleanup
of memory's two walks apart, the final passes, the stages after), the caches
cleared where the mask switches. All the phases on gives the old texts byte
for byte (aave311_DelegationAwareAToken, ensdom122_ETHRegistrarController,
...), none of them today's. On 44 contracts sampled from the 346 whose text
changed, four phases give all of it (but a loop variable's name in 6):

| phase | what the old range decided there |
|---|---|
| `cleanup_vars`, forward | a variable `p = mem[64]` kept past `mem[p] = x`: the write at `RANGE(mem[64], 32)` misses `RANGE(64, 32)` - solidity's `return x` (`return(mload(0x40), p + 32 - mload(0x40))`), 4,394 of today's `len _N - mem[64]` lines |
| `cleanup_mems`, forward | the same for MemState's pieces; and through a pointer taken before the word moved on (`_12 = mem[64]; mem[64] = _12 + 64; mem[_12] = ...`): the old range bounded `_12` by its value's range, `[0x60, ...)`; and in loops - a check with a message in a loop body (`mem[_44 + 4] = 32` where `_44 = mem[64]`, on a path that reverts) made the loop's writes go anywhere, every piece forgotten at its head |
| `cleanup_mems`, backward | a write at `mem[64]` (or below the word) dead though a read at `mem[64] + k` follows: the dead writes of totalSupply (`mem[64] = 128`, the call's arguments) |
| `cleanup_conds` | a condition kept past a write that misses what it reads (`commitments[sha3(mem[_31 + 32 len mem[_31]])]` past `mem[0] = ...`, `_31 = mem[64]`) |

The VM, the whiles, `loops_to_setmems`, `simplify_exps` and the final passes
decided nothing with it on that sample.

So the floors were right but read in one walk only, and the old range gave
three things they didn't have: a bound for a variable that holds the word's
old value, a bound where a loop's iterations that revert write at such
variables, and a bound after a loop that allocates at every iteration.

What makes them provable now is in part 1: the floors read by every walk
that decides about memory (Uses 1, 5), the floors of variables, a loop's
floors made by walking its body from its head (the iterations that revert
left out, the rising variables, the words that only grow, the body's
variables' floors for its own lines), a floor weakened rather than dropped,
and `floored` kept to the arithmetic of positions.

## Results (7-8 Nov 2026)

Parts 1 and 3 implemented (part 2 not yet); the npm corpus, 861 contracts
(the texts' lines: the printed lines of all 861):

| tree | copy loops left | `while` lines | lines | stagecheck, text_check |
|---|---|---|---|---|
| python's assumption (`mem[64] >= 0x60`) | 5,262 in 241 contracts | 8,997 | 545,648 | 0 different |
| part 3 alone (nothing assumed) | 5,579 in 247 | 9,568 | 647,045 | 0 different |
| parts 3 and 1, the floors in two walks (7 Nov) | 5,579 in 247 | 9,568 | 647,045 | 0 different |
| cxx23 with the Vyper agent's merge (storage copies as ranges...) | 5,540 in 247 | 9,151 | 643,886 | 0 different |
| that and the floors in every walk (8 Nov) | 5,094 in 227 | 8,144 | 573,577 | 0 different |

On 7 November, assuming nothing cost 317 copy loops (aave311's SupplyLogic
and BorrowLogic, ENS' NameWrapper, OpenZeppelin's ERC1155...), 571 `while`
lines, about 100,000 printed lines and some dead writes kept (`mem[64] =
128` and the call's arguments in aave311_DelegationAwareAToken's
totalSupply); the floors, read by two walks only, gave none of it back.
Read by every walk (8 November: "What the old range decided" above), they
give back more than the copies and the loops - 168 copy loops and 853
`while` lines fewer than with the assumption, every stage of the 861
contracts and their texts 0 different (stagecheck: 78,021 calls at the
folded stage, 77,732 the same, 289 inconclusive - one contract at the time
limit, as before;
text_check: empty world 39,059 calls, 39,017 the same, random world 39,063,
38,549 the same) - and 72% of the lines: 27,929 more than the assumption's
texts (0x032_Exchange 9,355, 0x042_Forwarder 3,390, uniswa410_SkipCallsTest
1,524...).

What is left:

- copy loops still worse than the assumption in 14 contracts (36 loops:
  aave311_BorrowLogic 14, repo_UniversalRouter 4, aave311_LiquidationLogic
  and SupplyLogic 4 and 3...) - decoded offsets (the second shape: Uses 4)
  and stored pointers (part 2), not yet done;
- `while` lines more than cxx23's in 8 contracts (13). 10 are loops whose
  copy the backward pass now finds dead, left stepping their variables
  (`while idx < _param3 + 32 * _param3.length + 36: s = s + 32; idx = idx
  + 32`, OpenZeppelin's ERC1155Holder and TimelockController, ENS'
  TestNameWrapperReentrancy): cxx23 converted the copy whole and dropped
  it, the trip count proven with the copy's memory address; a loop that
  does nothing, with no address to bound it, isn't proven to end. The 3
  others, and 3 copies not converted any more (0x013_LibAssetData 2,
  ensdom122_DummyExtendedDNSSECResolver 1), not analysed yet;
- an internal function's trace starts with no floor (no entry lines) - since
  round 12 it has what its calls have ("Internal functions" below);
- the cost (8 November, after the memos above): the 861 texts take 1.08
  times the user time of 85e7ce3123, the tree before the floors (61.2 s
  against 56.7 s, interleaved); the contracts below 0.3 s 1.27 times
  (the bytes getter's check, its worlds), aave311_BorrowLogic 2.1 times
  (1.40 s against 0.66 s), ENS' TestRRUtils 1.75 times, 0x032_Exchange
  0.79 times.

## The free memory pointer unknown: calls, copies (22 November)

The manual review (tranche 1) found the most frequent loss where the word at
64 is unknown: calls printed `args mem[mem[64] len ...]`, copies left as
loops, reverts and events as raw memory. Three causes, each fixed by what the
trace proves:

1. **A read held by a variable** (`mem/memory.hpp`, `MemState::alias`). The
   VM names an unknown `mload(0x40)` (`_1 = mem[64]`) and keeps `_1` on the
   stack; `cleanup_vars` puts `mem[64]` back where it is still valid, so the
   store reads `mem[mem[64]] = x` while the call reads `mem[_1 len 4]`. The
   store may overwrite the word itself (nothing places it), so its piece was
   dropped, and a piece at `mem[64] + 36` went with the next allocation
   `mem[64] = mem[64] + 100`. The forward pass now records that `_1` holds
   what `mem[64]` reads, until a write may change those bytes or `_1` is set
   again; when a write may change what a piece's range or value, or its own,
   reads there, the read is taken as `_1` instead - the same bytes, the write
   evaluating them before it writes. The lines are printed as they were.
2. **A join of floors none of which is below the other** (`floor_join`): the
   least of the constants each branch's floor is at least (their ranges, the
   branch's floors read), for a word or a variable (the VM's merge variables).
3. **A loop whose word's floor changes form** (`loop_floors_of`): a
   candidate stays where the floor there is proven at least it (via-IR's
   `mem[64] = p + n`, `p` taken from the word, isn't `mem[64] + n`); a
   candidate spoiled, or weakened before the loop to what says less, is
   replaced by the least constant it and the floors where it failed are at
   least, and the body walked again.

On eight reviewed contracts (c00585, c00217, c00054, c00005, c00557, c00366,
c00376, c00600): `args mem[` lines 524 -> 75, copy loops 361 -> 194, `while`
lines 557 -> 398, printed lines 57,546 -> 48,483.

## Loops: a floor kept as what it is at least (round 5)

After a loop that encodes or copies, the text lost what it knew of `mem[64]`
(the review's largest cause: calls, reverts, events and returns as raw
memory after loops). What the floors keep now:

1. **A rising variable whose start reads memory the loop writes** (`v =
   mem[64] + 32` before a loop writing at v): its start, read as it is, is its
   candidate - the positions next to it are made of the same read, which its
   floor at the entry (the word's floor plus 32) isn't; the walks of the body
   check that the loop leaves what it reads. A positive multiple of a floored
   word is at least that multiple of its floor (`32 * mem[128]`).
2. **A loop's writes at a word it moves** (it allocates: `mem[mem[64]] = x;
   mem[64] = mem[64] + 32`): the word read in a range as its floor plus an
   atom of its own (`forget_loop`) - the writes are above the floor, not
   anywhere.
3. **A floor that reads a word or a variable a line changes** is that one's
   floor there (`weaker`, `term_floor`), not the floor without it: `v >=
   mem[64] + 352` is `v >= F + 352` past the allocation that moves the word,
   F the word's floor before it.
4. **A candidate a walk of the loop's body spoils** is replaced by what it
   and the floor where it was spoiled share (`common_low`: the terms both
   have, the least constant - at most the candidate whatever its terms are,
   made of nothing the loop sets), not dropped: `v >= mem[64] + 32 * mem[p]
   + 164` past a write that may reach the length at p is still `v >= mem[64]
   + 164` - dropped, the loop's writes were anywhere and the word's floor
   went with them.

A loop's floors need the ranges to compare the two normal forms of `3 *
ceil32(n)` (`96 * (n + 31 >> 5)`): the mask readings of
`algebra/ranges.cpp`.

## Loops: the floors and the words at places, one induction (round 6)

A loop whose body writes through a pointer it reads from memory - an
array's word through the struct field that holds it, `mem[mem[_61 + 128]
+ 32 * i + 32] = x` (aave311's FlashLoanLogic) - lost the free pointer's
floor at its head: nothing placed the field's word, so the write could be
at 64. The word holds `_61 + 224`, written before the loop and never written
by it; but that is a fact about a word at a place, which the floors didn't
keep, and the walks that check a loop's floors decided with the floors
alone.

1. **A word at a place has a floor** (`alg::place_floor_key`: a read
   `MEM(RANGE(P, 32))`, P no constant and reading neither memory nor
   msize): written with a pointer - a value floored, at least what an
   allocation gave (`mem[_61 + 128] = _61 + 224`) - its floor is that value,
   kept while no write may reach the word (decided as for a word at a
   constant address), no line sets what P reads, and what the floor reads
   is left (or weakened); a loop that sets what P reads drops it from its
   candidates. At most 16 at once. `floored()` reads such a word as its
   floor plus an atom of its own (`d_P`, numbered per key by the context).
2. **The joint induction**: where a loop's walk loses a word's floor and
   the facts before the loop hold words at places, the body is walked again
   with both among the hypotheses - the free pointer's floor at the head is
   the floor before the loop, the field holds at least what was written
   there - and the pointers the body reads from a word at a constant
   address at least that word's floor as it is (`pointer_floor`: `_196 =
   mem[64]` at least `_61 + 288`, not at least the constant `_61` is at
   least plus 288 - the order of a write through `_196` and the field at
   `_61 + 128` needs the relation). The
   check is the walk's (`BodyFloors`): a hypothesis a line may change - a
   write that may reach the field or the free pointer's word, a line that
   sets what the field's place reads - is dropped and the body walked again;
   what stays holds at every iteration (induction). Its floors are taken
   where they keep more words' floors than the walk without the words at
   places; both inductions are sound alone. A loop that writes the field,
   or below the floor, or moves the place keeps neither
   (`tests/r6_place_floors_test.cpp`).
3. **A chain of pointers is read to its first link**: a floor that is one
   floored variable plus what reads no other such variable (`_3992 >= _3990 +
   352`; round 12: `_3992 >= _3990 + ceil32(_12) + 32`, a length a variable
   holds) costs `floored()` no level of its four (at most 32 such links in
   one call: `alg::link_floor`, `alg::kFreeHops`), so the constant the first
   link is at least is kept - in the floors a loop's own depend on too
   (`split_floors`, which follows the variables the loop reads through
   theirs); and a variable's floor dropped at the cap (64) is put in the
   floors that read it (`x >= y + k`, `y >= F`: `x >= F + k`) - a chain is
   never left hanging on a variable that has no floor any more.

FlashLoanLogic's executeFlashLoan: the loop over the assets keeps the free
pointer's floor, and with it every later loop and allocation - SafeCast's
reverts decoded (`revert with 'SafeCast: value doesn't fit in 128 bits'`),
raw reverts 12 -> 3, free pointer differences 26 -> 6 in its text.

Not yet: review c00904's unknown818ee976, whose market loop still loses
the free pointer's floor (the delegatecall's data `mem[mem[64] len _4048 -
mem[64] + 68]`). Its body writes through pointers read from pointers
(`mem[mem[mem[_6689 + 448]] + 32]`, `mem[mem[_6693]]`: places that read
memory, which no key names), copies return data to 0, and allocates some
forty times in one iteration (a chain longer than the variables' floors
the facts keep). The floors there need the fields placed by the memory
pass's own resolution of the pointers (the allocations' order), not words
keyed by their places' syntax.

## The memory pass's own walk: heads, joins, the floor two arms share (round 8)

Round 6's "not yet" - c00904's market loop, whose body writes through
pointers read from pointers and allocates forty times an iteration - and
the user's bytecode of round 7 (106 references to raw memory left in its
text) had one cause: what holds at a loop's head, and after a join, was
decided by the summaries and by the floors alone, which know no word of
the memory. The forward walk of `cleanup_mems` knows it.

1. **A loop's head is verified by the walk** (`verified_head`): the pieces
   the loop's summary can't place a write against, and the floors before the
   loop, are hypotheses for the head. A copy of the walk walks the body from
   them (a probe: nothing it makes is kept, its names are made again by the
   walk that counts); a piece or a floor that isn't the same at every
   CONTINUE and where the body ends without one is dropped, and the body
   walked again until nothing is. What stays holds at every head and after
   the loop (induction on the iterations). A write through a pointer the
   iteration stored in a field it allocated is where the walk reads that
   field, not anywhere. Left out of the hypotheses: a word at a constant
   place that holds a pointer (`pointer_words_`: the free pointer and its
   likes move in the body - the floors speak for them), and a 32-byte piece
   whose word is a value computed in the body (it would be another at the
   next head).
2. **A join keeps a word two arms leave different** (`join_names`): at a
   place that isn't a constant, as a variable set at the end of each arm -
   the piece after the if. The floors of the arms pass through the
   variable's (`floor_transfer` of each SETVAR). A word at a constant place
   gets no name (the free pointer after two allocations is a word the next
   lines read, at least the floor below).
3. **The floor two arms share** (`floor_join`, `shared_fixed`): where
   neither arm's floor is at most the other's and the floor before isn't at
   most both - two allocations past pointers each arm read into names of
   its own - the floor after was the constant both are at least
   (`least_bound`: 800, which says nothing against a buffer n bytes long at
   160). It is now what the two share of the part of each that nothing ever
   changes (`fixed_part` of `lower_sum`: the terms that read calldata or the
   context alone, with the least of their coefficients - `800 + 2 *
   ceil32(n)`), when that isn't below the constant. A mask shifted up to the
   top bit is the multiple of the mask it came from (`2 * ceil32(n)`, which
   the algebra writes as one mask of n a bit narrower shifted by one, shares
   `ceil32(n)` with the other arm's): 0x's fillOrder lost a rounded length
   from its floor at every join, and with it the order hash it kept in
   memory (93 references more, before the term was shared).

Results (both corpora, 1251 texts), with the naming of the words read
twice where a value stands (`vars.cpp` `place_words`, DESIGN.md): the
references to raw memory printed, 186369 -> 170791 in the npm corpus and
625614 -> 563343 in the review's - fewer in 2743 functions, more in 4 (by
4 at most) - counted by `tools/readability.py`'s `mem_refs`, the rule the
round adds (every `mem[...]` of a function's text, kept from growing); the
user's bytecode 106 -> 0; c00904's unknown818ee976 shows its delegatecall
again (`tests/readability/expect/52_memory_refs.txt`,
`tests/r8_*_test.cpp`).

## The pointers as variables (round 12)

A pointer that two paths, or the iterations of a loop, leave different is a
variable (`simplify/mems.cpp`: join_const_names, loop_words). Its value is
written nowhere in its place, so what it is at least is known through its
floor alone; these rules keep it.

- **At least what it is set to, as it is** (`relative_floor`, `own_floor`):
  `x = y + a`, `y` a variable with a floor, `a` a sum of amounts that are at
  least 0 as they stand: `x >= y + a`, `y` kept - the order of the two pointers
  whatever `y` is, which the constant `y` is at least doesn't give. It is an
  equality while neither is set again and no term of `a` changes; `floored`
  reads it link by link down to the constant. Where a link goes (`y` set again,
  the oldest of 64 dropped) the others read its floor instead: `x >= y + a` and
  `y >= F` give `x >= F + a`, the coefficient of `y` being positive
  (`with_term_floor`).
- **Where two paths meet** (`floor_join`, `shared_sum`): of `x >= F_then` and
  `x >= F_else`, what both sums have - each term with the lesser of its two
  multiples, the lesser constant - is at most either, the terms being at least
  0. Each arm's floor is asked of what holds at that arm's end (its floors, and
  the tests of its own path: `600 + ceil32(n)`, `n` checked there alone, is at
  least 600); the floor left is made of words, no test: it holds past them.
- **A loop** (`BodyFloors::next_head`): a variable each CONTINUE of which sets
  it to a value proven at least the floor it is given at the head - itself plus
  an amount, another pointer that is past it, its floor inside an inner loop -
  is at least that at every head, by induction, its start being so.
- **Past a loop that only its test leaves** (`floor_exit`): no BREAK, no path
  that falls off its body. The test is false there, of the values its variables
  have: `while x < B` leaves `word(x) >= word(B)`; `while x + c < B`, `c` a
  positive constant, `word(x) >= word(B) - c`: where `x + c` doesn't wrap it is
  the same inequality, where it does `x >= 2^256 - c`, more than `word(B) - c`.
  `B` must not wrap for the sum to be read as an integer: made of no word given
  unchecked, by the model's premise. It replaces the head's floor (the start)
  only where that is proven at most it, and not where `B`, read with the floors
  of its variables, comes back to `x`.
- **What a line that ran says** (`access_bounds`): the gas of a run is below
  2^64, that of memory grows as the square of its size, so a run past `mem[p
  len L] = v` had `L < 2^64`, and `p < 2^64` where `L > 0`. That is the model's
  premise for every word an address is made of but those the function is given
  unchecked, which a sum may wrap: an array of `n` words of the calldata, `n`
  never compared with anything (the compilers of 2018), copied by `mem[576 len
  32 * n] = call.data[...]`: past that line `32 * n < 2^64` is a condition of the
  path like a test, and `mem[32 * n + 576] = x` is past the word at 64. Not
  before it, and not of a place a line of no byte is given. A length that is a
  difference says it whatever is known of its words: past a copy of `32 * n -
  32` bytes `n` is at least 1, and `mem[p len 32 * n]` begins with the word at
  `p` (an array returned with its length lowered by one, which nothing checks:
  c00027's `getNormalizedWeights`).
- **The tests of the path, asked of a pair** (`MemState::set_pair_facts`,
  `pointers_kept`): where the floors leave open whether a write reaches a
  piece - or a word the trace uses as a pointer, or the memory a piece's value
  or a variable was read from: a struct behind `n` bytes, `n` checked, and a
  buffer 288 past them -, the two are compared with
  the conditions of the path and with what both accesses say (each starts below
  2^64, or didn't run). A sum, a multiple a test bounds bounds the sums made of
  it (`ranges.cpp` `fold_sums`), for positions only: no test of the trace is
  decided with it.

## The least values of a function (round 12)

A floor is a fact of a path. Each line makes it, keeps it or loses it, and
what is lost at one line is lost to every line after it: a join of two arms
that allocated by lengths of their own, a loop that moves the word by an
amount that can't be bounded, one write that isn't told apart. The next read
of the pointer, `_194 = mem[64]`, is then any word; the write through it may
be of the word at 64 itself, and of everything else: nothing placed through
memory is known again before the function ends. On the 455 texts of the
review most of the 115,990 reads left raw were behind such a write
(`corpus/tools/memwhy.py`).

But no path is needed to say that the pointer is at least 128. Whatever is
written at 64 in the whole function is a word read there plus something, or a
variable set to one, and no other write reaches it. That is an induction over
the function, not over a path (`simplify/bounds.{hpp,cpp}`,
`least_values(trace, entry lines)`):

- **What is said**: for each variable a place of the trace comes from, a
  number every value it is given is at least; for each word a place comes
  from, itself at a constant place or at a sum of words nothing changes (a
  struct's field: `mem[ceil32(cd[4]) + 448]`, `mem[_12 + 64]`), what it holds
  is at least, at each point where it is read. The numbers are a constant plus
  positive multiples of words nothing changes: the calldata's, the context's,
  the results of calls the trace makes once, a word of the storage no line of
  the trace may change (each store is of another place, no call may come back:
  the length of a stored array that the function copies, `mem[64] = _12 + 32 *
  stor3.length + 32`) - and the variables a run sets once at most (on one line
  in no loop, or on lines no path has two of), from where they are set. A pointer the function took, `_12 = mem[64]`, is such a
  variable: what it points to has its fields at places told exactly, and the
  pointers kept there are followed as the word at 64 is.
- **The proof**: suppose it of every step of a run before this one. An
  assignment gives a sum of words each at least what is supposed of it: at
  least the sum of those. A write is apart from a word where its start is at
  least the word's end - under the suppositions -, where the word's start is
  at least the write's end, told exactly or at most a constant past its start,
  or where the memory model says so whatever the words are; a number is
  compared with another by the variables they both have, the last set of the
  others put as what it is at least itself (`_15 + 32` past `_12 + 96`: `_15`
  is at least `_12 + 256`). Where the write is that very word, the word holds
  at least what is supposed of the value; else nothing is supposed of the
  word from there on. Where paths meet, what both had; at a loop's head, what
  the state before it and at each CONTINUE have. The walk checks this once
  per line, from suppositions that start too high and are only lowered
  (`meet`: the least constant, the least multiple of each word); the round
  that lowers none is the proof. A loop's body is walked again until nothing
  of it goes down, so that what comes after it starts from what it leaves: a
  function of ten loops, each moving the word, is two or three rounds, not
  ten. What still goes down after six turns (or six rounds) goes to nothing;
  after sixty-four (sixteen), nothing is said.
- **The premise** is the memory model's (`Top::Memory`): the words an address
  is made of are below 2^64, those given unchecked excepted
  (`alg::unchecked`): a sum with one of these says nothing, nor a variable
  given one. Nothing is supposed of a compiler: a code that writes 64 with a
  selector, lowers the word below what it wrote, or writes at a place made of
  the calldata gets what its writes prove - nothing, there.

**Where it is read** (`algebra/facts.hpp` `set_least_values`): installed by
each pass's `FloorScope` for the trace it runs on. A decision about positions
given facts - of the path, or none - is first asked with each variable and
word it reads as its least value plus an atom of its own (`lowered`: "some e
at least 0", which is what the induction gives; a variable's own least value
down to the constants and the words given), and none of the path's facts: it
depends on no path, so it is remembered by the pair of positions (`compare.cpp`
`floored_decision`), where the same question with the facts of each line was
asked again at each line. What that leaves open is asked as before, with the
floors (`floored`) and the conditions of the path.

Two places of the function's own objects are compared by one another too
(`least_le`, before the facts: `mem/memory.cpp` `pos_near`): `_12 + 64 <= _15 +
32 * i`, where `_15` is at least `_12 + 256`, whatever became of the floors
since. The difference is taken, the variable set last put as what it is at
least by those before it, until no word is subtracted any more - or the ranges
alone place what is left (`ceil32(n)` past n). The word at 64 has one least
value for all its reads, the function's first allocation: where the path has a
floor of it, `_39 + 96`, that floor is compared so (`pos_near_floored`), `_39`
by the pointers before it.

**What a word is, exactly.** The same induction says more where a value is a
sum told exactly - a number and words nothing changes, none left out: the word
is that sum, not only at least it, as long as the paths that meet and the
writes agree. So the field `mem[_12 + 64]`, given `_12 + 128` once and reached
by no write since, is `_12 + 128` wherever it is read, and a place told by it,
`mem[mem[_12 + 64] + 32]`, is `mem[_12 + 160]`, followed as any other: a struct
in a struct in a struct (c00904). The memory pass puts such words in the place
of their reads before it walks (`told_exactly`): its walk forgets at a loop's
head what the loop writes through places it can't tell, and these are told.

**The turn of a loop.** A function that does all its work in a loop takes its
objects there: `_38 = mem[64]`, set at each turn, is no word of the function,
and its fields were known to nothing. But the line sets it once at most at each
turn, and where every read of it is past that line in the same turn - no read
before it, none on a path of an `if` that leaves it out, none past the loop -,
all the reads are of one word until the turn ends. So a variable has a scope, the
loop of whose turn it is; what is said by it (the field `mem[_38 + 64]` is `_38 +
128`, `_41` is at least `_38 + 192`) is said of words read in one turn; and at a
CONTINUE, or on the way out, the words at its places are forgotten and the rest
is what it is by the variables that stay (`scoped`, `past_turn`). Where two turns
are compared - what a loop's lines read with what its other turns wrote, in the
rewriting of loops - these are not read (`alg::WithoutTurns`), and the writes of
"some turn" are placed by what the variable is at least in every one
(`alg::least_value`).

**An array of pointers** (`new Struct[](n)`: `simplify/array_fills.{hpp,cpp}`).
The loop that makes one gives each element the place of an object it
allocates at that turn. Which element is read later is an index's to say, so no
word at one place is followed; the array is, whole: past the loop - left by its
test, `n` turns made, the line that writes an element run at each of them, 32
bytes further each time - every one of its words is at least what the line
wrote, the end of the array and more. That holds until a write that isn't
apart from the array's bytes: of an element (a whole number of words from the
first), it lowers what is said to what it gives; of anything else, nothing is
said any more. A read is of an element where its place is a whole number of
words from the first one and the tests of its path put that number below `n` -
the code's own bounds check, `if s >= mem[_14]: revert`, `mem[_14]` being told
exactly. So `mem[mem[_14 + 32 * s + 32] + 96] = x` is a write past the array:
the word at 64, and all that was allocated before, are as they were.

What it does not say: that the objects two turns of a loop take are apart, nor
what a field of an element holds. Those are the floors' and the tests of the
path.

**When they are asked**: last (`simplify.cpp` `read_further`). A word the
memory pass knows from its first walk on isn't always one the rounds read
better: a pointer that is the sum of the lengths before it, `_14 + _2 +
floor32(-_615 + x + 32) + 96`, where the code reads one word it can call
`_889`; the 32 bytes a call returned, where a rule knows a function's selector
by its 4 bytes of memory; a loop's copy joined to what is written after it
before the loop is known to be a copy. Asked from the first round on they read
one in eight of the references to memory of 1,309 texts, and took something
from 35 functions - a call's name, a string, a power's loop -, all of which the
rounds had read without them.

So the function is finished with the floors alone first. Where its text still
has memory in it, the rounds go on from where nothing changed any more, with
the least values too: what they left is read, what they had read is no longer
memory. This second trace is the code's as the first is, and it is the
function's where it has fewer lines and references to memory in all, no more
of memory, and costs its reader less (`Reading`, on the two finished traces:
their characters, a line and a reference to memory as forty of them, a line
one level deeper as twenty); with no more lines that hand memory on as it is -
a call whose function only memory says, a return of a stretch of it -, and no
array less in what its calls, events and returns hand on. Else the first
stays, word for word. It has half of the time the function's job has left
(`Part`), and the memory: past either the first stays too. A function whose
memory the floors read whole - most of them - costs nothing more.

## Internal functions: what every call has (round 12)

An internal function made a function of its own - a recursive one - was
simplified knowing nothing of the memory it starts in, and its callers knew
nothing of it past the call: an INTERNAL line may write anywhere. `mem[64]`
had no floor in either, so a write at the free pointer might be over the
pointer itself: a call's data was `args mem[mem[64] len ...]`, its function
unnamed, a revert raw memory. (The 35 texts that had such functions read raw
memory in up to half their lines: 0x013_DevUtils 1,258 of 2,337, c00016 1,023
of 2,788.)

Once every function is made, all the calls there are are known, and what holds
at each can be proven (`simplify/internals.hpp`, `prove_calls`). For each
internal function a record (`CallFacts`):

- `words`, `args`: at every call of it, the word of memory at the constant
  address A is at least a number, and so is the argument k;
- `kept`, `results`: the same of the words, and of its results, wherever it
  returns;
- `reads`, `writes`: the classes of state (memory, storage, transient storage,
  accounts, calls' results, logs) a run of it, its own calls included, may read
  and write.

**The proof** is an induction on the calls and the returns of a run, in the
order they come. The records are hypotheses. Each trace is walked from what
its start has - the dispatcher's lines, or its record's `words` and `args` -
with the floors of this document; a call leaves what the record of its
function's returns says (`kept`, `results`), and each INTERNAL line is checked
against `words` and `args` of the function it calls, each LEAVE against `kept`
and `results` of its own. A number a line doesn't prove is dropped, and the
traces walked again without it, until every line proves all that is left. In
any run, the first call or return where a record doesn't hold would be one of a
line that was proven with every earlier one holding: there is none. A loop that
calls has hypotheses of its own the same way - what the words and its variables
are at least where it starts, checked at every way back to its head -, those it
breaks dropped and its body walked again; what is checked inside it counts only
from the walk whose hypotheses stood.

An argument is given to a parameter as a value is set to a variable: the same
floor, under the same premise (`Top::Memory`: the words an address is made of
are below 2^64), read by the decisions about positions only. A value made of
nothing that has a floor proves nothing but a number.

**The numbers tried** come from the code alone: for the word at A, the least of
the constants the dispatcher's lines leave in it; for an argument or a result,
the greatest of those - a pointer taken from such a word is at least it. That
says which numbers are worth trying; the walks say which hold.

**Nothing** is said where a function has no trace or a trace stops at a path
not followed (UNDEFINED) - it may call from there -, nor of the start of a
function no line calls.

**Used** in a second making of the internal functions and of those that call
them (`driver/pipeline.cpp`, `know_calls`), from the explorations the first one
made: `entry_floors()` where a trace starts, `floor_transfer` past an INTERNAL
line, its effect summary (`effects.cpp`) - a function that writes no memory
leaves its caller's memory as it was, one that reads none keeps no write of its
caller alive. The records were proven on the first traces, which are the code's
runs exactly: what is said is of the code, not of a text of it.
