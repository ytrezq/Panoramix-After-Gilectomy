# Package 4 (worktree 64): where pointers point, and copies of symbolic length

State: in progress (kept up to date as the work goes). Handed in in this order, each when it has no
regression: 1 T8 + T13 (returned bytes, precompiles), 2 T12 (calldata copies), 3 T12/T6 (checked words),
4 loops that check what they copy, 5 names, then 6 T6 (the least values of a function).

## How the causes were found

`PANORAMIX_MEMWHY` (round 12's report), and temporary instruments (removed before the commits): what
every test of the path would decide of each read left raw; the line at which the free word's floor is
lost; the write at which the induction stops knowing the word; a switch for each change, so that every
regression of a wide run was traced to the change that made it. Over the contracts of the brief, most
of the losses of the word at 64 have no constant base left: its floor is relative to a variable read
where nothing was known (`_847 + ceil32(return_data.size)`).

## Fixes

1. T8: joins' equal words are one variable (`vm_rounds.cpp`), a minimum compared with a number
   (`construct.cpp`), the minimums a path decides (`conds.cpp`, `compare.cpp`), an operand of a test read
   under the others (`mems.cpp`), a range live past the call that says its place (`deadwrites.cpp`), the
   running account's own code (`effects.cpp`), two merge variables set side by side (`conds.cpp`).
   T13: the outputs of the precompiles that return one size (`evm/precompiles.hpp`).
2. T12: the word a copy of calldata ends in, bytes inside one, two paths' pieces of one string, what a
   checked subtraction says besides itself (`copies.cpp`, `memory.cpp`); a loop's own test among the tests
   of its body (an element of an array at the loop's index); an offset read back from a copy stays the word
   the places are made of, and says at the end which word of the calldata it is - or of what a call
   returned: `_7 = mem[ceil32(_1) + 736]`, `_8 = mem[_7 + ceil32(_1) + 736]` are `_7 =
   ext_call.return_data[0]`, `_8 = ext_call.return_data[_7]` (about 11,000 such lines in 543 texts of the
   base, by their shape).
3. T12, T6: a word is small where every position that reads it is past a check of it
   (`checked_words.cpp`), looked for again when a round brings words of the calldata.
4. T12: a loop that checks each element it copies is its checks, then the copy
   (`loops/checked_copies.cpp`); copies byte by byte.
5. Names: a sum's name has the sum's floor; a variable that two paths set to a pointer each has the
   least of the two where they meet; an array's element read back from the calldata keeps its name; what
   nothing is left of takes none.
6. T6: the least values of a function (`bounds.cpp`, `array_fills.cpp`, `docs/alloc-floor.md`): one
   induction over all its assignments and writes, no path needed. Made of the calldata's words, of calls'
   results (a call made on several branches of which one runs is one call), of the storage's where no
   line of the function may change them (the length of a stored array copied to memory), and of the
   pointers the function took: a field given another object's place is that place wherever it is read,
   an element of `new Struct[](n)` is past the array, an object a loop takes is one object until its turn
   ends. Asked last (`simplify.cpp` `read_further`), see Decisions.
7. Smaller causes met on the way: a check that repeats one of its path (`conds.cpp` `Lasting`: c00978's
   175 repeated reverts, 113 left); four bytes compared through a cast (c01064's selector); what a loop
   past a join starts from (`mems.cpp`: a power of ten made of decimals()); a text's word keeps its zeroes
   where what follows it ends within a word (`lines.cpp`: Multicall3); the first bytes of a returned word
   read one way (`exp.cpp`: `ext_call.return_data[0 len 4] != 0xf23a6e61`).
8. The writes that stay (`output/fold.cpp` `joined_writes`, display alone): lines one after the other
   that write to places side by side are one line. Zeroes, whatever their order (`mem[_32 len 1472] = 0`
   for 46 lines); words copied (`mem[_48 + 288 len 320] = mem[_71 + 160 len 320]  # word by word`: the
   remark where a word written may be read later, or where the offset of a word of the calldata may
   wrap - the tests that hold before the line are asked); words of any value, a call's function before
   them (`mem[_5 len 100] = Bytes(4, 0x7d9d6074), nodeAddress, _param1, bool(_17)`, 120 characters at
   most). The text's checker reads and runs each of these forms.
9. An offset below 0 (`memory.cpp` `offset_ok`): two pieces of the calldata one after the other were one
   where the second's offset doesn't wrap, asked from above only; `calldata.size - 64` of a calldata of 40
   bytes is a word past its end, and `calldata.size - 32` is not.

## Decisions

- The least values are asked last, and their text is taken only where it is better. Asked from the first
  round on they read one reference in eight of what was left (2,079 functions of 1,309 texts), and took
  something from 35 functions in 17 texts: a pointer known early as a sum of lengths is no longer the
  shape by which the rounds know a call's function, a loop's copy, a power. So a function is finished
  without them first; where its text still has memory, the rounds go on with them from where nothing
  changed any more, and the second text is the function's only where it costs its reader less (characters,
  lines, references to memory and depth weighed), with no reference more, no data more that only memory
  says, no array less. Else the first text stays, word for word.
- An offset the code read back from its own copy of the calldata and never checked: the memory model
  trusts words of memory in an address and not those of the calldata. Read as the calldata's in the
  rounds it made every place built on it "anywhere", and the function lost more than it gained (c00149,
  c01038, c00511). It stays memory's in the rounds, and its variable is set to the calldata's word after
  the names are made. Nothing more is trusted than before.
- A sum of a pointer and a wide length got a name of its own at first (`wide_sum`): dropped - it named
  sums that others already did, and made differences of names of what was written out (c00098, c00515).
- What a call returned is told as its bytes at the end only, never in the rounds: a word of it is any
  word, and an address made of one would be anywhere (the same reason as the calldata's offsets).
- A floor for every variable set to a sum past the free pointer: tried, and dropped but for the
  variables two paths set (c00601 lost 44 decoded reverts to it: what is at least a sum of `_4` was read
  as what `_4` is at least, and the order of the places made of `_4` was gone).
- `readability.py`: a storage slot's mapping and keys count among the decoded raw forms (the text is
  longer by them); a "copy loop" moves its destination (`mem[0] = mem[_32 + 32]` in a loop is a key);
  a name read once goes with the raw references (its other read is decoded); `structs2`, `size_min`.
  Each with its case in the selftest.
- Words joined on one line: a word that another line reads by itself keeps its own line (who looks for
  `mem[_5 + 36]` finds it), a text goes with its length or keeps its line (the printer knows it by its
  length), a function's four bytes start a line, and three zeroes or copied words stay the shorter line
  they are.
- What the texts no longer have, proven where it was lost: c00752's branch for a token that the empty
  adapter parameters can't name, c00959's second check of one hash, c00099's event of several, c00565's
  empty code, c00932's messages nobody reads (expect/64_*).

## Not done, and why

- c00993's `mem[0] != 1` with no test of the returned size: the word holds what was there before where
  the call returns less than 32 bytes - no proof, the text is right as it is.
- c00480's clone arguments (`extcodecopy` of the running code): the case of an empty copy stays.
- c00555's view of 29 bytes packed in one word: an arithmetic of masks, not a copy.
- c00069's scratch writes over the word at 64: the word is really overwritten.
- c00088's `32 * n` never checked: it may wrap - the write may be anywhere.

## For the others

- `alg::Facts` and `floor.hpp` offer nothing new before commit 6; with it, `least_le` and the least
  values answer where two pointers are apart without the path.
- `src/output/lines.cpp`: `text_run` is package 1's; on a conflict take theirs.
- `src/loops/rewrite.cpp`: one call (`apart`) after `to_setmem` and `to_store`; package 6 knows.

## Numbers, commits, checks

- (to complete)
