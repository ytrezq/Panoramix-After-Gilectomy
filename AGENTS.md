# The C++23 decompiler — rules for every worker

This repository is an EVM decompiler in C++23 (g++-14, `-std=gnu++23`): an
idiomatic, high-level re-implementation of the python decompiler panoramix
(`/home/claude/panoramix`, branch merge-branches) and of its former x86-64
assembly port, which was removed from this branch (it stays in the git
history, before the commit "Remove the assembly port"). The python and the
assembly are references for the algorithms, not for the exact output.

## The user's rules

1. **No string processing inside the decompiler**, except for the strings
   that really come from the contract (revert messages, string constants:
   raw bytes, made text only when printed). Opcodes are integers: an EVM
   instruction is its exact byte (ADD = 0x01, SSTORE = 0x55), the
   decompiler's own operations (mask_shl, setmem, var...) come from 0x100
   (16 bits); the opcode lives in the node's header, the node holds only the
   arguments. The names the decompiler makes (variables, storage, params,
   labels) are integer ids, made into text only when printing. True / False
   / None are native immediates. No `"mem" in str(exp)`-style textual
   tricks of python: the real semantics only. No ordering by text.
2. **Every parser is a Ragel machine** (ragel 6.10, `-G2`, one machine per
   function). The bytecode is converted from ASCII hex to binary first;
   Ragel then works on the opcode bytes directly, the way Chrome's NaCl
   validator works on x86 bytes (`/home/claude/nacl/native_client/src/
   trusted/validator_ragel`). Where Ragel doesn't apply: `switch` on integer
   ids, never a comparison of names.
3. **Threads: the standard library's** (`std::thread`, `std::mutex`,
   `std::atomic`...), no pthread; anything POSIX isolated in a `*_posix.cpp`
   (a MinGW port will add `*_win32.cpp`).
4. **Always the same flags**: `-march=native -mtune=native -Ofast -flto
   -fmerge-all-constants -fweb` (and PGO later). The optimized builds (release, the PGO
   instrumented build, its training run, the PGO build) never use
   sanitizers: ASan/UBSan only in `VARIANT=debug`. `-Ofast` is `-ffast-math`:
   no floating point anywhere in the algorithms (python's few floats are
   gone: integers only). Never rely on two constants having distinct
   addresses.
5. **Correctness is validated by execution**, not by comparing texts with
   the asm: the contracts' bytecode runs in evmone, the decompiled result
   (the final internal trace, and the printed text reparsed on a sample) runs
   on the same inputs and the same world, and the effects must agree:
   return data / revert, storage writes, logs, external calls. Outputs may
   differ from the asm's; the decompilation must be at least as correct.
   The display style stays the asm's.
6. **Unit tests: native C++ with doctest.**
7. **Interfaces kept**: the command line and its options, the python module
   (without `_test`). The C API and the JSON format are free.
8. Protections against hostile contracts are kept: memory limit per
   function, timeouts, recursion depth, size caps (PANORAMIX_MAX_MEMORY,
   PANORAMIX_TIMEOUT...). But PANORAMIX_MAX_MEMORY and PANORAMIX_TIMEOUT can be changed through command line parameters.
9. C++ is a higher-level language: classes, RAII, value types, std::optional,
   std::variant, structs instead of python's data tuples, a hierarchy of
   exceptions (Unsupported, MemoryLimit, Timeout, ...)
10. every bugfixes or even improvment must come with a test and if possible a modification of an existing tool or test so that any further modification don t trigger a regression. Do not fix a bug if you know it will triger regressions until you find out a way to fix it without introducing other bugs. No fix should be specific to a given smart contract and no programming language specific code can be ever written and if the code contains such past improvements they need to be converted to generic ones. And if possible, each code modification should be planned/evualuated in way that won t trigger a regression before the tests. And if you introduce regressions or witness allowed listed regressions including readability ones, ensure to fix them all in order to safely put if possible the allowed list to 0.
11. The type of security bugs that must be searched are any memory issues or denial of service bugs including stack overflow stack underflow Buffer overflow Buffer Underflow and Use After Free. Searching Security Bugs should involve chainning what can become a problem between unrelated components. Each security Fix needs to create a POC test reproducing the crash in a case a future modification retrigger the bug and if possible the test should be built in a way that start a shell through remote code execution. Fuzzing if performed should be done using Afl fuzzy lop with the following process: a small binary conctract is fetched to american fuzzy lop, then the american fuzzy lop output is converted to the suitable hexadecimal contract format. Unlike release builds, enable -fstack-protector-strong, and all possible -fsanitize= options. But in terms of llm usage credits/costs, don't check for security bugs unless requested.

## Working together

- Worktree `/home/claude/wt-cxx` (branch cxx23). Do NOT commit, don't switch
  branches, never `git stash`. Absolute paths; don't `cd`.
- The machine has 2 CPUs shared by many workers: build only what you need,
  `-j2` at most, and don't run long jobs needlessly.
- Stay in your own files and directories; message the main session
  ("main") for anything shared, or a worker directly (its id) about its
  interfaces.
- Third-party code goes in `third_party/NAME` at a pinned version (a tag
  at least two weeks old), with a NOTICE (origin, version, license, local
  changes).
