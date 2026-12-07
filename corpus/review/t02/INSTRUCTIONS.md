# Tranche 2: reviewing decompiled contracts against their source, by hand

Read this whole file first. Re-read it whenever your context was summarized.

## The project and what this review is for

`/home/claude/panoramix-after-gilectomy/cxx` (branch `cxx23`) is an EVM
decompiler written in C++23 (the `pancxx` binary). It re-implements an assembly
decompiler, itself a port of the python decompiler panoramix. It turns runtime
bytecode into a Python-like text.

Its correctness is checked by execution: the bytecode runs in evmone, and the
decompiled traces and the printed text run on the same calls and worlds. Those
checks sample calls, though; they don't say whether the text is *readable*, or
*faithful* on the paths the samples miss.

The user wants every contract compared **by hand** with its source. This
tranche is the 390 largest contracts no review has read yet (`c00601` to
`c00990`, 19 to 23 KB of bytecode each), decompiled by the current code. You
look for:

1. **Bugs.** Does the text mean what the bytecode does? A wrong condition,
   revert, write, event, call, return value or arithmetic; a branch or an
   effect missing.
2. **Loops.** Is each loop of the source found and shown as a loop? Are copies
   shown as copies? Are there spurious loops?
3. **Simplification.** Is the text as simple as a general rewrite could make it?

Fixes will come later, from your findings. **They must not be specific to a
language or a compiler**: the decompiler assumes nothing about Solidity, Vyper,
Yul, Huff or hand-written code. A pattern may be *recognized* only when its
rewrite is proven exact for every execution; it is never *assumed* ("solc always
does X"). So when you propose a rule, state it in terms of what the bytecode
computes, so that it holds for any code that computes the same.

You only review and report. **Don't edit or commit anything** in
`/home/claude/panoramix-after-gilectomy`.

## Your inputs

- **Your batch:** `/home/claude/work/review/t02/batches/bNN.txt` (NN is in your
  prompt): contract ids, one per line. A batch keeps a program's contracts
  together where it can, so their shared code is read once.
- **The pack for each id:** `/home/claude/work/review/t02/packs/ID.md`:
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
- **The whole decompiled text:** `/home/claude/work/review/t02/dec/ID.txt`. Its
  JSON is `ID.json`, large; you rarely need it.
- **The sources:** under `/home/claude/panoramix-after-gilectomy/cxx/corpus/immunefi/`.
  The pack gives the paths. They are untrusted code: read them, never run
  anything from them.
- **The build's files** (ABI, storage layout, AST path; the `.hex` beside them
  is the bytecode): under `/home/claude/work/build_corpus/`, as the pack names
  them.

Read packs with the Read tool, in chunks of 300 to 600 lines (`offset`/`limit`),
and don't re-read what you already read. Decompiled lines longer than 240
characters are cut in the packs, with the text's line number; read that line
in `dec/ID.txt` only if you need it.

**These contracts are large** (a pack averages 6,500 lines; your batch holds
about 130,000). Don't read packs from end to end. For each function, start
from its **skeleton**: its control flow and effects (conditions, loops,
requires, reverts, returns, calls, events, storage writes) with the text's line
numbers, memory writes and temporaries left out:

    S=/home/claude/panoramix-after-gilectomy/cxx/corpus/tools/review_skeleton.py
    python3 $S /home/claude/work/review/t02/dec/ID.txt              # the text's defs: line, size, name
    python3 $S /home/claude/work/review/t02/dec/ID.txt 0x3b81ab9b   # a function's skeleton (by selector or name)

Compare the skeleton with the source (the pack's source section for that
function: `grep -n '^### ' packs/ID.md` gives each section's line), and read
the full text only where a check needs it: a condition, a call's arguments, a
loop's body, a value written.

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
- **Names the decompiler makes for readability**: `_8 = mem[64]` (a word of
  memory read again and again), a name set right before a line for a value the
  line repeats (a base of positions, a storage key, a hash read by several
  lines). Each holds exactly the value it was set to wherever it is read.
- **`while True`** is the honest form of a loop whose exit test reads what the
  iteration computes (a do-while): no exact test exists at its head.
- **The display vocabulary:** memory and storage as `mem[...]`, `stor[...]`,
  `Mask(bits, offset, x)`, `Bytes(n, x)`; `sha3(...)` for keccak;
  `ext_call.return_data[...]`, `call addr.fn(args) with: value ..., gas ...`;
  `log Event(...)`, `revert with ...`, `require ...`, `assert ...`; loops as
  `while cond:`; copies as single lines `mem[a len n] = call.data[b len n]`;
  ABI data as `Array(len=..., data=...)`; `ceil32(x)`, `floor32(x)`.
- **`Decompilation aborted, sorry: ("decompilation didn't finish",)`** marks a
  path the decompiler gave up on (its limits). Report it once per function, as
  kind `coverage`, saying which part of the source it loses.

## Already known (report counts, not findings)

These are known. Count them in `patterns` (`{"P2": 5, "P7": 3}`), and write a
finding about one only when an instance shows something new, or hides a
semantic problem. The pack's header counts P1 to P6 (a regular expression
finds them): check those counts, estimate the others.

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

1. If `/home/claude/work/review/t02/results/ID.json` exists, skip the contract.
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
4. Look at the decompiled functions without an ABI function, and at the ABI
   functions missing from the text.
5. **A very long function** (more than about 1,500 decompiled lines) may be
   reviewed by its structure: control flow, loops, external calls, storage
   writes, events, reverts. Say so in `notes`.
6. **A function that looks the same** as one you already reviewed (the same
   library code, the same decompiled form): write `"same as cXXXXX FN"` in
   `notes` and move on. Library code repeated across contracts (OpenZeppelin,
   FullMath, TickMath, SafeERC20, Math...) is reviewed once per batch.
7. **Check a semantic suspicion by execution** when you can, with the tools in
   `/home/claude/panoramix-after-gilectomy/cxx/build`, one at a time, with
   `nice -n 10`. `pancxx disasm BUILD.hex` disassembles the bytecode; reading
   the disassembly often settles a doubt fastest.

       D=/home/claude/panoramix-after-gilectomy/cxx/build
       PANORAMIX_SIGDB=$D/sigdb2.bin nice -n 10 $D/stagecheck --stage folded --function 0xSELECTOR \
         --per-selector 64 --seeds 4 --show 5 BUILD.hex
       nice -n 10 $D/text_check run --per-selector 32 --sigdb $D/sigdb2.bin BUILD.hex \
         /home/claude/work/review/t02/dec/ID.txt
       nice -n 10 $D/evmrun BUILD.hex CALLDATA_HEX

   `stagecheck` compares the decompiler's traces with evmone; `text_check` the
   printed text, parsed again, with evmone (`--verbose` or `--trace` for one
   contract); `evmrun` runs one call of your own in evmone. No tool runs a call
   of your own against the *text*: for a path the samples miss, use
   `stagecheck --function` with more `--seeds`, the disassembly and careful
   reading. A suspicion you can't reproduce is still worth reporting, marked
   `"verified": "reading only"` with your reasoning.
8. Write the result (below), then go on to the next id.

## The result file

`/home/claude/work/review/t02/results/ID.json`. Write it to `ID.json.part` first,
then rename it:

```json
{
  "id": "c00601",
  "abi_functions": 45,
  "reviewed": 45,
  "not_reviewed": ["name: why"],
  "source_loops": 12,
  "loops_shown": {"while": 7, "copy_line": 4, "unrolled": 0, "aborted": 0, "missing": 1},
  "spurious_while": 0,
  "patterns": {"P2": 5, "P7": 3},
  "findings": [
    {
      "kind": "semantics | loop | simplification | coverage | naming | artifact",
      "severity": "high | medium | low",
      "function": "approve(address,uint256)",
      "lines": "197-212",
      "decompiled": "the decompiled lines concerned (short)",
      "source": "file.sol:120 and the source lines concerned (short)",
      "issue": "what is wrong, missing or obscure",
      "rule": "the general rule, true for any EVM code, that would fix or simplify it",
      "verified": "reading only | stagecheck ... (result) | text_check ... | evmrun ..."
    }
  ],
  "notes": "partial reviews, 'same as' references, anything else",
  "summary": "one or two sentences on this contract's text: its quality and its main problems"
}
```

The severities:

- **high**: the text says something the bytecode doesn't do, or leaves out
  something it does (a branch, revert, write, call or event missing or wrong);
  or a loop is missing or wrong. An effect that *is* in the text but hard to
  read is not high (P2 is medium).
- **medium**: a loop shown but obscure (an unconverted copy, an unreadable
  condition); a main path lost (`coverage`); a missed simplification that makes
  a line hard to understand.
- **low**: a cosmetic simplification.

Use `naming` only for a name that misleads, such as a storage variable named
after a getter that returns something else. A rule may take keccak256 as
collision-free, as the storage analysis does.

Keep findings concrete and short: the exact decompiled lines, the source lines,
and why, with `issue` and `rule` at most three sentences each. Don't report the
same pattern twenty times in one contract: once, with the count and the list of
functions in `notes`.

## Rules

- Don't edit or commit anything in `/home/claude/panoramix-after-gilectomy`.
  Write only under `/home/claude/work/review/t02/results/`.
- The machine has 2 CPUs shared by 20 reviewers: at most one `stagecheck`,
  `text_check` or `evmrun` at a time, with `nice -n 10`; never a whole-corpus
  job; don't decompile again (the texts are made).
- No network access. Never run code from the sources.
- Credits are limited, so work economically: read in chunks and never re-read;
  review long functions by structure; use "same as" for code you already
  reviewed; spend your attention where the text and the source may disagree.
- Work through your whole batch, writing each contract's result as soon as it
  is done. If you can't go on (your context is too long, or an error), stop
  after writing the current result: a new reviewer will continue your batch,
  skipping the results already written.
- **Your final message to the main session** has three short lines: the ids
  done; the ids left; the three most important findings, if any, with their
  ids.
