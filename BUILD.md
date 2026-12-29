# Building the C++ decompiler

`make` runs in the repository's root. It needs
g++-14 / gcc-14 / gcc-ar-14, GNU make >= 4.2, ragel 6.10, python3 with its
headers, liblzma. The machine is shared: **`-j2` at most**, and each worker
builds in its own directory, `B=build-NAME` (`build*/` is ignored by git).

    make -j2 B=build-me            # the library, the CLI, the python modules
    make -j2 B=build-me check      # the unit tests (doctest) and tests/*.py
    make help                      # the targets and the variables

## Targets

| target     | what |
|------------|------|
| `all`      | `$(B)/libpanoramix_cxx.a`, the CLI `$(B)/pancxx`, the python module `$(B)/panoramix_cxx<EXT_SUFFIX>` |
| `check`    | `$(B)/pancxx_test` (every `tests/*_test.cpp` + `libvalidate.a` + `libevmone.a` + the library), run with `$(TEST_ARGS)` (doctest's: `-tc='sigdb*'`, `-s`...); then every `tests/*.py`, run as `python3 tests/X.py $(B)` (the validation tools built first: `tests/corpus_exec.py` runs them) |
| `unit`     | only the doctest binary, built and run |
| `validate` | the validation tools (`$(B)/evmrun`...), `libvalidate.a`, `libevmone.a` |
| `sigdb`    | `$(SIGDB)` (`$(B)/sigdb2.bin`): `pancxx build-db $(ABI_DUMP)` |
| `pgo`      | the PGO build in `$(B)/pgo/` (below) |
| `debug`    | `$(B)/debug/`: `-O1 -g`, ASan + UBSan (`-fno-sanitize-recover=all`), `_GLIBCXX_ASSERTIONS`, no LTO; builds the CLI and the unit tests and runs them. Any target in that build: `make VARIANT=debug validate` |
| `bench`    | `tools/bench.py`: `$(B)/pancxx`, `$(B)/pgo/pancxx` over `$(CORPUS)` |
| `readability` | `$(CORPUS)` decompiled into `$(B)/readability/texts/`, its readability compared with `$(READABILITY_BASE)` (below); fails on a regression `$(READABILITY_PROVEN)` doesn't allow |
| `readability-baseline` | `$(READABILITY_BASE)` moved forward: function by function, the best of it and of the texts of the last `make readability` (with no texts yet, `$(CORPUS)` decompiled by this build first) |
| `clean`    | `rm -rf $(B)` |

## Variables

| variable | default | |
|----------|---------|---|
| `B` | `build` | the build directory |
| `V` | `0` | `V=1` shows the commands |
| `VARIANT` | `release` | `debug`; `pgo-gen` / `pgo-use` are `make pgo`'s phases |
| `JOBS` | `2` | contracts decompiled at once by the PGO training |
| `CORPUS` | `corpus-npm/all_hex.txt`, made by `tools/fetch_corpus.sh corpus-npm` (861 contracts) | a list of `.hex` paths, a directory, or `.hex` files |
| `ABI_DUMP` | `$PANORAMIX_ABI_DUMP`, else `/home/claude/panoramix/panoramix/data/abi_dump.xz` | for `sigdb`: python panoramix's `panoramix/data/abi_dump.xz` |
| `SIGDB` | `$(B)/sigdb2.bin` | the C++ CLI's database (not the asm's format) |
| `READABILITY_BASE` | `tests/readability/npm.jsonl.xz` | the readability baseline: the measures of the npm corpus's texts |
| `READABILITY_PROVEN` | `tests/readability/proven.txt` | the changes proven right `make readability` accepts, each with its expectation |
| `REVIEW_CORPUS`, `REVIEW_BASE`, `REVIEW_PROVEN` | `corpus-review/all_hex.txt` (`tools/review_corpus.py`), `tests/readability/review.jsonl.xz`, `tests/readability/review_proven.txt` | the second corpus of `make readability`: the contracts the manual review read |
| `EXPECT` | `tests/readability/expect/*.txt` | the expectations `make readability` checks on both sets of texts |
| `TEST_ARGS`, `BENCH_ARGS` | | passed to the doctest binary, to `bench.py` |
| `EXTRA_CXXFLAGS`, `EXTRA_LDFLAGS` | | experiments only |

## The flags

Always (the user's rule): `-std=gnu++23 -march=native -mtune=native -Ofast
-flto -fmerge-all-constants -fweb`, `-flto=auto` at the link (the links'
recipes start with `+` so that LTO shares make's job slots: `make -n` still
runs them); `-Wall -Wextra` for our code (ragel's output also
`-Wno-implicit-fallthrough`; third-party code gets none of our warnings).
Every object is `-fPIC`: the python module is a shared object made of the
library's objects, and at the link LTO turns the CLI's code into PIE code.
`NDEBUG` is not defined: `assert` stays on. The module exports `PyInit_*`
only (a version script), so LTO internalizes everything else.
`pancxx --version` shows the build (`src/version.hpp`:
`panoramix::build_info()`; the Makefile writes `$(B)/obj/build_info.h`).

A change of the flags (the variant, `EXTRA_*`, `validate/Makefile.inc`)
rebuilds the objects concerned: the stamps `$(B)/obj/flags.*`,
`$(B)/obj/ldflags`; the member lists `$(B)/obj/*.list` rebuild an archive or
the test binary when a source disappears.

## Adding a module: no edit of the Makefile

- **C++**: `src/NAME.cpp` (+ `NAME.hpp`) is in the library: everything in
  `src/` is, but `main.cpp` (the CLI) and `pymod.cpp` (the module,
  compiled with `-DPAN_PYMODULE=panoramix_cxx`). POSIX-only
  code: `NAME_posix.cpp`; the MinGW port's: `NAME_win32.cpp`.
- **Ragel**: `src/NAME.rl` -> `ragel -G2` -> `$(B)/gen/src/NAME.cpp`,
  compiled with `-Isrc` (it includes `"NAME.hpp"`); `#line`s point to the
  `.rl`. A fragment only included by other machines: `NAME.rlh` (every `.rl`
  is regenerated when a `.rlh` changes).
- **Assembly**: `src/NAME.S`, GNU as through the C preprocessor;
  position-independent (RIP-relative: `-Wl,-z,text` rejects text
  relocations).
- **Tests**: `tests/NAME_test.cpp`, `#include <doctest/doctest.h>`
  (`tests/main_test.cpp` holds doctest's `main`); include paths `-Isrc -I.`
  and validate's. `tests/NAME.py`: run by `make check` with `$(B)` as
  `argv[1]`.
- **Validation**: `validate/NAME.cpp` / `.rl` -> `libvalidate.a`; a tool is
  `validate/NAME_main.cpp` or listed in `VALIDATE_TOOLS` -> `$(B)/NAME`.
  evmone's sources and flags: `validate/Makefile.inc`.
- **Third-party code**: `third_party/NAME` (a tag at least two weeks old, a
  NOTICE); its `include/` is on every include path (`-isystem`).
- **System libraries**: `LDLIBS` in the Makefile (today `-llzma`): ask.

## PGO (`make pgo`)

1. the release CLI and `$(SIGDB)` (`make sigdb`); the old `.gcda` deleted;
2. `VARIANT=pgo-gen`: `-fprofile-generate -fprofile-update=prefer-atomic`,
   the instrumented `$(B)/pgo/pancxx`;
3. the training: `tools/corpus.py --train` over `$(CORPUS)`, `$(JOBS)` at a
   time (`PANORAMIX_TIMEOUT=0`): each object's `.gcda` lands next to it;
4. `VARIANT=pgo-use`: `-fprofile-use -fprofile-partial-training`, the same
   object paths (`$(B)/pgo/obj/`): `$(B)/pgo/pancxx`, the modules.

A source changed between 2 and 4 only loses its profile (a warning).

## The scripts (`tools/`, python3)

- `corpus.py [LIST|DIR|X.hex...] [--cli P] [-j N] [--threads T] [--out DIR]
  [--json F] [--limit N] [--kill-after S] [--train] [-- CLI ARGS]`:
  `CLI decompile X --no-color` for each contract, N at a time, with
  `PANORAMIX_TIMEOUT=0` and `PANORAMIX_SIGDB` (`--sigdb`, default
  `$(B)/sigdb2.bin`): a line per contract, then the counts (ok, failed,
  crashed, timeouts), the CPU time (total, median, p90, p99, max), the peak
  RSS, the slowest, the failures. Exit 1 when one is not ok.
- `bench.py [LIST...] [--runs R] [-j N] [--limit N] [--bin LABEL=PATH[:DB]]`:
  `$(B)/pancxx`, `$(B)/pgo/pancxx` on the same contracts (one
  thread each, turns rotated): total CPU, median and percentiles per
  contract, peak RSS, the ratios to the first binary.

Try them on a few contracts first (`--limit 20`): the whole corpus is long.

## The readability check (`make readability`)

The execution checks prove that a text does what the bytecode does. They
can't see a text get harder to read: a revert string printed as raw memory
again, a copy back to a loop, a value written out in full where a name was.
`make readability` is the automatic form of what the manual review looked
for (`corpus/review/`). It decompiles `$(CORPUS)` with `$(B)/pancxx` into
`$(B)/readability/texts/`, measures each function of each text
(`tools/readability.py`, whose docstring lists the rules), and compares the
measures with the baseline `$(READABILITY_BASE)`, committed in the
repository. It fails on a regression that `$(READABILITY_PROVEN)` doesn't
accept, and writes:

- `$(B)/readability/report.md`: the regressions by rule, the totals before
  and after, the texts with the most;
- `$(B)/readability/regressions.jsonl`: one per line (`name`, `function`,
  `rule`, `old`, `new`, `allowed`).

```
make readability CORPUS=corpus-npm/all_hex.txt
```

The baseline is keyed by the `.hex` files' names: `CORPUS` must name the
files of `tools/fetch_corpus.sh corpus-npm` (in any directory). Another
corpus needs its own baseline (`READABILITY_BASE=...`).

It checks a second corpus the same way: `$(REVIEW_CORPUS)`, the contracts
the manual review read (`tests/readability/review.txt`: an id of
`corpus/review/contracts.jsonl` and its build), taken from the repository's
own compiled corpus as `corpus-review/ID.hex` by `tools/review_corpus.py`
(made when missing; nothing fetched), against `$(REVIEW_BASE)`
(`tests/readability/review.jsonl.xz`) and `$(REVIEW_PROVEN)`
(`tests/readability/review_proven.txt`); its report is
`$(B)/readability/review.md`. It holds the 390 contracts of the review's
second tranche (`corpus/review/t02/`) and the 490 of its third
(`corpus/review/t03/`: the largest of the list not in it before); a tranche
reviewed later adds its own.

A function of the new text is compared with the same function of the old
one (the same name; overloads paired by their parameters' types). A
regression is:

- a revert string, called function, event, custom error or decoded form
  (`Array(len=...)`) that the old function showed and the new one doesn't,
  unless the text shows it elsewhere (moved to a call site, into a helper's
  def - a string, call, event or error only: a decoded form is a kind, and
  the `Array` another function gained is not the one a function lost), or
  the function shows instead the selector the signature database gives that
  name (`compare --sigdb`: a name the printer withdrew, the data passed
  can't hold its params) or the name of a selector it showed (a baseline
  that is the best of several builds holds both: one text showed the name,
  another the selector), or it calls a precompile without a function once
  more (a precompile has none: a name its call had isn't lost); a cast
  heading revert data (`revert with uint128(caller >> 32) | 0x1de45ad1...`,
  the selector packed with an argument) is no custom error's name;
- a count past its tolerance: raw memory in reverts, returns, call
  arguments, call targets and event data; free-pointer differences left
  unfolded; storage keys hashed from raw memory; arguments split in byte
  slices; copies left as loops; `while True` loops, loop labels, rotated
  loops; GAS reads nothing uses; lines over 240 characters or with four
  rounded lengths; a product's check written out, the product divided
  back (`mul_guard`); a function of `def SafeMath:` that fails where a is 0
  (`half_mul`); a variable read that no line sets (`unset_name`: the text is
  wrong there); the high word of a product taken by hand (`high_word`);
  a sum a comparison is a factor in (`flag_sum`);
  raw memory writes; the nesting; the size; the paths cut
  (`cut`: the abort lines and the tests whose other side falls through to
  one far below - as many whether a cut path ends with its own abort or
  falls through to one - and `silent`: those tests alone). A line's
  nesting is its statement's (a wrapped statement's lines are no deeper
  than the statement), and the mean nesting counts only when the summed
  nesting grew too (a mean that rose because shallow lines left the text
  is no regression). The `while True` loops are counted with the rotated
  loops and the labelled jumps, the three prints of a loop whose exit is no
  plain test at its head: one that was rotated or left by a labelled jump
  and is now `while True` is no regression; a loop with a plain test that
  becomes `while True` is one, and so is a loop that becomes rotated or
  labelled. The long lines and the lines of four rounded lengths are
  counted with the copies left as loops: a loop that copied a buffer word
  by word and is now the one write of what the buffer holds (long because
  it shows the content) is no regression; a long line more with the loops
  as they were is one. They are counted with the raw memory forms too
  (`raw_revert`, `raw_return`, `raw_args`, `raw_fn`, `raw_log`, `ptr_diff2`):
  a call's data decoded prints what `mem[p len n]` stood for, the
  arguments of a 14-word call on one line; the long lines are no regression
  where the function's long lines, copies left as loops and raw forms
  together did not grow. A GAS read printed inside an expression
  (`inline_gas`) is counted with the raw forms too: the read a raw revert's
  buffer held is the decoded revert's operand, printed in the line that
  reads it (`revert with 0x2882569d, gas_remaining << 224`). A call whose
  function prints as a memory slice (`raw_fn`) is counted with the calls'
  raw arguments (`raw_args`): a call's data printed as raw memory is its
  function when it is the four bytes of a selector, its arguments
  otherwise - `args mem[p len q - p']` whose length now reads 4 is
  `a.mem[p len 4]`. A free pointer difference (`ptr_diff2`) is counted
  with the hashes of raw memory (`raw_stor`): a hash whose data is now read
  as its parts prints the difference its raw length held, which the
  pattern doesn't see there - `sha3(mem[p + 32 len -p + u - 32])` is
  `sha3(128, ..., mem[p + 192 len 32 * n - p + t - 160], ...)`. A hash of
  raw memory (`raw_stor`, round 10) and a call's arguments of raw memory
  (`raw_args`, round 11) are each counted with the references to raw
  memory (`mem_refs`): a word of memory a name held - for a key, `_5 =
  mem[0]` then `transient[sha3(_5, 0)]`; for a call's argument and a write
  of the call's buffer, `_115 = mem[p + 36]` then `args _115, _223` - is
  read in the line itself once the walk knows the word, or knows the write
  dead: the name's line gone, a hash or an args line of raw memory more
  for references fewer is no regression; one more with as many references
  is; an event's data (`raw_log`) and the top bytes of a word (`slice_check3`)
  likewise, since round 12. A string the new text
  shows within a longer one (`'contract.addressrocketVault'`, the bytes a
  hash is made of) isn't lost with the write that held it alone. A count
  kept with others is a regression only when its own count grew too: a raw
  revert more is one of the raw reverts, not also one of the `Error(...)`
  reverts counted with them.

What to do with one:

1. Fix it in the decompiler. A change that makes a text less readable is a
   regression even when it is exact. There is no list of regressions left
   to fix: `make readability` fails until they are.
2. When the change is proven right - the old form was readable only
   because it was wrong, or it showed a path the code never runs (a revert
   behind a condition the bytecode makes false, a dead branch) - write the
   expectation that tests the new text in `tests/readability/expect/`,
   the proof as the comment above it. For a `lost_` rule (an item no
   longer shown: a dead path, a misread), a `lacks PATTERN` line on the
   function whose pattern finds each item lost (a string as it is or
   quoted as the text prints it: `''` finds the empty string) is enough:
   the regression is accepted without an allow line (`tools/readability.py
   dead_path`), and `make readability` fails where a text shows the item
   again (`expect`). For a count, also a line `NAME FUNCTION RULE MOST  #
   proof` of `tests/readability/proven.txt` (`review_proven.txt` for the
   review corpus; the first three are shell patterns, MOST the most the
   count may reach) with a `has`, `least:N` or `most:N` expectation on the
   function pinning the form. A proven line without its expectation
   accepts nothing (`tools/readability.py proof_of`; `make readability`
   passes the expect files to `compare --expect`). The allow lists are
   meant to be empty: a line there is a count left to fix in the
   decompiler where it can be.
3. When the tool counts something that isn't a loss, fix the tool and add
   the case to its selftest (`python3 tools/readability.py selftest`, run
   by `make check` through `tests/readability_selftest.py`). Rules are about
   the printed text, never about a language or a compiler.

`make readability` lists the proven lines no change needs any more and
those whose count can go down; `python3 tools/readability.py compare
tests/readability/npm.jsonl.xz build/readability/texts --allow
tests/readability/proven.txt --expect tests/readability/expect/*.txt
--prune` rewrites the file so (when the comparison passes).

After a change that makes texts more readable, move the baseline forward:
`make readability`, read its report, then `make readability-baseline`, and
commit the baseline with the change. The baseline is a ratchet: for each
function it keeps the best of what it held and of the new text - each count
its least, each string, call, event, error and form shown in either
(`tools/readability.py best`). The baseline is never edited by hand nor by
a script that drops what a function showed or raises a count: a regression
is fixed, or proven right with its expectation; it never gets into the
baseline. (Round 5 broke that rule: its merges dropped items from the
baselines; `tests/readability/*.jsonl.xz` were rebuilt as the best of every
baseline committed since round 4's, so those regressions show again.)
The baseline was made from the texts of three builds (the build before
round 2's fixes, round 2's, round 3's) and moved forward since (round 4's):
what any of them showed is what the texts must show. After a change of the
tool's measures or of the counts it keeps together (`COMBINED`: `best`
keeps their least sum), it is made again from those texts with the new
tool.

### A fix's gain kept: pattern rules and expectations

A change that makes texts more readable adds what keeps its gain from
being lost by a later change unseen, in one of two forms (or a unit test,
below):

- **a pattern rule** (`PATTERN_RULES` in `tools/readability.py`): a count of
  the lines that match a regular expression, in the functions or in `def
  storage`, compared function by function like the other counts - the form
  the change made rarer (`storE7BF`-like names of hashed slots, `b ^ ((a ^
  b) * c)` selects...). The entry carries a line it counts and a line it
  doesn't, which the selftest checks. A rule listed in `EACH` counts every
  match in a line, not the lines (`mem_refs`, round 8: each `mem[...]` a
  function's text prints - the references to raw memory, the count the
  user's bytecode was given for). A baseline compares a rule only once
  it has measured it: its first line lists the pattern rules it measured,
  and the next `make readability-baseline` measures a new rule from the
  build's texts, so the counts the change reached become the ratchet. A
  rule counted with others (`COMBINED`: `mem_refs` with the long lines and
  the rounded lengths - a reference to raw memory fewer for a line made
  long) is first measured on the texts of the build before the change -
  `python3 tools/readability.py texts OLD_BUILD/pancxx build/sigdb2.bin
  corpus-npm/all_hex.txt DIR`, then `python3 tools/readability.py best
  tests/readability/npm.jsonl.xz tests/readability/npm.jsonl.xz DIR` (and
  the review corpus the same) - so that the comparison sees what the
  change traded: the baseline still holds the least of every count it had;
- **an expectation** (`tests/readability/expect/*.txt`, checked by `make
  readability` on the texts it decompiled, `tools/readability.py expect`):
  what one function of one text must show or must not - lines `NAME
  FUNCTION OP PATTERN`, with the comment lines before each saying why (the
  finding it pins). NAME is a text of either corpus (`c00699`, an npm
  name), FUNCTION a shell pattern of its defs' names (`storage` for `def
  storage`, `*` for all), OP `has` (a line matches), `lacks` (none does),
  `most:N` or `least:N` (lines that match), PATTERN a regular expression -
  the rest of the line - searched in each line of those defs, stripped of
  its indentation.

A bug of behaviour gets an execution test instead: `tests/corpus_exec/
*.txt`, run by `make check` (`tests/corpus_exec.py`), lines `ID CHECK
[ARGS...]` with the comment lines before each saying why. ID is a contract
of `corpus/review/contracts.jsonl`, taken from the repository's compiled
corpus and decompiled by the build; CHECK is `decompile` (it decompiles:
status 0, a text with defs), `text ARGS` (`text_check run ARGS` on its text,
with its JSON's side information and the signature database: no call
different, no line unparsed, no call `exhausted` - the text ran out of its
limits where the EVM ended, a loop that never ends where the contract
returns) or `stage ARGS` (`stagecheck ARGS`: no call different, no bug). A
case with the seed and the calls that showed the bug (`c00902 text --seed 1
--per-selector 64`) fails if it comes back. An ARGS word `pancxx:--option`
goes to the decompilation of the case, not to the check (`c00144 text
pancxx:--exact-memory --seed 3 ...`): `--exact-memory` is the memory model
without the assumption that a storage word in a memory position is below 2^64
(a length of 2^251 or more makes 32 * length + 160 wrap, and the default
texts, which forward the length written at mem[128], loop where the
contract returns: tests/corpus_exec/28_exact_memory.txt). It costs the
readable forms of the array copies (`Array(len=stor.length, ...)`: 994
regressions in the 84 review texts that have them): the default keeps the
assumption.

## Sanitizers and the optimized builds

ASan and UBSan are only in `VARIANT=debug`. The optimized builds (release, the
PGO instrumented build `pgo-gen`, its training run, the PGO build `pgo-use`)
never use them: the Makefile stops with an error if `-fsanitize` appears in
their flags (`EXTRA_CXXFLAGS`/`EXTRA_LDFLAGS` included).

## The core and the stages

Every directory `src/<dir>/` is compiled into the library (`*.cpp`, `*.rl`
through `ragel -G2`, `*.S`; the other platform's `*_posix`/`*_win32` files
left out). The op table is generated: `tools/gen_ops.py` reads
`spec/evm.def` and `spec/ops.def` and writes
`$(B)/gen/src/core/ops_gen.hpp` (included as `core/ops.hpp`); every object
waits for it. The library links GMP (`-lgmpxx -lgmp`).

The storage analysis' table of the hashes compilers write as numbers
(keccak of the first 4096 slots, of the first 16 keys of the first 64
mappings, solidity's and vyper's orders) is made at the build:
`tools/gen_storage_htab.cpp`, compiled with `$(HOSTCXX)` (the build
machine's compiler: it runs during the build, even for a cross build) and
exec's keccak, writes `$(B)/gen/src/storage/htab_gen.hpp` - not computed by
every process at its first storage constant (~15 ms).

