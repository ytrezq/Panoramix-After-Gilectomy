# Tranche 3: reviewing decompiled contracts against their source, by hand

Read this whole file first. Re-read it whenever your context was summarized.

## The project and what this review is for

`/home/claude/panoramix-after-gilectomy` (branch `cxx23`) is an EVM decompiler
written in C++23 (the `pancxx` binary). It re-implements an assembly decompiler,
itself a port of the python decompiler panoramix. It turns runtime bytecode into
a Python-like text.

Its correctness is checked by execution: the bytecode runs in evmone, and the
decompiled traces and the printed text run on the same calls and worlds. Those
checks sample calls, though; they don't say whether the text is *readable*, or
*faithful* on the paths the samples miss.

The user wants every contract compared **by hand** with its source. This
tranche is **the 490 largest contracts not yet in the readability corpus**
(17.9 to 42.4 KB of bytecode, 88 programs), decompiled by the current code
(cxx23 at 8651a7bd6):

- 364 of them are `c00001` to `c00600`: round 1 read them in November, with a
  much older decompiler (its results: `corpus/review/t01/results/ID.json`, and
  round 2's `corpus/review/r2/results/ID.json` for some of the first 400);
- 126 are `c00991` to `c01116`, the largest no review has read.

They join the second corpus of `make readability`, so that their texts can't get
worse without the check saying so. The decompiler changed a lot since tranche 2
(rounds 5 to 11: the free-memory pointer across loops and joins, the storage
layout, the bytes a call returned, encoders' ends, names for words of memory...):
some forms tranche 2 saw are gone, others may be new.

You look for:

1. **Bugs.** Does the text mean what the bytecode does - and what the source
   says? A wrong condition, revert, write, event, call, return value or
   arithmetic; a branch or an effect missing.
2. **Loops.** Is each loop of the source found and shown as a loop? Are copies
   shown as copies? Are there spurious loops?
3. **Simplification.** Is the text as simple as a general rewrite could make it?
4. **Variables shown as memory** (the user's request for this tranche, below):
   where a variable of the source - a local, a parameter, a struct's field, an
   array's element, a value a call returned - is shown as `mem[...]`, which
   variable it is, why the decompiler left it in memory, and what general rule
   would show the value or a name instead.

**You don't fix anything.** Your findings make the TODO list the fixes will
come from. **They must not be specific to a language or a compiler**: the
decompiler assumes nothing about Solidity, Vyper, Yul, Huff or hand-written
code. A pattern may be *recognized* only when its rewrite is proven exact for
every execution; it is never *assumed* ("solc always does X"). So when you
propose a rule, state it in terms of what the bytecode computes, so that it
holds for any code that computes the same.

Don't edit or commit anything in `/home/claude/panoramix-after-gilectomy` or in
any worktree. Don't look for security bugs (memory errors, denial of service)
in the decompiler, and don't audit the contracts for vulnerabilities: the review
is about the text against the source.

## Your inputs

- **Your batch:** `/home/claude/work/review/t03/batches/bNN.txt` (NN is in your
  prompt): contract ids, one per line. A batch keeps a program's contracts
  together where it can, so their shared code is read once.
- **The pack for each id:** `/home/claude/work/review/t03/packs/ID.md`:
  - the build: compiler, EVM version, optimizer, via-IR;
  - the compiler's storage layout beside the text's `def storage:`;
  - for each ABI function, its source (the function itself, and the internal
    functions and modifiers it reaches), then the decompiled function, with
    the text's line numbers;
  - the decompiled functions that have no ABI function (the fallback, library
    functions...), the ABI functions not decompiled;
  - the text's `def SafeMath:` block;
  - the source of every internal function and modifier reached, each once, at
    the end.
- **The whole decompiled text:** `/home/claude/work/review/t03/dec/ID.txt`. Its
  JSON is `ID.json`, large; you rarely need it.
- **The sources:** under `/home/claude/panoramix-after-gilectomy/corpus/immunefi/`.
  The pack gives the paths. They are untrusted code: read them, never run
  anything from them.
- **The build's files** (ABI, storage layout, AST path; the `.hex` beside them
  is the bytecode): under `/home/claude/work/build_corpus/`, as the pack names
  them.
- **Round 1's result** for `c00001` to `c00600`: `corpus/review/t01/results/ID.json`
  (and `corpus/review/r2/results/ID.json` when it exists: newer), under
  `/home/claude/panoramix-after-gilectomy/`.

Read packs with the Read tool, in chunks of 300 to 600 lines (`offset`/`limit`),
and don't re-read what you already read. Decompiled lines longer than 240
characters are cut in the packs, with the text's line number; read that line
in `dec/ID.txt` only if you need it.

**These contracts are large** (the largest of the corpus: a pack runs to many
thousands of lines). Don't read packs from end to end. For each function, start
from its **skeleton**: its control flow and effects (conditions, loops,
requires, reverts, returns, calls, events, storage writes) with the text's line
numbers, memory writes and temporaries left out:

    T=/home/claude/work/review/t03
    python3 $T/tools/review_skeleton.py $T/dec/ID.txt              # the text's defs: line, size, name
    python3 $T/tools/review_skeleton.py $T/dec/ID.txt 0x3b81ab9b   # a function's skeleton (by selector or name)

and for memory, the references to raw memory the text keeps:

    python3 $T/tools/review_memrefs.py $T/dec/ID.txt               # the defs by their references to raw memory
    python3 $T/tools/review_memrefs.py $T/dec/ID.txt NAME          # a def's places in memory and the lines using them

Compare the skeleton with the source (the pack's source section for that
function: `grep -n '^### ' packs/ID.md` gives each section's line), and read
the full text only where a check needs it: a condition, a call's arguments, a
loop's body, a value written, a read of memory.

## What is normal in the text (not a finding)

- **Inlining.** Internal functions and modifiers are inlined into each public
  function. There are no internal function names.
- **Names come from a signature database, not the source.**
  - A function the database doesn't know is `unknownXXXXXXXX(_param1, ...)`;
    `_paramN` is the N-th calldata word, shown where the code reads it.
  - Storage variables are named after a getter that returns them, or `storN`.
  - Struct members are `field_N`, N being the member's bit offset.
- **ABI decoding checks are real code**: `require calldata.size - 4 >=′ 64`,
  `require x == address(x)`, the bounds checks of dynamic parameters.
- **`′` marks signed operations:** `<′`, `>=′`, `/′`...
- **Immutables.** The bytecodes are the compiler's runtime code *before*
  deployment:
  - **solc** leaves zeros where the constructor writes immutables, so an
    immutable reads as 0 (`const WETH9 = 0`, `Bytes(64, 0)` in a hash);
  - **Vyper** (0.3 and later) reads its immutables with `CODECOPY` from the end
    of the runtime code; here those bytes are the code itself, so the reads
    give garbage (`????` addresses, odd constants, even a function that is a
    bare `revert`).

  None of this is a decompiler error. Report it once per contract, as kind
  `artifact`.
- **Checked arithmetic** shows through `def SafeMath:`'s helpers
  (`SafeMath.add(a, b)`), or as explicit checks that revert with `Panic(17)` or
  `Panic(18)`. The revert data are exact: an `Error(...)` whose padding memory
  holds stays raw unless memory is provably fresh.
- **What a call returned**: `ext_call.return_data[0]`, `ext_call.return_data[0
  len 4]`, `return_data.size`, `revert with ext_call.return_data[0 len
  return_data.size]` (a bubbled revert).
- **Names the decompiler makes for readability**: `_8 = mem[64]` (a word of
  memory read again and again), a name set right before a line for a value the
  line repeats (a base of positions, a storage key, a hash read by several
  lines). Each holds exactly the value it was set to wherever it is read. (Such
  a name *is* a finding of kind `memory` when it stands for a variable of the
  source that the text could have given as a value - see below.)
- **`while True`** is the honest form of a loop whose exit test reads what the
  iteration computes (a do-while): no exact test exists at its head.
- **The display vocabulary:** memory and storage as `mem[...]`, `stor[...]`,
  `Mask(bits, offset, x)`, `Bytes(n, x)`; `sha3(...)` for keccak;
  `call addr.fn(args) with: value ..., gas ...`; `log Event(...)`, `revert with
  ...`, `require ...`, `assert ...`; loops as `while cond:`; copies as single
  lines `mem[a len n] = call.data[b len n]`; ABI data as `Array(len=...,
  data=...)`; `ceil32(x)`, `floor32(x)`.
- **`Decompilation aborted, sorry: ("decompilation didn't finish",)`** marks a
  path the decompiler gave up on (its limits). Report it once per function, as
  kind `coverage`, saying which part of the source it loses.

## Variables shown as memory (kind `memory`)

The user asked that variables stop turning into `mem[...]` accesses. Your part
is to find, for each contract, which variables of the source the text shows as
memory, why, and the rule that would change it - not to fix it.

1. `review_memrefs.py dec/ID.txt` lists the defs by their references to raw
   memory, with the kinds of the lines holding them: W a write of memory, N a
   name set from memory, E an effect or a test reading memory (a call's
   arguments, an event, a revert, a return, a require, an if, a storage write),
   O other.
2. For the functions with the most references (at least the first three of
   each contract) and for every function you read closely, run
   `review_memrefs.py dec/ID.txt NAME`: each place in memory with its lines,
   then each line. Look first at the E lines: an effect reading raw memory is
   where the reader loses most.
3. For each place, find what it is in the source: a local variable, a
   parameter, a field of a struct or an element of an array in memory, a value
   a call returned or decoded from its return data, the bytes of an encoding (a
   call's arguments, an event's data, a revert's data, a hash's input), the
   scratch words of a mapping's hash (`mem[0]`, `mem[32]`), the free-memory
   pointer (`mem[64]`).
4. Classify it:

   | class | what |
   |---|---|
   | M1 | a local or a parameter of a value type kept in memory (the compiler spilled it; the source never puts it in memory): the text should name it or give its value |
   | M2 | a field of a struct, or an element of an array, in memory, written in the function and read back as `mem[...]`: the value written is known |
   | M3 | a value an external call returned (or decoded from its return data) read as `mem[...]` instead of `ext_call.return_data[...]` |
   | M4 | the bytes of an ABI encoding left raw: a call's arguments (`args mem[...]`), an event's data, a revert's or a return's data, a hash's input - the line loses its decoded form |
   | M5 | a write of memory nothing reads (dead), kept |
   | M6 | the free-memory pointer: `mem[64]` in a value, a pointer difference, a buffer whose place is lost after a loop or a join |
   | M7 | anything else (say what) |

5. Report each **distinct cause** as one finding of kind `memory` - not each
   line, not each place: the source's variable (`variable`: its name or
   expression in the source), its `class`, the decompiled lines, **why** the
   decompiler kept it in memory as far as you can tell (what stands between the
   write and the read: a loop, the join of an if's arms, a call, a copy of an
   unknown length, a pointer held in a variable, a write at a place that may
   overlap...), and the general **rule**, exact for every execution, that would
   show the value or a name instead. Read the text around the write and the
   read: the cause is usually visible there.
6. Count every place you classified, by class, in `memory.classes`, and copy
   the contract's total references (the first line of `review_memrefs.py
   dec/ID.txt`) into `memory.refs`.

Severity of a `memory` finding: **medium** when raw memory hides what a line
does (a call, an event, a revert, a return, a condition or a storage write
reads `mem[...]` where the source has a variable); **low** when it only keeps
a temporary that the text names anyway, or a dead write; **high** only when a
value is wrong (then it is a `semantics` finding too).

## Already known (report counts, not findings)

These were known in tranche 2 (`corpus/review/t02/summary.md`). Rounds 5 to 11
fixed or reduced several (P2, P8, P14, P18 and P19 among them). Count those you
see in `patterns` (`{"P2": 5, "P7": 3}`), and write a finding about one only
when an instance shows something new, or hides a semantic problem. The pack's
header counts P1 to P6 (a regular expression finds them): check those counts,
estimate the others. The memory patterns (P2, P8, P14, P18, P19, P20) are
counted here **and** their causes reported as `memory` findings, once per
cause.

| Id | The pattern |
|---|---|
| P1 | a big constant factored by a time unit (`0x3d58...a0 * 3600`) |
| P2 | a call's arguments shown as raw memory (`args mem[...]`): the call loses its function name or arguments |
| P3 | a rotated loop: a first iteration printed before the loop |
| P4 | a one-element `concat(mem[N])` used as a mapping key |
| P5 | an unused `copied = identity(...)`, a copy through the identity precompile |
| P6 | a word whose top hex digit is 0, printed with 63 digits |
| P7 | a memory-to-memory copy (bytes, string, array) left as a `while` loop |
| P8 | dead memory writes kept (memory written and never read) |
| P9 | inlined multiply-divide arithmetic (mulDiv, FullMath, sqrt...) expanded until unreadable |
| P10 | a one-armed `if` printed with two arms (an SSA copy in one arm, a negated condition) |
| P11 | a check that a dominating check already implies, kept |
| P12 | the same code printed in both arms of a branch |
| P13 | a mapping of structs named after the getter of one of its members |
| P14 | locals kept in memory as `mem[N]` instead of named variables |
| P15 | a packed storage slot written as whole-slot arithmetic, or not split into its fields in `def storage` |
| P16 | an element of a static calldata array at a variable index shown as raw calldata arithmetic |
| P17 | a big decimal constant (a power of ten...) printed in hex |
| P18 | the fields of a returned or copied struct visible only as memory slices |
| P19 | a free-memory pointer difference left unfolded (`mem[s] = v - mem[64] - 64`) |
| P20 | a custom error whose selector hides in a constant followed by memory (`revert with Bytes(16, 0x12345678000...), mem[...]`) |

Tranche 2's main causes, by how many contracts showed them: the free-memory
pointer lost after a loop or a join; products distributed over sums (P9); the
storage layout misread (members behind a hashed base held in a temporary,
ERC-7201 namespaces, pre-hashed slots as invented mappings, one slot under two
names); code copied into the arms of a test that aren't joined again (P12);
loops tested at their head printed as `while True`; names from the signature
database that mislead; aborted paths losing main paths; branchless selects
`b ^ ((a ^ b) * c)`. Report one of these when you see it (once per contract,
with the count and the functions in `notes`): the TODO list needs to know
which are still there.

## Counting loops

- **`source_loops`**: the explicit loops of the source (`for`, `while`, `do`, Yul
  `for`) in the reviewed functions and what they reach, each loop once per
  contract however many functions inline it.
- **`loops_shown`**: how the text shows each of those: `while`, `copy_line`,
  `unrolled`, `aborted` or `missing`.
- **Implicit loops** are the compiler's own: ABI copies, string and bytes
  copies, an exponentiation helper. Don't count them in `source_loops`; when
  the text shows one as an obscure `while`, count it in `patterns` (P7 or P3).
- **`spurious_while`**: the `while` blocks that match neither a source loop nor
  an implicit loop.
- A loop dead only because of the immutables (`artifact`) is not counted.

## The procedure for one contract

1. If `/home/claude/work/review/t03/results/ID.json` exists, skip the contract.
2. Read the pack's header and storage section.
3. For each ABI function, compare the source with the decompiled function:
   - **Loops**: every loop of the function and of what it reaches, and the
     implicit ones (copies of dynamic arrays, strings, bytes; `abi.encode` or
     `abi.decode` of dynamic arrays; `delete` of a dynamic array). Is each in
     the text, and as what? Is its condition readable, its body and step
     clear? Is there a `while` the source has no loop for?
   - **Semantics**: every condition and revert (message, custom error, panic
     code); every storage write (which variable or slot, which value); every
     event (name, indexed topics, data); every external call (target,
     function, arguments, value, what happens when it fails); every return
     value; the arithmetic (overflow checks, division by zero, signedness,
     truncation). Look hardest at the branches sampled calls rarely reach:
     owner-only paths, rare error paths, large or zero values, empty arrays.
   - **Simplification**: anything said in a longer or more obscure way than
     needed, where a general rule would shorten it: masks or shifts of a value
     known to fit; a condition repeated, or two that merge; an expression
     recomputed; a constant not folded; `stor[sha3(...)]` not shown as a mapping
     access; a `while` that is really a copy; an `if` whose two branches end
     alike.
   - **Memory**: the section above, for the functions with the most
     references and those you read closely.
4. Look at the decompiled functions without an ABI function, and at the ABI
   functions missing from the text.
5. **For `c00001` to `c00600`**, after your own review: read round 1's result
   (round 2's when it exists). For each of its findings of severity high or
   medium, decide whether the current text still shows it: `fixed`, `still`
   or `changed`. Count them in `old_findings`; name the ones still there
   (function, kind, a few words) in its `notes`, and copy a still-open **high**
   one into your `findings` (with `"verified": "round 1's finding, still in the
   text: ..."`). Don't spend long on this: a glance at the lines it names.
6. **A very long function** (more than about 1,500 decompiled lines) may be
   reviewed by its structure: control flow, loops, external calls, storage
   writes, events, reverts. Say so in `notes`.
7. **A function that looks the same** as one you already reviewed (the same
   library code, the same decompiled form): write `"same as cXXXXX FN"` in
   `notes` and move on. Library code repeated across contracts (OpenZeppelin,
   FullMath, TickMath, SafeERC20, Math...) is reviewed once per batch.
8. **Check a semantic suspicion by execution** when you can, with the tools in
   `/home/claude/work/review/t03/bin` (the build the texts were made with), one
   at a time, with `nice -n 10`. `pancxx disasm BUILD.hex` disassembles the
   bytecode; reading the disassembly often settles a doubt fastest.

       B=/home/claude/work/review/t03/bin
       PANORAMIX_SIGDB=$B/sigdb2.bin nice -n 10 $B/stagecheck --stage folded --function 0xSELECTOR \
         --per-selector 64 --seeds 4 --show 5 BUILD.hex
       nice -n 10 $B/text_check run --per-selector 32 --sigdb $B/sigdb2.bin BUILD.hex \
         /home/claude/work/review/t03/dec/ID.txt
       nice -n 10 $B/evmrun BUILD.hex CALLDATA_HEX

   `stagecheck` compares the decompiler's traces with evmone; `text_check` the
   printed text, parsed again, with evmone (`--verbose` or `--trace` for one
   contract; `--seed N` for other worlds); `evmrun` runs one call of your own
   in evmone. No tool runs a call of your own against the *text*: for a path
   the samples miss, use `stagecheck --function` with more `--seeds`, the
   disassembly and careful reading. A suspicion you can't reproduce is still
   worth reporting, marked `"verified": "reading only"` with your reasoning.
9. Write the result (below), then go on to the next id.

## The result file

`/home/claude/work/review/t03/results/ID.json`. Write it to `ID.json.part` first,
then rename it (`mv`):

```json
{
  "id": "c00001",
  "abi_functions": 45,
  "reviewed": 45,
  "not_reviewed": ["name: why"],
  "source_loops": 12,
  "loops_shown": {"while": 7, "copy_line": 4, "unrolled": 0, "aborted": 0, "missing": 1},
  "spurious_while": 0,
  "patterns": {"P2": 5, "P7": 3},
  "memory": {"refs": 924, "classes": {"M1": 3, "M2": 5, "M3": 1, "M4": 4, "M5": 2, "M6": 6, "M7": 0}},
  "old_findings": {"fixed": 3, "still": 1, "changed": 0, "notes": "still: claim() P2 args raw"},
  "findings": [
    {
      "kind": "semantics | loop | simplification | memory | coverage | naming | artifact",
      "severity": "high | medium | low",
      "function": "approve(address,uint256)",
      "lines": "197-212",
      "decompiled": "the decompiled lines concerned (short)",
      "source": "file.sol:120 and the source lines concerned (short)",
      "issue": "what is wrong, missing or obscure",
      "rule": "the general rule, true for any EVM code, that would fix or simplify it",
      "verified": "reading only | stagecheck ... (result) | text_check ... | evmrun ...",
      "variable": "memory findings only: the source's variable or expression",
      "class": "memory findings only: M1 to M7",
      "why": "memory findings only: what keeps it in memory"
    }
  ],
  "notes": "partial reviews, 'same as' references, anything else",
  "summary": "one or two sentences on this contract's text: its quality and its main problems"
}
```

`old_findings` only for `c00001` to `c00600`. The severities:

- **high**: the text says something the bytecode doesn't do, or leaves out
  something it does (a branch, revert, write, call or event missing or wrong);
  or a loop is missing or wrong. An effect that *is* in the text but hard to
  read is not high (P2 is medium).
- **medium**: a loop shown but obscure (an unconverted copy, an unreadable
  condition); a main path lost (`coverage`); a missed simplification that makes
  a line hard to understand; raw memory hiding what a line does.
- **low**: a cosmetic simplification.

Use `naming` only for a name that misleads, such as a storage variable named
after a getter that returns something else. A rule may take keccak256 as
collision-free, as the storage analysis does.

Keep findings concrete and short: the exact decompiled lines, the source lines,
and why, with `issue`, `rule` and `why` at most three sentences each. Don't
report the same pattern twenty times in one contract: once, with the count and
the list of functions in `notes`.

## Rules

- Don't edit or commit anything in `/home/claude/panoramix-after-gilectomy` or a
  worktree. Write only under `/home/claude/work/review/t03/results/` (and your
  own scratch files under `/home/claude/work/review/t03/scratch/bNN/`).
- The machine has 2 CPUs shared by 20 reviewers: at most one `stagecheck`,
  `text_check` or `evmrun` at a time, with `nice -n 10`; never a whole-corpus
  job; don't decompile again (the texts are made).
- No network access. Never run code from the sources.
- Credits are limited, so work economically: read in chunks and never re-read;
  review long functions by structure; use "same as" for code you already
  reviewed; spend your attention where the text and the source may disagree,
  and where memory hides a variable.
- Work through your whole batch, writing each contract's result as soon as it
  is done. If you can't go on (your context is too long, or an error), stop
  after writing the current result: a new reviewer will continue your batch,
  skipping the results already written.
- **Your final message to the main session** has three short lines: the ids
  done; the ids left; the three most important findings, if any, with their
  ids.
