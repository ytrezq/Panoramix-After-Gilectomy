# Tranche 3: the TODO list

What the review of the 490 largest contracts not yet in the readability corpus
asks of the decompiler (cxx23 at 8651a7bd6). Nothing here is fixed yet: the
user asked for this list instead of fixes. Each item says what is wrong or
could be better, where it shows (contract ids of `../contracts.jsonl`, the
function, the text's lines in the texts the reviewers read), the general rule
that would change it - exact for every execution, assuming nothing about a
language or a compiler - and what would fail if the fix were undone
(AGENTS.md rule 10: a unit test, a readability rule or expectation, an
execution check).

How it was made: 20 reviewers read the 490 texts against their sources with
`INSTRUCTIONS.md` (bugs, loops, simplification, and the user's request for
this tranche: the source's variables the text shows as `mem[...]`); their
results are `results/ID.json`, every finding `findings.jsonl`, the totals
`summary.md`. The main session checked the high findings, bisected the one
regression they found, ran the execution checks and counted the forms below
over the 490 texts. The counts "in N texts" are of the 490 texts unless said
otherwise; "contracts" counts the reviewers' findings.

Order: correctness first (section 1), then the variables shown as memory
(section 2, the user's request; by far the largest cause), then structure,
arithmetic, storage, names, coverage and the tools that would catch these
automatically.

## 0. The numbers

Over the 490 texts (3.07 million pack lines; 23,661 ABI functions, 23,520
reviewed; 2,607 source loops, all shown as loops):

| form | lines | texts |
|---|---|---|
| references to raw memory (`review_memrefs.py`) | 681,805 | 490 |
| `revert with memory` (a revert whose data stay raw) | 5,855 | 261 |
| `args mem[...]` (P2: a call's arguments raw) | 5,014 | 257 |
| a call whose function is read from memory (`call x.mem[...]`) | 153 | 49 |
| an event with raw data (`log ... mem[...]`) | 1,146 | 230 |
| `return memory` (a return whose data stay raw) | 853 | 179 |
| `- mem[64]` (P19: a free-pointer difference unfolded) | 7,549 | 237 |
| `_N = 96` (a returned-bytes merge variable round 11 didn't resolve) | 3,985 | 247 |
| `min(N, return_data.size)` | 32,641 | 428 |
| `ext_call.return_data[_a + k len _b]` (offset and length named) | 130 | 24 |
| `while True` | 1,478 | 109 |
| `Decompilation aborted` | 42 | 5 |
| functions the decompiler failed on | 1 | 1 |

The places the reviewers classified (`INSTRUCTIONS.md`, "Variables shown as
memory"): dead writes kept (M5) 86,456 in 396 contracts; fields of structs
and elements of arrays in memory (M2) 41,178 in 414; values calls returned
(M3) 11,409 in 356; encodings left raw (M4) 11,022 in 431; the free-memory
pointer (M6) 5,211 in 400; locals kept in memory (M1) 488 in 49; other (M7)
1,249 in 99. These are the reviewers' counts or estimates, not a census.

## 1. Correctness

### T1 (high) - Bytes an earlier call returned, printed as the last call's

The text prints a read of call k's return data as `ext_call.return_data[...]`
after another call or a create has replaced the return data. In the text's
vocabulary `ext_call.return_data` is the last call's, so the line says
something the bytecode doesn't do.

- c01108 (Safe's `scheduleTransaction`, `cancelTransaction`): line 862,
  `mem[_111 + 676 len ceil32(_34)] = ext_call.return_data[_33 + 32 len _34]`,
  copies the bytes `encodeTransactionData` returned (the call at line 812),
  passed to `checkSignatures` (870), after `getTransactionHash` (849).
- c00012 (the four `validate` functions, from SYSCON-10 at line 753 on), c01017
  (8 `assertValid*` functions): `sha3(ext_call.return_data[_29 + 32 len _30]) !=
  sha3(ext_call.return_data[_36 + 32 len _37])` compares the implementation's
  `version()` with itself, never the proxy's.
- c00441 (`migrate`, 475), c00042 and c00484 (`initialize`, after the AA
  tranche's `create`), c01054 (`destroyMinipool`, the key of `deleteAddress`
  hashes the empty return of `deleteBytes`).

None is reached by the sampled worlds (they never answer with well-formed
strings); every one is shown by reading the text and the source. The form
`ext_call.return_data[_a + k len _b]` appears 130 times in 24 of the 490 texts
(92 in 18 npm texts, 235 in 57 texts of the 880 of the review corpus): each a
candidate.

**Introduced by af444bfbb** (round 8, "loop heads verified by the walk"),
bisected: c00012, c00042, c01054 and c01108 have none of these forms at
e8273ec22 and all of them at af444bfbb (c01108's line 862 was `mem[_111 + 676
len ceil32(_34)] = mem[_92 + 544 len ceil32(_34)]`). The decoder's copy loop
of the returned bytes is now known at the loop's exit, so the bytes read
after `getTransactionHash` resolve to `RETURNDATA_BYTES(1, _33 + 32, _34)`:
right in the trace (the read is call 1's), wrong once printed. The memory
pass checks such values only where it reads a word a return reads, or a
call's data, again (`mems.cpp` `results_plain`/`fixed_by`, used by
`returned_word` and `reread`), not where an ordinary read resolves to a
piece; the printer snapshots a result read after another call only when its
offset and length are fixed by its own call (`output/ast_passes.cpp`
`snapshot_safe`).

*Rule:* a read of memory may resolve to a value holding
`RETURNDATA_BYTES(k, off, n)` only where call k is the last call or create on
every path to the read, or where `off` and `n` are fixed by call k (the
printer's snapshots); otherwise it stays a read of memory. Or (better text,
more work): bind call k's whole return data to a name right after call k when
a read past a later call needs it, and print the slices of that name.

*Test:* a unit test with two calls (the first returns bytes whose offset and
length the code reads from them and copies with a loop; the second returns
other bytes; a use after the second) whose text must not read the second
call's data; the readability rule of T37 below; text_check with worlds that
return ABI-shaped bytes (T36) on c01108 and c00012.

### T2 (medium) - An event without a known signature decoded into a structure its words don't have

c00567, c00572 (`createNewVerifierOnlyUpgrade`, lines 554-563): the unknown
event's data - one struct, its head an offset 32 - print as three arguments,
the middle one `Array(len=128, ...)` reading an offset as a length. The bytes
are right (line 554 hashes them flat); the structure stated is false.

*Rule:* without the event's types, print a dynamic argument only when every
offset and length read is consistent with one ABI reading of all the words
(offsets inside the data and in increasing order, lengths that fit); else
print the words raw.

*Test:* a unit test of the event printer with this data; an expectation
(`lacks Array(len=128`) on c00567.

### T3 (medium) - A conditional call target printed without parentheses

c00549 (lines 1884, 1914): `static call 0xa0b8... if c1 else 0xdac1... if not
c2 else cd[...].balanceOf(...)` reads as a call on the last operand. And
`x ^ (y ^ x)` is printed where it is `y` (the slippage revert's token).

*Rule:* the printer parenthesizes a call's target, a log's topic and any
operand that isn't an atom when it is a conditional expression; the algebra
cancels `x ^ (y ^ x)` to `y`.

*Test:* an output test of a call whose target is a select; a simplifier test
of the xor.

### T4 (low) - A SafeMath helper printed from one use's conditions

c00024 and c00469 (`mul3`, 10 and 8 uses), c00166 (`mul`, 54 uses; round 1's
finding, still): the helper as printed reverts for `a = 0`, which no checked
multiplication does; every use is right (its operand is a non-zero constant
or proven non-zero), the definition on its own is false.

*Rule:* print a helper with the guard its bytecode has (`if a and a * b / a !=
b`), or inline the check at the uses where `a != 0` is proven.

*Test:* a unit test of the helper's printed definition.

### T5 (medium) - A function lost whole: "a sum nested too deep"

c00564 (Instadapp's PayloadIGP135): `execute()`, the payload's only function
with effects (11 actions over about 60 vaults), is missing from the text,
listed as failed (`Problem with 0x61461954: algebra: a sum nested too deep`).
Round 1 had it up to an abort in its action 10. Already so in the build of 9
December, so not recent. Its 4 calls of `execute()` per world are the only
calls of the 490 texts that `text_check` finds different (seeds 0 and 6):
the text has no such function, so they fall to its fallback, a revert
without data, where the contract reverts with `not-valid-caller`.

*Rule:* a limit hit on one path ends that path with the abort line, as the
other limits do, never the whole function; and the sum that nests that deep
(a chain of allocations, each `p + ceil32(...)`, most likely) should be kept
flat.

*Test:* c00564 in the readability corpus (now: its baseline has the function
missing, so a text with it is a gain); a `tests/corpus_exec` case `c00564
text` (no call different: it fails today); a unit test that hits the depth
limit on one path.

## 2. Variables shown as memory (the user's request)

### T6 - The free-memory pointer: an invariant instead of path floors

The single largest cause - the reviewers name it in about 270 of the 490
contracts, more than any other: the text doesn't know that `mem[64]` is at
least 0x80, so a write at a place read from it (`mem[p + k]`) may, as far as
the memory pass knows, overwrite `mem[64]` itself; two reads of `mem[64]`
around such a write aren't equal.
c00005 (the Vault, lines 1096-1100), in a loop:

    _476 = mem[64]
    mem[_476] = 0x89560ca100000000000000000000000000000000000000000000000000000000
    revert with memory
      from mem[64]
       len _476 - mem[64] + 4

is `revert with 0x89560ca1`, as the same check prints outside the loop (lines
564, 573, 741); 136 such reverts in the text. The same cause gives most of
the raw reverts (5,855 lines), raw call arguments (P2, 5,014), pointer
differences (P19, 7,549), raw events (1,146) and raw returns (853) of section
0, the dead encodings around them, and blocks T7 to T10. The worst: c00012
(288 raw calls), c01115 (240 raw calls, 57 raw `Error` reverts), c01100
`upgrade` (140 raw calls, 160 raw custom errors), c00005 (136 raw custom
errors, 45 calls without their function), c00090 (127 raw calls), c00118
(125 raw reverts), c00473 `exactly()` (117 raw calls), c00447 (112 raw
errors, 34 calls, `CCIPMessageSent` raw), c00428 `queue()` (31 reverts, 17
calls).

The floors (`docs/alloc-floor.md`, `simplify/floor.hpp`) prove such facts per
path; they are lost at loop heads and joins in these texts (round 8 keeps no
pointer word at a verified head: "not the words that hold pointers at
constant places", af444bfbb).

*Rule:* prove once per function, by induction over its writes, that the word
at [64, 96) holds a value v with 0x80 <= v < 2^64 everywhere after its first
write: every write that may touch [64, 96) stores (a) a constant c with
0x80 <= c < 2^64, (b) a value read from [64, 96) (or held by a variable set
to one) plus a d of at least 0, where the sum is below 2^64 by the code's own
check (a revert or `Panic(0x41)` otherwise) or by a later access of nonzero
length at or past it (an access ends below 2^64: the gas bound DESIGN.md's
access facts use), or (c) a value read from [64, 96) (a restore); and every
other write is at a constant place outside [64, 96) or at q + k with q such
a value (at least 0x80 under the hypothesis) and k at least 0 without wrap.
A write the proof can't place (a place from calldata, a loaded pointer)
makes the invariant unproven for that function: the floors as now. Under
the invariant, a write at `mem[64] + k` never touches [64, 96), loops and
joins included - no head or join needs the pointer's word.

*Test:* unit tests of the memory pass (a write at the pointer inside a loop,
after a join, after a restore; a function with a write at a calldata place,
where the invariant must not hold); the readability baselines ratchet
`raw_revert`, `raw_args`, `ptr_diff`, `mem_refs`; expectations on c00005
(`revert with 0x89560ca1`), c00447 (`CCIPMessageSent` decoded), c00012; the
execution checks of every text that changes.

### T7 - The returned bytes' merge variable, round 11's join, in more layouts

`if not return_data.size: p = 96 else: <a buffer: the length, the bytes>; p =
buffer` (Solidity's `returndata` of a low-level call) is resolved by round 11
(`mems.cpp` `join_bases`) only in its simplest layout: 3,985 such merge
variables are left in 247 texts, their reads raw. c00097 and its 14 Harvest
siblings (43 of 47 SafeERC20 calls), c00523 and the other settlers (the
bubbled reverts), c01056 (29 TokenUtils decodes, 65 `ERC20CallFailed`
reverts), c00042, c00484, c00093,
c00086, c00991, c00096, c00532, c00126, c01096, c00498, c00412, c00414, c00094,
c00066, c00155, c00129, c00600, c01057, c01026, c00165. And the via-IR
allocation arms (`if 32 > return_data.size`: 117 times in c00085; c00014's
`positions()` returns three raw words).

The reviewers name four causes, to be measured per instance (instrument
`join_bases` with the first check that fails): the zero word at 96 not known
zero (a write at a pointer without T6's bound may overlap it); the join's
bytes dropped by a later write that may overlap them (T6 again); a loop (the
bytes are dropped at every loop head); a later `require` on the length that
refutes the empty arm (`require mem[p] >= 32`) not used.

*Rule:* T6; keep a join's bytes across a loop whose writes miss them (T9);
where a dominating test of the merged length refutes one arm (its value is 0
there), the read is the other arm's.

*Test:* `tests/r11_returned_bytes_test.cpp` with these layouts (a loop around
the call, a write at the pointer after the join, the refuting require, the
via-IR arms); a readability count of `_N = 96` merges (T37).

### T8 - Copies of `min(N, return_data.size)` bytes read under the test that makes them N

The code copies `min(N, return_data.size)` bytes, then checks
`return_data.size >= N` (via-IR's decoding of a call's result); the reads of
the copy after the check stay raw because the copy's length is symbolic:
32,641 `min(N, return_data.size)` in 428 texts. c00054 (775 lines), c00507
(almost every config field of `finishUpgrade` from raw memory), c00516
(`lastUpdate` as `mem[_3 + 560 len 16]` 77 times), c00993 (calls to `mem[_56 +
204 len 20]`), c00534 (`getMarket`), c00063, c00496, c01103 and c01085 (a
34-word ConfigData, even as call targets), c00481, c01072. A call's output
area is the same: the settlers test the returned bool as
`mem[0] != 1 or 31 >= return_data.size`, 654 times in 10 texts (c00069 96,
c00523 92, c00549 92, c00992 84, c01110 70...) - `mem[0]` holds `min(32,
return_data.size)` bytes of the result, and where it isn't all of them the
other operand decides, so it is `ext_call.return_data[0]`. After every call,
c00994, c01003 and c00049 print nine lines - two identical phis of `min(32,
return_data.size)`, an allocation check that cannot fail - that mean `require
return_data.size >= 32`.

*Rule:* decide whether a read lies inside a piece of symbolic length with the
path's conditions at the read (round 11's slices under the path's tests, for
every piece, not only a join's bytes): under `return_data.size >= N`, the
piece `mem[p len min(N, return_data.size)]` is N bytes, and `mem[p + k]` (k +
32 <= N) is `ext_call.return_data[k]`. `min(N, x)` under `x >= N` is N.

*Test:* a memory-pass unit test (a copy of `min(64, rds)` bytes, the require,
two reads); an expectation on c00516's `lastUpdate`.

### T9 - Memory across loops

A loop that writes nothing a later read sees ends what is known of memory:
c00596 (the `slippage` struct read raw after the actions loop, which never
writes it - every iteration restores `mem[64]`), c00146 (`mem[_64 + 704] =
_71` then `return bool(mem[_64 + 704])`, only writes at other offsets of the
same base between), c00060 and c00518 (the three topics of TransferRedeemed),
c00444 and c00017 (decoded NativeTokenTransfer fields), c00418 and c00415 (the
Position struct of `getPosition`), c00426 (7 reverts of `releaseOrMint`),
c00073 (arrays filled by one loop, read raw by the next), c01054 and c01095
(the same body decodes while it only counts, raw once it stores into an array
allocated before the loop), c00506 and c00132 (structs updated in the loop).

*Rule:* summarize a loop's writes - `base + stride * i` for i below the trip
count, or "only at places at or past the pointer" (T6) - and keep the words
outside them at the head and after the loop; an in-bounds store into an array
stays inside its allocation (`p + 32 + 32 i` with `i < mem[p]`, the array
written before the loop).

*Test:* memory-pass unit tests (a loop writing a disjoint array; one writing
past the pointer; one writing nothing); expectations on c00596 and c00060.

### T10 - Memory at joins

Two arms that write a word (or a struct at their own bases) differently leave
it raw after the join: c00058 (`roleConfig`), c00478 (`CallbackResult`), c00095
(`hookReceiver`, `mem[172 len 20]`, the target of 12 calls), c00142 (try/catch
fields), c00436, c00430, c00451, c01068 (the BridgeEvent: each arm writes the
same layout at its own base), c00413 (`keyConfig_` behind a pointer phi), c00113
(Vyper's return value, written in both arms), c00159 (`ddata` reassigned in one
arm), c00523 (the VIP branches' memory before the test of their constant
flag), c01017 (a call's buffer placed differently in each arm).

*Rule:* round 11's `join_bases` generalized beyond the returned bytes: a piece
both arms hold at a merge variable's place plus a constant is known after the
join - the same bytes, or a new merge variable for the word when the arms
differ; a word at a constant place both arms write gets a merge variable too
(join_names gives none to constant places today).

*Test:* memory-pass unit tests (a struct built at per-arm bases, a word
written differently in each arm, read after the join); expectations on
c00095 (the hook's call target named) and c00436.

### T11 - Locals kept at constant words of memory

Vyper keeps every local in a fixed word, via-IR spills locals to fixed words:
c00159 (`ddata`, `dpoint.bias`, `dpoint.slope`), c00113 (32 functions ending in
`return memory from N len 32`; the internal parameters `sender`, `receiver`,
`owner`, `shares`, `max_loss` read raw after the strategy loop), c00594
(`mem[288] = 0` used as `revert(0, 0)`, the call value and a hash pointer;
round 1's, still), c00523 (`pair`, `recipient`, `swapInfo`, `stable`),
c01057 (RollVars `r.i` and `r.callIndex`: loop counters as `mem[_11 + k]`),
c01030 (`newQuasiIbtPrice`).

*Rule:* a word at a constant place below the first allocation that the
function reads and writes only at that place - never inside a range a call,
a hash, a log, a return or a copy reads, never through a computed place - is a
register: its writes are assignments of a variable, its reads that variable
(merged at joins and loop heads as the trace's variables are). The same for
the fields of a struct allocated once and read and written only at constant
offsets of its pointer, that no range a call, hash, log, return or copy reads
holds (c01057's RollVars): each field a variable.

*Test:* a unit test with a Vyper-like local in a loop and in both arms of an
if; expectations on c00113 (no `return memory from`) and c00594.

### T12 - Reads inside copies of calldata at symbolic places

- c00048: the decoded agreement struct read at constant places (`mem[376 len
  8]`, a call to `mem[384]`) right after the decoder, because a bounded copy
  above it is taken as overlapping: the length checks bound it (< 2^64), so
  the copy ends below the struct.
- c00004, c00007, c00417, c00420 (`rc.extraArgs[rc.extraArgs.length - 1]`),
  c00145, c01001, c01076 (string parameters), c00170 (`_name`: a word that
  straddles the copy's end and the zero write after it), c00480 (a clone's
  immutable arguments, a copy of `extcodesize - 45` bytes), c00098, c00116,
  c00555 (a `bytes29` view: a pointer packed with a length).

*Rule:* round 11's re-read of a word of a calldata copy at a constant place,
generalized: a read at a symbolic place that the path's tests put inside a
copy of calldata is the calldata's bytes (same exclusions: not a word the
trace uses as a pointer, not bytes the code reads one by one); a word
straddling a copy's end and a zero write is the copy's bytes then zeroes; the
ABI checks' bounds make a copy's end a number below 2^64.

*Test:* round 11's memory-pass unit tests
(`tests/r11_returned_bytes_test.cpp`) extended; an expectation on c00048's
call target.

### T13 - The precompiles' return sizes

c00020 (51 `min(32, return_data.size)` around the deposit root), c00114 and
c00597 (SHA-256 results already named, read again as slices of the return
data). The EVM's SHA-256 (address 2) and RIPEMD-160 (address 3) return exactly
32 bytes when the call succeeds; ecrecover (1) returns 32 bytes or none.

*Rule:* after a successful call to address 2 or 3, `return_data.size` is 32.

*Test:* a unit test of the precompile results; an expectation on c00020.

### T14 - Writes the text prints twice

An encoding's memory writes are printed before the call, log or hash whose
line prints the same bytes decoded: c00085 (2,549 memory writes, 335 of them
selectors: 22% of the text), c01020, c01022, c01037, c01064, c01065, c01088
(call buffers and the scratch word `mem[0]`), c00029 and c01056 (477 and 153
writes of the scratch words `mem[0]` and `mem[32]`, the keys of the hashes
printed after them), c00413 (about 2,300 dead call-buffer writes of its
4,055 memory writes). The trace needs them (the call reads them); the text
doesn't, once the call line carries the values.

*Rule (printer):* a write whose bytes are read only by lines that print them
decoded, and that no later line of the text reads as memory, is left out of
the text (the reparsed text then runs the same: text_check).

*Test:* an output test; text_check of the texts that change; the readability
count `mem_writes` ratchets.

### T15 - Copies left as loops (P7)

The reviewers count 9,558 lines in 339 contracts: c00148 (348 of its 504
`while`, which also stop the forwarding around them), c00441 (about 260),
c01017 (178; five re-read their length at each test because the body may
alias it), c00142 (127), c00124 (about 85), c00029 (54), c00061 and c00558
(53 string concatenations each), c00133 (about 45), c00047 (the 68-byte copy of
an encoded `approve`), c00027 and c00028 (a 36-byte copy in 2 of 6 inlined
copies). Copies with a per-element mask (the cleanup of an `address[]`:
c01020, c01088, c01047, c01063); packed arrays copied between storage and
memory (`uint32[]`: c00041, c00486, c00539, c00545, c00077, c01035;
`uint96[]`: c00090; `bytes4[]`: c01064; a `bool[]` assigned fresh: c00002);
storage arrays copied with their first element peeled (c00161, c01014,
c00139, c00502, c00503, c00557, c00438); copies of a constant small length
(c00464, c00438: two-iteration loops).

*Rule:* `loops/rewrite.cpp`'s copies widened: a copy whose element goes
through a mask the loop doesn't change is the masked copy of the range; a
peeled first iteration rejoins its loop (P3); a loop of a constant trip count
of at most 4 is unrolled (T19).

*Test:* `loops/` unit tests per shape; the readability baselines ratchet the
`while` counts.

## 3. Structure

### T16 - Arms never joined again (P12)

3,858 lines in 159 contracts by the reviewers' count. c01115 (`getConvertState`:
15,085 lines for 25 of source, 17 copies of the tail of its try/catch arms),
c00127 (`updateState`'s branches never rejoin: `mintToTreasury` printed 22
times per function), c00085 (the whole dispatcher four times), c00992, c00998,
c01010, c01110 (Take.take's loop 16 times; 8 in c01106), c00058 (a 25-line
source as 1,197 lines), c00090 (about 1,000 lines twice), c00425 and c00459
(`getRollupExitRoot` in each arm), c00413, c00516, c01035, c01036 (arms that
differ only in the scratch word `mem[0]`), c01081 (six copies of the proposal
creation), c00011, c00026, c00463, c00506, c00513, c00551.

*Rule:* join the arms of a test when the code after them reads only values
both arms define (merge variables for those that differ, the scratch words
included); bound the copies a path may make of one tail.

*Test:* a structure unit test (an if whose arms differ in one word, a tail
after it); the readability counts of lines per function ratchet.

### T17 - One call or log shared by two paths

The compiler merged two calls or two events into one instruction after a
join; the text prints one line whose function or event is a variable: c00108
(18 calls never named: `redeem` and `redeemUnderlying` share one CALL,
`.mem[... len 4]`), c00063 (two event-library calls, `mem[mem[64] len 4]`),
c00561 (the selector `determineSpreadMethodSig` returns), c00049, c01029 and
c01087 (`log _189`: two events in one LOG).

*Rule:* where a call's selector or a log's first topic is a merge variable of
constants, print the line once per arm (the shared tail duplicated up to the
line, or the line split by the merge variable's value).

*Test:* a unit test of each; expectations on c00108 (`redeem` and
`redeemUnderlying` named).

### T18 - Dead arms kept because a value isn't carried to its read

- Storage: c00170 (each `nonReentrant` function writes `storD284_160 = 2`, the
  next `_simulatedTotals` still tests `2 == storD284_160 or ...`: 14 dead arms,
  about 2,500 of 10,116 lines).
- Transient storage across static calls only: c00079, c00532, c00573 (a
  STATICCALL can't change storage or transient storage).
- Memory constants: c00003, c00409, c00410, c00413 (`ctx_.isWrite = 0`: 88
  non-static `getExchangeRate*Write` calls in a view path; round 2 had it gone),
  c00124 (`new ChainAgnosticHash[](0)`'s length tested from memory: 250 dead
  lines), c00437 (`params` the constant `""`), c00133 (`configCount = 1`),
  c00043 (a struct field 2000), c00463 (`c and 10000` is 0 or 10000).
- A struct field tested again through a copy of its key: c01058, c01059,
  c01098 (`duration`, about 60 dead lines).

*Rule:* carry a stored value to its next read where no line between may write
that slot: a store to another slot (distinct keccak), a static call, a
precompile; a call that may re-enter keeps it unknown. Memory: T6 to T11.

*Test:* simplifier unit tests (a store then a read across a static call;
across a call: unknown); an expectation on c00170 (no second test of the flag).

### T19 - Loops of a constant small trip count

c01015 (`while idx < 1`, in its 8 zap functions; c01034 `< 2`), c00464 (trip
count 2), c00438 (six two-iteration copies of `uint256[2]` points): kept as
loops, their writes unknown after them - c01015 loses the free pointer and
everything after (the swap, the checks, the deposit, the event).

*Rule:* a loop whose trip count is a constant of at most 4 is unrolled
(exact).

*Test:* a loops unit test; expectations on c01015.

### T20 - Loops tested at their head printed as `while True` or rotated

1,478 `while True` in 109 texts. c00001 and c00040 (8 functions; the test a
flag computed one iteration ahead), c00059, c00134, c00557 (`claimComp`'s
suppliers loop), c00069, c00992, c00998, c01010, c01110 (the hop loop: first
hop decoded before it, the test at its end), c00030, c00067, c00119, c00152,
c00154, c00506, c00520, c00574, c00051, c00525, c00090 (21 renamed variables),
c00102, c00556 (the traversal's exits each carry the caller's tail); a test
that is a conjunction carried as a flag (c00024, c00469); loops that
re-validate their calldata array's offset at the head (c00015, c00443,
c00462, c00474, c01027); nested loops merged into one (c00425, c00459,
c00595, c00006, c00467, c00468); the varint loop (c00100).

*Rule:* (tranche 2's) keep a head-tested loop's test at its head; hoist out of
the loop the checks that read only words the loop doesn't change (the
re-validation of an offset); a peeled first iteration rejoins its loop.

*Test:* loops unit tests; the readability rules `while_head` and `rotated`.

## 4. Arithmetic and expressions

### T21 - Products distributed over sums (P9)

4,693 lines in 127 contracts: the 512-bit mulDiv expanded (c00075, 179 mulmod
lines; c00093, c00135, c00170 with 175 expansions, c00994, c00548, c00600),
Taylor terms of the compounded interest (c00037, c00145, c00516, c00532),
mulWad and divWad with their checks (c00024, c00469), sqrt's seven Newton steps
substituted into each other (c01026, lines over 1,000 characters), expWad
(c00411, lines of 1 to 3 thousand characters), the payment of c00499 and
c00515, products with both factors negated (c00170).

*Rule:* keep a product of a difference as the product (`a * (b - c)`, not
`a b - a c`) when its factors are named or repeated; name a value used by
several lines (T24).

*Test:* simplifier unit tests; the readability rule `long` ratchets.

### T22 - Checked arithmetic not folded

Multiplication guards left explicit although `def SafeMath` has `mul`: c00590
to c00592 (30 each), c01058, c01059, c01098 (37), c01074 (38), Harvest's
Aura strategies (c01080, c01082, c01089 to c01094: 17 each), c00108 (39
uses, 32 guards explicit;
the guarded operand in three forms), c00150 (the legacy guard `a != 0 and b >
max / a`); the check of `x * 10**18` where x is itself a checked product
(c01056).

*Rule:* match a guard on the operands' canonical forms: a product commuted, an
operand that is a checked result (`SafeMath.sub(a, b)` and `a - b` under its
check are the same value).

*Test:* simplifier unit tests of each form.

### T23 - Checked powers of ten as the compiler's square-and-multiply loop

1,876 such loops in 62 texts (a `while x > 1:` whose body starts with the
overflow check `if b > -1 / b: revert with Panic(17)`): 299 in each of
c00003, c00409, c00410 and c00413 (about 6,000 of their 39,000 lines), 154
in c01115, 56 in c00017 and c00444, 42 in c00561 to c00563, 20 in c01074.
All but one are `10 ** e` (the base set to 10 just before), in the branch
`e >= 78`, where they can only end in `Panic(17)`.

*Rule:* a loop that computes `b ** e` by squaring with an overflow check at
each step is `b ** e` with its overflow condition (for a constant b, `e >= k`
with b^k >= 2^256: a revert with Panic(17)); exact by induction on the loop.

*Test:* a loops unit test; an expectation on c00413's line count.

### T24 - Long expressions repeated instead of named

Harvest's Aura strategies (c01080, c01082, c01089 to c01094:
`_getGyroAmounts`' intermediate values in every guard and call, over 300
characters, four times each), c00086 and c00991 (the clone's
immutable-arguments offset re-expanded on 1,135 and 1,110 lines), c01057 (the
locals `amount` and `loopCount` never named: 100-character expressions in the
loop test, the allocation, the zero fill), c00133 (lines of 200 to 500
characters), c00499, c00515 (the payment in every check), c00135 (the free
pointer as its full sum in every allocation check; round 2's regression,
still).

*Rule:* name a pure expression where it is first computed when it is longer
than L characters and read by more than one line.

*Test:* a cleanup_vars unit test; the readability rule `long` ratchets.

### T25 - Selects and xor

`x ^ (y ^ x)` is y (c00549); `b ^ ((a ^ b) * c)` with c in {0, 1} is `a if c
else b` (c00527's saturating subtraction as a 300-character polynomial; c00027
and c00028: `max(block.timestamp, startTime)` as a distributed select in 8
lines).

*Rule:* xor cancellation; the select form with a boolean factor.

*Test:* simplifier unit tests.

### T26 - Factors zero under their dominating test

c00069, c00992, c00998, c01010, c01106, c01110 (`ActionInvalid`): inside
`if L >> 64:` the factor `not Mask(192, 64, L)` is 0, so a length is 0 and
the copy empty; the text keeps the product in three places.

*Rule:* simplify an expression with the conditions of its path (the masks
they make zero).

*Test:* a simplifier unit test.

### T27 - Members of calldata tuples as chains of offsets (P16)

c00015, c00443, c00446, c00462, c00474, c01027 (Pendle's tuple parameters typed
`array`, each member access a chain of calldata offsets recomputed at every
use, lines over 240 characters), c00046 (an element of an array of dynamic
structs), c00159.

*Rule:* name an element's base offset once (it is a pure function of
calldata) and print members relative to it.

*Test:* a unit test; the readability rule `long`.

## 5. Storage

### T28 - Mappings and arrays inside the members of a struct

c00078 (205 lines: `stor[sha3(k, sha3(id, 5) + m)]`), c00029 (192), c00010,
c00064 (nested twice for `swaps[swaps[id].previousSwapId]`), c00096, c00101,
c00137, c00154, c00157 (the receipts member), c00412 and c00428 (an array
member's elements raw, though its length is named), c00438, c00449, c00519,
c01044 (an EnumerableSet member), c01036.

*Rule:* `sha3(k, sha3(id, S) + m)` is the mapping at member offset m of the
struct mapped at slot S (`stor[S][id].member_m[k]`), the same for an array
member (`sha3(sha3(id, S) + m) + i`); `def storage` declares the member.

*Test:* a storage-analysis unit test; expectations on c00078.

### T29 - A struct reached through a hash held in a temporary

The key's hash is named (`_25 = sha3(caller, 5)`) and every member access
through it prints raw: c00059 (`stor[_25]` for `markets[cToken].field_0`),
c00557 (39 accesses lose `compSupplyState`, `compSupplySpeeds`, `compAccrued`,
`markets`), c00413 (2,208 reads through a slot phi), c00021 and c00030 (a
loop-carried slot), c00154 (117 lines), c00408 (`stor6[_param1][s]` in a test
and `stor[_160]` three lines later), c00419, c00065, c01058, c01059, c01098
(`_stream[token]` in two forms in one block).

*Rule:* read the temporary's value (the hash of a key and a slot) when naming
a storage access; a phi of two such slots names each arm's.

*Test:* a storage unit test; expectations on c00557.

### T30 - Packed slots not split (P15)

868 lines in 89 contracts: c00025 and c00529 (`staderConfig`), c00471
(`govToken` as `address(stor18 >> 8)` in 491 lines), c00481 (four uint64),
c00994 (seven fields; `_initialized` and `_initializing` merged into one
uint72), c00453 (TokenBucket), c00511 (Transmitter), c00119, c00125; three bools
read as one uint24 because the optimizer merged some of their writes (c00042,
c00484); c01056 (the namespace slot split as uint72 and uint184 instead of
uint64 and uint8).

*Rule:* a slot's fields from the reads' masks and shifts; a write that covers
several fields at once is not a field of its own.

*Test:* a storage unit test of merged writes; expectations on c00471.

### T31 - Slots the compiler pre-hashed, and lengths read as fields

c00024 and c00469 (`keccak(EMERGENCY_ADMIN_ROLE . 101)` as an invented mapping
`storBDA7` beside the same mapping's other keys), c00520 and c00574 (a Solady
set's root printed as a mapping keyed by a constant: 322 and 319 raw lines),
c00138 (`roundInfo.length / 2` printed `stor109.field_1` of a slot declared an
array).

*Rule:* a constant slot that is the keccak of a known key and a declared slot
is that mapping's element (t02's rule, still open); a shift of an array's
length is arithmetic on the length, not a field.

*Test:* storage unit tests.

## 6. Names

### T32 - Names from the signature database that don't fit

Parameter names from another function with the same selector: c00006, c00467,
c00468 (`liquidate`: the collateral called `nftAsset`), c00075 and c00548
(`deposit` and `mint`: the asset called `to`, the amount `chainId`), c00090
(`init`), c01021 and c01036 (`stake`, and the Deposit event's labels), c00554
(`withdrawFees(address,address)`: receiver and token swapped); creation code's
first four bytes taken for a selector (c00058: `atInversebrah`, back after
round 2 had fixed it); P13 (c00077, c00157).

*Rule:* use a database name for a call only when its data decode as the
signature's types; print parameter names only when every signature the
database has for the selector agrees on them.

*Test:* sigdb unit tests; an expectation (`lacks atInversebrah`) on c00058.

## 7. Coverage

### T33 - Jumps through a table of code addresses

c00016, c00466, c00536, c01104 (`swap`'s virtual machine: the run loop jumps
through a table of function pointers, "jump to a parameter computed at
runtime"): every instruction's effect on the swap is lost (round 1's finding,
still).

*Rule:* a jump whose target is read from a table of constants the code holds
(a code copy or a constant array) is a switch over those targets.

*Test:* a VM unit test of such a dispatch.

### T34 - Aborts after unjoined arms

c01115 (`executePipelineConvert`, `prepareStalkPenaltyCalculation`,
`checkForValidConvertAndUpdateConvertCapacity`: the paths multiply until the
limit, every path ends aborted, the stalk penalty and its storage updates
lost). T16 is the fix.

## 8. Tools that would catch these

### T35 - The printer's own check of call results

A debug check in the printer: every `RETURNDATA_BYTES(k, ...)` printed where k
is not the last call on every path, and not snapshotted, is an error (T1). Run
over the corpora, it counts T1 exactly.

### T36 - Worlds that answer with ABI-shaped data

`text_check` and `stagecheck` sample worlds whose calls rarely return
well-formed dynamic data (an offset, a length, the bytes), so the decoding
paths - T1's - are never run. A world that answers each call with ABI-shaped
data of the right shape for a known selector (or offsets and lengths that
point inside the data) would reach them.

### T37 - Readability rules for this list

`tools/readability.py`: count the returned-bytes merges (`_N = 96`, T7),
`min(N, return_data.size)` (T8), the reads of `ext_call.return_data` after
another call line with a named offset or length (T1), the `while` loops that
are copies (T15), so that each fix is ratcheted - each rule with its
selftest case.

## 9. Round 1's findings in the current texts

For the 364 contracts of c00001-c00600, the reviewers checked each high and
medium finding of round 1 (and round 2): **fixed 193, still 211, changed 136**.
Fixed, among others: the GAS reads, the aborts of c00092 and c00127, the
loops of c00144, the high finding of c00122, round 2's c00158. Still: mostly
the items above (P2 and the free pointer, P7, P9, P12, rotated loops, storage
reached through temporaries). Worse: c00564 (T5) and c00058 (T32).

## 10. Not in this list

No security audit of the decompiler or of the contracts (the user's rule).
The immutables (`artifact`: 181 findings) aren't decompiler errors.
