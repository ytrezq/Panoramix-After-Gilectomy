# The manual review, tranche 2: the 390 largest contracts no review had read

The 390 largest contracts of `../contracts.jsonl` that neither round 1 nor
round 2 had read: c00601 to c00990, 19 to 23 KB of bytecode each, from 66
programs (Harvest 54, Aave 24, ether.fi 22, Instadapp 21, Pareto 17, ...).
The user chose them; they are also the second corpus of `make readability`
(`tests/readability/review.txt`, its baseline the texts the reviewers read).

20 reviewers read them against their sources, a batch each (a program's
contracts kept together, so their shared code is read once), with
`INSTRUCTIONS.md` - round 1's instructions brought up to date with what
rounds 2 to 4 changed and the problems already known (P1 to P20) - and a
new tool, `tools/review_skeleton.py`: a decompiled function's control flow
and effects with the text's line numbers, so that 2.5 million lines of
packs needn't be read from end to end. A 21st reviewer finished the last
batch from its end. The texts: cxx23 at fac611e02 (round 4's code and the
memory write's fix below).

## The execution checks (the same 390, at fac611e02)

| check | calls | result |
|---|---|---|
| `stagecheck --stage folded` | 142,276 | 0 different, 0 bugs, at every stage |
| `text_check`, world seed 0 | 71,138 in each world | 0 different, no line unparsed |
| `text_check`, world seed 6 | 71,146 in each world | 0 different, no line unparsed |

Sampled calls agree everywhere. The reviewers' reading found what the
samples miss.

## Bugs

1. **A crash, fixed** (fac611e02). c00765 (Instadapp's
   AvocadoMultisigSecondary) crashed `pancxx` with SIGSEGV:
   `Facts::write_memory` bounded a write at an unknown place by its range,
   then wrote again at that range - and a range past 2^48 came back to the
   same branch with the same numbers, 70,000 frames deep. Such a range is
   now a write that may go anywhere (the branch's own sound fallback); a
   unit test covers it. The reviewers read c00765's new text.
2. **c00902, c00903 (Maple's `convertToExitAssets`): the text returns 0
   where the contract reverts.** The bytecode runs the checked subtraction
   `totalAssets - unrealizedLosses` on every path; the text folds its
   `Panic(17)` into the right operand of an `and` that `shares == 0` skips.
   Confirmed by execution: `text_check --seed 1` gives 5 calls different
   (`--seed 5`: 10); the seeds 0 and 6 above don't reach it. It is the
   class of round 2's c00158 and c00160, still open. Rule: a reverting
   check may be folded into an expression only where it runs on every path
   that reaches it - never into the right operand of `and`/`or`.
3. **c00699 (and c00785): an event's parameter names on the wrong bytes.**
   The data split in unaligned pieces get the parameters' names in order:
   `amount1=` labels the price's 20 bytes. The bytes are right, the names
   wrong. Rule: a name only on a 32-byte word of the data; unaligned pieces
   regrouped into words, or printed without names.
4. **c00940: paths cut without a mark** (reading only). 13 copies of packed
   `bytes4[]` arrays, each behind `if length:`, aren't joined: the paths
   multiply until the decompiler's limit, and the longer arrays' paths go
   on without their copies, with no abort line. Rule: join the arms after a
   copy when what follows depends only on values both define; a path the
   limit cuts ends with the abort line.
5. **c00811: a storage structure read the other way** (rated high by its
   reviewer; under the text's declared `def storage (vyper):` the slots are
   right). `_offsets[h][token][true]`, keccak(1 . p), prints as `stor1[p]`
   with mappings declared at slots 0 and 1 that the contract hasn't: the
   per-contract layout vote picked the slot-first order (see "Storage"
   below).

And five smaller ones: the Compound-style `Failure(9, 64, 0)` read as
`9, Array(len=0)` because 64 looks like an ABI offset (c00669, c00708,
c00766); a `def SafeMath` helper printed from a use where both operands are
the same value, so on its own it says `mul(a, b)` reverts whenever `b !=
a` (c00855); a loop's dead exit value printed un-rebased (c00753).

## The main causes, by how many contracts show them

Counted from the findings' text (a finding may name several causes).

| cause | findings | contracts |
|---|---|---|
| the free-memory pointer lost after a loop or a join: calls without name or arguments (P2: 6,967 lines in 258 texts), reverts, events and returns as raw memory, `p - mem[64]` unfolded (P19) | 237 | 169 |
| products distributed over sums: mulDiv, FullMath, fee and price arithmetic as polynomials, SafeMath.mul's check never folded (P9) | 111 | 101 |
| the storage layout misread: struct members behind a hashed base held in a temporary (ERC-7201 namespaces, nested structs) as phantom fixed arrays at slots 1..11; slots the compiler pre-hashed (`keccak(c . p)` as a constant) as invented `storXXXX` mappings; the per-contract layout vote taking a Solidity contract for Vyper because some of its code hashes slot first (Solady); one slot under two names | 142 | 99 |
| code copied into the branches of a test whose arms aren't joined again: 0x Settler's action loop 7 times per entry point, a swap loop's body in every arm (its selector printed 33 times), a CEther fallback's mint logic twice | 90 | 76 |
| loops with a test at their head printed as `while True`, the test inside | 76 | 73 |
| names from the signature database that mislead: a colliding selector's name for a 4-argument call, parameter names swapped (`assets`/`shares`, `totalBorrows`/`accountInterestIndex`), event labels from another layout | 71 | 68 |
| aborted paths losing main paths (`coverage`): IPOR's inlined ABDKMathQuad, Parallel's Parallelizer swapper (64 aborts), a 0x Settler (56), seven governance payloads' `execute`, Optimism's MIPS64 `step()` | 49 | 27 |
| branchless selects `b ^ ((a ^ b) * c)` (OpenZeppelin 5's min, max, ternary) and selectors chosen so, printed in decimal | 18 | 15 |

Loops: 1,925 loops in the sources, 1,893 shown as loops, 19 unrolled, 10
on aborted paths, 3 as copy lines, none missing; 3 spurious `while`.

## What next

- The semantic error of c00902/c00903 and round 2's c00158/c00160 have one
  rule to fix (bug 2).
- The free-memory pointer across loops and joins is the largest cause of
  unreadable texts, as on npm's uniswap tests: round 4's loop floors
  (`../r4/wip/`) are the start of that fix.
- The storage layout: read a mapping's order per access, not per contract;
  recognize a constant slot as `keccak(c . p)` of known slots; read a
  struct's members through a temporary holding its base.
- The structure: join a test's arms when what follows doesn't depend on
  which ran (the Settlers' copies, c00940); keep a head-tested loop's test
  at its head.

## The totals (tools/review_summary.py)

Contracts reviewed: 390 of 390.
ABI functions: 16664, reviewed: 16664.
Source loops: 1925; shown as aborted 10, copy_line 3, missing 0, unrolled 19, while 1893; spurious `while`: 3.

| kind | high | medium | low |
|---|---|---|---|
| artifact | 0 | 0 | 169 |
| coverage | 0 | 46 | 0 |
| loop | 1 | 37 | 21 |
| naming | 0 | 63 | 99 |
| semantics | 4 | 3 | 2 |
| simplification | 0 | 479 | 511 |

| known pattern | lines | contracts |
|---|---|---|
| P1 | 209 | 33 |
| P2 | 6967 | 258 |
| P3 | 418 | 110 |
| P4 | 1496 | 108 |
| P5 | 15 | 4 |
| P6 | 34 | 6 |
| P7 | 7228 | 300 |
| P8 | 41166 | 363 |
| P9 | 4862 | 142 |
| P10 | 3626 | 133 |
| P11 | 5479 | 307 |
| P12 | 1240 | 178 |
| P13 | 63 | 39 |
| P14 | 3414 | 181 |
| P15 | 1191 | 171 |
| P16 | 55 | 11 |
| P17 | 1696 | 49 |
| P18 | 1533 | 133 |
| P19 | 6868 | 194 |
| P20 | 1564 | 94 |

## The high findings

- **c00699** `swap(address,bool,int256,uint160,bytes)` semantics (contracts__UniswapV3Pool.sol:UniswapV3Pool): The 160 data bytes are split into pieces of 76, 20, 16, 16 and 32 bytes and the event's parameter names are attached to the pieces in order, so the line states amount1 = the 20-byte price and sqrtPriceX96 = 16 zero bytes, while amount1 is bytes 32..63 and the price bytes 64..95. The bytes, concatenated, are right; the labels are wrong for four of five fields (the same happens in c00785: `uint256 ltv=Bytes(62, 0)`). *Rule:* Attach an event parameter name only to a 32-byte-aligned word of the data; when the data are shown as unaligned pieces, regroup them into words (Bytes(76, 0), mem[620 len 20] = 0, 0, address(mem[608])) or print the data unlabeled. *Verified:* reading only (data layout of Swap: 5 words; the pieces sum to 160 bytes); this path is reachable only under the immutables artifact, but the labelling rule is general
- **c00811** `internal_0x105e (the SwapVM run loop used by quote), Decay instruction` semantics (src__routers__AquaSwapVMRouterDebug.sol:AquaSwapVMRouterDebug): The innermost level of _offsets[h][token][b] is keccak256(b . p) with the bool b (0/1) first and the computed parent slot p second; the text prints it as stor1[p] / stor0[p], which by the text's own convention (balanceOf[x] = keccak256(x . 0)) is keccak256(p . 1), another slot, and declares mappings at slots 0 and 1 that do not exist. Every read and the writes of the decaying offsets are printed at the wrong location. *Rule:* Fold sha3(a, b) into storB[a] only when b is the constant slot and a the key; when the constant is the first word and the second is a computed slot (a nested mapping with a constant key), print stor[p][1] / the parent mapping with the key 1 (here _offsets[h][token][True]). *Verified:* reading only: the text itself writes mem[0] = 1, mem[32] = _152 right before the read; text_check --per-selector 16 (195 calls same) does not reach this instruction
- **c00902** `convertToExitAssets(uint256) (unknown50496cbd)` semantics (contracts__MaplePool.sol:MaplePool): The bytecode runs checked_sub(totalAssets, unrealizedLosses) unconditionally before checked_mul (disassembly 0x1472 -> 0x4570, then 0x4053), but the text folds the subtraction's Panic(17) into the right operand of the multiplication test's short-circuit `and`: with shares = 0, totalSupply != 0 and unrealizedLosses > totalAssets the text returns 0 where the contract reverts with Panic(0x11). *Rule:* A reverting helper (SafeMath.sub2...) may be inlined into an expression only where it is evaluated on every path that reaches its original position; never into the right operand of `and`/`or` (or an arm of a conditional) unless the original check was guarded by the same condition: otherwise keep it as its own statement before the test. Separately, do not distribute shares * (a - b) into -1 * shares * b + shares * a. *Verified:* text_check run --seed 1 --random --each --per-selector 64 on this build: call 0x50496cbd(0) expected revert Panic(0x11), got return 0 (5 different); same on c00903's build (and --seed 5: 10 different); evmrun --seed 1/5 50496cbd(0): revert Panic(0x11)
- **c00903** `convertToExitAssets(uint256) (unknown50496cbd)` semantics (contracts__Contracts@25.sol:Pool): The bytecode runs checked_sub(totalAssets, unrealizedLosses) unconditionally before checked_mul (disassembly 0x1472 -> 0x4570, then 0x4053), but the text folds the subtraction's Panic(17) into the right operand of the multiplication test's short-circuit `and`: with shares = 0, totalSupply != 0 and unrealizedLosses > totalAssets the text returns 0 where the contract reverts with Panic(0x11). *Rule:* A reverting helper (SafeMath.sub2...) may be inlined into an expression only where it is evaluated on every path that reaches its original position; never into the right operand of `and`/`or` (or an arm of a conditional) unless the original check was guarded by the same condition: otherwise keep it as its own statement before the test. Separately, do not distribute shares * (a - b) into -1 * shares * b + shares * a. *Verified:* text_check run --seed 1 --random --each --per-selector 64: call 0x50496cbd(0) expected revert Panic(0x11), got return 0 (5 different); --seed 5: 10 different; evmrun --seed 1/5 50496cbd(0): revert Panic(0x11)
- **c00940** `getLiteImplementationModules()` loop (contracts__payloads__IGP104__PayloadIGP104.sol:PayloadIGP104): The 13 packed bytes4[] copies are not joined after their `if length:` test, so the rest of the function is duplicated into 2^13 paths and the decompiler hits its limit: only 2 of the 13 copy loops appear, every other copy shows element 0 and its continuation (length >= 2) is silently dropped (no else, no abort marker), no path has a return, and the all-empty path itself ends in the abort (text_check: 'decompilation aborted: 3', empty world). *Rule:* Join the arms after `if len: copy loop` when the following code depends only on values both arms define (pointers that are functions of len), so sequential copies stay linear; and a path cut by the limit must end with the abort marker, never by falling off the end of a block (which reads as STOP). *Verified:* text_check run --per-selector 4 (empty and random worlds: 3 calls 'decompilation aborted'); the missing else branches by reading
