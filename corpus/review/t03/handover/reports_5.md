# Round 12, package 5 (worktree 65, branch r12-65)

State at 08:30 on 29 Dec: T1, T35, T37's return-data rule and T36 are in cxx23
(a8a10f5f4). Part B, with your item 0 (no wrong `.length`) and item 1 (an array passed or
returned as a whole), is on r12-65. Checked on r12-60 5bb249e92 (0 regressions, below);
packages 2 and 3 came in with f6c7ee4dd, merged into it as c688a6e73: that state is being
built, then its unit programs, quick and one execution check decide. Its `make check` has
not been run.

## T1 - a call's results printed as another call's: fixed

**What it was.** The IR numbers calls, the text's `ext_call.*` are the last
call's. A read of call k's bytes at a place call k doesn't fix alone (a decoded
string's offset, a calldata flag) was printed as the last call's.

**Its extent, exactly** (T35's check, on 1,585 texts - quickread wide: 847 npm,
738 review): 172 results in 38 review texts, none in npm. Outside that list I
looked at four more texts only: c00012 28, c00441 1, c01116 4, c00673 2. The
152 slowest left are not counted yet (to do with T36's run over the corpus).
- The seven contracts the review reported, and the others of the same form.
- **A family nobody had reported**: 13 swap routers (c00596 c00612 c00655 c00674
  c00694 c00734 c00770 c00803 c00873 c00901 c00974 c01052 c01106; 114 of the 172)
  whose `amountIn = balanceOf(pair) - reserve` read the reserve from balanceOf's
  own answer: `SafeMath.sub(ext_call.return_data[0], ext_call.return_data[32 *
  (not flag % 2)])`.

**The fix** (`src/output/returned.cpp`, `name_results`: the last rewrite of an
ast). Each read is compared with the calls that may be the last one there; one
whose own may not be reads a variable of bytes set right after its call: `_2 =
ext_call.return_data[all]`, then `_2[_33 + 32 len _34]`. New op SETBYTES (trace
machine, text parser and interpreter).
**Why exact**: the variable is set by the line after each of call k's lines and
by no other, so at the read it holds what k's record does, whatever the offset
and the length read. The memory pass may resolve a read to any call's bytes.

**T35**: `misread_results` finds every read left. Run by stagecheck (a bug of the
folded stage) and by `tools/readability.py texts` (status 3), so by quickread
and `make readability`, at no cost of their own. A function out of its limits
before it was known is reported `unchecked`, and fails the run too. (My first
version put the pass and its report in one `try`: a pass that threw left the
text as it was and said nothing. The wide run below was made with it, so its "0
misread" doesn't cover such functions; the quick run on the final binary does.)
**T37, return data**: rule `stale_data`: 89 statements in 29 of the 880 base
review texts, 0 now. It sees only places named from data: the routers' form it
misses, T35's check doesn't.

**Tests, and that they fail without the fix**: `r12_return_data_owner_test.cpp`
(8 cases; the misprinted form is run too and must differ), parser and
interpreter cases; `expect/65_return_data.txt`: 24 expectations, all 24 unmet by
the base texts.

**Numbers**
- quickread wide (1,585 texts, the binary before the `unchecked` report): 0
  regressions, 970 expectations met; 38 texts changed, the others byte-identical;
  `long` 14,894 -> 14,875 on review; memory references unchanged.
- text_check on the 40 changed contracts at seeds 0 and 6, both worlds: 30,736
  calls, 0 different, 0 unsupported, 0 lines unparsed; 115 the EVM side left
  inconclusive. stagecheck on the same 40, five stages: 15,368 calls each, 0
  different, 0 bugs.
- The final commit, built alone: its 35 test cases pass; its texts of those 40
  contracts are the ones checked, byte for byte: 201 results named, 0 misread, 0
  unchecked.

**No default world shows the bug on the old texts**: at the seeds and calls I ran,
the texts from before T1 differ nowhere. T36's worlds show it on five of the seven
contracts; T35's check on all.

## T36 - worlds whose calls answer what is decoded: `--abi`

text_check and stagecheck, an option (no default changed, nothing in pancxx).
A call's answer has the shape its caller decodes - words, an offset, a length,
that many bytes -, the arguments are those that pass the function's own checks;
both learned by running: the shapes that get further into the code are kept
(`validate/abi_world.*`). Each call is run alone, in an empty storage and in one
of random words.
- On T1's seven contracts, the texts from before T1: 19 calls differ at seed 0, 6
  at seed 1 (c00012 c00042 c00484 c01017 c01108). **Not caught**: c00441, c01054.
  The texts after T1: 0.
- `tests/r12_abi_world_test.cpp`: 3 cases, 236 assertions.
- **What else it finds**: the texts of T1's binary, 455 quick review contracts, seeds 0
  and 1, 388,996 calls: **3 different**, 148 the text's machine can't run, no line
  unparsed.
  - The 3 (c00077, c00678 twice, `getAgentInstances`): the random storage gives an
    array the length 2^256 - 1. The code's `mem[64] = 416 + 32 * length` wraps and the
    next array lands on this one; the text keeps the two apart. This is the memory
    model's written premise (docs/alloc-floor.md: words of an address are below 2^64),
    not a new fault: left as it is. It is the memory pass, not the text: stagecheck at
    seed 1 shows c00678's two at stage `simplified` (c00077 hit the time limit first).
  - Of the 148, 82 are a random word taken for a `bytes`' slot of no valid encoding,
    53 are in five contracts and nothing new: the default worlds can't run them
    either. `stor[sha3(_param1, 11) + 7].length`, the length of a `bytes` in a struct
    of a mapping, which `def storage` doesn't type (c00123 0x5325e144, c00167
    `proposals` and 0x328dd982, c01001 0xa8ee49fe); 0x60e27464 and 0x786b844b of c00440
    and c00442 (reason "other"). I didn't trace the last 13.
  - stagecheck on the same 455, seed 0, four stages: 194,490 calls each, 0 different, 0
    bugs.
  So: no new wrong text among these 455. (The 425 larger review contracts and npm
  weren't run with `--abi`.)
- Built and run in a tree that had part B's files too; the commit alone was only
  checked for syntax, file by file, against its own export: main's merge was its first
  link alone (make check 809/809).

## B - memory's objects as variables

**What it is.** A notation for the bytes `mem[...]` said, defined in DESIGN.md
("Memory's objects, as variables"), read back by the text's parser and run by
text_check. x is the word that says where the object is: a variable, an internal
function's param, a word of memory, or the constant place it is at (`mem128`).

| form | is | in a source |
|---|---|---|
| `x.length`, `x[k]` | mem[x], mem[x + 32k + 32] | `path.length`, `path[i + 1]` |
| `x[k len n]` | mem[x + 32k + 32 len 32n] | the array passed, returned, zeroed, copied |
| `x[all]`, `x.data[a len n]`, `x.data[a]` | mem[x + 32 len mem[x]], mem[x + 32 + a len n], the word there | `bytes`, a call's data made in place |
| `x.field_N` | bits of mem[x + 32(N / 256)] from N % 256 on | `position.owner` |

`address(...)`, `uintM(...)` around one where fewer bits are read. Reads and writes alike.

**Where it prints** is told from the function's own accesses (`MemoryObjects`,
`output/objects.*`), no compiler's habit; the head of objects.hpp has the rules. An
array: an index the code compares with the word at x, or 32 bytes for each that word says.
Bytes: as many as that word says. A struct: words at constant places, one read or its place
kept. Anything else stays `mem[...]`: a call's data without a length, an encoding, a returned
buffer, a word past an array's end, a pointer that moves.

**Three rules more since 05:20**, each with its tests:
- *data the code decodes is bytes* (b7b20b16b): a first word compared with the bytes of some
  words, `require _24.length >= 32`, no word past as many read or set. It read `_24.field_0`,
  a struct: 178 such tests in 45 of the 1,270 texts; I listed them all, each was a length
  (the router's inputs c00446 c00884, the config of transmit c00981, a token's answer in the
  V3 pool, a signature's 65 bytes c00100). A wrong word of B's, so not left.
- *the digits of a number* (b7b20b16b): `mem128.data[idx len 1]`, `mem128.data[2 len 40]` for
  the buffer of OpenZeppelin's "account 0x... is missing role 0x...", whose length nothing
  reads: an index tested against 42 and 42 bytes set there. About 720 writes in 45 texts.
- *a number that ends a word* (9e620a51c): `address(mem[160])` for `mem[172 len 20]`,
  `uint32(mem[_1 + 32])` for `mem[_1 + 60 len 4]`, no object needed: about 1,000 reads in 200
  texts. The test of a bytes4's other bytes stays `not mem[idx + 4 len 28]`.

**Why it is exact**: each form is defined as its bytes, whatever x holds: a wrong guess
would mislead a reader, never change the meaning.

**One place holds one thing after another** (your item 0). What is at a place starts anew
where its first word is written and where the variable is set; each of these contents is
judged from the lines that may see it alone, and a line prints an object only where all it
may see are of one kind (`Contents`). The seven wrong `.length` (c00154, c00986, c00034)
are gone; on the merged tree, of 3,571 lengths written in 1,270 texts none is first read as
bytes of a range.

**Four rewrites of the ast go with it**, each with its proof in the file's head:
`name_bases` (`output/bases.cpp`: a place the code writes out at each access is set once),
`index_pointers` (`output/pointers.cpp`: a loop's pointer said by its index - not in the
brief, my decision), and in package 9's `name_repeats` two things: an object's address is
counted and named as it prints (Router02's path[i], path[i + 1] were `_6.field_256`), and a
write's width once, with its range (`_5[0 len n] = Bytes(_3, 0)`). name_repeats runs after
name_bases now (pipeline.cpp).

**What the merge with packages 1 and 4 changed.** An array's length is written and read by
nothing any more (each read of it is the value it had), so its write is gone, and with it
B's proof: `positionIds_[i]` was `mem[32 * idx + 160]` again. The count says it now: as many
words set or read together as an index of theirs is tested against, or an index from 0 on
tested against a count, no access of the word before them. With package 2 the writes of the
word at 64 go too, which said where an object ends: the check before an allocation does
(`if _8 + 288 > 2^64 - 1: revert`).

**Read beside their sources, on the merged tree** (what is still memory there is mostly
calls' data, package 2's):

| contract | function | reads as |
|---|---|---|
| uniswa211 Router02 | getAmountsIn, getAmountsOut | `_3[0 len path.length] = 0`, `_3[path.length - 1] = amountOut`, `_3[idx - 1] = getAmountIn(_3[idx], ...)`, `return Array(len=path.length, data=_3[0 len path.length])` |
| | _swapSupporting... | `_118 = _23[s]`, `_122 = _23[s + 1]` for path[i], path[i + 1] |
| c01057 exactly | rollFloatingToFixed | `r.amounts`, `r.tokens`, `r.calls` made and indexed; `_57[_127] = _124` is `r.calls[r.callIndex++] = ...`; the hash `sha3(_140[all])` |
| c00418 olympus | previewConvert | the position's members; its two arrays are the call's data (package 4) |
| c00138 | the pool's selection | the insertion sort: `_1683[s] = address(_1683[s - 1])` |
| c01055 chainlink registry | migrateUpkeeps | the four arrays; each checkData copied, `_496.data[0 len _497]` |
| c00103 paxos | execute | `_34.length`, `_34.data[0 len _23]`; left: `bytes[]` filled by a call data pointer (`mem[s] = _34`), the decoded `bytes` read as `_31.field_0`, `_31.field_256` |
| c01012 balancer | removeLiquidityHook | left: arrays decoded from a call's result, at `_52 + 480`, whose index is inside another name (`_62 = 32 * uint8(_15) + _52`, `mem[_62 + 512]`) |
| c01011 chainlink | setConfig | as the source; one array copied from the storage at `_24 + 480` (named since) |
| c00073 lido | _pullAndSplitFeeRewards | as the source, but the calls' data |

**Numbers.**
- quick on r12-60 50622ee13 with B (1,270 texts): **0 regressions of its own** - the two it
  shows (c00569, c00997) are the merged tree's, to_61.md's and gone with your tool -, 803
  expectations, 5 not met, none B's (c01001, c00994, c00499).
- what B takes on the same tree (r12-60 6193b52c5, your train7's texts beside mine): raw
  `mem[` 145,718 -> 104,375 (-28%), of those read 47,972 -> 26,810 (**-44%**); 39,871 places
  said by their object; lines and characters the same (+0.02%, -0.1%).
- executed: 44 contracts, those with most of the new forms, in six worlds: 49,136 text
  calls, **0 different**, 0 unparsed, 24 the text's machine can't run (random storage that
  is no valid bytes encoding); stagecheck 16,376 calls, 0 different, 0 bugs. Before that 6
  contracts, 5,916 calls, 0 different.
- processor time on eight large contracts, r12-60's build and mine: 24.32 s -> 24.86 s (+2%).
- unit tests: tests/r12_memory_objects_test.cpp (47 cases: each ast run by the trace machine,
  its text by the text's interpreter).
- a count of the tools reads `x[k]` as the memory it is (`as_memory`), so B makes no rule's
  count better by its spelling.

**Expectations of earlier rounds changed**, each with the proof beside it: uniswa211
getAmountsOut (20), c00679 (22), two of c00860 (54), c00765 (61).

## Left, and why

1. **Arrays of a fixed size** (your item 3): not done, there is nearly nothing left of them.
   On the merged texts 63 accesses in 20 of 1,270 have an index tested against a number and no
   length word (package 6 writes the loops of a few trips out, the memory passes read the words
   back; the slow texts keep some: c00732, Curve3pool, seven Harvest strategies). And "allocated
   here with a constant size" is no longer in the text: the write of the free memory's place that
   said it is one nothing reads. A new form (`x.words[k]`) for that would cost more than it says.
2. **`x[all]` where the length was read first** (3,984 ranges in 223 of 1,107 texts:
   `_143 = _136.length`, `mem[_136 + 32 len _143]`): the word could have changed between, only the
   memory pass knows it hasn't. Said another way, that needs no proof: `_136.data[0 len _143]`.
3. **One place under two names**: `_62 = 32 * i + _52`, then `mem[_62 + 512]` is an element of the
   array at `_52 + 480`; two spellings of one sum (`ceil32(return_data.size)` and `ceil32(_4)`, `_4 =
   return_data.size`).
4. **An object at a variable and a number** that nothing reads by an index: 1,784 encoded bytes
   and 426 arrays inside a call's data, written only: package 2 drops them.
5. **A storage string copied in two arms**, its short and its long form (`_468.data[0] = 256 *
   stor7[k].field_8`, `_468.data[0 len ...] = stor7[k][0 len ...]`): one `stor7[k][all]`. Package 3's.
6. A selector of four printable letters written to memory prints as text (`= 'nU?e'`, 8 lines of
   c01057, as in cxx23): not mine, a line of printer code.
