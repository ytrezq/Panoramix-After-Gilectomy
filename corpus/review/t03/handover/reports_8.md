# Round 12, package 8: storage accesses and database names

Branch r12-68, with main's r12-60 (b19d29119) merged in. T32 is in cxx23; everything else, up to fac5536ba, is in
main's tree (r12-60, e85608135).

| Commit | What | State |
|---|---|---|
| 08da55468 | names that don't fit (T32) | in cxx23 |
| 3924cb7a1 to cb6214098, 76d30d229 | storage: T28 to T31, and the merge with package 6 | in u1-refactor |
| 067493dec, efcbf78dc, 946c3149b | an index that is a small field; the tests' helpers | in u1-refactor |
| bad8abd2b | what main's whole check found (to_68.md, six points) | in u1-refactor |
| 82c89ee0f | a mapping's slot kept for the memory, a pointer's copies: each by its name | in r12-60 |
| 09ff40c50 | a short string stored whole: `name[all] = 'ostiumLP'` | in r12-60 |
| da2a00808 | arrays of packed values by a shift or a copy | in r12-60 |
| 2b57027d1, fd62d44e1 | the data at a slot a variable holds: `stor[_149].words[i]`, `.words[i].length` | in r12-60 |
| c2f6ab043, 22832a4b7 | a packed slot's fields where its writes tell them | in r12-60 |
| b2ab2c8bc, 77ae7b549 | names by the getters of encoded strings, of a list and its length, of a signed value | in r12-60 |

## What is done, by item

| Item | What | Where |
|---|---|---|
| T29 | a slot held in a variable is read as what the variable holds at the access | storage/held.cpp |
| T29 | where nothing is known at the access, the variable carries the key: `_731 = stor7[caller]`, `stor4[_731].field_256`; an array's walk or start carries the index | storage/keys.cpp |
| T29 | the same for a slot that other lines read too, mostly the scratch word of the next hash: `mem[32] = stor6[_397][_417].slot` | keys.cpp (marks), analyse.cpp |
| T29 | the loops number their variables from the same first one: each use of a name asked on its own | storage/webs.cpp |
| T29 | a library's storage pointers: `stor[_param1][_param3].field_936` for `stor[sha3(_param3, _param1) + 3].field_168` | analyse.cpp (OrderFinder) |
| T29 | a variable that is one of two places by a flag says which: `_24 = tokenConfig[_param1].slot`, else `_24 = stor4[_param1].slot`, then `stor[_24].field_160`; a mapping at such a slot: `stor[_15][delegatee]`; a list there: `stor[_149].words[0 len stor[_149]]` | analyse.cpp (slots_named), forms.cpp (data_place) |
| T28 | a struct's members that are mappings, arrays, bytes have types, declared under the variable | storage/types.cpp, forms.cpp |
| T30 | whole-slot writes cut in fields by the masks and the path's tests; a field stored back as it is has no line | storage/stores.cpp |
| T30 | the word of a packed slot held in a variable is a variable per field; one with fields cleared writes back those only: `stor211_160 = 1` for `stor[211] = _2 | 65793 << 160` | storage/parts.cpp, stores.cpp |
| T30 | packed arrays: `stor10[i]` whatever computes the index (`cooldowns[uint16(kitty[..].field_224)]`, `stor3 is uint16[2]`); a slot of the data copied or cleared whole is `stor11.words[t]` | types.cpp, forms.cpp (SW), analyse.cpp (Narrow) |
| T31 | a slot computed of constants is its number, `def storage:` says of what: `# Mask(248, 8, sha3(sha3('lido.StakingRouter.routerStorage') - 1))` | storage/computed.cpp, hashed.cpp |
| T31 | an array's length shifted is arithmetic; a bytes' length decoded by two arms is `.length` | forms.cpp, lengths.cpp |
| - | ranges of slots from the element, `stor13[0 len n]`, or up to an end, `stor13[0 ..< n]` | storage/ends.cpp |
| - | a short string stored whole: `name[all] = 'ostiumLP'` | paths.cpp (short_bytes), analyse.cpp |
| T32 | a name refused where the call's data or the calldata size can't be the signature's | output/names.cpp, analysis/signature.cpp |
| T30 | two halves updated at once by an element's field (c00714's `availableFunds`, `allocatedFunds`), a number the code computes for one field (UniswapV3Pool's `feeProtocol`), bits cleared beside the fields that are set (Uniswap v4's Slot0) | types.cpp (fields_taken), stores.cpp, mem/memory.cpp |
| P13 | the getter of one member of a struct names the member; a list, a string returned whole names the variable; so does the getter of a signed value (`tickLower`) | storage, analysis/traits.cpp, output |

Every form is proven at the access's slot and bits (`storage/check.cpp`), or the access stays raw.

## Measured

Build 25 (77ae7b549, main's b19d29119 merged in), one run over quick and every text these commits touch: 1,377 texts
(824 npm, 553 review), the slow ones with many raw slots among them.

- Against the committed baselines: npm 0 regressions. Review 9 rows in 9 texts: c00005, c00016, c00466, c00774, c00811,
  c00985, c00997, c01104 come from baselines measured before this branch's tool, which counts `slots` and `members`;
  c00569 (two strings) is in main's train7 as well, without these commits.
- Against main's train7 (packages 1, 4, 6, 8 up to bad8abd2b, and 9), both sides measured by this branch's tool: 0
  regressions in both corpora. No name that `def storage:` had there is lost; two are now the source's (slot 15 of
  c00077 and c00678).
- Expectations: 1,038 met, 1 not: c00499 (69_repeats:8), three lines past 240 characters, the same three in train7.
- Unit tests: the 40 programs I build pass (storage, names, text, print, machine, loops, memory).
- Executed, text and folded trace against the contract: 7 contracts with build 18, 12 with build 19, 8 with build 20,
  and 8 with build 25, the last commits' code. 0 different, 0 unparsed. Before the merges, 40 contracts with
  build 15: 0 different.

Not run by me: the other unit tests, `make check`, the 156 slow texts (but the 19 of slow_68.txt and those above), the
wide lists since build 15.

| 1,377 texts, `stor[` in them | cxx23 | train7 | this branch |
|---|---|---|---|
| npm (824) | 6,693 | 1,642 | 1,632 |
| review (549) | 30,019 | 1,211 | 1,046 |
| c00003, c00409, c00410, c00413 (one source) | 8,180 | 7,880 | 7,880 |

Of the 149 findings that quote a raw slot, with build 15: 117 had none left, 17 fewer, 6 as many, 9 were of slow
contracts without a new text. The other 251 quote none.

## Left raw, and why

What is left in those texts, by what the slot is made of (logs/left.py):

| What | npm | review | Where |
|---|---|---|---|
| a pointer the function is given | 1,589 | 192 | aave's libraries 1,569, UniV4 20; c00964 175 (its own layout), c00078, c00788 |
| a pointer that is one of two places | 16 | 503, and the four above 7,880 | c00556 109, c00809 94, c01043 83, c01040 28, c00616 27, c00986 24, c00011 22, c00614 20 |
| a slot read from memory | 18 | 147 | c01040 65, c00133 30, c00114 26, gnosis MockContract 16 |
| the hash of bytes still raw in memory | 2 | 108 | c00774 42, c01040 24, c00133 23 |
| the whole word of a slot of several variables | 1 | 73 | c01048 23, c00113 19, c00124 8, c00765 6, c00161 5 |
| other | 6 | 0 | the Safes' `getStorageAt` |

- **Given pointers.** `stor[_param1 + 4]`, `stor[_param1][user]`: the mapping's name is in the caller, not in the
  library's bytecode.
- **One of two places.** The text says which place on each path (`_24 = tokenConfig[_param1].slot`), then reads
  `stor[_24].field_160`: the source has a storage pointer there. No single name is right. c00413 and the three contracts
  of the same source (1,970 reads each) are of this kind.
- **Hashes of memory, slots in memory.** The bytes hashed are still raw memory: the memory packages' part. The accesses
  get their names by themselves once the memory is read.
- **Whole words.** Saved or compared (`stor[1] == _69`: c00124, c00765), or copied with bits no variable has (c00593): no
  name says all of it.
- **`getStorageAt(offset, length)`.** The source reads slots by number.
- **The code's own layout.** c00964 keeps words at `caller << 96`, by assembly: the source has no variable either.

## Decided not to do, and why

- c00024, c00469: the mapping's key (EMERGENCY_ADMIN_ROLE) is not in the bytecode, so the hashed slot can't be traced
  back to it: a slot of its own.
- c00047: a slot counted before a hash, `stor0[ref].field_-256`: the hash is a mapping's at 0, because the immutable
  suffix the source hashes is zero in this bytecode. True, and odd to read.
- c00054: a struct of six slots with an array of two at its third, declared `fixed array of struct of 1 slot`: the array
  is walked by a variable that starts at 2, so nothing at the access says where it begins. Names and values are right.
- c00090: a `uint96[]`, two in a slot, is declared `array of uint256`, its copy `uint96[](packed stor262[0 len ..])`: in this
  text an array of values narrower than a slot packs only widths that divide 256, so uint96 would say one a slot.
- c00517: `stor2 = -_50 + uint128(stor2) | (..) << 128`, two halves in one slot: cutting it needs `_50 <= uint128(stor2)`,
  tested on the path, taken into the range of the difference.
- c00027, c00028, c00821, c00997 (WordCodec, fields at bits 36, 60, 92 of a bytes32): the source packs them itself.
- c00494: four pairs of uint32 packed by the code in each slot of an array: its arithmetic stays.
- c01048: `_4 = 254` or 255 by a flag, an element of a fixed array of two structs (19 accesses, the only contract with
  this). Naming it needs a fixed array of no known length declared over two slots the code also reads directly: the
  rule `stor_fixed` counts exactly that as a regression.
- c00161, c01014, c00626: ranges at constant slots inside an array of fixed length (`stor[170 len 3]`, the second row of
  a `uint256[3][4]` at 167): 9 accesses. They could be `stor167[1]`, but nothing at the access says how far the array
  goes, and the slot after it may be another variable.
- c00113 (Vyper): a dynamic array copied with its length, `stor[5 len stor5 + 1]`, the only contract with this (19).
- Names of a namespace's members, `storFCA4_fca4a80e_12`, follow the names hashed slots have always had. They read
  badly, but other packages' expectations pin such names: not changed here.
- T32, parameter names of another function with the same selector (c00006, c00467, c00468, c00075, c00548, c00090,
  c01021, c01036, c00554 and others): the database's dump has one signature a selector (45 selectors have two lines,
  with the same names), so "every signature agrees" is always true. Nothing in the code says that a parameter's name
  is wrong.

## Mistakes of mine, and what became of them

- efcbf78dc moved the tests' helpers into a namespace, and I handed it in without compiling r12_storage_named_test.cpp,
  which no longer did. Main took it; 946c3149b corrects it.
- 067493dec said that CryptoKitties' `cooldowns[..]` was named. It was not: the expectation had never been run. The
  expectation left with bad8abd2b and came back with da2a00808, which names it; its text is checked.
- Two test files with the same names in the same namespace (mine and package 6's) made r12_loops_copies loop in one of my
  builds: efcbf78dc.

## For main and the others

- **The baselines have to be measured again** with this tools/readability.py on the texts, before the comparison. New
  counts: `slot_vars`, `slot_hashes`, `slot_consts`, `slot_sums`, `slot_words` (compared together: a slot named in a
  variable is as raw as its hash), `members1`, `slots`. `long` counts a line with each variable's name no longer than
  `storN`, and is weighed with the raw slots a line names. `best` keeps `slots` and `members`.
- What the tool no longer counts as a regression, each with its selftest: a declaration at a slot that had none (its
  accesses were raw), a longer `def storage:` for it, a mapping without a getter's name whose member has it now, the
  whole word of a slot of several variables.
- New in the texts: `x.slot` (a pointer's value), `x.words[i]` and `x.words[i len n]` (a slot of an array's data or of a
  struct, whatever is packed in it; of a slot a variable holds, `stor[_3].words[i]`), `x[i ..< j]` (up to an element),
  `x[all] = 'abc'` (a short string put whole). validate/ parses and runs them.
- output/fold.cpp: the run's end is un-nested from 48 lines on, 64 before (c00820's function got shorter than that).
- Older expectations changed because what they pin has another name now, the reason beside each: files 05, 06, 07, 08,
  20, 28, 31, 32, 34, 37, 39, 42, 50, 66. New: 68_storage.txt, 68_names.txt.
