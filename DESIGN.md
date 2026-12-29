# The C++23 decompiler - design notes

This repository is an EVM decompiler in C++23 (g++-14, `-std=gnu++23`): an
idiomatic, high-level re-implementation of the former x86-64 assembly
decompiler of this repository (removed from this branch, in the git history),
itself a port of the python decompiler panoramix. It prints a contract's
functions in panoramix's language, in the asm's display style: the command
line `pancxx` and the python module `panoramix_cxx`.

## What it is

A re-implementation, not a transliteration: the asm and python are
references for the algorithms - what to find, in which order, with which
caps - and for the display, not for the exact output. What python did with
text is done on the structure (an operation is an integer in a node's
header, "reads memory" a bit of its hash, a pattern a `switch`, a sort the
structural order); where its algorithms were quadratic or unsound they
were replaced (forward and backward walks instead of a rewrite of the
trace per variable, sums compared as integers only under a proven no-wrap
condition, induction variables proven), and its rewrites that execution
doesn't confirm are off.

The user's rules, binding here, are `AGENTS.md`'s: no string processing
but the contract's own strings (opcodes, names, flags are integers;
True/False/None immediates; nothing ordered by text); every parser a Ragel
machine (6.10, `-G2`), the bytecode decoded over its opcode bytes as NaCl's
validator decodes x86, `switch` on integer ids elsewhere; the standard
library's threads, POSIX only in `*_posix.cpp`; always the same flags
(`-march=native -mtune=native -Ofast -flto -fmerge-all-constants -fweb`,
PGO on top), sanitizers only in the debug build, no floating point, no
reliance on distinct addresses of constants; correctness by execution;
doctest; the command line and the python module kept (without `_test`),
the C API and the JSON free; the protections against hostile contracts
kept; high-level C++ (RAII, value types, `std::optional`, `std::variant`,
structs instead of tuples, an exception hierarchy).

Validated by execution: the bytecode runs in evmone, the decompiler's
result in this project's own interpreters, on the same calls against the
same world, and the effects must agree - return data or revert, storage
written, logs, external calls and creations. The result is every stage's
trace, from the VM's raw trace to the folded ast (the trace machine,
`src/exec/`), and the printed text, parsed back (`validate/text_*`). A
difference is the bug of the first stage that shows it; an exhausted
budget, a path the VM left unfinished or a construct a machine can't run
makes a call inconclusive, never "the same". The asm's texts are a
reference for readability only.

A main session wrote the core, the shared files (`src/core/`,
`spec/ops.def`, the Makefile) and the integration; about twenty workers
wrote the rest, each owning a directory: the twelve lots the comments
name, the evmone harness, the typed calldata, the text parser and
interpreter, the signature database, the front ends, the build.

| lot | directory | |
|---|---|---|
| 1 | `src/evm/` | the decoder |
| 2 | `src/algebra/` construct, eval, masks, linear | normal forms, concrete evaluation |
| 3 | `src/algebra/` ranges, compare, facts | ranges, decisions, path facts |
| 4 | `src/mem/` | the memory model |
| 5 | `src/vm/` | the symbolic VM, discovery, recursive internal functions |
| 6 | `src/loops/` | whiles, loop summaries, induction, loop rewrites |
| 7 | `src/simplify/` | the simplifier, the effect summaries |
| 8 | `src/analysis/` | the function traits, SafeMath |
| 9 | `src/storage/` | the storage analysis |
| 10 | `src/output/` | the folder, the printer, the JSON, --explain |
| 11 | `src/exec/`, `validate/stage_check*` | the trace machine, stagecheck |
| 12 | `src/driver/` | the pipeline, the jobs, the limits |

Dependencies: GMP and gmpxx, liblzma (the signature dump), python3's
headers (the module); g++-14, GNU make, ragel 6.10 and python3 to build.
Vendored in `third_party/` at pinned versions, each with a NOTICE (origin,
version, license, local changes): doctest v2.5.3; evmone v0.24.0 with the
evmc of its tree (ABI 19) and intx v0.15.0, for the validation only (never
in `pancxx` or the module; one local change, `EVMONE_FIXED_GAS`: GAS
pushes what the validation's Session says, the gas left the trace machine
and the text's interpreter read too); sha256-simd (commit
df94ecd9, the repository's only one),
whose Go assembly `src/sha256_*.S` translates into GNU as - nothing of it
is compiled.

## Layout

Paths relative to the repository's root.

    AGENTS.md, BUILD.md, DESIGN.md  the user's rules; the build; this file
    Makefile, .gitignore    the build (every source found by a glob); build*/ ignored
    spec/evm.def            the EVM's instructions (the asm's): immediate, stack words, fork
    spec/ops.def            every operation of the IR: number, name, arity, sort, properties

    src/decompile.hpp       the library's interface: decompile(), Decompilation, the log
    src/main.cpp, cli.hpp, cli.rl  pancxx: panasm's commands and options (Ragel readings)
    src/pymod.cpp           the python module, compiled as panoramix_cxx
    src/hex.hpp, hex.rl     hex text into bytes, the first thing done to any bytecode; escapes
    src/fetch.hpp, fetch.rl an address's code from a node (web3's provider, JSON-RPC)
    src/net.hpp, net_posix.cpp, io.hpp, io_posix.cpp  sockets; files, streams, signals
    src/log.cpp, version.hpp, version.cpp  the log lines; the version and build flags
    src/sigdb.hpp, sigdb.cpp, sigdb_impl.hpp  the signature database: format, build, lookups
    src/sigdb_dump.rl, sigdb_type.rl  the dump's JSON lines; ABI type texts (Ragel)
    src/sigdb_posix.cpp     the mapping, the cache directory, the write-then-rename
    src/sha256.hpp, sha256.cpp  SHA-256: the block function chosen by cpuid, generic code
    src/sha256_{shani,avx2,avx,ssse3}.S, sha256_asm.h  sha256-simd's blocks in GNU as

    src/core/               the core (main's), namespace pan
      base.hpp, smallvec.hpp, sync.hpp  integer aliases, hints; SmallVec, Tri; SpinLock
      ops.hpp               Op, OpInfo, info(), has(), op_name() (over ops_gen.hpp)
      value.hpp, node.hpp   Value, NodeHeader, the kinds, NameKind; payloads, content hashes
      context.hpp, context.cpp  Arena, chunk pool, HashCons, PcMap, Context, mk*, Importer
      memo.hpp              Memo, MemoSet, Key2/Key3, MemCharge, ModuleState
      budget.hpp, budget.cpp, env.rl  limits, the environment (Ragel), Budget, check_stack
      errors.hpp            the exception hierarchy
      evmint.hpp, evmint.cpp  EvmInt (python's ints on gmpxx), Word256 (EVM words)
      intops.hpp, value_int.cpp  python's arithmetic on int Values; ints to and from Values
      order.hpp, order.cpp  compare(), StructuralLess
      dump.hpp, dump.cpp, sexpr.rl  S-expressions: dump(), dump_trace(), parse_sexpr()
      platform.hpp, platform_posix.cpp  threads, stacks, clock, memory, mappings, fork
      watchdog.hpp, watchdog.cpp, jobs.hpp, jobs.cpp  the watchdog; parallel_for
      contract.hpp          ContractShared, ParamInfo, EntryCondition, FunctionInfo...

    src/evm/                lot 1, the decoder
      decoder.hpp, decoder.cpp  Bitset, Insn, BlockEnd, Idiom, CodeMap, analyse(), metadata()
      analysis.rl           the linear pass: the CodeMap
      listing.rl, exec_ref.rl  every instruction in order; a block through a callback
      metadata.rl, classes.rl  the CBOR metadata tail; (tests) the class of each opcode
      text.cpp              disasm and decode: panasm's texts

    src/algebra/            lots 2 and 3, namespace pan::alg
      construct.hpp, construct.cpp  the normal-form constructors, apply(), normalize()
      eval.hpp, eval.cpp    eval_op() (the word operations), eval_const(), Evaluator
      masks.*, linear.*     MaskShl, mask constants, bit bounds; the linear form of sums
      ranges.*, compare.*   intervals of words (Range, Top); decisions (Tri), eval_bool
      facts.hpp, facts.cpp  path facts: a persistent list

    src/mem/memory.hpp, memory.cpp  lot 4: widths, ranges, MemState, fill, splits

    src/vm/                 lot 5, namespace pan::vm
      vm.hpp, vm.cpp, entry.hpp  the raw trace's format; discover(), run_function()
      vm_impl.hpp           Node, Link, End, LoopVar, CallMerge, Vm
      vm_exec.rl            the exec machine with the VM's handlers
      vm_core.cpp, vm_rounds.cpp  a node's run, handlers, effects; the rounds, make_trace
      flow.hpp, flow.cpp    the code's blocks and joins, what schedules the arms joined
      discover.cpp          the dispatcher's run: selector tests, entry conditions

    src/loops/              lot 6, namespace pan::loops
      loops.hpp, internal.hpp, util.cpp  make_whiles(), Induction, LoopSummary; helpers
      whiles.cpp, analysis.cpp, rewrite.cpp  whiles; summaries, inductions; the rewrites

    src/simplify/           lot 7, namespace pan::simplify
      simplify.hpp, internal.hpp  simplify_exp(), simplify_trace(), the passes; helpers
      effects.hpp, effects.cpp  EffectSummary, summary(), affects(), independent()
      simplify.cpp          the driver: rounds, final passes, compaction
      exp.cpp, lines.cpp    simplify_exp's local rules; the line-level rules
      vars.cpp, mems.cpp, conds.cpp  cleanup_vars; cleanup_mems; cleanup_conds, min_ifs
      bounds.{hpp,cpp}      the least values of a function (docs/alloc-floor.md)
      array_fills.{hpp,cpp}  the arrays a loop fills, one element at each turn
      shared.cpp            a call, a log two paths share, printed in each
      internals.hpp, internals.cpp  what every call of an internal function has
      checked_words.cpp, copies.cpp  words checked first; reads in copies of a length no number
      passes.cpp            the other passes of python's _simplify_trace
      products.cpp          512-bit products divided by hand, the numbers they are (r12)

    src/analysis/           lot 8
      traits.hpp, traits.cpp  params, payable, read_only, const, getter
      safemath.hpp, safemath.cpp  SafeMathTable; checked arithmetic made SAFEMATH calls

    src/storage/            lot 9
      storage.hpp, internal.hpp  StorageType, StorageVar, StorageLayout; Access...
      analyse.cpp, paths.cpp  the analysis, the rewrite; slot paths, hashes as numbers
      types.cpp, forms.cpp  types and packed variables; the printed forms
      check.*, regroup.*, getters.*  forms checked; split stores regrouped; getters
      names.hpp, names.rl   whether a getter's name names its variable (Ragel)
      semantics.cpp         locate(): the forms on concrete values

    src/output/             lot 10, namespace pan::output
      output.hpp, print.hpp the entries; Out, names, Printer
      fold.hpp, fold.cpp, ast.cpp  the folder; make_ast, ast_stage
      ast_passes.cpp        the ast's own passes; the text's view
      text_forms.hpp, text_forms.cpp  what a text will show, counted: the better of two
      repeats.cpp           what the ast writes out again and again, named (r12)
      selects.cpp           a sum a flag steers, the choice it is (r12)
      exp.cpp, lines.cpp, names.cpp  expressions; lines and loops; names from the ids
      contract.cpp, json.cpp, text.cpp, output.cpp  the contract's text; JSON; numbers
      objects.cpp, bases.cpp, pointers.cpp  memory's objects as variables; their places, their pointers named
      escape.rl             text from outside made printable (Ragel)

    src/exec/               lot 11: machine.hpp, machine.cpp (the trace machine), keccak.cpp

    src/driver/             lot 12, namespace pan::driver
      pipeline.hpp, internal.hpp  Stage, ContractResult, run_pipeline(); Run, messages
      pipeline.cpp          the run: discovery, jobs, waves, contract phase
      decompile.cpp, api.cpp  decompile(): thread, context, limits, outputs; the interface

    validate/               the validation by execution, namespace validate
      Makefile.inc          evmone's sources and flags, the tools
      world.*, session.*, precompiles.cpp  the world; a call against it; precompiles
      effects.*, evm_runner.*  Effects and compare(); evmone over a Session
      calls.*, probe.cpp, scan.*  the planned calls; selectors by probing; scans (Ragel)
      abi_encode.*          typed calldata from the database (AbiEncoder)
      evmrun.cpp            evmrun: a bytecode's calls in evmone
      stage_check.*, stagecheck_main.cpp  check_contract(), SessionHost; stagecheck
      text_lexer.*, text_lines.hpp, text_parser.*, text_ast.hpp  the text parsed (Ragel)
      text_interp.*, text_check.*, text_check_main.cpp  the text run; text_check

    tests/                  doctest suites and black-box tests
      main_test.cpp core_test.cpp evm_decoder_test.cpp evm_dfa_proof.py ranges_test.cpp
      algebra_a_construct_test.cpp algebra_a_eval_test.cpp mem_model_test.cpp
      mem_corpus_test.cpp vm_basic_test.cpp vm_corpus_test.cpp output_print_test.cpp
      loops_{whiles,analysis,rewrite,fuzz,corpus}_test.cpp storage_{forms,analysis,corpus}_test.cpp
      simplify_{exp,trace,dump,scratch}_test.cpp traits_basic_test.cpp safemath_basic_test.cpp
      exec_machine_test.cpp stagecheck_session_test.cpp driver_pipeline_test.cpp
      sigdb_test.cpp sha256_test.cpp cli_test.cpp hex_test.cpp fetch_test.cpp
      validate_{world,effects,runner,calls,abi}_test.cpp validate_test_util.hpp
      text_parser_test.cpp text_interp_test.cpp
      cli_surface.py pymod_surface.py driver_robustness.py driver_threads.py

    tools/
      gen_ops.py, gen_grammar.py  spec/*.def -> ops_gen.hpp; evm.def -> evm_grammar.rlh
      gen_storage_htab.cpp  the storage's hash table -> htab_gen.hpp
      corpus.py, bench.py   the CLI over a corpus (and PGO's training); the asm compared

    third_party/            each with its NOTICE and LICENSE
      doctest/ evmone/ evmc/ intx/  doctest v2.5.3; evmone v0.24.0, its evmc; intx v0.15.0
      sha256-simd/          the Go sources of src/sha256_*.S (not compiled)

    $(B)/gen/               generated (shared by a build's variants)
      src/core/ops_gen.hpp, src/evm/evm_grammar.rlh  the op table; the decoder's grammar
      src/**/*.cpp, validate/*.cpp  ragel -G2's output of each .rl
      tools/gen_storage_htab, src/storage/htab_gen.hpp  the generator; the hash table
    $(D)/obj/               objects and stamps (D: $(B), $(B)/debug, $(B)/pgo)

A build makes `libpanoramix_cxx.a`, `pancxx`, `panoramix_cxx<EXT_SUFFIX>`,
`pancxx_test`, `libvalidate.a`,
`libevmone.a`, `evmrun`, `stagecheck`, `text_check`, and `sigdb2.bin`
(`make sigdb`).

## Conventions

- **Values** (`core/value.hpp`) are one 64-bit word:

      ...1      a small signed int, 63 bits: v = i64(w) >> 1
      ...0000   a node pointer, 16-aligned; 0 is NIL ("no value", never None)
      ...010    an immediate: [15:3] ImmKind, [31:16] sub, [63:32] payload

  The immediates are Bool, None, Name(kind, id) and Leaf(op, n), an
  operation without operands whose n numbers a call's result
  (`Leaf(CALL_SUCCESS, 3)`) or a read equal to no other (each GAS read).
- **Nodes** (`core/node.hpp`): a 16-byte header {u16 kind, u16 op, u32
  size, u64 hash}, then the operands (EXPR), items (LIST, whose op says
  values or trace), limbs (BIGINT) or bytes (BYTES). The hash is
  content-based, the same in every context and run; its top byte holds the
  content flags (F_MEM F_MSIZE F_STORAGE F_STATE F_VAR F_CALLDATA F_LOOPCTL
  F_WRITES), the OR of the operands' and the op's: python's `"mem" in
  str(exp)`, a walk, is `v.has_flags(F_MEM)`.
- **Operations are integers** (`core/ops.hpp`): an EVM instruction is its
  byte (ADD 0x01, SSTORE 0x55) with the IR's operands (SHA3 takes byte
  expressions, a call's first operand is its id), the decompiler's ops are
  0x100-0x1ff. `info(op)` (O(1), any u16) gives the arity, the sort, the
  property bits (COMM, ASSOC, R_* reads, W_* writes, HALT, CONTROL,
  NUMBERED...) and the content flags derived from them, generated by
  `tools/gen_ops.py` from `spec/evm.def` and `spec/ops.def` (the build
  fails on an unknown name, a duplicate, a decompiler op below 0x100;
  numbers are never reused). Code dispatches with `switch (v.op())`;
  `op_name()` is for dumps and the printer, which keeps its own
  precedences (`OpInfo::prec` is 0).
- **Names are integer ids** (`NameKind`: TMP, LOOP, MSIZE_VAR, PRECOMPILE,
  PARAM, STORVAR, FUNC, FALLBACK, INTERNAL, LOOP_ID, SAFEMATH_PARAM), read
  as themselves (`ADD(Name(TMP, 3), 1)`), text only when printed. The
  contract's strings are BYTES nodes, the database's names raw bytes, both
  escaped when printed; no `std::regex`, nothing keyed or sorted by text.
- **Parsers are Ragel machines** (`src/X.rl` -> `$(B)/gen/src/X.cpp`): the
  decoder's, the environment's, the S-expressions, the command line, hex,
  a node's answers, the signature dump and its types, getters' names,
  escapes, the CBOR metadata; in `validate/` the scans, the tools'
  options, the printed text's lexer and parser.
- **Integers only**: PANORAMIX_TIMEOUT is read in thousandths, limits are
  integer nanoseconds, python's float `2 ** -k` prints as a division.
- **Determinism**: the output depends on the code and the database only -
  values ordered by `compare()`, never by pointer; memo tables never
  iterated for output; parallel results placed by index.
- **Errors** (`core/errors.hpp`):

      std::exception
      +-- Error                 the decompiler's: the stages catch them
      |   +-- Unsupported       an analysis can't: the stage degrades
      |   +-- InvalidInput      malformed input
      |   +-- InternalError     a broken invariant (a bug)
      |   +-- LimitExceeded
      |       +-- MemoryLimit   a function's memory (PANORAMIX_MAX_MEMORY)
      |       +-- DepthLimit    recursion too deep for the stack
      |       +-- SizeLimit     a structural cap (nodes, bytes, a shift)
      +-- Abort                 not an Error: `catch (const Error&)` lets it by
          +-- Timeout           the watchdog's

  A job catches Error, Abort and `std::bad_alloc` ("out of memory: the
  system gave no more"): its function becomes a problem, the others go on;
  what fails the contract phase fails the decompilation (`DecompileError`).
- **Threads**: the standard library's; the system is behind
  `core/platform.hpp`, `io.hpp`, `net.hpp`, `sigdb_impl.hpp`, implemented
  in `*_posix.cpp` (a MinGW port adds `*_win32.cpp`, the Makefile picking
  the platform's files).
- **Protections in the code**: `check_stack()` at the entry of every
  function recursing on the input, `poll()` in loops over nodes, lines and
  rounds, caps from `limits` (the asm's values) - the stages' rules; no
  tool checks them as the asm's `recursion.py` does.

## The core

**Contexts and arenas** (`core/context.hpp`). A Context is an Arena, a
HashCons table, a Budget, a PcMap, the contract's read-only
`ContractShared` and the modules' states; each function, the discovery,
each fold and the contract have their own. The current one is `cx()`, a
`thread_local` set by an RAII `ContextScope`; `mk(op, args...)` (arity
checked), `mk_list`, `mk_int*`, `mk_bytes` make nodes on it, and
`mk_like(orig, args)` returns `orig` when nothing changed, so a walk that
changes nothing returns the same Value (fixpoints and memos rely on it).
The arena bumps through 4 MiB chunks freed with the context, from a
process-wide pool (256 kept, 16 after a decompilation): 2 MiB-aligned
huge pages, reused without zeroing (`alloc()` zeroes, `alloc_raw()`'s
callers write all), each charged to the budget before it is mapped.

**Hash-consing.** Open addressing, a slot the node's pointer (48 bits) and
16 bits of its hash: every node goes through it, so `==` is structural
equality and a Value keys a memo. The global context is a frozen first
layer: `init()` interns the frequent big constants (2^k, 2^k - 1, -2^k
for k in 62, 63, 64, 128, 160, 192, 224, 255, 256), then nothing writes it
and every table looks it up first, lock-free.

**Imports and compaction.** Values never cross contexts by pointer: an
`Importer` rebuilds one on `cx()`, memoized by source word (a shared
subtree once). A job imports its FunctionInfo at its start (reading
immutable nodes, never another context's table) and its results into the
contract's context at its end, under a mutex, with no deadline.
`Context::compact(roots)` moves a context to a fresh arena - the roots
imported, each module state kept (`compact_prepare`) or dropped, the PcMap
re-keyed, the old arena put back on an exception; the simplifier compacts
between rounds past `compact_threshold()` (PANORAMIX_COMPACT_MIB, else
min(256 MiB, a quarter of the limit)).

**Memo tables** (`core/memo.hpp`): `ctx.state<T>()` makes a module's state
on first use, `clear_caches()` is python's; `Memo<K, V>`, open addressing
keyed by a Value or a `Key2`/`Key3` of raw words, never erased, is
charged to the context's budget. Per context: no locks.

**The budget** (`core/budget.hpp`) bounds a job's memory, stack and time.
Memory: a `CountingResource` (`std::pmr`) throws MemoryLimit before it
takes bytes past the limit - `resource()` for per-job containers,
`charge()` for chunks and tables. Stack: `attach_thread()` sets a mark at
the thread's stack low bound plus min(1 MiB, half the stack), and
`check_stack()` is one compare of the stack pointer with it (DepthLimit);
`poll()` is the same, for loops. Time: the watchdog's `expire()` raises
the mark to the top, so the next check throws Timeout - a deadline costs
nothing on the hot path. `half_budget()` halves what is left (the asm's
phases). `core/env.rl` reads the environment once; `scaled_timeout(base)`
is base x factor (128 bits; none at 0 or less); `job_memory_limit` is
PANORAMIX_MAX_MEMORY, else the machine's memory (the cgroup's if lower) /
(threads + 1), 1 GiB at least.

**The watchdog** (`core/watchdog.hpp`), python's SIGALRM: one thread,
started by the first `Watchdog::Watch` and never destroyed, waking every
50 ms while a watch (an intrusive list) is linked; past a deadline it
calls `expire()` once, under the lock `~Watch` takes too, so a budget only
has to outlive its watch. A forked child forgets its parent's watches.

**Jobs** (`core/jobs.hpp`): `parallel_for(n, threads, fn)` runs `fn(i)` on
min(threads, n, 1024) threads - the caller's and workers with 64 MiB
stacks - from an atomic index; `fn(i)` stores its result at index i, so
nothing depends on the thread count; the first exception is rethrown
after the joins; `fn` sets up its own budget and context. As the caller
works too, `decompile()` runs on a thread with a worker's stack: on an
8 MiB main thread a job could hit DepthLimit where a worker wouldn't.

**The platform** (`core/platform_posix.cpp`): `spawn(fn, stack_size)`
keeps the asm's 64 MiB stacks with `std::thread` by setting the default
thread attributes around its constructor, under a lock, and blocks the
asynchronous signals in the new thread - chosen over bounding the
recursion depth, which would fail 4000 nested ifs earlier than the asm.
Also stack bounds, clock, memory (the cgroup's limit), peak RSS, CPUs,
huge-page mappings, fork handlers (the chunk pool's and `spawn`'s locks
held across a fork; the watchdog reset in the child).

**Integers** (`core/evmint.hpp`): `EvmInt` is python's int - an inline
i64, an `mpz_class` only past it - with floor division and shifts and
two's complement bitwise ops; shifts, exponents and mask widths past 2^20
bits throw SizeLimit, so no number of the contract reaches GMP unclamped.
`Word256` (four limbs, `mpn_*`, `__int128`) has the yellow paper's
operations in EVM stack order (`shl(shift, x)`; x / 0 = 0).

**Order and dumps.** `compare()` (`core/order.hpp`) is the structural
order - NIL < ints < False < True < None < Leaf < Name < Bytes < Expr <
List, then by contents - wherever python sorted by `str`. `dump()` and
`dump_trace()` write S-expressions (`(add 1 (mask_shl 160 0 0 caller))`,
`{...}` for a trace) that `parse_sexpr()` (`sexpr.rl`) reads back: the
tests build values with `V("...")`.

**The plan's choices, and why.** The current context is a `thread_local`,
not a parameter: constructors run deep in recursions, and a job runs on
one thread. A line's pc is kept beside it (`PcMap`), not as an operand:
equal lines stay one node, which the folder's sharing of prefixes by
pointer needs. Call results are numbered by call id, so the IR never says
"the last call". The core declares only what several lots share
(`core/contract.hpp`): the storage layout, the SafeMath table and the
contract's result are their lots'.

## The decoder

The front ends make the hex bytes (`hex.hpp`) first; the bytes are
decoded as NaCl decodes x86, by Ragel automata made from a description of
the instructions. `gen_grammar.py` writes `$(B)/gen/src/evm/evm_grammar.rlh`
from `spec/evm.def`: `insn`, an alternative per opcode (a PUSHn's n bytes
firing `$imm_byte`), whose last byte fires its class's action
(`insn_plain`, `insn_push`, `insn_dup`, `insn_swap`, `insn_jump`,
`insn_jumpi`, `insn_jumpdest`, `insn_halt`, `insn_unknown`), which each
consumer defines before the include: one grammar, several machines.

- `analysis.rl` (51 states), the linear pass, makes the `CodeMap`, all
  that persists besides the bytes: bitmaps of instruction starts,
  jumpdests (not a 0x5b of push data) and static destinations, the idioms
  (NaCl's superinstructions: PUSH then JUMP or JUMPI, solc's DUP1 PUSH4
  EQ PUSH JUMPI), the free memory pointer set first, a push the end cuts,
  static jumps to a non-JUMPDEST, where the CBOR metadata starts.
- `listing.rl` and `exec_ref.rl` (33 states, the start their only final
  state): the instructions in order, and a block through a callback - the
  skeleton of `vm/vm_exec.rl`. Entered at any instruction start, they
  decode as the linear pass does.
- `metadata.rl` (71 states) reads the CBOR tail (the contract's `Lang`).

A cut push reads zeroes; an unknown byte ends a block as the EVM's
invalid; past 2^32 - 1 bytes every entry throws SizeLimit.
`tests/evm_dfa_proof.py` (in `make check`) proves the automata on `ragel
-x`'s output as the asm's `verify_dfa.py` does: totality, each
instruction's class on its last byte and back to the start, the idioms
exactly where the former assembly port's `tools/evm_spec.py` patterns end. `disasm` and `decode`
are byte-identical to panasm's on the 1121 corpus contracts and 1535 other
codes; the analysis takes 4.9-6.0 ns/byte on Seaport15 (lot 1).

## What the stages share

**The algebra** (lots 2, 3). Every expression is built by its
constructors in normal forms - flattened sums with the constant first and
the terms in `compare()` order, products `MUL(k, ...)`, every mask a
canonical `MASK_SHL(size, off, shl, x)`, ISZERO pushed through
comparisons - so the same operations on the same operands are the same
node; `apply(op, args)` is the VM's entry. A constructor never changes the
value (lot 2's property tests); `eval_op` is the one definition of the
word operations, shared with the trace machine. `linear(v)` reads a sum
as `constant + sum(coeff * term) mod 2^256`, an integer only when a range
proves it can't wrap: `range(v, top, facts)` holds v's word for every
value of its leaves, so `x + 1 > x` stays undecided until something like
`x < 10` is known. `Top::Word` assumes only what every execution
guarantees (calldatasize, gas, msize below 2^64) and is all the VM's
pruning uses; `Top::Memory` adds that a memory address's words are below
2^64 but what the contract is given unchecked. Decisions are `Tri`.
`Facts` - a path's conditions, known memory, bit lengths - are
persistent lists in the arena: a child path adds one in O(1). The floors of
the simplifier's walks are a list of their own: a walk takes the conditions a
line leaves and the floors after it from two sets of facts at every line, for
nothing so, and what depends on the floors alone is remembered by them. A variable's
value enters a decision only when stable (one value, no state read).

**The memory model** (lot 4, `src/mem/memory.hpp`). Every byte element
carries its width (`SIZED(n, v)`), never guessed from a mask. A word that stands
without one has the width of its place; another put for it stands as it did
(`keep_width`). Ranges are
compared under `Top::Memory`; `overlaps`, `contains`, `overwrites` answer
Tri, an unknown being a "may", so an unresolved read stays a MEM read.
`MemState`, forward known memory, keeps a piece only while no later write
may change what it reads (msize never kept); `fill` makes a read a DATA of the
writes' slices; `split_setmem`, `split_store` take a line and give lines.

**The effect summaries** (lot 7, `src/simplify/effects.hpp`) answer "may
this line change what that expression reads" for lots 6, 7, 8 and 10: per
node, memoized, the state classes read and written (memory, msize,
storage, transient, accounts, call results, gas, variables, logs,
calldata, context) with their places (ranges, slots, keys, names, call
ids; "anywhere" past 32) and how the paths end; `affects`, `independent`
(the folder's hoisting), `ends`, `storage_may_alias` are conservative.

## Nothing assumed of the compiler

The decompiler reads EVM code whatever made it: solc's legacy and IR
pipelines, Vyper, Yul, Huff, Fe, hand-written assembly. A pattern of one
compiler may be *recognized* - that is reading, and every rewrite it leads
to is proven or checked exact - never *assumed*. What the tree inherited
from python and the asm, and what became of it (the audit of November
2026):

| what | where | now |
|---|---|---|
| `mem[64] >= 0x60` (python's `FREE_MEMORY_POINTER`) | `algebra/ranges.cpp` | removed; the floors give what the trace proves (`docs/alloc-floor.md`) |
| `mem[0x40] = 0x60` before a function whose entry state isn't known | `vm/vm.cpp` | removed: memory unknown there |
| the free memory pointer flag (`ContractShared::free_memory_pointer`, `sets_free_memory_pointer`) | `core/contract.hpp`, `evm/decoder.cpp` | removed |
| a mapping's hash order (solidity's `keccak(key . slot)`, Vyper's `keccak(slot . key)`) taken from the CBOR metadata, then (the port) one order for the whole contract by a vote of its hashes | `storage/analyse.cpp` | read per hash (`decide_orders`): the word that is a slot - a constant, a hash's place - against one that isn't is the slot; two slots (`keccak(1 . h)`) are decided by the family's other hashes, then the metadata; each mapping's type has its own order, `mapping (slot first) of` under a header that names no language (round 5, t02's c00811) |
| the dispatcher's selector tests | `vm/discover` | recognized by their semantics (EQ, XOR, SUB, ISZERO, AND, OR of the selector word; jump tables are code the VM runs): Vyper 0.3.10 to 0.4.3's tables, `gas` and `codesize`, give every function; the selector word read wherever the code puts it - a copy of fewer than 32 bytes of the calldata is known as its number (`vm::memory_fact`: Vyper 0.3.1 copies the selector to mem[28] and reads the word at 0) |
| a comparison of anything read from `calldataload(0)` with a 4-byte number taken for a selector's test (a dispatcher on the first byte became functions 0x00000000...), an AND with any condition for Vyper's size guard, a selector's last target for all its calls, the negated tests for the default function's short calls | `vm/discover.cpp` | removed: a test is a selector's only where it decides every call as the machine dispatches (the first 4 bytes of 4 or more; a shorter calldata reads as its bytes then zeroes: a selector ending in 0 needs the size guard or a proof); a function is kept only when every call of its selector reaches its one node with no line on the way but the entry's (SETMEM, SETVAR, checks), else it is the default function's, which is then all of the dispatcher |
| solc's default function reached with the selector on the stack or not | `vm/` | the stacks' common top is the entry's; where the code reads the words below it or overflows the stack with them, `UNDEFINED(STACK)` |
| copies whose source and destination can't overlap by the allocation discipline | `loops/rewrite.cpp` | never assumed: proven (the floors) or left a loop |
| a copy loop of the storage's words (python's `loop_to_setmem_from_storage`, which the port had dropped) | `loops/rewrite.cpp` | one line where the induction proves the trips: `mem[p len 32 n] = stor[slot len n]` (`STORAGE_RANGE`); Vyper's `!=` loop condition (a XOR) read as one |
| copy loops that write the storage (Vyper's stores of strings, DynArrays and structs; solc's legacy bytes and string stores, their tails cleared) | `loops/rewrite.cpp` (`to_store`) | one line where the induction proves the trips and the loop's reads can't see its writes: `stor[slot len n] = mem[p len 32 n]`, `= call.data[...]`, `= 0`, `= stor[r len n]` (`STORE_RANGE`; storage to storage only where no iteration reads a slot an earlier one wrote: the backward distance 0, at least the trips, or a multiple of a power of two above them) |
| python's one fixed array per root slot, an array of structs laid out from a slot (Vyper's DynArray of structs) printed as one array per field, its elements reached with an offset index (8 n - 3) as arrays near 2^256 | `storage/analyse.cpp` | the same stride's roots merged into one array of structs at the lowest root whose slots hold no other variable; a member reached through a variable holding an element's address (c + S x) raw, not an array at the member's offset |
| checked arithmetic (OpenZeppelin, ds-math, Panic 0x11 / 0x12, Vyper, a hand-written check) | `analysis/safemath.cpp` | recognized; each site's abstraction proven (the result and the conditions put back have the site's normal forms: `alg::same_value`), else the checks stay - the four random points are gone |
| the storage forms (python's four worlds) | `storage/check.cpp` | recognized; a form proven (its slot and bits the access's once the hashes of constants are computed: the same normal form), else raw - the four random worlds are gone |
| a bytes getter's copy of the bytes (python's `bytes_tail`: lengths drawn around the code's numbers, about 100 worlds) | `storage/getters.cpp` | `return name[all]` checked on a complete set of boundary worlds (the trace machine runs both, the same RETURN or REVERT bytes in every one: the short form of every length 0 to 31, the long form's flag with each of them, the long form of every length 32 to 95 and of every residue mod 32 at 3, 4, 2^13 and 16,320 words, the short form's flag with every length 32 to 127, garbage past the length - in the slot word, the last data word, the slot after the data - and in the neighbouring slots), not proven; else the getter keeps its trace |
| solidity's length of a storage bytes or string, `(x & (256 * iszero(x & 1) - 1)) >> 1` | `simplify/passes.cpp` | recognized exactly: `LENGTH(key)`'s meaning is that formula (the machine runs it), below 2^255 by it (`max_bits`: a copy's end `L + 160` past `L >= 32` doesn't wrap, its trip count takes no max); Vyper's length slot is a plain word |
| params' types from masks, solc >= 0.8's validation | `analysis/traits.cpp` | recognized; the trace machine runs the checks taken out |
| python's `small_words` (a word given to the contract below 2^64 in memory positions) | `simplify/` | made sound: past a check bounding it on every path |
| the metadata's language | `driver/` | displayed (`lang`), and the storage tie |
| Error(string) / Panic decoding, event and storage names, `# solidity >= 0.8` on a SafeMath function failing with a Panic (Fe's encoding too) | `output/` | display only (the asm's) |

Validated on code that isn't solc's: Vyper (the corpus branch's Lido
contracts, 0.3.6 and 0.3.7, every EVM version they know; a 27-function
contract by 0.3.10, 0.4.0 and 0.4.3, both optimizer modes; the 130 Vyper
artifacts of the Immunefi corpus) and the fixtures `tests/fixtures_test.cpp`
runs (stagecheck's and text_check's checks, `compile.sh` makes them): Yul
(`yul/`: overlapping copies and MCOPY, a dispatcher on the first byte, the
word at 0x40 lowered or unused), Vyper 0.3.7, 0.3.10, 0.4.0 and 0.4.3
(`vyper/`: storage strings and a DynArray of structs copied word by word,
interfaces, nested mappings, a default function), hand-written code (`asm/`:
a token as Huff writes one, packed calldata dispatched on its first byte).
Huff's and Fe's compilers weren't installable (no GitHub release reachable).

## The pipeline

`driver::run_pipeline(code, options)` (`src/driver/pipeline.hpp`) runs a
contract through the stages into a `ContractResult`; `run_until` stops at
a stage; `driver::decompile()`, behind `pan::decompile`, runs it all and
makes the outputs.

| stage | made by | where |
|---|---|---|
| Raw | lot 5's VM: IF, LABEL / GOTO | the jobs |
| Whiles | lot 6: WHILE / CONTINUE | the jobs |
| Simplified | lot 7 (python's orig_trace) | the jobs |
| Analysed | lot 8's traits; lot 9's storage forms (python's func.trace) | the jobs; the contract phase |
| Folded | lot 10's asts, then lot 8's SafeMath (python's func.ast) | the contract phase |

What a trace loses and execution needs is kept beside it
(`core/contract.hpp`): a `FunctionInfo` has its kind, selector, entry pc,
`EntryCondition`, params (`ParamInfo`: the calldata offset `Name(PARAM,
k)` reads, ABI kind, bits), call sites, loops, traits, problem and trace;
an `EntryCondition`, the selector, the checks that held on the
dispatcher's path (facts, never evaluated again), the non-payable check
lot 8 takes out of the body with its halting line (`value_fails`), and the
dispatcher's lines before the body (`entry_lines`). A `ContractResult`
has, per stage, the same functions in the same order (the dispatcher's,
the fallback; internal functions by entry), the problems, the storage
layout and the SafeMath table.

**Discovery**: the VM on the dispatcher alone (`vm::discover`), on a
context of its own with half a function's memory and (60 + 180) s scaled.
A selector test is recognised on the JUMPI's condition (EQ or XOR of the
selector word with a 4-byte number, their difference, ISZERO negations,
Vyper's AND / OR with conditions the path's facts decide for every call of
4 bytes or more, `iszero(selector)`), its paths giving the
EntryCondition; the selector word is read wherever the dispatcher puts it
(the VM knows a copy of fewer than 32 bytes of the calldata as its number:
Vyper 0.3.1's `calldatacopy(28, 0, 4)` then `mload(0)`); the
fallback is where no selector leads (lot 5: the asm's
selectors on 1121 of 1121 contracts). A selector's function stands only
when every call of it gets to its one node, each condition on the way
decided by the selector's value or a check whose other branch reverts (an
entry line of the function: Vyper 0.3.1's one callvalue check before the
non-payable selectors' tests), and
no line but the entry's on the way; the default function's start likewise
(else all of the dispatcher is the default function, the kept selectors'
tests failing there: Vyper 0.3.1's, whose shorter calls skip the callvalue
check). A failed discovery
logs python's "Loader issue: ..." and leaves the fallback alone.

**Jobs**: one per function (`--function`: those whose name starts with
it) on `parallel_for`, each with its own budget (a function's memory, 180
s scaled), watch and context: `vm::run_function`,
`loops::whiles_function`, `simplify::simplify_function`,
`traits::analyse_function`, the deadline checked between them, each
stage's FunctionInfo imported into the contract's context at the end.
**Waves**: the recursive internal functions a wave found that aren't known
yet (by entry) are the next wave - python's semantics. **Two
explorations, one text** (round 12): where the VM hands back two of a function,
one that joins more of the arms of its tests beside the other
(`VmResult::joined`), both are made to the last stage and the joined one is
taken where its text reads no worse (`output/text_forms.hpp`: the function's
ast, its checked arithmetic made calls, walked in the printer's layout, its
counts compared with the slacks of `tools/readability.py`'s rules - lines
fewer, nothing named by the other left out, no count grown past its slack; the
one that goes on where the other stops, whatever its length): a call two arms
chose the function of has none it can name past their join, a pointer each
moved is a variable there. A choice between exact texts, nothing in it to
prove; `PANORAMIX_LOG=debug` says each, with its counts and the one that
decided. **What every
call has** (`know_calls`): once every function is made, what holds at each call
of the internal functions and at each of their returns is proven over all the
traces (`simplify/internals.hpp`, docs/alloc-floor.md "Internal functions"),
and those functions and the ones that call them are made again from their
explorations, knowing it. **Problems**: a
function failing at a stage keeps the traces before it, has no trace from
it on, and its `problem` indexes `ContractResult::problems` (job order):
"Problem with NAME: message" in the log, `I failed with these:` in the
text, the other functions going on.

**The contract phase**, on the contract's context: lot 9's storage (half
of what the limit leaves; on an Error, python's "Storage postprocessing
failed. This is very bad!" and the raw forms), lot 10's asts (a context
per function, on threads), lot 8's SafeMath (on an Error, "SafeMath
failed: the arithmetic stays as it is."), the `StageObserver` for the
stage checks. Under `decompile()` it has the asm's limits (base + imports
+ one function's) and deadline (180 s scaled), then `print_contract`
(each function's text on a thread), `to_json`, the disassembly.

### The VM (lot 5, `src/vm/`)

The VM (python's vm.py) explores a function's paths as a tree of nodes,
breadth first by rounds. A node is a block (start pc, symbolic stack, the
path's `alg::Facts`, lines, its `End`, children); the tree's links are a
contiguous `Link` array (parent, depth, a skew-binary jump pointer for
O(log n) ancestors, the subtree's stamp and summary), so walks up don't
read the nodes. A block runs in `vm_exec.rl`, lot 1's grammar with the
VM's handlers inlined (pure ops push `alg::apply(op, args)`, effects are a
`switch`). A JUMPI is decided by `alg::eval_bool(cond, facts)`: only
branches no execution takes are pruned. A round (20 of 200 steps at most)
runs the frontier, finds loops (an ancestor at the same pc, stack length
and jumpdest words) and recursive internal functions, makes loops LABEL /
GOTO with loop variables and merges branches that meet again; the asm's
subtree summaries, generation stamps and an incremental frontier spare
the merges' walks (`PANORAMIX_VM_CHECK=1` checks them against python's
full walks). Past 20000 nodes (5000 with a frontier over a sixteenth of
them, 5000 for the dispatcher) or 60 s scaled, the paths left end in
`UNDEFINED(UNFINISHED, pc)`.

**The arms of a test joined** (round 5; the schedule, round 12). The plain
exploration merges two arms only when they get to a block in step: where one
takes longer, what follows is explored - and printed - once for each, then
once for each arm of the next test in each copy. The exploration that joins
them (`VmOptions::joins`) makes the early ones wait where more printed lines
than so many follow the join (`join_lines`). It is made beside the plain one
(`VmOptions::both`) where that finished with copies - an eighth of its lines at
least, and what is joined an eighth shorter; a fourth where its trace has more
than a thousand lines, a third past four thousand, not past 24,000: another text
of a function costs what the function did, a long one's much more a line -, or
stopped at a read of the return data of no one
call, two arms merged in step; the driver takes the one that reads better, or
that goes on where the other stops. Where the plain one doesn't finish, round
5's schedule is in its place (`RunSetup::eager`, `mark_eager`: a path goes on
for a few nodes past a join, then waits while one of the frontier may still get
there, the merges tried at every step - fewer arms joined, each pointer its own
arm's), one that joins more beside it likewise; or, where it doesn't finish
either, the one that joins the fewest and does. Where a path
waits is read in the code's **flow** (`vm/flow.hpp`): the blocks and the code
addresses on their stacks, from the entry, nothing else of the words known; its
joins, what can still get to each (`ancestors`), the lines what follows a block
prints, each path apart (`tail_lines`: what a copy of it costs). A jump it
doesn't follow - to an address read from memory, one chosen by arithmetic -
ends it until a path of the exploration gets past, which it learns (`learn`:
0x's Settler dispatches so). It schedules the exploration and decides nothing
of the trace: whatever the order, each node is a path of the code. `mark_waiting`, each round:
- a path at a join that more lines follow runs on while it prints a line at
  most, then waits while another path may still get there, or - every path
  below the IF they parted at must have got there or ended for the merge - has
  yet to end; a path that got there and ran past isn't waited for - but one that
  waits itself at a join before: merged there first -, and one that
  ended within those lines stays where it is (`ends_soon`: an early `return
  code`, a guard, the tail of a few lines in each arm) - but where it failed
  and had nothing of its own but the left of a `&&`, false on it
  (`shares_failure`: `a and b` is one test, its failure printed once);
- the ways out of a loop inside another are joined whatever follows
  (`between_loops`): a copy for each would be printed in the inner loop's body,
  the outer one's next iteration a `continue` with a label;
- when every path waits (`let_go`): the merges already possible first, then
  the paths the others only need to end, where what follows them is shorter
  than what follows the join (copied, they end); else the first join in the
  code's order is let go, its paths going on alone to the next join they pass.
Not merged: paths that fail within a few lines with a number of their own, on
the stack or each written at one place in memory (`own_errors`: `revert with
'55'` in each arm, not one revert of a variable) - none waits at such a tail,
those that get there together with a value computed on each side share it; and
paths of which
one doesn't know whose return data it has (a loop's head: one iteration's
call or another's) while something after the join reads it (`reads_return`) -
merged, it would be no one call's, and the read stopped the path.

**Where a recursive function starts** (round 12). The paths of a recursion that
wait at joins may meet the function past its start - in a helper it calls
first, one block late in each arm -, and the block found so has the helper's
return address among its words: a function of a parameter that is a code
address, its return a jump to a parameter ("jump to a parameter computed at
runtime": the swap loops of c00016, c00466, c00536, c01104). `call_entry` takes
the block that has no code address among its arguments, and where the merged
arms had already run past it (`merged_start`) the function is explored again
from its beginning, that start known.

The raw trace (`vm.hpp`): SETVAR, SETMEM(RANGE(p, n), v) with explicit
widths, STORE, TSTORE, LOGs, numbered calls and creations, PRECOMPILED,
INTERNAL; IF with both branches; LABEL(Name(LOOP_ID, k), setvars) and
GOTO, the setvars simultaneous; the halts, LEAVE, UNDEFINED(reason, pc). A
call's results are `Leaf(CALL_SUCCESS, id)`, `Leaf(RETURNDATASIZE, id)`,
`RETURNDATA_BYTES(id, off, len)`, `Leaf(CREATE_ADDRESS, id)`; when paths
whose last calls differ merge and the return data is read after, a
`CallMerge` sets a temporary on each path and a copy becomes an IF on the
id. State reads an SSTORE, TSTORE or call may change are snapshotted into
variables before it; an expression past 150 nodes gets a variable; each GAS
read is numbered and a variable set where the code reads it (the gas left
changes with every instruction: nothing may move it, merge it with another
or take it for loop invariant - every line consumes gas for the effect
summaries), but the gas of a call made by the next instruction (`GAS
CALL`), the call line's operand; a CODECOPY of at most 1024 known bytes is read from
the code; a push past 1024 words is `INVALID(STACK_OVERFLOW)`;
`--verbose` adds ASM lines. A recursive internal function (a jump to an
ancestor's start with its return address on the stack) is decompiled
apart, its params `Name(PARAM, k)`, its calls INTERNAL lines, its returns
LEAVE.

### Loops and whiles (lot 6, `src/loops/`)

`make_whiles` makes each LABEL and its GOTOs `WHILE(cond, body, id,
setvars)` with `CONTINUE(id, setvars)`: `while True` with the exits inside
(always equivalent), or python's nicer form when equivalent - the exit
test the first IF after the label with a branch looping back, the lines
before it rotated only when they set no loop variable, hold no jump and
change nothing a setvar reads (a copied call keeps its id), and only
when what each copy before a CONTINUE prints is little (`max_rotated`: two
statements; a SETVAR none, a check one - none when no line of the
iteration changes what it reads: the copy before the loop decides those
before the continues, the simplifier drops them -, a write at a constant
place the next lines hash none: the words of a mapping's key) - a test at
the end of the iteration, a do-while or Vyper's range loop, would print the
whole first iteration before the loop. Such a test, when it tests the
values the next iteration starts with (its counters stepping by constants:
`t - 1`, `i + 1 != N`) and holds at the first head (by constants, or by
the conditions known at the LABEL - make_whiles carries the enclosing
IFs' and the checks', the guard a compiler puts before a loop whose test
it moved to the end), is made the loop's head: `while h:` with h the test
read a step back, the exit reading the variables a step back too, nothing
copied (`head_test`; solc's zero-filling of a new array of structs, c00088's
`while idx - 1`). Else `while True`, the iteration once, the test at its
end and what follows the loop after it; the exit's merge variables
renamed or the exit run after the loop, a loop left only by a failing
check `while not check` - but not by a check whose branch only fails (a
Panic's, an Error's data made in memory) where the loop has an exit test
of its own, unless it tests a counter against a bound (a search that
reverts past the end): c00134's `while u >= t`, a subtraction's check,
printed its real bound as an exit inside the body, `continue loop1`. A GOTO outside its LABEL is
Unsupported, as python failed. `summary(while)` gives a loop's variables,
names set, effects, the memory an iteration may write and read, breaks;
`induction()` is python's parse_counters as a proof (a counter, a
constant step, an invariant bound), with trips and end values only when
the counter can't wrap. The rewrites are sound by construction:
`loop_to_setmem` (zero fills, copies whose source and destination can't
overlap the wrong way, calldata copies, the words of consecutive storage
slots - `stor[slot len n]`, `STORAGE_RANGE`; under the path's facts; 0 or 1
trips unrolled; a loop whose body only moves its variables - a copy whose
writes were dead - dropped where the induction proves it ends, under
`Top::Word`, its variables' last values set: a bound past what the counter
reaches without wrapping may make it never end, and it stays; a copy in
words of L bytes cut to L where the next line writes 32 bytes or more at
its end - solc's cleanup word - in a trace that reads no msize), `to_store`
(a loop whose one write is a STORE of a word: memory, calldata, storage
words or zeroes into consecutive slots, `stor[slot len n] = ...`,
`STORE_RANGE`), `propagate_storage_in_loops` (an exact change of
variables, made for a variable stepping by additions only - python's
condition: a hash loop's `s = sha3(s + h0) - h0` reads as nothing),
`rename_var`. On the corpus (lot 6, before its second round):
14,281 loops, 95.5% with a `while cond`; 3,353 trip counts proven of
10,659 counters.

The second round (triage issue 8, `analysis.cpp`, `rewrite.cpp`) gave
`loops_to_setmems` the path's facts (IF conditions and requires, each
dropped once a line changes what it mentions; the trip count's no-wrap
proof also uses the memory model's bounds: `require len <= 2^32`, then a
copy to `ceil32(len) + k`), sets each loop variable's last value before
the single memory write (solc <= 0.5's `while idx >= 32` copies whose
length is read from memory the copy overwrites), accepts addresses and
bounds read from memory when the loop's writes over all its iterations
provably miss what they read, and gives `LoopSummary::mem_writes` one range
over all iterations for writes at the free memory pointer (the simplifier
trusts it: mem[64] stays known past such loops). Copy-loop lines printed
in the corpus: 1,403 in 164 contracts before, 1,055 in 92 after (the asm:
242 in 19); `while` lines 11,071 -> 10,144 (the asm: 7,645); stagecheck
folded on the 153 contracts concerned, 0 different at every stage.

What stays a loop is mostly a copy into a fresh allocation at mem[64] from
a pointer loaded from memory - an earlier allocation (UniversalResolver's
abi.decode copies, zx_Coordinator's `bytes[]` signatures, most of
zx_Exchange): that the two don't overlap follows from solc's allocation
discipline (earlier allocations lie below the current mem[64]), which the
loop alone can't show. The asm converts them with python's unchecked rule,
which execution showed unsound on overlapping copies; no assumption is
made here instead. What the trace itself proves is used
(`docs/alloc-floor.md`, `simplify/floor.hpp`): the *floors*, path facts
`word(mem[A]) >= F` for a word at a constant address A that the code
writes - made where the code writes the word (its new value, or the old
floor plus what an allocation adds), kept across lines and loops that
provably miss the word and what F reads, lowered at a join to a value
proven below both branches' - which the decisions about positions read as
`mem[A] = F + d`, `d >= 0`. Nothing presumes what the word is for: a
hand-written allocator bumping another word gets the same proofs. The
variables that hold such a word's value, or an address past it, get floors
the same way (`_12 = mem[64]`: `_12 >= F`), and every walk that decides
about memory reads them: the forwarding, `cleanup_vars`' and
`cleanup_conds`' kills, the backward pass' dead writes. A loop's floors are
made by walking its body from its head (the iterations that revert left out;
a pointer its CONTINUEs only step up, a word it only allocates from).

Round 12 (the loops the source doesn't have, or writes otherwise). *Powers by
squaring* (`powers.cpp`, first in `loops_to_setmems`): one iteration of the
body is read symbolically; where it squares the base b, halves the exponent n
and multiplies what it gathers, a, by b where n is odd, every head has `a *
b**n = A * B**E` (A, B, E the starts, mod 2^256), so the loop leaves the power
and is replaced by it. The checks on the way read b alone (`b > max / b` before
it is squared) and a and b after the loop (`a > max / b`): with a constant base
they fail from some exponent on, with a constant exponent from some base on - a
bound found by running the recurrence's numbers for every exponent that can
leave the loop, not by knowing the helper - and the text has the one check,
`e >= 78`, and `10**e`. No constant start, no bound: the loop stays. Then an if
one of whose arms gives what the other computes where it runs (`if e: 10**e
else 1`, `if x < 307: x**2 else: checked x**2`) is that arm (`simplify/arms.cpp`:
the arm written with what the condition says where the *other* arm runs, the
same lines), only for arms that compute (variables set, checks), and not where
the number makes a divisor 0. A variable set to a power read three times or more
keeps its name; so does one two arms met in, where a line would print wide with
its value. And the folder un-nests a page of lines that shared a short end with an
early failure or an early end (`output/fold.cpp`, `end_guard`: `if c: A else: B; T`
is `if c: A; T`, then B and T one level up), which a path become the longest by such
a merge could nest: 64 lines for an end of three, 32 where one assignment comes
before a short last line (`stor0 = 1; stop`), 21 for that line alone.

*A few trips* (`unroll.cpp`): a loop that runs its body once or never is its
lines, whatever paths go back to its head (each `continue` followed by what the
body leaves; not where the lines after an if would print twice); its trips are
counted by the induction, or by running the test on its numbers (`n = n / 2`).
One of up to eight trips is run through too, the variables of all iterations but
the last renamed, where the iterations have no more lines than the loop with
its heads, no break, call, log or gas read: whether that reads better depends on
what the memory pass makes of the known addresses (c01015's `calls[]` of one
element: the pointers it lost were all the calls after it), so the simplifier's
rounds are run on both forms and the second is kept only if it has no more
lines nor references to raw memory than the first, and fewer of one
(`Driver::unrolled`).

*Copies* (`to_setmem`). The loop may copy a word at each turn or fewer bytes
(`out[i] = data[i + 80]`, byte by byte): the same proof, the place moving by as
many bytes as it writes. A word read as a value of a narrower type - its low
bits, those sign-extended, its high bits, its truth, or zero bytes beside some of
its own - copied word by word is the copy of the words so read: the bytes op
`WORDS(kind, bits, b)` (`mem::words`, printed `address[](mem[p len 32 * n])`),
which slices, widths, merges and the machine know word by word; the same number
in each word is one of them (`repeat(96, n)`: a new array's pointers to an empty
one). A read of the last m bytes of a word is one where the lowest of those words
doesn't start below 0. An array of a type narrower than half a word is kept several
to a slot, and its copy goes through the slot and the byte in it: both are run by
their numbers through one slot, the elements they read the next ones each time
(`packed.cpp`), and the copy is `uint32[](packed stor[base len n])`: as many values as
the slots it says, packed in the first of them. A copy in words of L bytes whose buffers are apart for L
bytes only, not for the rounded length (a string packed right behind another), is
the copy of L bytes where the next line writes over what the last word left past
them (`tail_covered`: that line, or the first of an if that runs wherever
something is left). A copy that counts the places it writes, up to an end E made
of a sum (`while p + n + 32 > idx + 32`), runs `(max(E, S) - S) / 32` times, S its
start: the max goes where E can't have wrapped below S (`place_facts`) - p was
written at before the loop, so its gas was paid (`paid`); n is bounded by its bits
or by the path; a length in the storage by the memory model's premise, not with
`--exact-memory`. A count down by e while at least e runs `u / e` times. From 32 on past
a test that there is a first word (written before the loop), it runs `ceil32(n) / 32
- 1` times. What the
copy has apart joins it (`joins.cpp`): its first element, its last partial word -
itself a merge by a mask of bytes, `mem[q] & ~(256**k - 1) | mem[p] & 256**k - 1`,
which is the write of those bytes alone (`partial_word`, k bounded by the
path) -, but not a word that counts what is written after it: an argument's
length and its bytes are two things. A write as long as n says, alone in `if n:`, goes out of it (it writes
nothing where n is 0: `arms.cpp`, `out_of_guard`), and bytes from past the end of
the call's data or of the code are zeroes. The source of a copy as long as
something says is read with every test of the path (`mems.cpp`, `copied_from`), as
the loop that made it was (`word_copied`): the bytes a call returned past the
decoder's test that they are within them. Their place and their length keep the
variables the code read them in (`kept_tmps`), as in the bytes `reread`: the copy
goes once nothing reads it, and with it what kept those variables from being
written out - two reads of memory, in the middle of a string that a call is given.
Likewise a word of a buffer that a return reads by its first bytes only (a
`bytes4`) stays the variable it is once no loop stands between the two
(`vars.cpp`, `data_word`). A call's input read in two parts while
the loop that copies it was one still - its whole words from the copy, the rest
where it was copied from - is what the copy holds once both places are known to
hold the same (`mems.cpp`, `one_buffer`).

Where nothing tells the source from the destination - two pointers loaded from
memory -, the loop is no copy of a range: a word it wrote may be one it reads
later. The final text says what it does, in one line: `mem[p len n] = mem[q len
n]  # word by word`, the bytes op `WORDWISE(b, p, way)` - each word read once those
before it are written, from the first on or (`, the last first`) from the last;
not where its length is still the larger of an end and its start.
(An end that a line before named is written out to count the trips: `written_out`.)
It is made once every pass has run (`RewriteOptions::in_words`): nothing is known
of memory for it, the rounds see the loop and make the plain copy as soon as a
fact allows it; a copy whose places read as names by then - the word of memory
they come from, which the loop might have written, apart - is made there too; the
machine, the text's parser and interpreter do the copy in that order. The same
remark on the calldata's bytes, or a call's (`joined_writes`, below): each word at
its own offset. `PANORAMIX_MEMWHY` reports each loop of one write the rounds left a loop,
with the first proof that failed (`memwhy.py sum`: "loops of one write").
There a value the loop leaves in a variable is set only where a line reads it
before the variable is set again (`live.cpp`: loops share their variables' names),
and in the next line where that one alone does; a word of memory that a variable
set before still holds is read as that variable.

With their copies one line each, more functions reach the check that runs a bytes
getter (`storage/getters.cpp`): its worlds have an address, a caller and a block, 0
in one out of four only - `if this.address: ... another contract's name()` is no
getter -, and the effects of the two runs are compared too. A copy of as many
slots as something says weighs two lines in the vote on a slot's type
(`storage/analyse.cpp`, `LineCounts`), what it printed as its first word and the
others. The word a short string is kept in prints with the string beside it.
What went round such a copy says it again: the arm for no bytes at all (`if 0 >= n:
revert A`, the loop's first test before it) does what the copy's arm does where n
is 0 (`arms.cpp`, `ended_alike`), and an encoder's padding, cleared where n isn't
whole words, is one write of `ceil32(n) - n` zeroes when both arms end the run too
(`conds.cpp`, `AlignIfs`): fourteen lines of an old error, three of them its
revert, are six.
And the arrays of encoded data are looked for once more at the end (`finish`): a
length that read as a word of memory in one place and as the call's data it holds
in another reads one way by then.

*Tests at the head* (`whiles.cpp`). The exit's merge variables are renamed the
loop's own when some order sets each break's values all at once (`at_once`). The
checks before a `while True`'s exit test that nothing in the loop
changes run before it, once: the first iteration runs whatever happens, and
decides them for the others (an offset of the call's data validated again at
each head). An exit that only fails is the loop's where the test is of a
counter that every way back steps by a constant. Two loops the code comes back to
at one place - an inner one that stands first in the outer one's body, its
variables set anew by each way back of the outer one - are the two they are
(`HeadTests::split`). A test held in a flag, computed before the loop and again
at the end of each iteration for the next one's values, is read at the head
(`flags.cpp`): the test C is one of the flag's values with the variables' next
values made the variables again (the bits of `x >> 1` bits of x), and is kept
only where every value given to the flag is C of the values the loop goes on (or
starts) with - compared as truth values, with what other flags set just before
hold and the words of memory the lines before the loop wrote. A word the test
reads likewise, a number too: the length of an array read again at the end of each
iteration, once memory says it is 1 both times (`_89 = 1; while s < _89: ...; _89 =
1`, c00081: a loop run once, then its one iteration).
Three forms are the final text's alone (`head_tests(trace, late)`): the memory
pass knows more of the ones before them, where each way out of a loop still ends
with its own lines. A loop that breaks elsewhere too is `while not c: ...` with
the exit's lines behind the same test after it, `if c: ...`: a break leaves c
false, where no path that falls off the body changes what c reads
(`HeadTests::keeps`). The variables an iteration sets before its exit test (`_2 =
mem[64]; if s >= 15: ...`) are set after it, on both sides where both read them,
and a test held in one of them is read as its value (`tested_first`). And a way
out that runs the lines after the loop itself, to the end of the run, leaves the
loop there (`exit_tails`): they print once. Before them, the variables of a loop
that are equal at every head - the same start, the same next value on every way
back once they are taken for one - are one variable (`twins.cpp`,
`equal_variables`), and a loop whose test the
code makes for the next iteration at the end of each - and for the first one
before the loop, with what it reads of the element, `if 0 >= n: X; e = a[0]` - is
tested at its head (`turned.cpp`, `turned_back`): every way back stands behind a
test that is G with the variables' next values, one G for all, and runs one X
where it fails; G holds where the loop starts, by the path; so testing it at the
head instead runs the same lines. A variable that is a function of the others at
every head (the element `a[i]`), or that the lines before the loop and before
each way back set to one, is set there after the test; the test before the loop,
the loop's first, goes.

### The simplifier (lot 7, `src/simplify/`)

`simplify_trace` installs the trace's variables in the algebra, then runs
at most 40 rounds of python's passes in python's order until one changes
nothing (or 60 s scaled: less simplified, not wrong) - simplify_exps,
cleanup_vars, cleanup_mems, precompiled_results, min_ifs, split_lines,
cleanup_conds, loops_to_setmems... - then the final passes (max_to_add,
ABI arrays, fix_storages, readability); a pass given its last input
returns its last output, and one that makes an expression past one of the
algebra's caps (SizeLimit) leaves the trace as it was (`Driver::kept`,
`SimplifyStats::capped`): less simplified, not wrong, where the function
was lost whole for one expression of one of its paths. (c00564's `execute`,
11 actions over 60 vaults, was: `a sum nested too deep`, past 64 sums one in
the other. The constructors' sums are flat, but one a pass rebuilds with
mk_like holds the sum put in it: a chain of allocations, each `the end of
the one before + a size`, read one in the other within one walk of the
memory pass, is as deep as the chain is long. A sum has no depth of its own
now: the terms it is made of are counted, those nested in it each time they
are reached - 2^16 at most, which bounds the work -, the recursion is the
stack's to bound.) The writes before a call run again to read
its data (`called_data`) are those that may meet the bytes read, and those
the bytes they write are read from, no others: of `execute`'s hundreds of
writes, a few at each call. `simplify_exp` is python's local rules as a
memoized bottom-up rewrite, each rule tested by evaluation. `cleanup_vars`
is two walks, not a rewrite per variable: forward, a variable's value
replaces its reads (up to 150 nodes) where nothing since changed what it
reads; backward, unread SETVARs dropped (the variables read counted
exactly: past a summary's cap of 256 names, its parts') - a gas read only
where no read of the gas left may run after it (the gas left is lower at
each read: one after it would read another value; c00226's reads for the
gas of a precompile's call, which its line doesn't keep). The ABI
arrays (`abi_array`): a data whose words read as one encoding - head words,
some of them offsets of tails that each start with a length - has each tail
in its offset's place, `Array(len=n, data=...)`, only where that is its one
reading. Where its first word is 32 and the words after it are an encoding of
their own (`one_tuple`), one dynamic tuple, or the number 32 and its members,
are the same bytes, and only the types would say which: the 32, then that
encoding as a data of its own, whose offsets count from its start, `32,
concat(Array(len=0, ...), a, Array(len=36, ...))` (c00567's event of a struct
no database knows printed the offset of the struct's bytes as an array's
length, `32, Array(len=128, ...)`; four functions returning a struct of two
`bytes` the offset of the second). Before the
names, `copies_from_sources` (display only): a write of bytes in two parts
or more that would print long and that a range of memory holds where it
is - a copy the rounds resolved into what it copies, a call's data copied
into the call's buffer - is written as the copy of that range, `mem[p len
n] = mem[q len n]` (the range at the latest piece whose bytes begin with
the write's, read whole as those bytes: the lines that made them and the
call that reads the copy print them). The final
`name_values` names for display: first the long sums of positions and
the hashes of memory, and a write whose whole value is the word of memory
a variable of the trace was set to, where it still holds it, writes that
variable (`mem[q] = _111`: the code storing what it read, not the copy
`mem[q] = mem[p]` the rounds made of it where the floors showed the word
unchanged); then (a pass of its own, `name_hashes`) the hashes
the lines read, whatever they read - one name set before the first line
that reads it, read wherever it still holds that value after, put back
where fewer than two lines read it (a hash the rounds write out wherever
it is read: its variable put in each place, the memory pass's reads of
calldata where they were memory the trace doesn't know): not one narrower
than 20 characters, not made by nor written in the bytes the printer
decodes (a call's, a log's, a return's, a revert's data: a variable set
to such a name reads as it there, at most); not one holding what the run
of checks right before the line reads where the line uses arithmetic they
check, and not in arithmetic a check checks that those bytes have too -
nor in that check (lot 8's SafeMath finds the check's operands and its
sum alike in it and in the lines that use them); in a storage slot
written only as a key under either layout of a mapping's slot
(`slot_keys`), and not a key holding a hash that votes for the layout
(two parts, one a number: `vote_language`) - never as a slot the
storage's forms may read, under either layout (`stor[sha3(0xa5b4..,
..)]`, `stor5[sha3(32, ..)]`: a hash whose first word is a number stays,
the forms read that word as the slot where mappings hash it first). A
variable of the trace's own set to a hash no name holds is its name where
it holds, no line made; one set to a hash a name holds reads as that name
(`_22 = _24`: its line gone with its readers, the name takes its number).
The same hash, the same name (an if's branches alike for the folder); a
name both branches set before anything changes what its hash reads, set
once before the if; the names numbered after the words', the other
passes' as without them. Then (a pass of its own) a base of two positions or
more, one rounded (`p + ceil32(n)`), that a line printing four rounded
lengths or more repeats - the base the most places read, set before the
line and read wherever it still holds (not one the run of checks right
before the line reads: lot 8's SafeMath); then (a pass of its own) the parts a line
that would print long repeats - over 240 characters, its indent counted
(an estimate of the printed width, `Widths`) - each set right before the
line, the one that saves the most first, until the line fits in 200 or
repeats none, and read wherever that value still holds after; the same
value, the same name (the branches of an if stay alike for the folder),
and an if whose branches only set one variable (cleanup_conds' `v = not c
or x`) gets its names before it. A sum named twice, its terms in two orders
(in the line that names a term of it they stay where they stood), is read by
the later of its names, whole or in a longer sum (`as_named_once`): abs(x)'s
arithmetic has x in both. Not named: storage slots, hashes, memory
places and byte strings (the storage's, the memory pass's and the
printer's forms read them), a part whose own line would be long, the
arithmetic a check reads anywhere and the reads the checks right before
the line read (lot 8's SafeMath finds a check's operands in the line that
uses them). A storage key that a variable of the trace's own holds
(`_275 = sha3(...)`, its value written out in the slots, which the
storage's forms parse) is written as that variable in a long line and
where the variable still holds the hash after it (`hold_keys`), no line
made: a part of a slot's hash, a hash itself, that the storage's forms
read as a key under either layout of a mapping's slot (key first or last)
and not as the slot of an inner mapping (`may_be_slot`: a variable there
would be a slot of its own for the forms) - the slot keeps its hash and
its place (`transactionsExecuted[_275]`, the storage section as it was);
not where the line uses arithmetic the checks right before it check and
the key is among what they read. A key no variable holds gets a name of
its own (`_22 = sha3(..)`, then `stor2[_22].field_48`) where the line is
long as its numbers, hashes and places print (`Widths`' faithful measure)
and the key prints twice in it (as a key, or a word of its own: a log's
topic) or is 40 characters wide and the line no longer long with its name
(a name read once costs a line: a line that stays long gains nothing by
it) - not a hash of memory the trace doesn't know. `cleanup_mems` likewise with
MemState (forward, reads replaced by what reaching writes wrote, under the
conditions known on the path - a call forgets only the pieces that read
what it changes, its own numbered results among them, not an earlier
call's: the free memory pointer moved by `ceil32(return_data.size)` of one
call stays known past the next; backward, unread writes dropped: quickly in
the rounds, exactly once they are done - "The writes nothing reads" below),
changing nothing a msize read would see. `cleanup_conds` keeps up to 64 known
conditions as facts and removes what they decide - and, however many come
after it, a test that reads nothing but the calldata, the context and
variables is decided where it is asked again (round 12, `Conds::Lasting`: `if
not _546: revert` before each division by `_546`), until a line sets one of
these; the lines after a line
every path of which ends (a branch decided in its if's place, an if whose
branches both end once simplified: the VM's join after it, reading
variables set on no path left) are dropped. Python's `small_words`
is made sound (`SmallWords`, `simplify.cpp`): a word the contract is
given counts as below 2^64 in memory positions only past a check bounding
it on the lines every execution that goes on runs - a check of `k * len`
bounding len where the product can't wrap, by the checks before it on
the same lines (a checked multiplication's `len and k * len / len != k`)
or len's range. Off unless execution
confirms them (`SimplifyOptions::dubious`): python's rewrites known to be
unsound (postprocess_trace's `len % 32` branches assumed equal,
replace_var into setmems past clobbers).

Round 7 (a bytecode of no source the user gave, whose text read far more
memory than python's): before the rounds, `thread_failures`
(`thread.cpp`) gives a path a join merged the failure its own numbers
decide after the join - an error code returned from several places and
tested after them (OpenZeppelin's ECDSA `tryRecover` / `_throwError`) -
where no other path may still reach that failure (moved, never copied),
two failures at least, not in a loop's body; the tests after the join then
read variables the threaded paths no longer set, and what each path wrote
in memory is known where it reverts or goes on. `cleanup_mems` reads again
a word the floors leave open with the path's equalities (`len == 64`: a
signature's words are the calldata's), takes a call's output copied over
memory known zero as its whole zero-padded word (`mem[x len min(32,
return_data.size)]` after `mem[x] = 0`: ecrecover's `signer`), and names
before a line a struct's word (at a place that isn't a constant) holding
arithmetic of slots the line may store, surely or not - before an IF whose
arm may store them, so that both arms hold the name. `loops_to_setmems`
makes a loop whose body never jumps back an if (`never_loops`).
`name_values`' long lines' pass names the widest words of a precompile's
input (`ecrecover(h, v, r, s)`'s arguments) until its line fits.

(r12) A field of a word is 0 or not wherever a mask moves it: under `if L >>
64: revert`, `not Mask(192, 64, L)` is 1 past the if and 0 in it, and the
length `(not Mask(192, 64, L)) * L` of a decoder that makes a length past 2^64
a 0 is L, or 0. Such a product is decided in a line's words, in a condition's
numbers (its truth values stay: an operation's check is matched whole), and in
the lengths of the memory lines read and write - at every line that has it or
at none, since a write and a read are matched by the length they share.

Round 8 (the same bytecode: 106 references to raw memory left, none now;
and review c00904's market loop, the one regression round 6 left) - the
memory pass's own walk decides what the summaries and the floors alone
could not (`docs/alloc-floor.md`, its last section):

- **A loop's head verified** (`mems.cpp` `verified_head`): the pieces a
  loop's summary can't place a write against and the floors before the loop
  are a hypothesis for its head; a copy of the walk (a probe) walks the body
  from it, and what is unchanged at every CONTINUE and where the body ends
  holds at every head and after the loop (induction); the rest is dropped and
  the body walked again. Not the words that hold pointers at constant places,
  nor a word holding a value computed in the loop.
- **Joins** (`join_names`): a word at a place that isn't a constant which
  two arms leave different is a variable set at the end of each - the
  trace's own where both already end set to it, the name a join inside an
  arm made for it (no `_47 = _46` at every level of a chain of ifs), else a
  new one; set where the word is written when that word is a value computed
  there (`named_at_writes`), and kept as itself by `cleanup_vars`. A word at
  a constant place (the free pointer, scratch) gets none: the floor both
  arms share places what follows.
- **Aliases** (`mem/memory.cpp` `MemState::alias`, `read`, `write`): a
  variable set to a read of memory nothing knows is that read's name - a
  position written with one and read with the other is the same position,
  compared in one form; a copy of a variable (`copies_`) reads as the first.
- **Copies in words**: a loop that copies whole words (`loops`'
  `word_copy`) is the copy it makes; a copy nothing reads again is dropped
  where its tail's zero padding is (`unread_copy`); a loop that only counts
  to a bound read from memory is dropped where the trace reads no msize
  (`drop_counting`).
- **A buffer read**: a word copied into a buffer from elsewhere between
  bytes not known is read with them, one read of memory - unless it counts
  the bytes after it, an array's length (`read_as`).
- **A hash of memory** written to a word (not at a constant place) and held
  by two lines or more is read from that word in a walk after the rounds
  (`hash_fold`): written out once.
- **The naming** (`vars.cpp`): a long sum both branches of an if name is
  named once before it (`hoist_sum_names`); in the words' pass, a word of a
  buffer the bytes of a call, a log, a return or a revert read twice - or
  both branches read first - is a variable and the array read from it
  (`data_words`); a word of a buffer read where a value stands is the
  variable that holds it, or one set before the line (`place_words`; before
  a loop, for a bound no iteration changes) - the rounds put a variable's
  read of memory where it is read wherever the floors show the word
  unchanged, so that the memory pass may read through it on a path that
  knows more (the user's signature length, fixed by a test), and what they
  leave is as many references as the variable had readers. Not in a line the
  trace has twice (the lines two branches go on with, which the folder
  writes once: they stay the same).

Round 9 (the allow lists' last lines and the residues of round 8):

- **A word equal to its top bytes in place** (`exp.cpp` `top_bytes_check`):
  `w == c * t`, w a word read at p (memory, a call's return data), t its
  first n bytes and c = 2^(256 - 8n) - the check that a decoded word is a
  bytes4 - is the 32 - n bytes after them all zero, `not mem[p + 4 len
  28]`, not a slice shifted to the top of a word (`mem[p] == mem[p len 4]
  << 224`).
- **Copies of one name** (`vars.cpp` `merge_copies`, the naming's last
  step): a variable whose assignments, two or more, all copy one name w set
  once by a line no loop holds is w - `_57 = _54` at the end of both arms of
  an if (a join's name the naming left a copy of the word's other name in
  each) gone, its reads reading w.
- **A held word in decoded bytes** (`data_held_`): the variable of the trace
  that holds a word of a buffer where a call's, a log's, a return's or a
  revert's data read it stands in those bytes, as where a value stands - the
  word the rounds wrote where the variable was read once round 8's floors
  showed it unchanged (c00683's array length `_102`); not in a line the
  trace has twice.

Round 10 (the three functions round 9 left with more references to raw
memory than before round 8 - their causes, each a generic rule;
`tests/r10_causes_test.cpp`):

- **Two names of one value** (`mem/memory.cpp` `same_`): a variable set to a
  read another variable holds (`_1 = mem[64]` ... `_2 = mem[64]`, nothing
  written at the word between them) is noted as a name of the same value,
  until either is set again. The state keeps one alias per read - the
  second took the first's place - and a write through the word itself
  (`mem[mem[64]] = n`, compared as `_2`) couldn't be told from the pieces
  placed through `_1`: they were dropped as bytes it might overwrite, and
  the error built there was a revert of raw memory (0x's
  isValidOrderSignature). `as_names` reads the names of one value as the
  newest of them, where a write is compared with a piece and - new - where
  a read is (`read_as`: a piece and a read, one placed through the word,
  the other through its name). The pieces stay as they were placed: where
  two paths meet, both still have them.
- **A read a name holds, in what a read finds** (`mems.cpp` `held_names`):
  the value of a piece may itself read memory elsewhere - a word copied
  into a buffer, `mem[p + 164] = mem[q]`; where a variable holds that read
  (`_102 = mem[q]`), the line that reads the buffer reads the variable. Left
  a read of `q`, the backward walk had to tell `q` from every write between
  the copy and the call, and kept one it couldn't (c00683: the zero of the
  call's own fifth word, written after three loops).
- **A write of the bytes its range holds** (`mems.cpp`, the forward walk's
  SETMEM; `MemState::holds`, `note_read`): a piece of that very range with
  that very value - the write changes nothing, and what is known stays as it
  is past it (the pieces a write there might have reached, the names that
  hold reads). A frame's words saved before an inner call and written back
  after it were the copy of a range onto itself while nothing was known of
  them (`_3 = mem[1280]` ... `mem[1280] = _3`, which the line rules drop),
  and a write no line dropped once the walk knew what the words held
  (`mem[1280] = _50`: Curve3pool's 13 words written back unchanged after
  each inner call). Which of the two writes goes: where a read left in the
  trace may have read the bytes since they were written (each piece notes
  it: the reads the lines keep, a loop's, an if's test), the first stays
  for that read and the second is that copy, dropped; where none did, the
  second stays as it is and the first is the one the backward walk drops,
  overwritten before anything reads it - the free pointer set twice to one
  value, the second time past the lines that read through its old value,
  stays set there. Not where msize is read.
- **A word of memory lot 8 left one read** (`output/ast_passes.cpp`
  `ReadInline`, `inline_word_reads`, after lot 8 as the gas reads'): the
  naming names a word two reads of the trace share - a checked operation's
  test and the operation -, lot 8 folds the test into the operation's call
  and the name is left with one read (`_70 = mem[p]`, `mem[p] =
  SafeMath.mul(_70, x) / 10**18`). Read in the line, where that line is the
  next one (or follows only lines that set such names) and reads it once as
  an operand of a value - of what a write stores, of what a variable is set
  to, of a check; not in a place nor in bytes the printer decodes, where a
  word's name is what the text shows instead of raw memory; not the whole
  of what a write stores (a word read then stored is the variable written:
  `held_word`); not where the line would then print past the long line's
  width. Only the variables lot 8 left so (the ast before it is compared):
  one a line read once already - the trace's own, set where the code read
  the word - stays as the rounds and the naming left it. Likewise those the
  folder leaves so (round 12, `ast_here`): a word named before an if whose
  branches begin with the same line, `mem[64] = _255 + 64`, once it is one
  line.
- **A word a loop's test reads** (`vars.cpp`, the naming's WHILE): the words
  at constant places the condition reads that no iteration changes are
  named before the loop, as those its setvars read are - one name for the
  test and the lines past the loop. The setvars' read was that name's
  anchor; where the memory pass now knows what the word held there (zeroes
  of memory nothing wrote: c00966's loop over an array never set, its
  length the word at 96), the test is the first to read it.

Round 11 (an encoder's end of bytes, one value on both paths, and what
follows from it - the allow lines it made needless gone;
`tests/r11_encoder_ends_test.cpp`):

- **A word's bytes masked off are those bytes written zero** (`lines.cpp`
  `cleared_bytes`): `mem[p] = ~(256**k - 1) & mem[p]` is the write of k
  zero bytes at p + 32 - k, `(256**k - 1) & mem[p]` of 32 - k at p, k a
  count of bytes at most 32 (its range decides it) - the last word of an
  encoded `bytes` cleared past its end, `mem[q + floor32(n)] = ~(256**(32
  - n % 32) - 1) & mem[q + floor32(n)]`, is `mem[q + n len 32 - n % 32] =
  0`, a write the memory pass reads as zeroes. Round 12: cleared by a number
  too (`mem[p] = mem[p len 17] << 120` is `mem[p + 17 len 15] = 0`); and where
  the pass knows the bytes kept (`mems.cpp` `past_end`): `mem[p + 64] = x <<
  240`, x the word written at p + 34, is `mem[p + 66 len 30] = 0` - the piece
  that ends there stays whole, a call that passes the 66 bytes on reads `x,
  Bytes(30, 0)` (Safe's checks of a contract's signature). Only bytes that end a
  piece begun before the word: a selector written again stays the word it is.
- **An if on a count's alignment whose arms agree** (`conds.cpp`
  `AlignIfs`, `align_ifs`, before `conds_trace`): `if not n % 2^b: <then>
  else: <else>` where the else arm, written with what it knows (n % 2^b
  isn't 0: its floor and its ceiling, `floor(n) + 2^b == ceil(n)`), is the
  then arm once n % 2^b is 0 - the encoder's end `q + n` on one path,
  `q + floor32(n) + 32` and the zeroes past the bytes on the other - is
  the else arm on both paths, in the trace: `mem[q + n len ceil32(n) - n]
  = 0; end = q + ceil32(n)`. The arms' own variables are written where
  they're read first; n rounded up is an opaque name while they're
  compared (2 * ceil32(n) is a mask of its own). The memory pass then
  reads the buffer whole: USDC's permit decodes its isValidSignatureNow
  call, Safe L2's log of the transaction, Safe's check of a contract
  signature's hash. Not where the end is the free pointer's next value: a
  memory object's end is the base of what follows, its name stays.
- **A write of bytes a piece holds** (`mems.cpp`, the forward walk's
  SETMEM, round 10's exact write widened): bytes within one piece the
  state holds, the same - the zeroes a selector's word has after its 4
  bytes written again (the cleared bytes above) - the line goes, whatever
  read them since (the write before covers more than it). Not bytes
  across pieces, nor over memory nothing wrote: what the writes are is how
  the bytes are read. The state's pieces are left as the write would leave
  them, the bytes the same: where an if's arms join, the piece one arm
  writes is the piece the other writes - a merge variable for its two
  values (EntryPoint's paymaster, zero on one path, the address on the
  other: `_1`, not the raw word wherever the address is read).
- **A merge variable that is the end of ranges from one base** (`conds.cpp`
  `RebaseEnds`): `v = B + a` and `v = B + b` on two paths, every read of v
  a range's length `v - B` from that B (a value no state read makes, its
  variables set once), is the length itself - `v = a`, `v = b`, `mem[B len
  v]` (c00737's call data, `args mem[_23 len _21 - _23]`). Round 12: with
  more added to it too, the ranges of an encoder's buffer that begin after its
  selector (`v - B + ceil32(n) + 64` bytes at B, others at B + 4); and with a
  base set again elsewhere (`one_base`): from the first line that sets or reads
  v to the last one nothing changes B, and v is set there on every path before
  it is read - the free pointer of a loop's iteration, a variable now, moved
  past what the call returned once the call is made.
- **The revert or return at a join, in each arm** (`conds.cpp`
  `sink_tail`): an if whose arms both go on, then the end of its list - at
  most 4 lines, the last a revert or a return whose data is raw memory
  read whole, its length ending at a variable both arms set (the end each
  arm moved its buffer to) - those lines copied into each arm, where the
  memory pass reads each copy with that arm's state: EntryPoint's
  simulateValidation built its ValidationResult error on two paths and
  reverted once past them, `revert with memory from mem[64] len _372 -
  mem[64]`; each path's revert is decoded now. Not into an arm that ends,
  nor where an arm holds a join of its own (a copy per path there), nor
  lines of a loop's; at most 4 copies.
- **A gas read is not printed in bytes of memory** (`output/ast_passes.cpp`
  `ReadInline`, Read::Gas): the data of a revert, a return, an event, a
  call, a check's error, a hash's were written where the gas was read,
  lines before the one that uses them - `revert with 0x2882569d,
  gas_remaining << 224` printed the gas left at the revert, where the
  code stored the word it read before its writes (c00601). Its variable
  stays: `_274 = gas_remaining`, `revert with 0x2882569d, _274 << 224`.
- **`iszero(a - b)` is `a == b` where b is apart from a** (`exp.cpp`
  `difference_eq`): not where b's operands are parts of a - the sum is a
  polynomial of them with its terms on two sides, `_9 * (-2 * t + _9 + 1)
  + t * t != t` for (t - _9) * (t - _9 - 1), whose own form the same line
  prints in its division (aave's compounded interest: the overflow checks
  of `exp * (exp - 1)`); the sum is tested as it is.

Round 11, second part (the bytes a call returned, read where the code
copied them, and the two rules that kept it from costing a write or a
name anywhere; `tests/r11_returned_bytes_test.cpp`,
`tests/r10_causes_test.cpp`, `tests/r7_precompile_words_test.cpp`,
`tests/readability/expect/56_returned_bytes.txt` - 26,246 references to raw
memory fewer in the two corpora, 21,386 writes of raw memory, 29,007
lines; no function with more of either count):

- **The bytes both arms hold at a merge variable's place** (`mems.cpp`
  `join_bases`, `bases_`): Solidity keeps what a low-level call returned as
  `if not return_data.size: p = 96 else: <a buffer at the free pointer: the
  length's word, the bytes>; p = buffer` - the empty bytes' slot or a copy -
  and reads through p. Past the join every such read was raw memory: each
  arm's bytes are at a place of its own, the join keeps neither. A piece
  one arm holds at its value of the variable plus a constant (its length
  and its bytes reading no memory and no name the arms set) that the other
  arm holds as well at its own value plus that constant - read there with
  what that arm's test makes zero, where nothing in the arm changes what
  the test read (`return_data.size` on the empty path: the word at 96 zero,
  no byte after it) - is what memory holds at the variable's place past the
  join, on both paths: `mem[p]` is `return_data.size`. Kept beside the
  memory's state, not in it (a piece placed at a variable would leave every
  read the walk can't tell apart from it undecided): it answers the reads
  of its own bytes alone, and goes with the first line that may write
  there, sets a name it reads or changes what its bytes read; a loop drops
  them all, an if keeps those both arms leave. Only a variable the lines
  after the if read as a place (a pointer - not a status each arm sets),
  and not two constants (`arm_decision`'s). Not in a shadow walk, nor where
  msize is read.
- **Bytes within them, by the path's tests** (`read_at`): a read inside
  such bytes - `mem[p + 32 len 4]` past `if mem[p] < 4: revert` - is that
  slice of them, `ext_call.return_data[0 len 4]`, where the conditions of
  the path put its end within their length (0x's isValidOrderSignature
  returns the comparison with the magic value: `return memory` three times
  before).
- **A field of a struct decoded from a copy of calldata** (`read_at`,
  `copied_word`): a word at a constant place, or the low bytes of one, that
  the path's tests put inside a copy of calldata at a constant place is the
  calldata's word - `mem[192]` of `mem[160 len n] = call.data[p + 36 len
  n]`, past the decoder's `require n >=' 160`: `cd[p + 68]`. Read again
  with every test of the path, as a call's input is, and kept only where
  the result is the calldata's alone; the variable the code set to the
  field is then that word wherever it is read (an event's data past writes
  that leave the copy unknown). Not a word the trace reads as a pointer -
  an offset of the struct: its name is the place of what it points to, a
  sum of calldata words there reads worse -, nor bytes that are no word of
  the copy (four bytes read one by one stay the one read the rounds make
  of them: c00825).
- **A signed test as an unsigned bound, for those reads** (`with_signed`):
  `x >=' c`, c a constant that isn't negative, says x isn't negative
  either - at least c, below 2^255: the ABI decoder's test of a struct's
  length. The facts' own bounds read a signed test only where the word's
  range is already below 2^255 (compare.cpp `bounds_into`); read so for
  every comparison, the bound changed the conditions lot 8's SafeMath
  forms are matched on (c00679's checked multiplications), so it is added
  to the facts of these reads only.
- **A long precompile line names a hash that holds a word of memory**
  (`vars.cpp` `name_precompile_words`, round 7's rule widened): the digest
  an `ecrecover` checks was a variable read twice - by the write of the
  precompile's buffer and by the call; the write dead, it printed in the
  line (c00771: 430 characters, its hash reading a field of a struct in
  memory, which the rule left to the memory pass as it does a bare word).
  A hash is named whatever it hashes; a word of memory, or arithmetic on
  some, is still the memory pass's to read.
- **A write of the bytes its range holds, where they were there when the
  arm began** (`mems.cpp`, the forward walk's SETMEM, `arm_entry_`; round
  10's rule): of two writes of the same bytes with no read left between
  them, round 10 keeps the second and leaves the first to the backward
  walk - which keeps it too where another path reads the bytes: a
  mapping's key and slot written to the scratch words before a test of the
  slot and again in each branch that stores it stayed twice (0x's
  executeTransaction). Where the state the arm being walked began with
  holds those bytes already, the write that made them is before the
  branch, the other paths' to read: this one is the copy and goes, what a
  write of the word tells of it kept (its floor, the path's write). A read
  of raw memory between the two made the second the copy before - the
  reads through the returned bytes' variable did, where they are now read
  as what was returned. Words at a constant place the trace reads as no
  pointer: where a pointer's word is set is where what is read through it
  is placed from, and the second of its writes stays (round 10's free
  pointer set twice: PoolManagerTest). Bytes one write made: those two
  paths each wrote before they met (`joined_`) are two writes to keep for
  this one, where the backward walk drops both (0x's Staking). Not in a
  loop's body, where no iteration begins with the arm's state.
- **A word of memory read in the store that reads it** (`output/
  ast_passes.cpp` `ReadInline`, round 10's rule for a word lot 8 left one
  read): the stores the text prints are lot 9's `set` and the transient
  storage's `tstore`, which the rule read as lines a word may not stand in
  (a STORE's value alone was one): `_9 = mem[q]` then `totalSupply[_8] =
  SafeMath.sub(totalSupply[_8], _9, ...)` kept the name the folded check
  and the store shared wherever the two lines were adjacent - they are,
  once the scratch words' second writes no longer stand between them. The
  value of such a store is read as a STORE's; its place stays a place.

Round 12, buffers and structs across joins and loops (`simplify/mems.cpp`,
`mem/memory.cpp`, `simplify/joined.cpp`; `tests/r12_low_zeroes_test.cpp`,
`tests/r12_buffers_joins_loops_test.cpp`):

- **The low memory nothing wrote** (`MemState::low_`, `least_start`): a
  call's memory is zeroes where nothing wrote, and the state keeps what was
  written since the start - the spans at constant places, the ranges at the
  others. Such a range says where its write was only as long as what it reads
  stays: a variable set again (the next iteration's buffer), the free
  pointer's word written through and then moved, a loop - and the state then
  forgot that anything was zero. It keeps, of each write, the constant its
  start is at least where it is made (the floors there: the memory model's
  positions, below 2^64), and when the range goes, that constant: every write
  no longer placed started at or past `low_`, so the bytes at constant places
  below it that no span holds are zeroes, whatever became of the variables. A
  write whose start nothing bounds ends it, as before. What it is for: the
  empty bytes at 96 of `if not return_data.size: p = 96 else: p = <a buffer>`
  (zero: nothing ever writes there), without which round 11's join
  finds nothing at `p` in any function with a loop.
- **At a loop's head** (`verified_head`, `LowZeroes`): where the loop's
  summary places a write nowhere, the low memory known before it is one more
  hypothesis of the walk of the body: at each way back to the head, the
  constant the iteration's writes start at or past, and the words at constant
  places it wrote; what both sides share is the next hypothesis, until a walk
  leaves it as it was (induction). The memo of these walks is keyed by all a
  state knows (`MemState::key`), what is fresh with it.

  On 1,270 texts of the corpora (the quick part): 382 reverts of raw memory
  fewer, 7,100 writes, 9,790 references to raw memory, 409,000 characters - a
  read of memory nothing knows keeps every write before it that it may see.
- **What two paths leave at the places of their merge variables**
  (`simplify/joined.cpp` `join_arms`, `MemState::place`; round 11's `join_bases`,
  generalized; `tests/r12_buffers_joins_loops_test.cpp`): for each variable the
  two arms of an if end with - found from the end of each arm up, through the
  checks on the way: a buffer made behind the test of its allocation -, at its
  values a_t and a_e: what the one arm holds at a_t + k and the other at a_e + k
  alike is what memory holds at `p + k` past the join; a word both know, each with
  a value of its own, is a variable set to it at the end of each arm where a line
  reads that word through p or through a variable p is copied to, a join further
  out (`PlaceReads`; a struct each arm fills: `_n = ext_call.success` / `_n = 0`),
  the arms' own where they end with one; the bytes as many as such a word says
  (the message one path got, none in the other: `_n = return_data.size` / `_n =
  0`) are the name's many, or 32 times the name (an array of `_n` elements, none
  in the other), where what they are made of has none either when the name is 0;
  two variables that keep one constant difference on both paths are one and that
  much more (`_225 = _223 + 256`: a relation of the walk, the lines after read the
  first). Every statement is of the values at the end of each path, which are the
  values past the join on that path. Where the word at p itself is known so - a
  length -, the lines past a check of it are no longer read as one arm's (round
  6's `arm_decision`): both arms' are known - but the pointers that arm left at
  constant places (`Pending::pointers_only`: the free pointer where no bytes were
  returned is the one before the call).
- **Facts beside the pieces** (`MemState::placed`): a piece at a place that
  is a variable would leave every read the walk can't tell apart from it
  undecided, and two merge variables may both be 96: what is known at such
  places is kept beside the pieces, each fact true by itself - no read is
  left open by one, what the pieces leave of a read is asked of them
  (`read_placed`, one after the other from its start; `Forward::read_at`:
  within one of them, by the tests of the path). A write, a variable set, a
  store, a call drop or cut them as they do the pieces; where two paths meet
  a fact stays that both know, as a fact or by their pieces; at a loop's head
  they are hypotheses like the pieces (round 8).
- **What is allocated after isn't there** (`MemState::Piece::below`): p is
  one of two places, so nothing says how far past it the next buffer is, and
  the first line that wrote at the free pointer forgot the struct. A fact
  keeps the word of a pointer its bytes end at or below on both paths (each
  arm moved the free pointer past what it made): a write that starts at that
  word, or past it, isn't in them. When the word changes, what it held - the
  state's value of it, the name that holds it - takes its place, or the fact
  says nothing of it any more.
- **An error's text each arm sets** (`conds.cpp` `sink_numbers`): the code of
  two checks' ends shared - `_7 = '77'` on one path, `_7 = '82'` on the other,
  one `revert` past the join that encodes the word -: a revert whose data reads
  a variable each arm leaves at a number of its own is each arm's last line,
  with its numbers (round 11's `sink_tail` did it for data in raw memory). An
  arm that ends with an if whose branches each leave one - three checks of a
  struct, the last two in the first's branch - gets the line as it is, and
  its own if is next: in four copies at most (`number_ends`).
- **A local computed from a slot, past a store of the slot** (`snapshot`): a
  message's hash made of a nonce, kept at a constant place and read past the
  line that moves the nonce on, was raw memory; the word is given a name before
  the line, as the words of a buffer are (round 7) - not at a place a hash of
  the trace reads (the scratch words), nor a pointer's.
- **A constant given to a variable that is a buffer's place on another path**
  (`floor.cpp` `merged_place`) is its floor there: past the join `p` is at
  least the lesser of the two, 96, so a write of the free pointer's word leaves
  the bytes at it. So is a sum of lengths each path sets such a variable to
  where it knows the pointer (`_168 = 83 + ceil32(a) + ceil32(b) + 384` on one,
  `51 + ...` on another: the end of the text a message begins with): a variable
  set on two lines has no value for the algebra, and what is written there
  next, of a length no test bounds, might have been over the free pointer's
  word - which every pointer read after then was.
- **Pointers past pointers** (`floor.cpp`): what a variable set to the free
  pointer's word is at least was a constant; the word's own floor may say where
  the allocation before it is, `_14 + 96`, the struct at `_14`. A variable set
  to the word keeps that (`pointer_floor`, round 6's in the loops' walks
  alone), one set to the word and more the word itself while no line moves it
  (`past_pointer`: `_290 = mem[64] + 32 * n + 320` is past the struct at
  `mem[64] + 96`, over a call too, which may store the slot n was read from;
  and a sum of the variable that holds the pointer, where it reads state - the
  algebra has the others by their value), and where two paths meet a floor is
  compared with what each path left with that path's own floors (`floor_join`:
  `_418 + ceil32(n)` on the one is at least the `_14 + 96` of before the if, as
  `_418` is): a floor made of no variable against one that is, too (`992 +
  ceil32(a)` before the if, `tmp79 + ceil32(b)` in the arm), and where neither
  path's is at most the other's nor what was before, what the two share of the
  lengths of the calldata and of what earlier calls returned (`fixed_part`),
  not the constant alone - also where what the word was before the if holds on
  both, but says less: 128, where both moved it past `160 +
  ceil32(return_data.size)`. So a struct made before a row of ifs that call and
  allocate stays known past them. And the word is at least the variable that
  read it (`_5 = mem[64]`, then `mem[64] = mem[64] + 96`: past the struct at
  `_5`), in every pass's floors. A line that changes what such a floor reads
  leaves the floor of that (`weaker`), or the constant it is at least where
  nothing of the sum is left (`left_of`); a line that writes no memory leaves
  what is read from it. A sum whose floored words stand inside a term - the
  free pointer moved past an array measured by the names that hold its ends,
  `64 + _16 + floor32(_19 - _16 - 33)` - has no lower sum: the variable set to
  it is at least it (`var_floor`), and it past a constant. The floors of 64
  variables are kept, the last ones set (24 before: the end of an iteration of
  a swap's loop sets forty names, and the pointer's floor went through the
  first); a variable a loop doesn't set, at least what no line of it changes,
  is at least that at every iteration, whatever the walk of a body of more
  names than that has forgotten (`loop_floors_of`). A chain of allocations is
  followed floor by floor: a
  floor made of one other pointer and what no floor says anything of - a
  length, a variable without one - doesn't count in the depth the comparison
  goes to (`facts.cpp` `link_floor`).
- **A place an earlier call's results say, across a loop of other calls**
  (`forget_loop`): what was written past the `ceil32(return_data.size)` bytes
  of a call made before the loop stays - each call's results are its own -,
  as `forget` keeps it past a call; not the word of a pointer (round 8: a
  name past the loop, not the sum of the lengths it is made of).
- **What a call returned, checked below 2^64** (`simplify.cpp` `SingleCalls`):
  a word of a call's return data is one of the small words (round 5: a position
  it is in doesn't wrap) as a word of the calldata is, where the code tests it
  before any position reads it and the call runs once at most - on no line of a
  loop, one line of the trace or lines of branches one of which runs -: it is
  the same word wherever it is read. The words are looked for again after each
  memory pass (`Driver::renew_small_words`): the check of an offset or a length
  read from the memory the return data was copied to is one of the call's word
  once the pass reads it there.
- **The tests of the path as inequalities of integers** (`algebra/entail.hpp`
  `follows_le`; `tests/r12_decoded_returns_test.cpp`): a decoder tests sums -
  `p + o + 31 <' p + L`, `L - o >=' 352`, `p + o + 32 * n + 32 <= p + L`, `i <
  n` -, and the comparisons used a test where it shares a side with what is
  asked or bounds an expression by a number. Where no side of a test can wrap
  (every word it is made of below 2^64: by its range, by another test, as a
  small word; the words of the place the bytes lie at, p, as a position's - not
  an offset read from memory, which may be anything there) it says I(y) - I(x)
  >= 0 or 1 of the integers of its linear forms; what is asked, I(b) - I(a) >=
  0, follows when it is one such difference, or a multiple of it, or of two,
  and what the ranges say is at least 0 (`i < n` 32 times: 32 * i + 32 <= 32 *
  n). Checked against the EVM's own comparisons on random tests and words. An
  index the contract is given (`i < n`, i a word of the calldata) is a word
  below 2^64 by the test, and so is the place it makes in the copy. A length
  rounded up to words says what it is, n <= ceil32(n) <= n + 31, as a test would.
- **A place the copied data's own words say** (`simplify/in_copy.hpp`): a word
  `mem[p + o + 32]`, o the first word of the bytes a call returned and the code
  copied to p, is `ext_call.return_data[o + 32]` where the tests put it inside
  the copy - the struct, the string, the array an ABI decoder reads -, and
  `mem[p + 32 * i]` of a copy of the calldata, or of an array's slots, its
  element (32 * i a sum of words or one mask moved up: `in_rows`). An offset or
  a length read so, that positions are made of, stays memory's word until the
  test that bounds it is one of the call's (`mems.cpp` `kept_place`, package
  4's rule for the calldata's words, for both: read as the call's word in its
  own test first, and in the line that sets a variable a test bounds; the
  small words looked for again, then its other reads): the call's word
  unchecked would be one that may be anything. A pointer a loop moves
  through the copy is the place where it starts and the loop's index
  (`simplify/filled.hpp` `in_step`: of the variables every CONTINUE moves by a
  number, each by the one it moves by one: `s = s0 + 32 * (i - i0)`), an index
  below 2^61 where it starts at a number: gas is a word of 64 bits, and each
  jump back costs 8 of it. The low bytes of a word of the calldata read so are
  that word's (`memory.cpp` `low_bytes`: `cd[p + 36] == uint32(cd[p + 36])`, a
  decoder's check of a value's type, not `cd[p + 64] >> 224`).
- **What a loop copying checked words leaves** (`simplify/filled.hpp`): an
  array taken out of the calldata word by word, `require cd[idx] ==
  address(cd[idx]); mem[s] = cd[idx]`, stays a loop - its test may revert -,
  but past it every iteration went on, and did what the loop without the test
  does: a copy, whose one write (`loop_to_setmem`, its proofs) is what memory
  holds there. A word written cleaned where the test says it is the word itself
  is that word. The array's elements, `mem[p + 32 * i]`, are the calldata's.
- **Arrays a loop fills with a function of its index** (`simplify/rows.hpp`
  `rows_of`, `MemState::place` with a stride): where every place an iteration
  writes moves by a number (D) from one to the next, none is written twice (the
  places apart as ranges, or by their residues by D) and the loop is left by its
  condition alone, the word at start + D * i is, past it, what the iteration i
  wrote there, for each i below the trips - an expression of the index where it
  reads nothing the loop changes. One such family of words is a fact with a
  stride: the array of the structs' places (`a + 32 * i`: p0 + 96 * i), a field
  of each (`p0 + 96 * i + 32`). A read at a place that is a row of it, the index
  below the trips by the tests, is that expression of the index; `arr[j].x`,
  two reads, is the calldata's word. A write beside the field in every row
  leaves it, any other in the range ends it. At a loop's head they are
  hypotheses like the pieces (a loop that writes one field of each struct, its
  place read from the array, leaves the others); the loop's own test, `i < n`,
  is a condition of the path in its body. What is known past a loop stays beside
  the word its last iteration wrote (`last_piece`, round 6), which is one of the
  writes it was kept through.
- **A slot's value a variable holds** (`MemState::hold_slot`,
  `tests/r12_held_words_test.cpp`): memory made of a slot before a call is
  forgotten with the slot at the call, which may store it anew - the bytes in
  memory stay what they were. Where a variable was set to the read of that slot
  and nothing stored it since, they are made of the variable, past the line
  (`_6 = token` over a call, `approve`'s data encoded from `token` before it and
  passed on after); a field of what the variable holds, those bits of it. No
  name more: the snapshots (rounds 7, 12) are for what no variable holds.
- **The variables an arm sets behind its checks** (`mems.cpp` `end_sets`): the
  names a join makes are set at the end of each arm, after the check whose
  branch holds the rest of the arm - the code's own variables, set at the end
  of that branch, are the arm's as before (what each is beside a word of memory:
  round 6's `join_rels`).
- **The last walk** (`simplify.hpp` `held_reads`, after `name_values`): a read
  of memory the passes left raw, the word a variable of the trace was set to or
  bytes of it, nothing written there since, is the variable: `_29 = mem[p +
  160]` and `address(_29)`, not `mem[p + 172 len 20]`, in the line after. The
  write that stood between the two may have gone in the walk before: a dead
  write is only known dead once every read is resolved. It resolves nothing
  else and renames nothing - the names are those the text has. A line the trace
  holds in more than one place (`repeated_lines`: an ending two branches share,
  printed once after the if) reads a name only where all its places do: a name
  of one path would make them two. What a variable is where two paths meet is
  asked of every word at a constant place that a line sets a variable to
  (`set_words`), not of the pointers' alone as in the rounds: `_10 = mem[256]` is
  the share that each path of a checked multiplication left there and in `_12`
  (cToken's seize).
- **A pointer a field holds, in the walk that verifies a head** (`mems.cpp`
  `known_`): `p = mem[s + 64]`, then `mem[p + 32 * i + 32] = x` in the body of
  a loop: the algebra has p as what the trace sets it to, the read, so the
  write was one anywhere and the hypothesis of the head - the field among it -
  fell with it: no loop that fills an array a struct points to was verified.
  That walk reads such a variable as the value the hypothesis has at the place,
  while nothing changes either; its lines go nowhere, and the walk that counts
  writes the value in the line. The summary the hypothesis is made with leaves
  a write at a variable the body reads from memory, where no floor says how far
  it is, to that walk (`forget_loop`, `loaded_names`): applied as one that may
  be anywhere it took the field before the walk could check it. Two shifts of
  one field of a word (`32 * (x >> 248)`, `64 * (x >> 248)`, each one mask) are
  multiples of one number for the ranges (`algebra/ranges.cpp`
  `field_at_zero`): the end of the first array is at most the free pointer past
  both.
- **A place a variable holds, as the sum it was set to**
  (`MemState::hold_sum`): a buffer's place that is a long sum of lengths stays
  in its variable (round 5: `long_sum`), and what the code wrote at the free
  pointer before it read it lies at the sum itself, which nothing related to
  the variable: `mem[_154] = 100` written at `ceil32(a) + ceil32(b) + ... +
  640`, read at `_154`, was raw memory - the more of the pointer's value is
  known, the more often. Two ranges undecided as they are compare with such
  variables as their sums, while neither the variable nor a word of the sum
  changes; so do two the algebra knows to meet, by the variable's one value:
  how far one starts past the other is a number between the sums alone.
- **Places a number apart** (`memory.cpp` `by_distance`): `p + n + 32` and `p + n
  + 36`, n a word the contract is given that no line tests, were left undecided
  by the algebra, whose sums may wrap between the two - a selector written at the
  one, its argument at the other, kept as two raw writes. They are where bytes
  start and end that a line which runs reads or writes: memory costs the square
  of its size, so both are below 2^64 and in the order the number says. Of places
  alone: not of a word that is only a value (`word_le`).
- **The free pointer and the paths' variable, one place by two names**
  (`mems.cpp` `relate`, `read_from_related`): where two paths allocate, each at a
  place of its own, a join leaves the variable they set (`_2864`) a number away
  from the pointer's word (round 6's relations), and what they wrote at the
  variable's places. A sum past the variable is written past the pointer's name
  where a line read it (`in_sums`): the places of an image built in two dozen
  pieces are numbers apart again, whichever of the two each was reached from. And
  a call's data read at the pointer, which a loop past the join filled, is what
  the paths left at `_2864 + 288`: its selector, its first words.
- **A returned struct taken apart past its copy** (`mems.cpp`
  `with_lower_bounds`): `p` is where the call's data went, `p +
  ceil32(return_data.size)` where the struct made of it is; its first word
  written, the second of the copy was no longer known - the size may be 32. The
  path checked it, `return_data.size >=' 256`: such a bound of what a call
  returned keeps the pieces apart from the write as one of the calldata does
  (round 6), and pieces at constant places too, but the words read as pointers.
- **A call's data as long as two reads of the pointer are apart**
  (`short_slices`): the encoding's end is the free pointer plus 36 on both
  paths of an if, `_8 = mem[64] + 36`, and the data from the pointer to it was
  left `mem[mem[64] len _8 - mem[64] + 96]` where the length comes to a number
  - so that a slice of a few bytes doesn't show as a selector (round 5) -; one
  of 36 bytes or more is a call's data.
- **Words each path leaves that read locals** (`MemState::join_words`): the
  value may read words at constant places (`mem[256] * _7`), where old
  compilers' code keeps its locals; not other memory. And the words as far past
  where a word at a constant place points, the free pointer that each path moved
  its own way: `mem[64] + 32` past the join, a flag that is 1 on one path and 0 on
  the other at the head of what the function returns. And a word one path holds
  whole and the other in parts, the two bytes a line of it wrote beside those that
  were there (a write says only what it changes: c00785's `ltv`): the parts make
  all its 32 bytes, so that nothing else lies in it once the name is.
- **Bytes of the calldata one after the other** (`memory.cpp` `next_place`):
  the lines of a loop written out read `cd` at `40 + (1 + (1 + 0)) + p` until
  the next pass; each byte the next of the one before, one read of the calldata
  (`cd[p + 40] >> 224`), not four of them moved and or-ed. A sum of two equal
  rounded lengths, one mask for the algebra, prints `2 * ceil32(n)`.
- **What the walks of a loop's body are remembered by** (`MemState::key`): the
  names a state holds - of reads, slots, sums - too: a walk from one state
  keeps by them what a walk from another with the same pieces forgets.
- **A length read in the place a loop writes at** (`verified_head`): an
  encoder's loop writes past an array, at `mem[64] + idx + mem[p +
  ceil32(mem[128]) + 160]`: the word at 128 counts as a pointer's (a position
  reads it), and of those the head keeps the floor alone, so that a pointer
  stays the word it is past the loop and not the sum it is made of. A word
  whose value is no sum is as short: the array's length is one more hypothesis,
  without which the loop wrote anywhere.
- **The names a big loop sets** (`effects.hpp` `kMaxNamed`,
  `loops/analysis.cpp`): a summary keeps 32 places of each class of state, and
  past them says "anywhere"; a loop, a branch, that sets forty names set any of
  them, and nothing that reads a variable - a buffer's place, a floor made of
  the pointer before it, a check of the path - held at its head or past it. Of
  the variables and of the calls' ids, told apart at a glance, it keeps 128,
  and of a loop's variables all.
- **What the zeroes of the low memory cost a loop's head** (`verified_head`):
  they are one more hypothesis of the probes, so a head could run out of its
  rounds, or the function of its steps, on a loop whose pieces settled before -
  and keep nothing. The walks made for the zeroes alone are on a budget of
  their own; when they run out, or the rounds do with the zeroes still changing,
  the head is verified again without them, as if they had not been known.
- **A hash only slots read** (`vars.cpp` `wide_key_cands`): the id of a batch,
  `sha3(targets, values, ...)`, known once its buffer is, was written out in
  each `stor8[...]` that reads it: named at the first (round 6 wrote such a key
  as its name where another line had made one).
- **A word of the calldata at an offset the calldata says** (`vars.cpp`
  `wide_cd`), read where the memory it was copied to was read: a decoder's
  chain of offsets, `cd[_param1 + cd[32 * idx + _param1 + 36] + 100]`, written
  out in each test, key, call's or event's bytes that read it. Printing wide
  (40 characters), it is named as a word of a buffer is, at its first reader;
  the calldata doesn't change. A name read once in the end is put back,
  counting the lines as the text has them (`count_text_reads`): the line both
  branches of an if begin or end with is one, the name's own among them. These
  names are made before the lines that print long are looked at
  (`name_values`): a line that reads such a word is long for it, and what those
  lines repeat is around it - `31 + cd[...]`, set anew before each -, with the
  checks a check before them decides out already. So are the words of what a
  call returned at an offset its first words say. The first bytes of such a
  word as a mapping's key (`stor10[Mask(128, 128, cd[32 * idx + _param2 +
  36])]`) are named as round 6 names a slice of memory there.
- **One name for one word** (`vars.cpp` `word_copy`, `named_rec`,
  `reads_loop_var`; `tests/r12_word_names_test.cpp`, `r6_named_chains_test.cpp`).
  A length read twice had two names - `_58 = mem[_18 + 160]` with `_88 =
  mem[_18 + 160]` ten lines above, the trace's own two reads, or one of them
  made for a line that printed long -, and `p + 32 * _58` beside `p + 32 *
  _88` says nothing of how far they are, to the reader nor to the passes after
  (a loop between them might write either): a variable set to a word another
  one holds reads as that one while both hold. The base of the places past
  lengths that names are part of - `_139 = _134 + ceil32(cd[_138 + 36])` - is
  looked for again once those names are in the sum: each allocation wrote the
  whole sum anew. And a loop's variable past its loop, the length of a number's
  text its iterations counted, is a term of the base of what follows as any
  other length, where round 6 left every loop's counter out of a base. A short
  read counts too, of the calldata or of what a call returned at an offset the
  code computed, where a variable was set to it (`held_read`): `_36 = _9[_7]`
  read again at each step of an iteration is `_36`. What a loop leaves in its
  variables is known where the length its test reads is in memory
  (`induction_reading`), and so what the buffer past it is based on. The words a
  RETURN gives back read as the names that hold them; one that none holds, past
  an if whose paths are long, is set in a variable at the end of each
  (`returned_on_paths`), for the folder to write the return there: a page of
  lines nested under one check, for the word `mem[_9 + 64]` that differs, was the
  price of knowing the rest.
- **A length and the data after it are two things** (`memory.cpp`
  `words_then_data`): an encoding taken whole from what a call returned or from
  the calldata, `X[o len n + 32]`, is its words and its data, `Array(len=n,
  data=X[o + 32 len n])`: a run of whole words and a run of as many bytes as the
  last of them says (or as a variable or memory does, which may be that word), no
  fewer for the words before it, stay two parts of a buffer.
  What is one is made one: the last bytes of a word cast to as many
  (`plain_bytes`), a run of zeroes that ends with the zero bytes of a word (`0,
  address(x)`, not `Bytes(44, 0), Bytes(20, address(x))`). The length of an
  array may be a word still in memory (`passes.cpp` `word_of`: `Array(len=mem[256],
  data=...)`), and a line the last walk reads names in is looked at again for the
  arrays it then holds (`held_line`: a length that is a variable now).
- **Where a loop's pointer ends** (`loop_rels`): its distance to the free
  pointer's word was kept where it read no memory; a length the loop's test
  reads from memory is the variable that holds it there, when the loop changes
  neither: the data of a call, `mem[64]` to `s`, is `32 * _3 + 32` bytes long.
  That the loop doesn't write the length it tests is decided with the floors at
  its entry (`loops.hpp` `induction_reading`): `while i < mem[a]: mem[t] = ...;
  t = t + 32`.
- **A few bytes copied one by one** (`loops/rewrite.cpp` `given_element`): a
  loop of two to eight iterations whose writes are bytes of the calldata or of
  what a call returned - a selector's four, read there since the copy they came
  from is known - is its writes, as one that copies elements of memory (round
  5).
- **Copies the tests of the path make lines of** (`loops/rewrite.cpp`,
  `tests/r12_decoded_returns_test.cpp`, `r12_buffers_joins_loops_test.cpp`): the
  array a decoder copies out of the bytes a call returned, `while idx < p + o + 32
  * n + 32: mem[s] = mem[idx]`, to a buffer past them. Its end is no less than its
  start where p is below 2^64, which an allocation's two tests say (`p + k >= p`,
  `p + k <= 2^64 - 1`: `alg::small_by_tests`, in `place_facts`); and source and
  destination are apart by the test that the array ends within the bytes, `p + o +
  32 * n + 32 <= p + return_data.size`, the buffer starting at `p +
  ceil32(return_data.size)` or past it (`ends_before`: `alg::follows_le`). A loop
  tested where its lines end alone, whose test holds where it starts as well, is
  the one with that test at its head (`tested_first`): the same iterations, and
  past it the variables one step behind - `while True: assert s < 24; mem[p + s +
  96 len 1] = mem[p + s + 32 len 1]; if s + 1 < 24: s = s + 1, continue` is a copy
  of 24 bytes, then `s = 23`. That a line before the loop wrote at p, its gas paid
  (`paid`), is asked with what the path tests of the number of bytes it wrote: a
  call's answer is copied first, `return_data.size >=' 96` tested after.
- **Three forms of the printer** (`output/`): the first
  bytes of a word a call returned, moved to the top of a word, as that word's
  top bits (`exp.cpp` `returned_top`: `Mask(32, 224, ext_call.return_data[0])`,
  as the calldata's); the first bytes of a word of the calldata compared with a
  constant whose other bits are 0, those bytes (`calldata_top_eq`: `call.data[p
  len 1] != 0x22`, for `Mask(8, 248, cd[p]) != 0x2200...`); a key packed as a
  text and an address after it, the address across two words of the hash, as
  the two (`sha3('interestEnabled', Bytes(20, address(_param1)))`).
- **A pointer and the variables made of it** (`mems.cpp` `relate_sum`, `join_rels`,
  `hold_rels`). The algebra gives a variable no value that reads memory: `_135 =
  mem[384] + ceil32(s) + 859`, where an encoder's last loop writes, had nothing to
  do with the free pointer, `mem[384] + ceil32(s) + 475`. While neither that word
  nor the variable changes, the two are 384 apart (a relation of round 6, the
  variable's own value). At a join where one path knows what the pointer's word is,
  `_164 + 576`, and the other only that the variable is that word, `_419 =
  mem[64]`, the variable is the word past it too. And every relation - of a join,
  of a loop's end, of a variable moved by a number - is a sum in the state of the
  memory (`hold_sum`): a write past the variable leaves what lies past the word,
  and is read from either.
- **What a write leaves of what reads memory** (`memory.cpp` `write`, `survive`): a
  piece whose value or place reads bytes that the write may reach is forgotten,
  unless the place read as the sums held say (`hold_sum`) is away from it.
- **Words made of fields** (`memory.cpp` `split_word`, `one_word`; `vars.cpp`
  `wide_parts`, `bytes_named`). A sum (a product) of multiples of 2^z, z a whole
  byte, is a field at z in memory as in a slot: the end of a call's data, an amount
  that is a sum moved up before 28 bytes of the next word. The other way, fields
  that are bytes of one word of memory, each where it is in that word - an id made of
  a hash with a byte of its own set in it -, are that word with those bytes: a slot
  is given it whole, not a struct's fields, and where two lines read it, an event's
  topics and what the function returns among them, it has a name. So are the bits of
  one hash, each where it is in it, with a type set among them - of the variable that
  holds the hash too (`alg::holds_hash`) -, and a mapping's key put together so in
  each line that fills its record (`key_of_parts`). A field written where it is
  read from, the rest of its word cleared - `mem[p] = mem[p len 4] << 224`, the
  bytes after a call's data - is a write of those zeroes alone (`mems.cpp`
  `narrowed`).
- **A slot's word past the line that stores the slot** (`mems.cpp` `snapshot`): a
  struct in memory filled from slots, read past a call that may store them or past
  `deposits[id] += amount`, was lost with the slot at that line. A variable is set to the
  word before it, for every slot the line may store (round 7: calls, whose slot no
  variable held), but where the store writes what the slot holds, nor where the
  line reads an element that may be another of the array it stores: no line past it
  would know the word.
- **Words left in memory, named** (`mems.cpp` `named_raw`, after `name_values`). The
  words of buffers that two lines or more still read, a length in a loop's test, in
  the place of the zeroes past its bytes and in the length of a call's data, have one
  variable, set before the first of them. The code had it; the rounds put its value
  in its readers by all the floors and sums they know, and the naming, which knows
  fewer, gave each reader a name of its own, read once, put back. This walk knows
  what the rounds knew. A part of such a word that lines in both arms of an `if` read
  (the byte an RLP decoder tests) has its name before the test.
- **A value stored by its parts** (`passes.cpp` `whole_stores`, before `name_values`).
  The store of a word made of parts is split into its fields for the rounds
  (`split_lines`). Where the stores side by side make all the bits of the slot and
  the word they make stands elsewhere in the trace - a registry's id, made of a hash
  and a type: the key of its record, and the element pushed on the list of the ids -
  they are the one store of it again: one name for the value, and a list of words, not
  of structs of one slot (c00551, c01055). (An `or` has its operands in the order the
  code put them together: the parts are compared as a set.)
- **A copy that goes on past its first word** (`mems.cpp` `from_first_word`): a
  library copies n >= 32 bytes as a word, then the n - 32 bytes after it, each a write
  of its own to a place a sum away. Where the memory knows the n bytes at the source as
  one piece - the calldata's, whose place no test bounds - the second write makes the
  two the whole copy (Wyvern's order, whose hash both paths of the copy make).
- **An array returned whole** (`mems.cpp` `read_at`, `counts_bytes`): `mem[p len 32 *
  n]` of an array of n - 1 elements is its length at p and its elements after it where
  n isn't 0, which `require n - 1 <= 2^64 - 1` says. Bytes are not read by every
  test of the path (round 7: a pointer resolved by bounds alone is the long sum of
  rounded lengths it is), but these are, when what they are made of has a word that
  says how many follow it.
- **A string of the storage in memory** (`mem/memory.cpp` `string_bytes`, `meet`;
  `simplify/passes.cpp` `length_of_arms`; `tests/r12_storage_strings_test.cpp`).
  solc copies `string name` as its slot keeps it: nothing where its length n is 0,
  the slot's word but its low byte where n is below 32, else the words at
  keccak(slot). Past these tests both paths hold the string's n bytes,
  `SALL(SR(slot))`, printed `name[all]`: by its definition (the machine's
  `getter_bytes`), the form it reads is the one the length decoded says, not the
  low bit, so for any word in the slot. Where the code tests the low bit, only
  after the check that it says what the length does (`stor & 1 == (n < 32)`:
  Panic(34)). The knowledge is a fact beside the pieces (`MemState::place`),
  dropped by any store; on the path where n is 0 the range has no byte, nor the
  value (`none_there`: any fact as wide as its range, `if n: mem[p len n] = ...`).
  The two copies, read by nothing then, go. The length decoded by two arms, `if
  stor & 1: n = stor >> 1 else: n = stor >> 1 & 127`, is `LENGTH(slot)` in the
  rounds already. The storage's analysis reads such bytes as an access of the
  length (`StringReads`), the place it is of given to the text. Switched off
  (`mem::kStorageStrings`) until its texts have been read.
- **A place told by the tests before it** (`mems.cpp` `place_by_tests`; `tests/
  r12_told_places_test.cpp`). `buffer[t - 1] = c` after `t - 1 < buffer.length`,
  `result[i - start] = x` after `i - start < result.length`: the place is k times
  the word the test compares plus a rest, mod 2^256, whatever t, i and start are.
  The word is below the test's other side, itself below 2^64 by the tests before;
  so nothing wraps, the write is at the rest or past it, and the words before the
  array (its length, the free pointer) stay what they were, at every iteration of
  a loop (`verified_head`): the digits of a number written from their end, a page
  of a list.
- **A write that was made had fewer than 2^64 bytes** (`write_made`): gas pays for
  them. An old compiler's array argument, whose length no test bounds, is copied
  to 160 by `mem[160 len 32 * n]`: past that line `32 * n`, as a word, is below
  2^64, and what is written at `160 + 32 * n` isn't at 64. This, the places told
  by tests, the arrays one path alone has and the pointer's word through a chain
  of joins are switched off (`kToldPlaces`, `simplify/joined.hpp`) until their
  texts have been read; so is what tells a slot of a mapping in a mapping from
  another mapping's own, a hash hashed where the other has a small number
  (`kNestedSlots`, `simplify/effects.hpp`).
- **Lengths that are how far two places are** (`vars.cpp` `lengths_of`,
  `name_lengths`): `mem[_83] = _82 - _83 - 32`, the length of an encoding that ends
  where each of two paths left off, once known stood in each line that reads the
  word. A difference of places that is the length of some bytes of memory, or that
  length rounded up, and that two lines read is a variable set before the first;
  one that a call's or an event's data reads, once is enough. An operand of a
  checked operation stays as the check has it. In the same way a sum that is k
  times a variable's value is k times the variable (`as_multiple`: `_47 * _10` for
  `_47 * _121 + _47 * _196`, which the check divides by `_10`).
- **A value that a variable of the code's own holds** (`vars.cpp`
  `name_long_exprs`): a long line that computes again a product or a quotient some
  variable was set to reads the variable, no second name made: the check of a
  product a fee is a factor of, `if x != x * _7 / _7 and _7`, and the product itself,
  among a call's arguments, `_7 * x`, have the same two names - which is what
  SafeMath's calls are found by. A word a call returned reads as the name that a
  check before the line gave it, however short, there too.
- **Names nobody needs** (`vars.cpp` `put_back_next`, `put_back_words`,
  `copies_out`; `mems.cpp` `count_raw`). A word of memory that a variable is set to
  for the next line alone is read in that line - asked again at the very end, where a
  later pass took the other readers away -, a variable set once to another, `_4 =
  _21`, or to the word of memory another holds (`held_reads` says so of the line), is
  that one while it isn't set again, and a line names a word once: a part named
  before it reads as its name in what is named next (`name_word`). A hash of memory
  that the code holds in a variable is read in the one line left that reads it, the
  digest it is part of having a name (`hashes_once`), while that memory is
  unchanged. A choice made by an if, `if a: v = a; else: v = b`, reads each of the
  two once, as its line does (`v = a or b`: `one_choice`).
- **A buffer's word that the code reads again** (`vars.cpp` `read_again`,
  `Env::kept`). The rounds put a variable's value where it is read as long as the
  word it was read from is unchanged. Where only the floors say so - a write at the
  free pointer, past the array whose length `_103 = mem[_2]` is -, the variable
  stays now, if the code reads it twice or more: `while s < _103`, not `while s <
  mem[_2]`, a loop that for a pass that knows less may write its own bound and is no
  copy; and every place made of the length, the free pointer's next one first, no
  sum that reads memory. The names' pass can't find those names again: what it knows
  of a pointer two paths moved is less than a round knew. A hash of memory the same.
  Not a word at a constant place, the pointer's or a local's: what it holds is known
  there, and one name for each reading of it hides that two places are one.
- **Places by the words that a check names** (`vars.cpp` `returned_offset`,
  `placed_word`, `wide_place`): a word at an offset of what a call returned that a
  place of the same data is made of, `ext_call.return_data[_13 +
  ext_call.return_data[0] + 32]`; the length of a string the calldata holds in a
  struct, where places are made of it; the base of a place past an array that the
  code measured by where it ends, `_65 + floor32(_71 - _65 + 31)`: each printed in
  full in every line that reads past it, and has a name.
- **Floors along a chain of allocations** (`floor.cpp` `split_floors`,
  `facts.hpp` `link_floor`): a floor that is one variable with a floor of its own,
  and lengths, is a link that costs no depth, here as where the decisions read
  floors (docs/alloc-floor.md): dozens of pointers down, the constant they are all
  past is still there.
- **A bound of a word and more** (`compare.cpp` `bounds_into`): `x + k` in [lo, hi] is
  x in [lo - k, hi - k] where that is an interval of words. `require n - 1 <= 2^64 -
  1`, an array made with the elements of another but the first, says that n is at
  least 1 - 0 - 1 is 2^256 - 1 -, so that its first word lies before the end of
  the data (`mems.cpp` `with_lower_bounds`).
- **A pointer a variable holds through a loop** (`mems.cpp` `verified_head`): `_307 =
  mem[64]`, then the loop: where an iteration leaves the word at 64, the variable
  is that word past the loop - one more hypothesis of the head -, and `mem[mem[64]
  len _307 - mem[64] + 2112 * n + 64]`, the data the loop filled, is a number of
  bytes.
- **An error built where its path left the pointer** (`conds.cpp` `moved_place`): the
  revert past an if whose arms leave the free pointer at two places ends each arm,
  as one that reads a variable of the arms does (round 6).
- **What the storage's printer takes from here** (`storage/`): a mapping's slot that the
  code keeps as data past its instructions and copies to memory to hash it
  (`hashed.cpp` `loaded_constant`) is a constant of the code as those it pushes;
  a getter that returns several lists as long as one of the storage names it after
  the one that returns it alone (`analyse.cpp` `names`: getPoolTokenInfo, past
  getPoolTokens); the top bit of a word read whole - a
  number's sign - is no field of it (`types.cpp`).
- **In the text**: a tested sum whose first term is negative is printed with its
  signs turned (round 5) but where its products share a factor and some are
  positive (`output/exp.cpp` `negated_sum`): `_50 * (-_129 + _267 + _268)`, as the
  lines that compute with it have it. A call's data, an event's, whose array's length
  got its name in the last walk is that array (`mems.cpp` `with_arrays`).

Round 12, the words the code keeps at constant places - the free pointer,
locals - across joins and loops (`simplify/mems.cpp`, `simplify/floor.cpp`,
`simplify/coalesce.cpp`; `tests/r12_constant_words_test.cpp`,
`tests/r12_variable_names_test.cpp`):

- **A word two arms leave different is a variable** (`join_const_names`):
  where nobody gave the word at 64 a name past a join, `_12 = mem[64]; mem[_12]
  = selector` might be a write of the word itself, and the pointer, and all
  that is placed through it, stayed raw memory to the end of the function -
  the first loss of the word in 918 of the 2,319 traces that read it raw. Each
  arm ends setting one variable to what the word holds there, and the word is
  that variable past the join: what a compiler does to keep a word of memory
  in a register. Exact whatever the arms do: the SETVAR is the arm's last
  line, its value what the walk knows the word holds there - or, for a word
  the trace uses as a pointer, the word read (`_v = mem[64]`) where one arm
  lost it. What both paths hold at the word plus the same constant
  (`MemState::meet`) is at the variable plus it (`name_word`). The name is one
  both arms end with already (the code's own merge variable), or the one a
  join inside an arm made (no `_47 = _46` at every level of a chain of ifs);
  only words some line reads get one, and a name no line reads goes.
- **A word a loop changes is a variable of the loop** (`loop_words`): the
  pointer of a loop that allocates at each iteration, a counter kept in
  memory. In the WHILE's setvars what the word holds before the loop, in each
  CONTINUE's what it holds there, where the body leaves the loop a SETVAR: at
  every head, and past the loop, the word is the variable - by induction on
  the iterations, nothing asked of the loop. The walk that verifies a head
  (`verified_head`, round 8) finds these words: each known before the loop is
  its variable by hypothesis, at least what the word is at least there; the
  walk says what it is at every way back; one not known at one of them is no
  variable, one every way back leaves as it was is its value, or a name set
  before the loop; a variable the loop has already that starts as the word
  does and that every way back sets to it is the name. A break is a way out like
  the test's: the SETVAR before it is of the lines after the loop, for the
  passes that drop what nothing reads and those that share names too
  (`Backward`, `coalesce.cpp`: what is live at a break is what is live there).
- **Two variables both arms end with at one value are one** (`twin_names`):
  the compiler's merge variable of the pointer it returns and the word its
  allocation left at 64. The lines past the join read the one as the other.
- **A write the path's tests keep off a pointer's word** (`pointers_kept`):
  `mem[p + 32 * n + 128] = x` past `if n > 2^64 - 1: revert`. The state and the
  floors decide a write by the floors alone; for the words the trace uses as
  pointers, what they leave open is asked again with the conditions of the
  path, and what was known of such a word - its value, the variable read from
  it, its floor - stays.
- **What a loop leaves, asked of the walk that knows the memory**
  (`forget_loop`'s hypothesis, `verified_head`): a write at a pointer the
  iteration reads from the word it moves on (`_381 = mem[64]`), of which the
  summary knows nothing, is left out of the hypothesis as a write at a place
  read from memory is: the walk of the body knows the word (its variable) and
  decides the write; placed anywhere by the summary, it took with it all that
  was known before the loop - the fields of the struct the body fills its
  arrays through (c00005: `mem[mem[p + 64] + 32 * idx + 32] = _381`). A word no
  line of the body writes is what it was, first; its variable where the walk
  finds it changed. The copies decided at the loop's start (`word_copied`)
  are decided with all that holds there.
- **The tests of the path** (`settled`, `both_hold`, `facts_with`): a MIN or a
  MAX they decide is what they say it is where a line reads it, the test of a
  loop included (with those no iteration changes); past an if both arms of
  which go on, what holds at the end of either holds; a loop's floors, and
  what each arm of a join knows of its own pointers, are decided with them -
  `600 + ceil32(n)` is at least 600 where n was checked, in that arm alone.
  Past a loop that only its test leaves (no BREAK, no path that falls off its
  body) the test is false: a fact of the path, and the bound a floor of the
  loop's variable (`floor_exit`): `while idx < p + 118`, then `mem[ceil32(idx)]
  = 0` - past the word at `p + 64`. Two tests say a third (`third_truth`): two
  truth values are not the same, and one of them is known - past `if
  uint1(stor[k]) == (n < 32): revert`, a storage string whose lowest bit is 0 is
  shorter than 32 bytes.
- **A variable set to a read that is a short value nothing changes** (the
  calldata, the context) is read as that value in the walk that finds it
  (`copies_`): the tests made of the word bound the places made of the
  variable. Not a number: that the variable is a place of its arm's is what
  `join_arms` reads.
- **The floors of the variables** (`floor.cpp`; docs/alloc-floor.md, "The
  pointers as variables"): a variable set from a pointer is at least that
  pointer plus what was added (`relative_floor`), one several paths set at
  least what they share (`shared_sum`), one a loop steps at least its start
  where every CONTINUE sets it to no less (`BodyFloors::next_head`), one an
  inner loop moves at least its floor inside it for the loop around.
- **One name for a value handed on** (`coalesce.cpp`, the simplifier's last
  step): `_24 = _22` in the arm that computed it, `_24 = 0` in the other, then
  `_31 = _24` and `_31 = 0` a level up - a register allocator's coalescing: two
  variables one of which is a copy of the other are one where neither is set
  while the other is still to be read for something else (liveness over the
  structured trace). Not a name a storage slot reads; not the variable a test
  reads and the one its arm hands it to (`if y: x = y else: x = b` is `x = y or
  b`).
- **A variable a loop steps that nothing reads goes** (`vars.cpp`,
  `Backward::setvars`): what the iteration before copied, read by its own
  step alone, is neither the WHILE's nor a CONTINUE's - and the loop is then
  the copy it was, one line.
- **What a `while True` ends with goes after it** (`loops/whiles.cpp`
  `without_end`): the assignments its ways out leave alike, once for them all,
  run where the body falls off its end, which is where the loop is left; after
  the loop they are the same, and the test that leaves it is the last line of
  its body, for the loop's head to have it.
- **A copy counted from a pointer two paths set** (`loops/rewrite.cpp`
  `placed_induction`): `while idx < _84 + 32 * n + 64`, idx from `_84 + 64` on:
  the sums may wrap for all the facts say, and the words between them have no
  number. But a line before read `mem[_84]`, and ran: `_84` is below 2^64
  (`place_facts`), asked too where no number of iterations is known, not only
  where it isn't a constant. As many bytes as a line wrote are fewer than 2^64
  too, and a variable two arms set is where each leaves it at a number or at
  what its own lines paid for (`paid_in_arms`): `_22 = 32 * n` past the zeroes
  of n words, 0 in the other arm - the length of what two paths return, copied
  in one line.
- **The start of a storage array read through a variable** (`HeldSlots`):
  `s = sha3(sha3(stor7, 11) + 3)`, then `stor[s] = ..; s = s + 1`: the loop may
  change stor7 for all its lines tell, and its variable couldn't be counted from
  that start. The variable set to the slot before the loop still holds it,
  `sha3(_90)`, which no line of the loop changes: `s = 0`,
  `proposals[_221].field_768[s] = ..`.
- **A pointer past its loop is itself** (`vars.cpp`): not the closed form of
  its last value (`253 * path.length + 3` for the pointer that started at `64
  * path.length + 192`): the place of what follows, at least its floor.
- **A failure's shared end in each path that built its message** (`conds.cpp`
  `sink_tail`): where the buffer is at a merge variable - each path's pointer -,
  the few lines and the revert that end them all are read once per path, each
  with its own message (aave's `'77'`, `'82'`...), up to 8. Not a return whose
  arms lost their pointer - each past a copy of a length nothing checks -: two
  copies of raw memory where one was (`sets_raw`). Nor where no arm made the
  buffer it reads (`made`: an arm writes within 4,096 bytes of where it points
  the variable, or points it at a number): each copy would read there what the
  one past the join reads. One place and two lengths, each arm having written
  its message there, is one of these too: `_18 = 28` past `mem[_61 + 260] =
  'FINANCE_EXECUTE_PAYMENT_TIME'`, 27 past `'FINANCE_EXECUTE_PAYMENT_NUM'`.
- **The folder** (`output/fold.cpp`): of two paths of as many items, the one
  that prints the most is the one that goes on (`heaviest_last`: an if whose
  branches join is one item whatever it holds - with a line of memory fewer the
  main path was as long as a failure's three lines, and the rest of the function
  nested under the check); an iteration's skip that sets a variable of its own
  before the shared end is a guard like the others (`guard_tails`), and where
  that variable only hands on what the iteration would have changed - `_30 =
  _27`, then `_27 = _30` with the `continue`, no other line reads it - the guard
  says neither (`set_through`); a short failure that three checks or more,
  nested one in the other, end in is each one's, a guard (`checks_deep`), also
  where both arms of an if end in it.
- **What two arms leave alike is after the if** (`share_ends`): the assignments
  both arms end with, once each arm's word is known - a line instead of two,
  and a variable set once: its value is known to the passes (a write at
  `mem[_64]`, a read at the sum both arms set `_64` to). Assignments change
  nothing but their variables; one moves past another where neither reads
  nor sets the other's. Not a product that a check of the arm tests on its way
  there: the two are one operation, `_17 = SafeMath.mul(334000, _17) / 100`, in
  each arm. Behind an arm's last check they are the arm's end too:
  every path past the arm runs them. One whose operands the check right before
  the if reads (`if not n: revert`, then `_10 = a / n` in both arms) goes before
  the if, beside its check, where neither the condition nor the arms have
  anything to do with it: `SafeMath.div(a, n)` as before.
- **The end of padded bytes, set on two paths** (`aligned_ends`): of `if not n %
  32: _30 = _13 + n + 160 else: <the zeroes>; _30 = _13 + floor32(n) + 192`, how
  far the variable is from where the bytes start is one value on both paths,
  `_30 - _13 = ceil32(n) + 160`, kept with the copies until either is set again:
  the length the code writes in front of those bytes, `_30 - _13 - 32`, reads
  back and rounds up for the next copy of them. (What each arm wrote in the buffer
  it made is `join_arms`', "What two paths leave at the places of their merge
  variables".)
- **Two ends that are one where an arm runs** (`one_ends`): `_38 = p + 224` in
  the arm where n is 0 and `p + 32 * n + 224` in the other, the end of an
  array's words; `p + 32 * bool(n)` where n is below 32 and `p + ceil32(n)`
  else, a storage string's. What holds at the end of one of the arms proves the
  two sums the same there (`none_there`: their difference has no term but what
  is 0, or a ceil32(n) less 32 for an n of 1 to 32), so that arm says the
  other's: both set the variable to one sum, one line sets it past the if, and
  what is placed after it is placed, whichever arm ran. Sums of what no line of
  either arm changes, a storage array's length among them. Not a product that
  the arm checks on its way there, however the two are written - `if n: _2 =
  SafeMath.mul(n, 65)`, 0 else -: the call is that arm's (`checked_product`). The
  variable is one two paths met in (`met_with`): a line that would print wide with
  the sum in its place reads the name. The end of an encoder's bytes is found with
  any whole 2^b added to what its test rounds (`AlignIfs`: `floor32(n + 79)` where
  the test is of `(n + 15) % 32`).
- **A copy known at the end of an arm** (`copies_`, `twin_names`): of an arm
  that alone goes on, all of them; of two that do, those of both. An arm that
  ends in an if of its own knows there that its two variables are one, and the
  join around it finds the pair.
- **The write right after a variable is set to the pointer** (`at_set_name`):
  `_31 = mem[64]`, then `mem[mem[64]] = x`, one place whichever way it is
  written; where the word is known as something computed - a sum, the low bits
  of an amount written over the pointer's word, `uint24(_154)` -, the write is
  placed at the variable, as those after it are: what is read through `_31`
  finds it. The variable is a place from then on, though the trace made none of
  it - an error's selector alone, no word after it -, and its floor is kept as
  one's is (`scope_of`).
- **What a test says of what is known is said in place**
  (`MemState::restate`): past `require return_data.size >= 32` the piece of
  `min(32, return_data.size)` bytes is one of 32. Not written again over the
  others: at a place past lengths nothing checks, `mem[ceil32(n) + ceil32(m) +
  192 len 32]`, a write may be of any word, and the free pointer's was lost at
  the test after each call (Solidity 0.5's decoders).
- **A copy in words of words read elsewhere** (`word_copied`, `words_apart`):
  a loop that copies a range word by word copies a word that memory held
  before it too, `mem[_p + 32] = mem[_q]`, where the two ranges are told
  apart: the range is that copy, whatever some of its words were read from.
- **Not a word of text** (`texts_there`): where each arm wrote its own message -
  `'unauthorized'`, `'not provider'` -, or its length in front of one of a few
  characters - `6`, `'fToken'` -, the words stay in memory: variables would make
  numbers of what the paths wrote. Nor two texts of three characters or more at
  one computed place, `'104'` and `'124'` (`short_text`; four may as well be a
  selector).
- **A variable set to one number** (`constant_names`) wherever it is set - the
  count of a list of one, read again by each iteration - is the number.
- **A word a variable holds is read as the variable** (`held_reads`, package
  3's): the last walk over the memory, after the names; a line both branches of
  an if have, where both hold the variable (`held_here`: it stays one line).
- **The word a function returns from an earlier call's bytes**
  (`returned_word`): resolved past another call too, now that the text says
  whose bytes it reads.
- **A copy nothing reads goes whole** (`cleanup_mems`, `counting_loops`): a
  loop left with nothing but its counting stays where nothing proves that it
  ends - what proved it was its write, at places the run paid for. Where the
  dead writes dropped leave such loops, the copies are made one write each
  first.
- **Ranges a constant apart** (`memory.cpp`, `apart_by`): `p + 132` and `p +
  144`, of lengths that are numbers, are compared by these numbers, whatever p
  is - a sum of a length nothing checks, that may wrap: an access that runs is
  below 2^64, so of two that run one starts exactly that far from the other,
  and one that doesn't run touches nothing. Whether they meet, which bytes of a
  piece a write leaves and which of a read it gives (`overlaps`, `contains`,
  `survivors`, `untouched`, `read_as`).
- **The algebra** (`algebra/ranges.cpp`, `compare.cpp`, `linear.cpp`,
  `construct.cpp`): in a position - never in a test, whose decisions the VM and
  the threading read -, a sum, or a multiple, that a test of the path bounds is
  bounded by it (`fold_sums`: `2 * n <= 2^64 - 1`, then `64 * n`; the terms of
  each such sum read once, before any is folded - a mask in one asks a word
  whose own reading would fold the same sums again; the sums of the most terms
  first, then those of the fewest, each order giving what the other loses) - in
  each of two places, and in how far they are apart (`p + 96 * n + 224` less `p
  + 64 * n + 256`, the 32 * n - 32 bytes a copy wrote, though neither place has
  a bound of its own); what a condition says of a variable it says of its floor
  plus what it is past it (`RangeQuery`, floored); a pair of words a condition
  orders, through the sums on either side (`chain`, `bounds_into`); `32 * n +
  31` rounded down to words is `32 * n`, and `ceil32(n) + 68` is `ceil32(n) +
  64` (`mask_rules`: a number split into its multiple of 32 and what is left of
  it); `2^k` times a field of a slot that has the other bits is `2^k` times the
  slot; `2 * ceil32(n)`, one mask of n in the normal form, is ceil32(n) twice
  where sums are compared (`with_multiples`); a field of 64 bits or less is
  below 2^64 whoever gives it (`unchecked_of`), a field moved up by k bits is 2^k
  times as large as the field in its place, at most; the whole words from a place
  on and the rest past them are one distance however the rest is written -
  `floor32(p - 352) + p % 32` is `p - 352`, the mask of the low bits having dropped
  the 352 (`rebase_low_fields`) -; sums of the same terms, a
  constant apart, each hold what the other says (`relate_sums`: `32 * n - 32`
  bytes copied, `32 * n + 32` read, whichever the path met first). As a value,
  `x + (x < y) * (y - x)`, a maximum without a branch, is `max(x, y)`, and `min`
  the other way round (`exp.cpp` `chosen`: an amount a transfer takes once, not
  a line of sums); words written of zeroes, then a word's low bytes, are the
  zero words and that word (`zero_words`, `merge_zeroes`: `Bytes(92, 0),
  uint32(_15)` is `0, 0, uint32(_15)` in a struct of a call's arguments, in an
  array's bytes, and in an event's data beside an array).
- **The names** (`vars.cpp`, `reads_buffer`, `twice_in_long`,
  `name_rounded_exprs`): the hash of a buffer at a constant place keeps its name
  (its bytes are known only as long as nothing is written there); a word of the
  calldata, 24 nodes or more, that a long line reads twice in its places gets
  one; the base a sum holds more than once - `_b + 2 * ceil32(n) + 1344` beside
  `_b + ceil32(n) + 480` - is named in both; an element of a packed array that
  keys a mapping - `uint32(stor[(n + i) / 4 + ..] / 256**(8 * ((n + i) % 4)))`,
  twice in every line that reads the mapping once its hash is known - is named
  as a hash is (`packed_word`); how far one place is from another - `_42 - _30 -
  32`, the bytes an encoder wrote less the word of their length, which the code
  reads back from that word - where the copy, its test, the zeroes after it and
  the call each read it (`places_apart`); a variable that the decoded bytes hold
  in front of as many bytes stays the name it is (`data_lengths`: with the word
  read there in its place, `ext_call.return_data[_1 len 32 *
  ext_call.return_data[_1] + 32]`, the length and what follows it are one read,
  and no array); a word of the calldata that has a name is that name in the
  values and the decoded bytes too (`calldata_named`: an array's length in an
  array, `cd[_27 + _28 + _param1 + 36]`), but in a checked operation, which its
  check spells; and a word a variable holds is found by its place with the names
  of sums as their values (`Env::compare_as`: `_47 = mem[_20 + 384]`, _20 = _14
  + _46, read again at `_14 + _46 + 384` - one name, not two); the operand of an
  absolute value, which the text prints once, counts as read once (`abs_of`);
  some bytes of a word at a constant place, `mem[332 len 20]`, have a name as
  the word has (`word_read`); a variable set to a word that another one holds
  there is set to that one (`_117 = mem[_28 + 448]`, _12 holding it: a product
  checked by the one name and read by the other was two); a word put together
  from the fields of others that eight places read or more stays the variable it
  is (`wide_step`: `id = h & ~mask | kind << 128 | uint128(h)`, a store of which
  would be a store of every field).
- **What the variables are, told again** (`retell`): the algebra has the value of
  each variable with one, and the words that are small, from the trace they were
  read in. Once the rounds change nothing any more they are read again - a length
  that was a word of memory at first is the call's data by then, by the copy the
  walks found -, and the rounds go on as long as that says something new, four
  times at most; and once before the loops' last forms, where loops are left
  (c00569's copies: their lengths are the calldata's only once the sources of the
  copies are written).
- **Where a range ends** (`floor.cpp` `scope_of`): the bytes a call takes up to
  where its encoder got, `mem[_799 len _840 - _799 + 32]`, are placed by both
  ends: `_840`, at which nothing is written, has a floor too.
- **What a line gives away makes no place** (`Forward::gives_`): the bytes of a
  return, a revert, an event, of a contract's creation, are read as what the
  function was given though nothing checks how large that is; only where the
  trace makes places of the word does it stay memory's (`kept_place`).
- **The keys of a slot a variable holds** (`slot_keys.cpp` `name_slot_keys`):
  `Subtraction storage s = subtractions[action.service][action.id]`, then lines
  that write the storage: the slot can't be written out where it is read, its
  keys may be others by then, and `stor[_18].field_256` names it by its hash.
  Once the rounds are done, each word of the storage such a slot is hashed from
  is a variable set right before it: the same values, and the slot, made of
  variables nothing sets again, is written where it is read -
  `stor4[_7].field_512[_8]`. Only a variable that is a slot, or a part of one by
  the slot's form - a hash of a key and a slot, of a slot, a place counted from
  one (`is_slot`): a hash that is itself a key, a Safe's transaction with its
  nonce in `approvedHashes[owner][_6]`, says no more written out than by its name.
- **The word of short bytes** (`memory.cpp` `short_array`): `a << 96 | 40`, an
  address kept as `bytes`, is one value of its slot - the length twice in its
  last byte, the bytes at its top -, not two fields of it.
- **A word half known** (`reads`): where the state knows only the high bytes of
  a word whose low bytes a line reads - zeroes written in front of an address -,
  the line says `address(mem[p])` as it did, not the 20 bytes at p + 12 cast
  again.
- **What it costs**. More facts are known at each line, more pieces are kept
  past it, and each decision about two places read all the facts. The pieces of
  a buffer - at one base plus constants - are compared with a write, or a read,
  at once (`apart_buffers`), and one by one only where that leaves it open. The
  walks of a loop's hypotheses (`verified_head`), those of the loops in it with
  them, walk twelve times its lines at most, and a page more: a share for each
  loop (`ProbeShared`), a function's in all three times that - one share for a
  function was spent by its first loops, and what the last ones leave of an
  error's words was asked by none (c00435: 2,000 lines, thirty loops three
  deep). A loop of 16 lines, no loop in it, is asked whatever the others took. A
  pair is asked with the facts that concern it (`Facts::relevant_to`: those that
  read a word it reads, or a word such a fact reads; the sizes of the calldata
  and of the return data link no two), which is also the same list - the memo's
  key - wherever the path learnt of other words only. A question asked with
  facts takes what they bound from a list made once for all the questions of a
  line (`RangeState::bounds_of`), of it only what is about something the
  question reads - each value has the bits of what is in it (`Bits`), the values
  its variables stand for included -, and a word that no fact is about has the
  range the context remembers (`concern`), not one computed again for each
  question. A value read with its floors in place is remembered with the floors
  it was made of (`FlooredState`), not with the whole list: the chain of a
  function's allocations was read again, sum after sum, for every piece of
  memory at every line. The walks that rewrite the loops no longer follow the
  floors through an if that is the last line of its list: the lines past a check
  are in its branch that goes on, so each check walked again all that follows
  it.

**What a write left, known at its next read** (round 12; `conds.cpp` `Conds`):
the arms no path takes any more were kept where the value stored wasn't carried
to the test that reads it back - an inlined check of a lock just taken, of a
state just set.
- A word of the transient storage written is what was written until a line may
  write it again, as a storage field is; neither is changed by a STATICCALL
  (nothing under it writes either, whatever the code called calls).
- A variable set to a read of the state is a copy of it for as long as neither
  changes (`copies_`): the slot `streams[_9]` past `_9 = tokens[i]` is
  `streams[tokens[i]]`, a write through one read back through the other.
- Of many writes learned, those no test of the trace reads go first.
- A slot that is a number, less than 2^64 away from the number a mapping is
  laid out at (keccak(k . p), p a hashed slot: a namespace's base, a variable
  next to it), isn't the slot of one of its elements (`effects.cpp`
  `near_hashed_word`): the hash of bytes that hold p would be p but for its 64
  low bits - the argument that tells a small slot from a hash, a word of 192
  bits found instead of 192 zeroes.

**One call, one log of two paths** (round 12; `shared.cpp` `split_shared`): the
code may go on, where the arms of a test meet, with one CALL for both - the
function's four bytes written in each arm - or one LOG of the event each chose:
past the join the function is a word of memory, the topic a variable, and
neither is named (c00108's `redeem` and `redeemUnderlying`: `call a.mem[p len
4]`). The lines from the join to the call go at the end of each arm - `if c: A
else: B`, then L, is `if c: A, L else: B, L`: each path runs the lines it ran,
once - where what each path left there says a number, not the same in all, and
the bytes the call is given (the log's data) are known on each: no memory as it
is printed twice for once; the call keeps its number, the copies excluding one
another. What a path left is read back from its end, line by line: the bytes at `mem[64]` are those written
at `_14 + 416` where `mem[64] = _14 + 416` was written before them - the
difference of the two places, read back in turn, is 0.

**A variable that is one number** (round 12; `vars.cpp` `put_numbers`): every
assignment of it sets the same one - the word a loop's head and the end of its
body hold, both arms of a test -, named while what they hold wasn't known: read
as the number (Compound's error text: `while s < 22`, not `while s < _221` with
`_221 = 22` before the loop and in it).

**A small number each arm sets, stored** (round 12; `mem/memory.cpp`
`merge_zeros`): `x = 1`, `x = 2` in the arms of a test, then the byte of a slot
set to x: x has two bits (its range), and the store of a byte was the store of
two bits and that of six zeroes above them, the declaration a struct of the
two (c00601's `stor6 is mapping of struct of 1 slot`). The zeroes up to a whole
byte go with the value, its bits now counted there as the split counts them.

Round 12, package 4 (memory whose length or place is a sum of the words the
contract is given: the copies of what a call returned read under the tests
that give their size, the end of a string's copy, the bytes inside one, the
words each position checks first, what every pointer of a function is at least;
`tests/r12_symbolic_copies_test.cpp`, `tests/r12_calldata_copies_test.cpp`,
`tests/r12_checked_words_test.cpp`, `tests/r12_pointer_invariant_test.cpp`,
`tests/r12_array_elements_test.cpp`, `tests/readability/expect/64_*.txt`):

- **The least values of a function** (`bounds.cpp`, `docs/alloc-floor.md`):
  what each variable a place comes from, and the word at each place such a
  place comes from, is at least wherever it is read, by one induction over all
  the assignments and all the writes of the trace; asked first in each
  comparison of two places, before the floors and the conditions of the path.
  A pointer whose floor a join lost is still at least what the function's
  first allocation is, so the write through it leaves the word at 64, and what
  the entry of the function wrote, as they are. A pointer the function took is
  a word nothing changes from then on: the pointers its object's fields hold
  are followed as the word at 64 is, and two objects are apart by what one is
  at least past the other (`least_le`). Asked last (`Driver::read_further`): the
  function is finished without them; where its text still has memory in it the
  rounds go on with them from where nothing changed any more, and the trace they
  make is the function's where it costs its reader less (its characters, lines,
  references to memory and depth weighed), no reference to memory more, no call
  or data more that only memory says. Else the first stays, word for word.
- **Words told exactly, arrays of pointers** (`bounds.cpp`, `array_fills.cpp`,
  `docs/alloc-floor.md`): a field that holds one word wherever it is read is
  that word, a place told through it a place like the others; an element of an
  array whose every element a loop gave an object of its own is at least what
  each was given, where the tests of the path put its index below their
  number. A write through either leaves the free pointer and what was
  allocated before as they are.
- **A join's words of the same values are one variable** (`vm/vm_rounds.cpp`
  `merge_at`): where two paths meet, each word of the stack they disagree on
  is a variable set on both. Two words whose values are the same on every
  path - the size a decoder rounds for the free pointer and the size it
  checks, `if 32 > return_data.size: _1 = _2 = return_data.size else: _1 = _2
  = 32` - are one: `_1`, which is a minimum (`min_ifs`), where two variables
  each set beside the other were none. The rounds that join did so; now the
  first exploration does.
- **A minimum compared with a number** (`algebra/construct.cpp`
  `cmp_minmax`): `min(c, x) >= d` is `x >= d` where c >= d and false where it
  isn't; each comparison of a minimum or a maximum of a constant with a
  constant likewise, an equivalence for every word x. The signed ones too, of
  a minimum whose constant is below 2^255 (a number of [0, c]). So the
  decoder's `min(32, return_data.size) >=' 32` is `return_data.size >= 32`, a
  bound of the word the copy's length is made of.
- **The minimums a path decides** (`conds.cpp` `bounded_exprs`,
  `compare.cpp` `apply_facts`): past `require return_data.size >= 64`, the
  copy's length `min(64, return_data.size)` is 64 in every line - values and
  places alike, a loop's start values and its test, what a CONTINUE sets -,
  as the memory pass's state has it past that test (`constrained`): a word
  read at a place written the old way met no piece. The sizes the tests say
  are kept apart from the other conditions, which are at most 64 (a function
  past them forgot the size, and wrote one place in two ways).
- **Two merge variables set side by side** (`conds.cpp` `RebaseEnds`): a call's
  data at one of two places, both numbers once the sizes returned are known,
  `_26 = 512`, `_28 = 580` on one path, 480 and 548 on the other, `mem[_26 len
  _28 - _26]`: wherever `_28` is read, both are what one path set them to, and
  their difference is that path's, 68 on both.
- **An operand read with what the others say** (`mems.cpp` `read_under`): x
  of `x or y` is asked only where y doesn't hold, x of `x and y` only where y
  does. A read of memory left in one is read again there: a token's optional
  result, `mem[0] != 1 or 31 >= return_data.size`, is
  `ext_call.return_data[0] != 1 or 31 >= return_data.size`. The test is the
  same: x' equal to x wherever y isn't 0 gives `x' and y` the value of `x and
  y` for every y; x' equal to x where y is 0 gives `x' or y` its truth (and
  its value where both are 0 or 1).
- **Bytes inside a copy whose length is no number** (`copies.cpp`
  `copied_bytes`): a byte of a `bytes` argument at an index the code checked
  (`mem[p + n - 1 len 1]`), an element of an array copied. With d where the
  read starts in the copy and L its length: d <= L and d + n <= L as words, by
  the floors and every test of the path; L, the length of a copy that was
  made, is below 2^64, so nothing wraps. An element of k bytes at k * x + c of
  k * y bytes, x < y. A write past what a call returned, rounded up, misses
  the words the test says are there (`with_lower_bounds`: the conditions on a
  call's results too).
- **An offset read back from a copy** (`mems.cpp` `kept_place`,
  `given_offsets`): `_13 = mem[_10 + 192]`, `mem[_10 + _13 + 224]`: what a
  decoder of a structure in a `bytes` argument does. The word is the
  calldata's; but a place is a sum of words below 2^64 save those the contract
  is given unchecked, and each place made of it would be anywhere from then
  on. So a word of memory that places are made of (`place_words`: read in one,
  or in what a variable read in one is set to) stays memory's in the rounds
  where no check bounds the calldata's - but in the test that bounds it, read
  so first: the word is a small one then, and its other reads follow. After the
  names are made, when nothing
  asks where a place is any more, its variable is set to what it is: `_13 =
  cd[_param3 + _10 + 68]`, and `_7 = ext_call.return_data[0]`, `_8 =
  ext_call.return_data[_7]` in the copy of what a call returned. The words read
  at those offsets are the calldata's in the rounds already.
- **What a precompile returns** (`evm/precompiles.hpp` `fixed_output`,
  `algebra/ranges.hpp` `set_fixed_results`): a call that succeeded to SHA-256,
  RIPEMD-160 or the pairing check returned 32 bytes, to alt_bn128's addition
  or multiplication 64, whatever the input - the EVM's own rule. The
  condition `ext_call.success` of such a call says so of its
  `return_data.size`. Not ecrecover (nothing for a wrong signature), the
  identity, the exponentiation, nor a later fork's precompiles (an account
  without code on a chain that hasn't them: a success of no bytes).
- **Two fields compared at the top of their words** (`exp.cpp` `fields_eq`):
  `Mask(16, 240, x) - (y << 240)`, y of 16 bits, is 0 exactly where x >> 240
  == y: both words have their low bits 0, and are equal where the others are.
- **A range read past the call that says its place** (`deadwrites.cpp`
  `widened`): before a call, what is read after it at `p +
  ceil32(return_data.size) + k` is somewhere from p + k on, its size not
  being known yet: from the least that term may be to the most, where it has
  a bound (a minimum with a number), in the place of all of memory.
- **A word a copy of calldata ends in** (`copies.cpp` `top_bytes`,
  `memory.cpp` `untouched`): a string parameter copied to memory and stored:
  the last word of its bytes, or its only one, holds the copy's as far as its
  end - no word of the calldata, whose next bytes are something else. Where
  the code masks the rest away (`~(-1 >> 8 * (n % 32)) & mem[p +
  floor32(n)]`), or the word written past the bytes is zero (`mem[p + n] =
  0`), it is `~(-1 >> 8 * k) & cd[s]`, k the copy's bytes in it: read from
  the pieces, with the tests of the path that put n below 32. The zeroes past
  a string's end are kept up to the next buffer (`ceil32(n) - n` of them,
  none on some executions: a piece that may have no bytes says nothing
  there).
- **The bytes two paths hold in pieces of their own** (`memory.cpp` `meet`):
  an encoder copies a string's words, zeroes in the last past its bytes, and
  clears them again where it isn't full, `if ceil32(n) > n: mem[p + n] = 0`:
  one path has one piece, the other the bytes and the zeroes apart. Each
  piece of a length that is no number is read in the other path's state, and
  stays where both say the same. Where what the source has past the string is
  unknown, the path that clears it has zeroes there, `ceil32(n) - n` of them,
  and the other none at all - its test says ceil32(n) is n -: zeroes on both.
- **What a comparison says besides itself** (`copies.cpp` `said_besides`): as
  words, x - k is at most x exactly where x is at least k (below, it wraps to
  2^256 + x - k, more than x). Past `if n - 1 > n: revert` a string isn't
  empty: `mem[p + n - 1 len 1]` is its last byte, `call.data[s + n - 1 len 1]`.
  And two sums that can't add up past a word's end, by the checks before, are
  compared as integers: the terms they have in common go, `p + offset + 31 < p +
  length` is offset + 32 <= length; of signed words, what is taken from one
  side goes to the other, `length - offset >=' 64` is offset + 64 <= length. So
  a decoder's own checks put the words at an offset it read inside the copy.
  (Without those bounds they say nothing: an offset past the length has a
  difference as large.)
- **The running account's own code** (`effects.cpp`): `ext_code.size(
  this.address)` and its bytes are the same as long as the call runs (set once
  by the constructor that ends, destroyed or delegated between transactions
  only): no call changes what is placed by it, a clone's immutable arguments.
- **An event's topic, of a word a name holds** (`vars.cpp`): `indexed
  to=address(_29)`, the word the lines before checked and hashed, and not
  `address(mem[_1 + 160])` where the memory pass knows it is there still.
- **A value that is what the other path sets, once the test's word is 0**
  (`conds.cpp` `min_ifs`): `if not n: v = 0 else: v = ~(-1 >> 8 * n) & w` is
  `v = ~(-1 >> 8 * n) & w` on both paths, `if not b: v = 0 else: v = a / b`
  is `v = a / b`: v's value with the test's word written 0 is the other
  path's.
- **A loop that checks each element it copies** (`loops/checked_copies.cpp`): a
  decoder's `require cd[s] == address(cd[s])`, `mem[t] = address(cd[s])` for
  each element of an `address[]` is the loop of the checks alone, then `mem[t0
  len 32 * n] = call.data[s0 len 32 * n]`: no iteration reads what the copy
  writes, a check that fails throws the memory away with the run, and the
  check says that the element's mask changes nothing. The array is then known
  in the hash, the event, the call that read it (1,855 such loops in 320 of the
  1,741 texts).
- **A word's top bit alone** (`algebra/construct.cpp` `top_bit`): `x & 2^255 ==
  2^255` is `x <' 0`, for every word x - the words two's complement reads as
  negative are those with that bit; of a word of the storage too, whose bit is
  a field read.
- **The end of the bytes past the last whole word** (`conds.cpp` `unified`): the
  encoder's `if n % 32 == 0: end = p + n else: end = p + floor32(n) + 32` was
  one line where both arms compute the same from ceil32(n); a variable that
  holds what is past floor32(n) alone - 32 in one arm, n % 32, 0 there, in the
  other - is ceil32(n) - floor32(n) on both paths, by the same equality.
- **A word named for two paths whose lines became one** (`output/ast.cpp`): the
  last passes name a word of memory both arms of an if read; the fold that
  makes the arms one line leaves one read, which takes the word in the place of
  its name (`mem[64] = mem[64] + 96`).
- **A pointer nothing is left of** (`vars.cpp` `plain_bumps`): where the words
  of an object are all read as what they are, its writes dead, `_1 = mem[64]`,
  `mem[64] = _1 + 96` is one line, `mem[64] = mem[64] + 96` (or `_4 = mem[64] +
  ceil32(_2)`): the variable is read by the next line alone, once, and a line
  reads before it writes. Asked again after the last names are made, which may
  leave a word one read.
- **A name made for a sum has its floor** (`vars.cpp` `name_in`, `floor.cpp`
  `var_floor`): `mem[64] = _9 + 192`, `_9` the name of `_4 + ceil32(_2) +
  ceil32(_3)`: the free pointer is at least what `_4` is, as with the sum in
  its place, and the names of the words that a write past it leaves hold. A
  variable that two paths set to sums of their own, each at least the free
  pointer's floor, `_123 = ceil32(n) + 736` on one and `ceil32(n) + 704` on the
  other, has the least of the two where they meet. (One of a single value gets
  no such floor: `_4 + 576` read as what `_4` is at least would no longer be
  in order with the other places made of `_4`, c00601.)
- **The element of an array of the calldata keeps the name it had**
  (`vars.cpp` `element_cd`): `_149 = mem[32 * idx + 160]`, read back as the
  calldata's by the memory pass, is `_149 = cd[32 * idx + _param2 + 36]` where
  it is read again, as the word of memory would be. And a long line that copies
  an array names the length it prints twice.
- **A field at a number, holding what slots held** (`mems.cpp` `snapshot`): a
  word of memory computed from slots a line may store anew is named before that
  line; the words at constant places from 128 on - an object's too, its pointer
  a number since the sizes of what the calls returned are known - as those at
  any other place. Below, the hashes' scratch words: only for a sure store.
- **`2 * ceil32(n)`** (`output/exp.cpp`): two buffers of n bytes are one mask in
  the canonical form, `Mask(250, 5, n + 31) << 1`: printed as twice (4, 8 times)
  a rounding, the bits past the word's top being out of both.
- **A copy byte by byte** (`loops/rewrite.cpp`): `out[i] = data[i + 80]` for
  each i below n, writes of as many bytes at each turn, a word's or fewer, is
  the copy of the n bytes under the proof of the copy word by word: it says
  nothing of 32.
- **The words every position checks first** (`checked_words.cpp`;
  `tests/r12_checked_words_test.cpp`, `r12_path_checks_test.cpp`): a word of
  the calldata is small (below 2^64 in an address: `alg::unchecked`) where
  each position that depends on it is on a path past a check of it, whatever
  the branch - not only where the check is on the lines every execution runs.
  An offer's terms decoded only where its type says so: the copy made there,
  whose length the decoder checked, is no longer a write anywhere, and the
  struct filled just before is still known (c00048's call target). A position
  depends on the words of its text, on what the variables it reads were given,
  on what was stored in memory where it reads memory (a variable given what
  memory holds: on what was stored by then, `_3 = mem[64]` before the length
  is). One word is written in several ways, `cd[32 * 0 + a]` where a loop's
  first turn was unrolled, `cd[_2]`: they are one here, checked once, read
  anywhere, and each of them is small. A word that is the same wherever it is
  read and that was checked where a variable was given it stays checked for every
  position the variable makes, past a join too: `free = 672 + n` in the arm that
  decoded the string and checked n, `free = 672` in the other - no check of n
  holds past the two, and no value `free` may have needs one (`given_late`, the
  words that were not checked yet at some assignment). A word that is another at
  each turn of a loop - the length of the element decoded at that turn,
  `cd[_param6 + cd[idx] + 36]` - counts where it is checked at that turn: no
  variable it reads set again between the check and the position, nor between
  the check and the assignment or the store that brings it there (c01115's
  swaps, each with bytes of its own: the free pointer past the loop). So for a
  word returned by a call, not made again since. A write of n bytes is a check
  of n too: a run that goes on past it had n below 2^64, or no gas would have
  paid for the memory - a decoder that checks no length copies it. After the
  loop its writes are at such words as atoms (`mems.cpp` `small_words_apart`).
  They are looked for again after each memory pass (`Driver::renew_small_words`:
  the check of a length read from memory is one of the word copied there now)
  and when a round brings words the trace didn't have, a string's length in a
  `bytes` argument (`look_again`) - in the
  form of a trace whose short loops are run through too, and given up with it
  (`Driver::unrolled`): they are small by the checks of that form's lines.

**Why memory is still raw** (`mem/why.hpp`, a developer's report; round 12):
with `PANORAMIX_MEMWHY=1` one more walk of `cleanup_mems` after the rounds -
made for its report, its trace thrown away - says on stderr, for each read of
memory it leaves, what took from its state the last thing it knew of those
bytes (`Loss`: a write that may overlap them, two paths with a value each, a
loop's summary...; `MemState` keeps the losses beside its pieces, only while
the report is on), for each write its backward walk (`deadwrites.cpp`)
keeps, the live range that reads it and, where that is a bound of what is
read, what made it one (each write once: a walk made for the report, from what
the walk before found at the loops' heads - `ExactWalk::report_kept`), and for
each loop what is known before it that the walk of its body loses, with the
first line that loses it (`verified_head`: one write anywhere in a body of
thousands of lines and the function's memory is gone at every head).
`corpus/tools/memwhy.py` runs it over a list of contracts and counts by cause
(`run`, `sum`, `show` for the shapes behind one cause, `heads`): what a change of
the memory pass should aim at, and what it did.

**The writes nothing reads** (`simplify/live.hpp`, `live.cpp`,
`deadwrites.cpp`; round 12). 68% of the memory the review texts printed was
in writes, and the backward walk kept 88% of those it kept because it gave
up: a line that changed what a live range is placed from made every byte
live. It says now what a range is before each line, or a bound of it:

- **What is live** at a point: ranges `[start, start + len)`, or from a start
  on, made of what the trace has there, each with the conditions under which
  it is read. The invariant (live.hpp has it whole, with its proof): the trace
  without the writes dropped is in the same state as the trace with them, but
  for memory, which agrees on every live byte, and for the variables no line
  that stays reads. So all of it is decided in the
  states of the trace as it is given: the floors and the conditions known of
  it serve, and a write that only a dropped write reads goes with it.
- **A value for no one** (`LiveNames`): beside the ranges, the variables a line
  that stays reads later. What is read into another one - the free pointer, to
  move it past a buffer: `_24 = mem[64]`, `mem[64] = _24 + 96` - is read by
  nothing, whatever the trace does with it: where the word isn't read after,
  every move of it goes at once, and in a loop too, where the word is read
  by its own moves alone. (What a loop's own variables are set to counts as
  read, as `cleanup_vars` has it: the text shows it.)
- **A line that writes what a range reads** (`Before`): a variable set, a word
  of memory written is read as the value it gets - `mem[p + 32 len mem[p]]`
  before `mem[p] = n` is `mem[p + 32 len n]`; a part of the word written, that
  part. What a line changes in a way not known (a call's
  `return_data.size`, a write that may be there) leaves a bound: the terms
  of the start that change replaced by what they are at least - a floor, a
  constant, the least of a minimum's, a multiple of 32 of those -, of the end by
  what they are at most, or no end. Each bound is proven: by the comparison of
  the two, or term by term where neither sum wraps.
  A word read back from a copy of as many bytes as a length says is one of those
  bytes where the length is known to reach that far: what is read at the offset
  a call returned, `mem[p + mem[p]]` past `mem[p len return_data.size] =
  ext_call.return_data`, is read under `return_data.size >= 32`, whichever side
  of the copy the check is on, and what the call was given at `p` isn't
  (`exact_where`: the range's own conditions, those that hold before the line).
- **What is written on the way** to a read (`LiveRange::but`): a range nothing
  places - `mem[mem[32 * s + 160] + 32]` - may be anywhere, but the bytes at
  constant places that a line between writes for sure are that line's, not
  what was there before: `mem[64] = 128`, then `mem[64] = 32 * n + 160`, then
  such reads: nothing reads the 128 (the bytes below 1,024, by fours: at every
  iteration of a loop alike, their places being numbers).
- **A loop** is walked to a fixpoint: from what follows it, what an iteration
  reads before it writes it added until nothing is new - never more than ten
  walks, and a budget for the trace (24 times its lines, 4,096 more: past it a
  head is a bound of all the loop's lines read); what a line does to a range is
  remembered for the next walk (`LiveState::said`, `left`). A loop
  without a test (`while True`) is left by its BREAKs alone: what follows it
  isn't read at its head. What one iteration reads a
  constant further than the last (a source copied word by word) is one range
  at once, up to where the last iteration reads where the trips are known
  (`LoopHead::onward`), without an end elsewhere. At the head of a loop one
  of whose lines goes on with a loop around it, what that loop's next
  iteration reads is live too: the quick walk missed it, and dropped a word an
  inner loop wrote, read by the outer one's next iteration alone (in no text
  of the corpora; a unit test).
- **What is known at a point** (`Known`): the floors, as before; what the
  lines before set some variables and words of memory to - a range from past a
  join is made of the join's variables (the bytes a call returned, or none), and
  within the branch that copied them those are its own pointer and the
  length's word it wrote just before the copy: the copy writes all the range
  reads, what was there before is read by nothing -; the tests passed on
  every path to it, and those on the path to the read (`if i < n: ... mem[p +
  32 i]` read only where `i < n`); the words nothing wrote yet, zero as memory
  is at the start (`ZeroWords`: solc's empty `bytes` at 96, `mem[128 len
  mem[96]]`, is no byte at all), past a loop too, whose summary may be cut at
  its number of places: each of its lines is asked (`each_write`); a condition
  that can't hold drops the range.
  `floor_pointer` keeps the relation of two buffers: `_196 = mem[64]` is at
  least `_61 + 288`, not only at least what `_61` is at least plus 288.
  Conditions serve only for the comparisons of places that have a part they
  are about (`subjects`, `touching`: a comparison known serves for one that has
  a side of it, a bound for what holds the bounded word; a part is a variable, a
  read, or an expression of numbers alone that is none, a call's first word:
  `things`), said with the values known there too (`mem[p] >= 32` is
  `return_data.size >= 32` where the line before wrote it at `p`): the lists
  that serve come back at many lines, and with them the answers remembered. A
  signed comparison of two words below 2^255
  is the unsigned one, and `x < y` says that `x + 1 <= y`: solc checks where
  the bytes a call returned lie with `offset + 31 <′ end`, and it is what
  proves that they are within the copy (`Decider::proves`).
  Most of what is asked compares the words of a buffer with those of another
  one that nothing places from it, and has no answer - found so after all the
  ways to one. What keeps them so is seen once for the two buffers: their
  difference adds a word that may be up to 2^64 and takes one away, in each way
  the ranges read it (`alg::loose_terms`). No number of bytes past them changes
  that, nor does a condition that bounds neither of the two words
  (`mem::unordered`, which `pos_le` asks first, for every pass that compares
  places). Of a write and a range, places of one base and constant ones are told
  by their numbers, the unordered ones at once (`WriteAt::left`); the rest is
  asked, and remembered.
- **When** (`drop_unread_writes`): once the rounds are done, which keep the
  quick walk; then the rounds again, theirs the exact one from there on
  (`ExactWrites`: what they find leaves chains of writes unread, one a round
  for the quick walk). These rounds are the same as the whole products' below
  (`unsettled_`: what is done where nothing changes any more is done there
  together), and in each the variables and the expressions their values go into
  are settled before the memory's walks, the conditions and the loops read them
  (`settled`): most of a function's time is in these passes, and one made on an
  expression yet to be simplified is made again. Before the drop the memory pass
  goes first, as ever: a field of a word is the word's it finds,
  `address(ext_call.return_data[0])`; simplified before, it is some bytes',
  `ext_call.return_data[12 len 20]`. A
  dead write of the pointer's word is what keeps a variable of a place apart
  from the word: with it gone in the first round, `_130 = _125 + 100` was read
  as `mem[64] + 100` up to the next write of the word, and as nothing past it.
  For the same reason a variable whose line has another variable's place and
  a constant keeps that form beside its value (`vars.cpp` `Entry::from`): where
  the value stops being said, it is said as its line has it - of one variable:
  a sum of two, a pointer and a length read from memory, may wrap where
  nothing bounds them, and says less than the variable set to it.
- **The entry's writes** the text shows before a function are those the
  body may read (`entry_writes_read`), not those it reads before writing them as
  the lines stand. Asked first going down from each write, by the floors alone
  and no further than where its bytes are written over (`bytes_through`): 98
  functions of 100 read none. Else by the same walk, asked for the bytes they
  wrote alone: what is read apart from each of them is left out where it is
  read.
- **What the lines left read** is named again where they are fewer
  (`name_values`): with nothing written between, the rounds put a word where
  the variable set to it was read. A name that holds a word stands for it in the
  bytes the printer decodes too, in a length or a place as well as whole
  (`name_here`: `mem[_6 + 160 len 32 * _7]` of returned bytes), in an event's
  topics, and for some of the word's bytes (`low_named`: `address(_26)`, not
  `address(mem[32 * s + 160])`, where `_26 = mem[32 * s + 160]`; `Mask(32, 224,
  _17)`, not `mem[_11 + 32 len 4] << 224`; `uint16(_7)` where
  `_7`'s last bytes are the slice). A line the trace has in several places -
  the end two branches share, which the folder writes once - gets a name only
  where each place has the same one: the first place walked says which, and
  the walk is made again without those that differ (`Forward::apart`). A name
  set once to another is that one (`merge_copies_in`), a name read once by the
  line after it is put back (`put_back_next`). What a line does to the floors
  and to the names is decided on the line as it was before the names
  (`seen_line`): the floors know nothing of a name set to a sum of lengths, a
  write through it took the free pointer's floor with it, and every name past
  that. The memory pass knew more, and the next write of the pointer, which
  gave the names back what they had lost, is gone: so the walk of the names
  carries two things more (`Path`), and a floor or a name goes only where
  neither proves it. The conditions of the tests on the way (`tests`: `mem[32 *
  n + 928] = x` leaves the pointer's word where `n` was checked to be at most
  2^64 - 1; in a loop, its own test too, `idx < n`), and the floors of the
  lines as they are named (`named`: in fewer terms, which the comparisons still
  take apart - `504 + 32 * _23 + _25 - 32 * n`, `_25` three lengths). A long
  line reads the words the variables of the trace hold as those variables
  before its parts are named (`held_words`: a storage read keyed by raw memory
  is no part to name), and so does a line that isn't long where it reads then
  what a name made for a long one holds (`held_form`: the checked product and
  its check have the same words, `SafeMath.mul(_33, _1518)`). A wide hash - the write of memory that made its name, a
  mapping's scratch word, is gone - is named before the first line that reads
  it in the innermost block that has all those that do (`plan_hashes`). A read
  that one branch of an `if` names and the other reads too is named before the
  `if` (`share_reads`).
- **A name is read for its value only where it holds** (`unname(e, env)`): what
  a hash of names is, is looked up with the names in it as their values, and
  `_3 = sha3(..., nonce)` past `nonce++` isn't the hash of the nonce any more:
  the line keeps `_3`. (With the writes of memory between gone, the text of a
  multisig's `execTransaction` had the transaction's digest made of the nonce
  after it moved.)
- **A word named for two lines**, one of them a check that the driver's last
  passes decide and drop, is put back in the other one, the line after it
  (`put_back_words`, the last step, on the names the naming made for words of
  memory: `RunFlags::word_tmps`).
- **What only a dead write showed** and the text can say elsewhere, it says: a
  text packed with a value in one word of a hash - `uint136(x >> 24) |
  0x696e74...`, then `Bytes(3, uint24(x))` - is the text and the value,
  `sha3('interestEnabled', Bytes(20, x))` (`lines.cpp` `over_edge`: a value over
  the edge of two parts, the number beside it in each apart; the bytes that
  make a proxy's code likewise); a text that fills a field of a slot, or keeps
  its length in the last byte of one, is printed as the text or beside the
  number (`output/lines.cpp` `text_value`, `kept_string`), and a
  word of memory that is a text and zeros too, its length's write before it
  or not (`text_run`; four letters may be a selector: a number; one, a power
  of two); so is one a variable is set to, the reason two failures share
  (`word_text`: `_28 = 'EMA time span must be positive' << 16`).

Once the rounds change nothing, `whole_products` (`products.cpp`, r12) reads
the products of two words the code took whole, 512 bits, and divided by hand -
the high word from the remainder by 2^256 - 1, the divisor's odd part inverted
modulo 2^256 by Newton's rounds: ten lines of polynomials at each division, in
181 texts of the two corpora (25,000 lines) - for the numbers they are,
`mulhi(x, y)` and `muldiv(x, y, d)` (two operations of the IR, mulmod's
siblings; the quotient's low word), and the rounds run again without the steps
nothing reads. No library's text is known to it: the theorem is proven at the
top of the file, and each part of the code is shown to be the number it asks
for by its polynomial over the same atoms, the coefficients mod 2^256 -
whatever the algebra distributed, whatever variables hold the steps, the
quotient's two halves or-ed or added, the remainder the product's or made of
its two words; the inverse by the identity 1 - o J = (1 - o s)^m and the bits
its first guess s is good for, tried on every odd residue mod 2^8. A word two
ways of an if give, `if mm < lo: v = mm - lo - 1 else: v = mm - lo`, is one
word, the comparison a number in it. A product's bits from 2^k on, `x * y >>
128` of its 512, are its quotient by 2^k. The check of the quotient, `d <= hi:
revert`, stays, said of hi. Where the other arm of the test of hi divides the
low word, both arms are the one quotient: `if hi and d <= hi: revert`, then
`muldiv(x, y, d)` - whatever says there that the product is one word (`mm ==
lo + (mm < lo)`, `lo / y == x or not y`, times d), or that nothing of the high
word is left once the remainder is off. The variable the two arms set keeps
its name in a wide line (`RunFlags::met_tmps`). x * 1 taken whole stays too, 0
as its high word is: the check the source makes of it, and its error, with it.

### Traits (lot 8, `src/analysis/traits.hpp`)

`analyse_function` is python's Function(): the params (a known selector's
head words from its `Entry::known()` entry, else inferred from
`CALLDATALOAD(4 + 32k)`: masks give uintN, address, bytesN, a truth value
bool, an offset an array, solc >= 0.8's validation and its mask forms the
type), those reads then `Name(PARAM, k)`; `cleanup_masks` past a param's
validation; payable (the leading `if callvalue: revert`, or the
dispatcher's hoisted one, taken out: `nonpayable` and `value_fails`,
which the trace machine checks first); `read_only` (no write line);
`const` (read only, one RETURN of nothing that varies, one path);
`getter`. Internal functions are left alone. A bool param stays `bool(p)` once
checked where a select without a branch reads it (`((x < y) ^ bool(p)) * (x ^ y)
^ y`, `selects`): the printer writes `x if .. else y` by its being 0 or 1.

### Storage (lot 9, `src/storage/`)

`storage::analyse` parses the slot of every access (`STORAGE` read,
`STORE` written) as a path from a variable - a root, a mapping
(keccak(key . slot); Vyper's slot . key), an array's data, offsets,
lengths - the hashes compilers write as numbers found in a table made at
build time (`gen_storage_htab.cpp`: keccak(n) for n < 4096, keccak(k . n)
for k < 16 and n < 64, both orders). The order of a mapping's hash is the
code's own: a vote of the hashes it computes (`vote_language`), the CBOR
metadata only breaking a tie (it is the compiler's claim, not the code's;
a hash the vote doesn't explain is printed raw). Split stores are regrouped, types chosen by
most accesses, names taken from getters with a good name (`names.rl`).
A word the code reads or writes whole, and otherwise reads only at bits that
are no whole bytes - a number that packs others itself, `stor7[k] >> 116` cut
to 50 bits -, is a `uint256`: a struct of one slot whose members lie at the
bits 116 and 166 is nobody's (round 12, `type_of`; one more line whose bits
are known must not turn a mapping of words into a mapping of structs).
The length of a fixed array is what the code checks its indexes against
(`uint256[8]`); where nothing is checked, the turns of the loops that read it
(round 12, `turns.cpp`): `i = 0; while True: .. stor[4 + i] ..; if i + 1 != 5: i =
i + 1, continue; break` reads five words from the slot 4 on - i < 5 at every
head, by induction -, and when every other access of the array is one of those
words, by its number, it is a `uint256[5]` (Vyper's copy of a string: its
length, then its data).
The roots typed fixed arrays of one stride S > 1 are the fields of
arrays of structs (`merge_struct_arrays`: an array of structs laid out
from a slot, as Vyper's DynArray of structs after its length): each root
of the stride whose S slots hold no other variable, lowest first, starts
one, the roots of its first element and those within S below it moved
there (an element's index written with an offset), and, when it's the
stride's only one, those past 2^255 (8 n - 3 for the element n - 1 at 5);
a fixed array of words inside an element (a field's words a loop reads
with a counter of its own) has no form of the struct's: raw. A member
reached through a variable holding an element's address (c + S x) is raw,
not an array at the member's offset. So is one at b + k, b the base of a
struct the code computes - a hash, the bits of one from a bit on kept in
place (a namespace's base, keccak(..) & ~0xff), a variable all of whose
values are one -, k < 2^16: member k of the struct at b, never the element
b of a fixed array at k (no `stor3 is fixed array ... at storage 3` the
contract hasn't, no name over the members of different structs); b a
variable holding a mapping value's slot (a hash of more than one word) or
a namespace's base, its bits print as the struct's, `stor[b].field_N` with
N = 256 k + the bit, the numbers `name[key].field_N` gives the same member
where the path is typed (a hash written out keeps its slot's sum, `stor[h
+ k]`, as short). A slot k + p, k < 2^16, p a storage pointer the function
is reached with - a param, a word of the calldata, the caller or the
origin (or bits of one moved: `p << 96`), a sum with one among its terms, a
variable every value of which is one or itself plus what it adds (a loop
stepping from it) - and no index (nothing bounds it) is the place p points
at, never the element p of a fixed array at k: nothing is declared at k
(aave311's libraries took `stor0 .. stor8 is fixed array of ... at storage
0 .. 8` for a `ReserveData storage` param), its accesses print from the
pointer - `stor[p + k]` and its bits raw, a mapping at it `stor[p +
k][key]` (an SI over a place of no type: the element of a mapping there
hashed key first, `storage::locate`'s and text_check's reading), the
members of its element `stor[p][key].field_N` as a typed struct's - each
checked as any form (one hashed slot first, or an array's data at the
pointer, raw).

Which word of such a hash is the pointer (round 12, `decide_orders`): the one
that can be a slot against one that can't, a word of 160 bits or fewer - an
address, a `uint16(s)`, a param the function checks to be so -; and where the
code has such pointers, a hash of one with anything else follows them,
`keccak(0 . p)` too, the element 0 of the mapping at p (`stor[_param2][0]`),
not the mapping at 0 slot first. A hash that is a mapping's key each time,
`used[keccak(id . nonce . account)]`, says nothing of its words: `id` is no
pointer, and `delays[id]` elsewhere is the element it is. The hashes the
ranges start at have their order as the accesses' do, though no access has
the same.

**Slots through variables** (round 12; `storage/held.cpp`). The code keeps
an element's slot in a variable - `_24 = keccak(token . 9)`, then
`stor[_24]`, `stor[_24 + 2]` -; its accesses are the element's wherever the
variable still holds that hash. `Held` walks each trace forward with the
facts "the variable X equals the expression V": a SETVAR of a hash, of a sum
over one, of such a variable plus a constant makes one; a line that sets X
or may change what V reads (`simplify/effects.hpp`) ends it; an if's arms
leave those they share; a loop counts whole at its head, its exact set of
written variables where a summary overflows; a variable set to one
constant-of-the-call value keeps it the whole call. In the slot of an access
X becomes a *tag*, a fresh name whose value is V: the parser, the orders of
the hashes, the hashes made in advance and the checker read through the tag,
the text prints the variable where it is a key. The tags leave before the
trace does (`untagged`), and the variables nothing reads any more with them.
A pointer moved to a member (`_5 = _4 + 3`) counts its members from `_4`.

Where no expression holds at the access - the key read from a storage
written since, another element at each turn of a loop or on each path - the
variable carries the *key* (`storage/keys.cpp`): when every SETVAR of X sets
it to T[k], T one expression with one hole (a mapping's key, an array's
index) and everything T reads beside the hole is unchanged from the SETVARs
that reach a read to that read (a walk of its own), the SETVARs set X to k,
evaluated where the slot was, and X reads as T[X]: `_731 =
stor7[caller].field_512`, `stor4[_731].field_256`. Exact for every
execution: T[k] is the word X held. Variables set to one another - `s =
_33`, `_12 = s` - have one T, and such a SETVAR moves the key as it moved
the slot. The hole is the longest key that qualifies, one read from the
memory before any other; a key over 28 characters, over 20 when it reads the
storage, or one read from the memory, is carried even where it could be
written out - each access would repeat it.

The lines that read X for something else than a slot - mostly the scratch word
of the next hash, `mem[32] = _397` - are marked: `LOC(T[X])`, the same number.
The analysis writes a mark as the place it is where it proves one, `mem[32] =
stor6[_397].slot` (`FormRewrite`, `slot_place`), else as the hash. Each such
line costs that name's length, and X stays where they cost more than its slots
are worth (`drop_others`); an array's walk, whose end is compared with a hash,
is priced by that hash.

A variable that is a slot of one array's data each time it is set is the
index of its element (`index_forms`): one that walks it, `t = keccak(2) + 3
* k` then `t = t + 3` at each turn, T = keccak(2) + 3 * hole, 3 the greatest
divisor of its steps and of its indexes' coefficients; one set to the
array's first slot on a path and to `keccak(2) + n` on another. What is left
raw, `stor[_24].field_160`, is a variable of elements of two mappings, or of
one of two members of a struct - its slots a constant apart, no index in
any -: a storage pointer in the source too. Where either word of the hash may
be the slot - `keccak(0 . _8)`, `_8` itself a mapping's - both readings are
tried: the one every value of the variable has is the one. At an access, `_8`
is the slot when it is a place each time it is set and the hash it holds has
its slot last, as `keccak(0 . _8)` has it then (`Values::slot_first`): the
order comes from the code's own hashes, never from a language.

What such a variable is set to is the slot of a place still, one on each
path: `_24 = stor3[_param1].slot`, `_24 = stor4[_param1].slot`, and
`stor[_24].field_160` where it is read (`SLOT_OF`, `slots_named`) - which
mapping and which key, each proven to be at the slot. A variable such a pointer
is a copy of is one too. The slot is marked at the line that sets it, with what
the variables in it hold *there* (`Held::marked`: a walk of the function's
trace, as for its accesses): `_291 = _39 + 2`, _39 the element's slot, is
`_291 = proposalVotes[_param1].field_512.slot`; one line at two points may be
two places. A number is one only where each of the variable's is a variable's
slot, nothing is added to it and no other variable takes it: else it may be an
index.

A mapping at a slot a variable holds - `votes = kind ? _votes : _props`,
that is `_2 = stor65.slot` or `stor7.slot`, and `keccak(user . _2)` - is no
variable of the contract; its element prints from the slot, `stor[_2][user]`
(`Path::reference`, `pointer_form`), as from a param's, `stor[_param1][user]`,
one that is a member of such a struct from there, `stor[_1 + 3][user]`. A
constant hashed with such a variable, `keccak(0 . _2)`, is a tie for the
orders: 0 may be the slot.

The loops of a function number their variables from the same first one: a
name is a slot in one loop, a position of the memory in the next. What is
asked of every value a variable is set to is asked of a *web*
(`storage/webs.cpp`), the SETVARs of a name whose values may meet at a read:
each web of a name that has several is a name of its own while the keys are
carried, and gets the old one back; and what is asked of the variable beside
a constant slot, `stor[t + 51]` - an index, or a pointer -, is asked of its
web's values too (`index_in_loops`). A variable that a constant is multiplied
with somewhere, `32 * _4`, is an index wherever it comes from: no pointer is.
T is written out where its variable was read, so that a name in T may be read
past another web's SETVAR of it: such a SETVAR changes what T reads.

**The members of structs that are more than words** (`StorageType::members`):
a place's type is one kind, chosen by the weight of its accesses; what a
struct holds past its first word - and beside it, a set's positions hashed
with its values' slot - is as many kinds as it has members. Each constant
offset m of a place whose accesses go on through a hash (a mapping's key, an
array's data, a bytes' length) has a type of its own, inferred from those
accesses alone, declared under the variable: `stor5[key].field_512 is
mapping of uint256`. `SF(base, 256 m)` gives it, so that `sha3(k, sha3(id,
5) + 2)` is `stor5[id].field_512[k]`. The member 0 is what is at the place
itself in another way than its type is: a mapping hashed with it, an
array's data, the elements at offsets the code computes (a fixed array).
N of `.field_N` counts bits from the struct's base at any depth (`SF(SF(b,
x), n)` is `SF(b, x + n)`).

**Packed slots** (`storage/stores.cpp`, `mem::split_store`): a write of the
whole slot that keeps its other fields is the writes of the fields it sets.
`split_word` cuts what is or-ed together where each part's bits are apart
from the others'; if the terms as they are don't show it, the constants the
slot is masked with are cut into their runs of ones, and a value takes the
bits it may have by the tests of the path before the write (an enum's
`_param1 < 3`), which the forward walk of `split_stores` keeps. A write of
the bits a variable took of the slot, or of the value the last write put
there, with no write between, goes: the bits are there. The fields of a slot
come from its writes, then from its reads (`fields_read`): a variable that
covers two fields the code reads apart is those fields where every write over
several of them can be cut and the whole word is read nowhere, unless more
lines read it than either - a number, its `n / 32` and its `n % 32`; the parts of
one number - 1 in the low byte of a uint64, 0 in the seven above it, what a
split makes of `_initialized = 1` - are one variable where they are written
together each time and a read takes them as one (`Accesses::together`). A
word the code reads only whole, and puts at once each time, one value there
and numbers in its other bits - a hash's 240 bits under a version -, is one
variable (`one_word`), what the split took apart or-ed again (`regroup.cpp`:
the parts cover the word, none reads the slot, so that one write of their or
leaves what they left). A number put in the slot of a bytes or a string that is
1 to 31 bytes as they are kept there - them, zeroes, twice as many in the last
byte (`short_bytes`) - is those bytes, `name[all] = 'ostiumLP'`:
`SET(SALL(name), bytes)`, the same word stored, the place proven as any other
(`text_form`). Another number stays the parts its split made, or is one word
where a line writes the slot whole: cut at the bit that says which form it is, it
says nothing. A word, or a field of it, stored back as it is beside another store
of the slot has no line. A word a variable holds for one of its fields - each use
takes the same one, or tests it where it is, zero or not - is that field
(`NarrowVars`); one held for several, each use within one variable of the
slot, is a variable for each (`parts.cpp`): `_25 = stor[3]` with
`address(_25 >> 64)` and `uint8(_25 >> 24)` is `_25 = stor3_64` and `_61 =
stor3_24`, read by the line that read the word (or the bits of it from one
on, `stor[0] >> 208`; not where the slot is one the variable itself gives,
`_5 = stor[address(_5)]`: the first line would change the second's). Bits
read as one value that are two or three variables side by side are these
or-ed, `stor13 | stor13_160 << 160 != 1` (`joined_form`). One that holds the word with
fields cleared, `_2 = stor[211] & M`, has them 0 whatever is written since:
bits of it written back are cut in the runs that are the slot's own still (no
line), cleared (a 0) and the others; or-ed with flags, the cleared ones
vanish (`stores.cpp`, `runs`). A word times 2^k is the field of its low 256 -
k bits, a bytes20 as the code returns one, where another field starts right
after it or the code reads or writes that one itself; so are the low bits a
constant keeps of a wider read, the high half shifted down with its sign
(`LowFields`). A short bytes' word - bit 0, the length in the 7 bits above,
the bytes - stays one value; so does a word read whole of which the code takes
bits that are no whole bytes, `data >> 112 & 0x3fffffff`, or that nothing
writes and as many lines read whole as in any part (`one_number`): a uint256
of the source that the code packs itself. A word of several variables stored
back as it is, an update by 0, is the first of them set to itself.

**Packed sums.** The fields of an element's word added up, each where it is
in it and all of them, are the word (`Narrow`: bits apart, no carry):
`x.field_256 += (2^112 - 1) * n` for a struct's two balances changed by one
addition. The bits from `off` on of a sum of one term below 2^off and
multiples of 2^off are the multiples' (`mask_rule`): the low term carries
nothing into them, whatever wraps - `(low + (high << 112)) >> 112` is high. A
constant slot's fields stay the variables they are.

**Arrays in their place.** Slots from a constant one on that the code only
ever takes together, `stor[159 len 8]`, and never one alone, are an array
there (`Accesses::side`, `array_in_place`): a list from the slot after its
length on (Harvest's rewardTokens), a fixed array copied whole. Its element is
as wide as it is read, its length the most slots taken at once - none is said
where the code computes it. A range over a slot that is a variable of its own
stays raw: two names for one slot. An array the code indexes, whose length no
line checks, is as long as what takes it whole from its first slot on, a call
it is passed to (c00161's `address[9]`, `uint256[3][4]`): the slots inside it
are its elements, a row stored `stor167.words[3 len 3]` (`element_at`). The
place is proven as any range's (`check_range`: the first element's slot is the
first slot, an element is one slot). The function that returns all of it, or a
list of it, names it (`returned_slots`).

**Lengths of bytes** (`storage/lengths.cpp`). `if s & 1: v = s >> 1 else: v
= (s >> 1) & 0x7f`, s a slot's word, is `v = LENGTH(slot)`, the two cases of
its definition: `v = name.length`, one line for four. The bit by its name too,
`_47 = uint1(stor[k])` right before, where the check of the encoding and the
copy of the bytes read it again (`set_before`: no store between).

**Constant slots.** A slot the code computes of constants alone - the base
of a namespace, `keccak(keccak('example.main') - 1) & ~0xff`, the hash of a
text, the complement of one - is that number (`storage/computed.cpp`): every
byte hashed is known, in a variable too when each line that sets it sets that
constant. The analysis then sees what a compiler that folds it leaves, the
variables of the namespace, the first of which says in `def storage:` what it
is computed from (`# Mask(248, 8, sha3(sha3('example.main') - 1))`). A
mapping's key is as the code writes it, `hasRole[sha3('MINTER_ROLE')]`.

A constant slot is looked for among keccak(key . slot)
and keccak(slot) of the slots, the keys and the constants of the contract
(`hashed.cpp`), in the orders its own hashes are in; an element found so
prints from the mapping, every member of it, but where its first member is
an array whose data are hashed (the length would print the key at each
read). A slot the code hashes of constants alone, one of them bytes shorter
than a word that are no text - keccak(slot . 0x978aab92), a set's root - is
a constant slot of its own (`SeededSlots`) where nothing else is hashed with
that slot: not a mapping of one key. What lies from it on is that one
place's; it is named after the slot hashed, `stor5_root`, its line of `def
storage:` saying what is hashed: `# sha3(5, Bytes(4, 0x978aab92))`.

**Ranges.** The copies of the storage's words (`STORAGE_RANGE`,
`STORE_RANGE`) aren't accesses, they type nothing; but where they start is
a place: from an element of an array of one slot an element, from a word of
a bytes, they print `name[i len n]`, the slots of n elements from the i-th
on (`Checker::check_range` proves the slot). Where the elements are packed in
a slot or take several, a slot of the data is no element's: it is the word of
the data it is, `stor11.words[t]` for `stor[t + sha3(11)]` (`SW(array, i)`:
the i-th slot of the data, whatever the type says is in it), and a range of
them `stor11.words[i len n]`; so is an access of such a slot that takes no
element's bits - a loop that copies an array eight elements at a time, a
write under a mask that moves - and a range of a struct's slots, copied whole,
`stor23[pid].words[0 len 3]`. The data of a list, or a string, at a slot a
variable holds, keccak(_149) + i, are so the words of what is there:
`stor[_149].words[i]`, `stor[_149].words[0 len stor[_149]]` (`data_place`: the
slot by definition, whatever `stor[_149]` is). A loop that writes slots up to an
end - the rest of an array cleared, `for (p = first; p < end; ++p)` - makes
max(first, end) - first of them, modulo 2^256 (`storage/ends.cpp`); with both
slots of one array, `SLOTS_TO(first, end)` prints the two elements: `name[i
..< j]`, the slots from the i-th element's up to the j-th's, that one not,
none when it is no further. That is the count by definition, however the
sums of a hash and an index wrap: nothing about i and j is assumed.

**Names.** A variable is named by a getter that returns it or its element,
a mapping of structs by the getter of the whole struct first. The getter of
one member of a struct names the member (`StorageVar::named`), not the
mapping - `stor1[id].proposalDeadline`, `uint64 at field_64` in `def
storage:` -, unless the code uses nothing else of the struct; the getter of
an element that a member's own mapping holds names neither. What a struct's
mappings and arrays hold counts for no other use of it: the getter of its one
value beside them is the struct's (`proposalVoteTally(id)`, `only_member`). A
function that returns a list or a string whole, by its length and whatever its
elements are read as - `Array(len=oracles.length, data=address[](oracles[0 len
oracles.length]))` -, names the variable, or the mapping it is an element of;
after the getter of one element, though: `accountAssets(user, i)`, the source's
name, before `getAssetsIn(user)`. Two or more parts of one element, words, lists
or strings, name its mapping. A slot wider than what its getter returns is named
by it where the code reads no other bits of it apart (an address in a slot
written whole).

The accesses become the printer's forms - `SV(Name(STORVAR, i))`,
`SI(base, key)`, `SL`, `SBL`, `SF(base, n)`, `SR(slot)` locations;
`ST(size, loc, width)` reads, `SET` writes (of an `ST`, of an `SALL`),
`SALL(loc)` bytes - each checked: by `storage::locate`, which the trace machine runs too, the form
must denote the access's slot and bits for every value of what they are
made of - proven (`storage/check.cpp`: both places as expressions, a hash
of constant bytes computed, a hash's DATA operands flat, then the same
normal form, `alg::same_value`), never sampled - else it is printed raw.
A bytes getter becomes `return name[all]` only when the trace machine
runs both with the same RETURN or REVERT bytes on a complete set of
boundary worlds (`storage/getters.cpp`, checked, not proven): every length
from 0 to 159 under the long form's flag and from 0 to 127 under the short
form's (an even slot word can't say more), every residue mod 32 at 2^13 and
16,320 words (the most the check machine's 1 MiB memory holds with the
bytes copied twice; 2^16 words would need 4 MiB), garbage wherever an
encoding has bytes past the length, the neighbouring slots set; the storage
made of fixed patterns, so the verdict is the same on every run.
Everything is made aside and swapped in at the end.

### The folder and the ast (lot 10, `src/output/`)

`make_ast` runs on a context and budget of its own (1 GiB; past it, the
trace stays unfolded): the entry's checks and the SETMEMs the body may
read first, the ast passes, `short_circuits`, the folder. The folder is
python's - `as_paths` (the branchless paths, an IF followed by lines one
MERGED_IF item), `fold_paths` (what a level's paths share at their
beginnings and ends taken off, the rest grouped by first condition,
recursively, on stretches of the paths rather than copies: n^2 for n
nested ifs where python's slices cost n^3), `flatten` (an if whose
branch ends made an if without else, the lines both branches end with
after it - but not the one line that ends the run when it prints whole in
each, a stop or a Panic, nor two that leave a branch empty: a guard's
revert shared with the main path nested the main path under the negated
guards, guard by guard, the revert at the function's end - c00152, c00284;
of the longest paths, one that returns rather than one that fails is the
main one, `main_last`: the failure the guard, not the side its copies on
shorter paths join - 0x031's getSignerAddress, round 7),
`cleanup_ors`, `make_ifs`, `merge_ifs` (hoisting by the effect summaries),
`fold_aux` - and a failed assert leaves the trace as it was. Then
`guard_tails` (not python's): where a block of a loop's body ends `if c:
B`, a few assignments and the loop's own `continue` (the ending the skip
and the path through B share, taken off both), the skip is made a guard -
`if not c: <the ending>`, then B one level up, then the ending - guard
after guard where B ends the same way; when the ending is 5 printed lines
at most and B at least 8 times as many (what the copy adds in characters
is no more than the un-nested lines lose: no function prints longer or
deeper for it; the same lines run in the same order on each path; a
variable the `continue` leaves as it is prints no line). Round 12: the exit of
a loop at the end of its body likewise (`exit_guards`): `if c: A else: B`,
then a few assignments - the values the loop leaves - and the break, are both
branches' end, so the shorter leaves the loop (`if s >= 1: ...; _11 = 512;
break`) and the rest of the iteration is one level up. Then
`lighter_guards` (not python's, round 12): where a block ends `if c: A`, A
ending the run, then B, which ends it too, either side may be the guard;
`flatten` nests the side whose longest path has the fewest lines, a loop one
line however long it is - where A prints twice the lines of B or more, and B
goes no deeper, it is `if not c: B`, then A (c00139's redeemAllowed: a loop
of 190 lines under the `if`, once the memory writes that made its path the
longer were gone). The
ast passes keep the
text faithful where python's can't name what the IR numbers: a call's
result read where another call may have run since, and a gas read printed
with or after another, get a variable (python's snapshots: `_1 =
ext_call.return_data[0]`) - a read of more than 32 bytes a variable per
word, the read their concatenation (a variable holds a word, the trace
machine's and the text's; python's VM snapshots the stack's words) - and a
variable of the trace set to such a result is that variable (`merge_copies`:
`_268 = _9`, the word a long line's part had been named for); after
lot 8's SafeMath, a gas read the next line uses once (where every run of the
line evaluates it: not a loop's condition, a branch, the right of an `and`,
a call's gas) and no other line is printed in that line (`require
gas_remaining >= 5000`), elsewhere its variable stays; a word of memory a name
holds for two reads that lot 8's calls, or the fold - the line both arms of a
test begin with, printed once before the if (round 12) -, left one likewise
(`inline_word_reads`); an if
whose branches differ only by call ids is its lines; every
`UNDEFINED(UNFINISHED, pc)` is one line. The ast stays executable:
REQUIRE, ASSERT, LAND, LOR, MERGED_IF are IR ops. Last, `joined_writes` (not
python's, round 12): what lines one after the other write to words next to each
other is a line for each stretch of bytes they fill: zeroes, `mem[_32 len 1472] =
0` for 46 fields given their first value; words copied from words next to each
other, `mem[_48 + 288 len 320] = mem[_71 + 160 len 320]  # word by word` - from
memory in the order of the lines (`WORDWISE`), said unless the two places are a
number apart that keeps a word written from being read later. Words of the
calldata, of what a call returned, are each at an offset of its own: `call.data[
_param1 + 36]` and `call.data[_param1 + 68]` are the 64 bytes from the first on
unless the second sum wraps, and the line says `mem[p len 64] = call.data[_param1 +
36 len 64]  # word by word` unless what the offset is made of tells that none does,
or a test before the line (`require _param1 <= 0xffffffffffffffff`; the tests that
hold there, `joined_writes` keeps them down the blocks until a line changes what
they read). No such place reads memory, which the line before might move.

**A call's results, named as its own** (round 12; `output/returned.cpp`,
`name_results`, the last rewrite of an ast, once the folder and lot 8 moved
its lines). The IR numbers its calls: `RETURNDATA_BYTES(k, off, n)` are bytes
call k returned, whatever ran since. The text has no numbers: its
`ext_call.success`, `return_data.size`, `ext_call.return_data[...]`,
`create.new_address` are the last call's. The snapshots above hold in a
variable the results whose place the call itself fixes; a string decoded from
what a call returned is at a place the code computed since, and round 8's
memory pass, which follows a decoder's copy loop, brought such reads past the
next call: `ext_call.return_data[_33 + 32 len _34]` said the last call's bytes
(tranche 3's T1: seven contracts whose text compared a version with itself, or
passed the hash call's answer for the transaction encoded before it). Now
every read of a result is compared with the calls that may be the last one
made there; one whose own call may not be is read from a variable of bytes set
right after each line that makes that call:

    _2 = ext_call.return_data[all]
    ...
    mem[_111 + 676 len _34] = _2[_33 + 32 len _34]

- `SETBYTES(_2, k)`: the variable holds all the bytes call k returned;
`RETURNDATA_BYTES(_2, off, n)`, printed `_2[off len n]` (its length always
said), reads them as a call's, zeroes past their end. The trace machine and
the text's interpreter keep such a variable's bytes. A size, a success, a
created address is a word: a variable each. It holds for every execution: a
run that reads a result of call k made it before (else the IR's bug: a record
not written), the variable is set by the line after each of its lines and by
no other, so at the read it holds what the record does - whatever `off` and
`n` read, whenever they were set. So the memory pass may resolve a read of
memory to any call's bytes. The last call is known line by line (`At`): a
branch that ends leaves nothing to what follows it, a loop's head is met by
its CONTINUEs until nothing changes, and the variable a merge of the VM's set
to the id of each path's last call (`CallMerge`) says by its test which it
was: the copy of the return data after such a merge is one line, the text's
own last call's. `misread_results` lists the reads left (none): stagecheck
counts them as bugs of the folded stage, and `PANORAMIX_RESULTS=1` reports on
stderr what was named, what is misread, and the functions out of their limits
before it was known: `tools/readability.py texts` runs with it, so `make
readability` fails when a text of either corpus misreads one or wasn't checked.

(r12) The last passes of an ast, once nothing but the printer reads it:

- `read_selects` (`selects.cpp`): a sum a flag is a factor in - `a * (1 - c) +
  b * c`, `y + c * (x - y)`, c a comparison or a variable every line sets to a
  truth value - is the sum with 1 for c where c holds, with 0 where it
  doesn't: written as the choice, `a if c else b`, min, max (the branchless
  select the printer reads), where that prints shorter - in two lines too, `v
  = x * (1 - c)` then `w = v + y * c`, the one reader of v. A variable that
  holds a choice's product, `v = c * (a ^ b)`, each read of it `v ^ b` in the
  lines after it that leave b as it was, is the choice; and in `x or b != p`,
  b a truth value, x takes p for a flag: where it is none the test holds
  without x. Its zero test, which the algebra writes as the difference or the
  equality of the select's two sides (`c * (a ^ b) - b`), is the select's;
  that of a quotient rounded up, `((a - 1) / b + 1) * bool(a)`, written `-((a
  - 1) / b) * bool(a) == bool(a)`, is the product's again; a word or 0 by the
  word's own test, `0 if x else x`, is 0, or the word. Not where a SafeMath
  call stands in it: the arm not chosen may be the one that fails. The
  printer, for its part, writes a difference only its truth counts of as its
  two sides compared, `_33 == 10**18` for `not -_33 + 10**18`, in an `or`, an
  `and`, a choice's test (a statement's own test keeps the sum, turned so that
  it starts with what is added).
- `name_repeats` (`repeats.cpp`): what the ast still writes out again and
  again - the base of a tuple's members in the calldata, a rate in each term
  of an interest, the steps of a square root each written with the one before
  - is set to a variable before the first line that reads it, and read by it
  while nothing changes what it is made of: where the name saves 40 characters
  or more, or 12 in a long line that reads it twice, or for a word of memory
  (each reference gone is worth more than its characters). It is counted, and
  read, as it prints: a sum the printer writes as products (`alg::factor_sum`)
  is those products here, its factors what is read of it - x = u - k * ln2,
  the argument of each of an exponential's steps, is one name in all of them,
  where the terms the normal form spread it over are in no text -, a sum the
  way round most of its readers have it, `-x` where it is taken away; a choice
  or an absolute value (`choice_of`: min(a, b), `a if c else b`, abs(x), whose
  nodes hold each of these words several times) has each once, and a name put
  in it leaves it one; a difference tested stays the comparison the printer
  makes of it where that is shorter (two slices, `mem[a len 4] == mem[b len
  4]`), and a length made of a difference is written out. Some terms of a sum,
  or of the bits put together in a word, are named together in a longer one
  too; an expression a variable of the ast's own holds reads as that variable;
  a variable set to another that no line reads then goes, one the ast had
  already unread stays, and a variable each path sets to one name is that name
  (`simplify::merge_copies`: three arms of 0x032's fillOrder, `_585 = _5`).
  What says more than a number keeps its words, below 60 characters: a name
  (`owner`, `_data.length`), one operation of words that have names (`32 *
  path.length`, `block.timestamp - lastUpdate`, `min(_5, _amount)`; not the
  operation in a line past 240 characters that has it twice or more) - not a
  word of memory, `uint128(mem[736])`, which says where it is. A place is named
  without its number of bytes (`_9 + 132`, `_9 + 164`): the words next to one
  another share it, and a text after its length is still read as one. In the
  number of a storage slot, what says which region it is in is read in its
  place, `stor[(owner << 96) + _6 + 64]`, not in a name for a part of the sum:
  a hash, a word in the high bits alone (the 2^64 slots from there on are its
  own), a sum with one of them that is hashed; its indices and its keys have
  names, and so has the number of a slot that is a hash and nothing else. Bytes
  put together (a selector over the top of an address, four bytes of memory
  shifted to their places) are the word or the list they make, none of them
  named. The number of 32 bytes a computation is modulo - a field's prime in
  every `mulmod` - has a name from its sixth read on, which the sums and
  comparisons with that number read too (`p - x`). One that may fail (a
  SafeMath call) is only set before a line that evaluates it first in every
  run; where that line, or one after it, reads the call again in an operand it
  may skip, the call is its plain arithmetic, as SafeMath's own pass writes it
  past a call that ran. An arm of a branchless select that may fail has a name
  whatever it saves: the text would skip it in a choice, and reads the name
  there (`_x if n % 2 else 10**18`, not `10**18 ^ (10**18 ^ x) * (n % 2)`). So
  has a word by a truth value read twice, `x * c` - a product, or a sum the
  algebra spread the flag over -: a choice by itself only, it stays the product
  within a sum, a length (the difference a length is made of too), and its name
  is set to the choice, `_x = _48 - 4 if not Mask(192, 64, _48 - 4) else 0`,
  then `len _x + 132`; where a SafeMath call stands in it, which keeps it a
  product anywhere, the call's name. A
  name one line reads in the end is its value there again. The trace is walked
  until a walk changes nothing, twelve times at most - a variable that reads as
  another's name makes the next one's word a third's: a chain of flags computed
  again is the first chain's -: what is part of a name one walk gave, or holds
  it, is counted again in the next, and a part of what waits so, worth less
  than it, waits with it (a member's place, `_param3 + cd[idx] + cd[_param3 +
  36] + _7 + 36`, is one name and a number, not three words) - where that name
  is read, no further: each scope has its own names in the first walk, however
  many there are. A name lasts to the line that may change what it is made of:
  a summary of effects lists 32 variables, so a long if, a long loop is asked
  for all those it sets. An ast with a label left in it - a loop that is no
  while, whose lines run again - is left as it is.

The naming of the simplifier (`name_values`) can't do it: the storage's forms
and SafeMath match on the arithmetic after it, and it leaves them what they
read.

**One variable for the two a copy joins** (round 12; `output/one_name.cpp`,
`one_name`, the last rewrite after that one). Where paths meet with a value
each, the VM makes what they hold a variable each path sets; a path that has
its value in a variable already copies it. The source has one variable there:
`x = a; if c: x = b`, not `if c: _12 = b`, `else: _12 = _3`; and a result the
arms of a test compute, then set again for the test around it, is one of its
variables. The two of a line `y = x` become one where no line needs both with
two values: they are apart when, right after a line that sets one, the other is
live (read on some path before it is set again) - but for the copy itself -, the
interference of a register allocator's coalescing (Chaitin, 1981). Where none
does, the one variable holds, at every point of every run, the value of each of
the two that is live there: the line that sets one leaves the other dead, or
equal. What is live is the least set, from the last line up, a loop's head
walked until it holds what its CONTINUEs need. The copy goes, and an arm that
only held it (`if c: x = b`, or `if not c:`). The loops' own variables, set all
at once by their heads and CONTINUEs, keep their names.

### SafeMath (lot 8, `src/analysis/safemath.hpp`)

`safemath::rewrite` makes checked arithmetic calls of `def SafeMath:`
functions (OpenZeppelin, ds-math, solidity >= 0.8's Panic(0x11) and
Panic(0x12), increments, Vyper): a run of checks (failing with
REVERT(None), an Error(string), a Panic or INVALID where their condition
holds) followed by a line using the checked result where every run of the
line evaluates it (not in the second operand of an `and` or an `or`, which
runs only where the first lets it) - past lines that
can't fail or change what the checks read (a loop of such lines among
them when lot 6's induction proves it ends: a copy loop where another
build has MCOPY), and checks failing the same
way - loses the checks, the result becoming `SAFEMATH(n, a, b,
messages...)`. A site's checks are abstracted over a and b and proven:
the function's result and conditions put back at a and b have the site's
normal forms (`alg::same_value`, `algebra/identity.hpp`), else the site
keeps its checks; equal sites are one function of the `SafeMathTable`.
The lines past the one that evaluated the call read it as the call too - the
checks passed: either is exact -, but in a branchless select whose other arm
has one (round 12): `min(a, b)` runs a's calls then b's, the bytecode's select
its own order, so one whose two arms call prints as its xor - unless every
call of both reverts with one data (a Panic(17), whichever fails).
Caps (8 checks a group, 512 lines of uses, 8 checks passed) only narrow
the search; an Error leaves every ast as it was.

(r12) **A function of the block is true on its own.** What a site's checks say
of a and b is what the function says of every a and b. A check made of a
number, or simplified by what its path knows, said less: `b != a * b / a` is
the product's check where a isn't 0 - for a = 0 the function printed fails,
the product doesn't (c00024's `mul3`, called with 2419200; c00166's `mul`,
called with a rate a division before it had checked). `ExactConds` holds the
forms, over free a and b, of the condition that says *exactly* that an
operation wraps, each with its proof in the comment above it: a + b wraps iff
a > a + b, iff a > ~b; a - b iff b > a, iff a - b > a; a * b iff a isn't 0 and
b != a * b / a, iff b > (2^256 - 1) / a; a / b fails iff b is 0. A site whose
condition is proven one of them at its operands is of the function that says
so; the product's check without its `a != 0` is where every call's path shows
its a isn't 0 (`NonZero`: the conditions and the checks passed, the calls
evaluated before, an order between the two words of a difference), else the
function keeps the check the bytecode has. A test of a width - `x ==
address(x)` before `x << 96` - is a cast's or an ABI's, no product's, unless
it fails as an overflow.

**A check where it stands.** The call goes where the result is first used,
when nothing between may fail another way or change what is read. Such a check
kept its two or three lines otherwise - a call or a store on the way, the use
in one branch or after an `and`, the division's check of `a * b / c` between
-, the product written out in it twice, and wherever it was read. It is now
its operation's call at its own place, the result in a variable, `_v =
SafeMath.mul(a, b)`, read past it until a line may change what it is made of
(`Rewriter::placed`; the call written in the line after it where that is its
one reader, evaluates it before anything else that may fail, and doesn't grow
long). The condition is matched on what its operands *are*: a call standing in
it as the arithmetic it gives (`plain`: `SafeMath.sub(p, q)` is p - q past its
check), a variable that is, wherever it is read, the word of the expression
its lines set it to, as that expression (`Words`: nothing that may run between
its line and its last read changes what it reads - `_28 = (block.timestamp -
_22) * _21 / year * supply / 10^18` is the `_27` checked ten lines before;
each value of a name the display gives to several is one of its own there,
`Apart`), the product commuted or distributed, the legacy `b > (2^256 - 1) /
a`, a condition or its quotient held in variables only the check reads; a
product's check without its `a != 0`, where the path says a isn't 0. The
result is found the same way, a part of a longer sum too (`a * b + 2^255`
spread over a's terms), and by its operands' own variables once a line changed
what they were read from (`_105 = stor5` before a call, `a * _105` after it);
by a truth value the algebra spread over a sum's terms (`c * (10**18 - r)`
where the text had `10**18 * c - 10**11 * c * x`). A product by 2^k divided
back is the low 256 - k bits of the operand, `n != Mask(255, 0, 0, n)`, as the
algebra writes it.
Exact: the same condition is tested at the same place in the same state, with
the same data where it fails, the calls standing in it evaluated as they were.
A call standing in a read that the check's line doesn't evaluate goes with the
read where it ran before the line on every way to it, nothing changed since: it
gives the word it gave, and fails in no run (`_166 = SafeMath.div(_62, _61)`
tested first, then _166 * _47 checked, the event's data `_166 * _47 / _45`
evaluating the division again); the check's own operand is that call then.
The checks left are looked at once more by the words read from memory, and by
what two variables hold of one value for a time (`Words`, deep: `_209 = mem[a]`,
the check on `_211 = mem[a]`, the memory written since: `_211` is `_209`
wherever it is read, set to the same word with nothing between that could
change it, neither set again) - only those left: a word opened to what it is
made of is one more thing a line may change.
A sum checked for each of its two terms (`x > x + 1`, then `1 > x + 1`) is
checked once. One comparison, `x > y`, may be the check of three operations
where y - x is a difference b itself: y - x, y - b whose result is x, x + b
whose result is y; it is the one whose operands are written out in the other
word (`p - q - (a - f) > p - q` is `a - f` taken from `p - q`, as the code has
it). The zero test of a product, one of its terms moved across the comparison
by the algebra (`x * x - x * y + y == x`), is its name's. And where the calls
standing in a condition fail otherwise than it does (`require SafeMath.mul(c,
d) and (a == a * b / b or not b)`, a product over a denominator checked
another way), they are set before it, in the order they ran, the check then
one of its parts'. A product's check that nothing reads the result of, and
that no operands can fail - of a field, a flag, a word rounded down: the
greatest they may be, multiplied, is a word -, goes; not one with a message,
the source's own. A check both arms of an if end with, the product read past
them, is written once, past the if. Where the arms check it elsewhere - one
reads the product, in another nothing does, and it is read past the if again
(c00127's exp * (exp - 1)) -, the word has one name, set on each way where its
check stands (`every_way`). Not made calls: the others whose result nothing
reads after them; one part of an `or` whose other bounds the same sum (`p + n
< p or p + n > 2^64 - 1`: a place in memory, not an addition); a panic that
says neither an overflow nor a division by 0.

**Two's complement.** The sum, the difference, the product of signed words are
functions of the block too, `addSigned`, `subSigned`, `mulSigned`: a compiler
checks them by the signs of the operands, in one condition (`b >=' 0 and a + b
<' a or b <' 0 and a + b >=' a`) or in a line for each case (`b >=' 0 and a >'
MAX - b`, `b <' 0 and a <' MIN - b`; a product's four), 22,234 of these lines
in 178 texts. The checks that fail alike one after the other are read as the
cases of an operation at the operands they show, each case the algebra's own
form; a case missing is one a number of the operands decides, or one the path
does (`a >' 0` known: the arms around the block, the checks passed before it,
nothing since changing what they read). Their `or` is the operation's overflow
for every a and b (the proof is above `Rewriter::place_signed`), one line of
the block says it.

### The printer (lot 10, `src/output/`)

The only place values become text, in the asm's display: python's
precedences and forms (`mem[a len n]`, `stor[...]`, Error and Panic
decoded, `log Event(...)` named by topic), `while` with sequential
setvars, names made from the ids (`_N`, NICE_NAMES, the ABI's names or
`_paramN`, storage names made unique). `Out` counts the characters
python's color codes take, so the functions' priority (self-destructing
first, then python's colored length) holds with `--no-color`. Text from
outside is escaped (`escape.rl`): the database's names keep their valid
UTF-8, their C0, DEL, C1, bidi controls and invalid bytes written `\xNN`;
a contract's bytes print as a literal only when text, `\\ \' \n \r \t`
escaped. A word of a line's arguments that is a text of five letters or more and
zeroes, no length before it, is the number that text is, `'admin' << 216` (a role,
a key of 32 bytes); after 32 bytes of a text it is the text's end and its zeroes
(`text_and_zeros`). An expression a word of its line follows prints at the precedence
that word needs: a call's target is an atom or stands in parentheses, its
function comes right after it (c00549's `static call a if c else
b.balanceOf(...)` read as a call of a, or of what b.balanceOf gives: now
`(a if c else b).balanceOf(...)`), a value before ` wei`, a start before
` len `, a topic before `: ` no bare conditional. The
`--explain` sections come from the jobs, in job order (1 GiB at most).
When printing, an if whose branches print the same and whose condition
can't fail prints as its then-branch.

**Memory's objects, as variables** (round 12; `output/objects.*`,
`output/bases.cpp`). What a source writes `amounts[i]`, `pool.tokens.length`,
`position.owner` is memory at a distance from a word the function keeps; the
text wrote the distance, `mem[_114 + 32 * idx + 32]`, `mem[_117]`, `mem[_73 +
44 len 20]`. It writes the object now, by the word `x` that says where it is -
a notation, each form defined as the bytes it stands for:

    x.length       mem[x]
    x[k]           mem[x + 32 * k + 32]
    x.field_N      the bits of mem[x + 32 * (N / 256)] from bit N % 256 on (0
                   the lowest), up to its top
    x[all]         mem[x + 32 len mem[x]] (read: a list of bytes' item)
    x[k len n]     mem[x + 32 * k + 32 len 32 * n]: n elements of an array from
                   the k-th on, read or set
    x.data[a len n]
                   mem[x + 32 + a len n]: n of the bytes after its length, from
                   the one a past them on, read or set; x.data[a] the word there
    address(p), uintM(p)
                   the low 160, M bits of such a place p, where fewer are read
                   than it has
    Mask(32, 224, p)
                   the first 4 bytes of such a word p, where they are in it

`x` is a local variable, a param of an internal function (a word), a word of
memory (`mem[576][idx]`), such a place itself (`_5.field_512[idx]`: the array
the struct's third word points to), or, `mem128[idx]`, the constant place 128
(`mem128[2]`: where its length is one number, and more than 2; `mem128.data[0 len
_8]`, bytes there: from the first on, or as far as such a length goes).
N is the storage's (`stor5[key].field_256`: 256 for each slot after, then the
bit). `x[k len n]` counts elements, as the storage's own does (`stor7[0 len
stor7.length]`); of a variable that holds the bytes a call returned they are
those bytes (`_2 = ext_call.return_data[all]`, then `_2[k len n]`): what the
variable is set to says which. `x.data[a len n]` counts bytes as the call's data
does (`call.data[a len n]`): a call's data made in place reads as what it is,
`_14.length = 68`, `_14.data[0 len 4] = 0xa9059cbb`, `_14.data[4] = _202`. No form
can be taken for another: calldata's
(`_param1[k]`, `_param1.length`) start from a param of a function of the ABI, the
storage's from a name of `def storage` or from `stor[...]`, and the printer
gives no two of them one name. In a list of bytes (a hash's, an event's, a
call's arguments) an item is as many bytes as it says: whole words only print
so there, 20 bytes stay `mem[_73 + 44 len 20]`.

Where no object is told, a number read as fewer than 32 bytes that end a word is
that word's under a cast too, `address(mem[160])` for 20 bytes from 172 on,
`uint32(mem[_1 + 32])` for 4 from `_1` + 60 on: a word is taken to be at a multiple
of 32 from the other terms of the place, and whatever wrote the bytes, its low
ones are the number (`ends_word`; the place's constant is past the word's other
bytes, so the word's is not below 0). Bytes at the start of a word or inside it
stay the range they are, and the test that more than 20 are zero, `not mem[idx +
4 len 28]`: a question about the bytes4 before them. In a list of bytes zeroes
before them make the word, `1, uint128(mem[_5])` for `1, Bytes(16, 0), mem[_5 + 16
len 16]`, where the list is in words there (16 zeroes and 16 bytes of a packed one
are two values, and an address's 12 and 20 are one everywhere).

Where a place prints so says nothing of exactness, only of what a reader takes
it for; it is told from the function's own accesses, never from a compiler's
habits (`MemoryObjects`, one walk of the ast before it is printed). In this
order:
- an array: the word at x is its length. An index is compared with it - in the
  loop that has that index: loops share their variables' names - or with what
  it was set to; an element at a number is where the code goes on only when that
  number is below it, read for nothing else (`if 0 >= mem[x]: revert`; a value
  checked to be in its range, `if mem[x] > 1: revert`, is a member's); a loop's
  pointer walks as many words (`s = x + 32`, then `s = s + 32`); 32 * mem[x]
  bytes at x + 32 are one range, or are left before the free memory's place;
- bytes: a range of mem[x] bytes at x + 32, or a literal of that length written
  there, or mem[x] set to a distance from x (`_140.length = u - _140 - 32`: where
  the bytes end, less where they start), or the free memory's place put as many
  bytes after the first word (what an encoding leaves), whatever variables say
  the two sums; or mem[x] is a number, that of the bytes up to the next place the
  code keeps, all of them words it writes and none it reads (the arguments of a
  hash); or mem[x] is compared with the bytes of some words, and no word past
  as many is read or set (`require _5.length >= 96`, then three values: data
  the code decodes; or with 65, where the last byte read of it is, a
  signature's). What a test of its length says of one name of a place, its
  others have, whose words alone would say a struct. Its length word; all of
  its bytes where they are read as that (`sha3(_140[all])`); of the others
  those at a number, or one a loop's variable counts, past its length
  (`_140.data[0 len _143]`), as far as they go where that is known: the
  length's words where it is a number, up to the next place the code keeps. At
  a constant place no line has the word of, as many bytes set or read together
  as an index of one of them is tested against, a number, are the bytes of one
  too (`if idx >= 42: revert`, `mem128.data[idx len 1]`: the digits of `new
  bytes(42)`, whose length nothing reads) - no whole word of them, which may be
  another path's something else;
- an array again, where nothing says a length - most often it is written, but
  each read of it is the value it had, so the write is gone ("The writes nothing
  reads"): words at x + 32 * i + 32 by a variable i, none at x + 32 * i. At a
  constant place x past 96 (scratch, the free memory's place and zero are
  before), where i is tested against something that is no number and no line has
  the word at x. As many words set or read together at x + 32 as i is tested
  against say the length: that count;
- a struct: words at constant distances from x, two or more, and one of them is
  read, or x itself is kept in memory (at a constant place: where that is read)
  or in another variable, or the next place kept is right after them; or one
  word past the first, where x was read from memory. Its members end where a
  range, a word across two, a write of fewer bytes, an access at a computed
  distance starts (a call's data being built, an encoding are no struct's; two
  members read together, past the first, are no range: words the code writes one
  by one), and where the code keeps another place - a pointer it stores, the free
  memory's after the allocation - or checks one to be no number too big for a
  place (`if _8 + 288 > 2^64 - 1: revert`, before it takes the memory up to
  there): the next object;
- none of a variable read from memory, or from what a call returned, that the code
  checks to be in a range (`_1 = mem[128]`, `require _1 <= 2^64 - 1`): a distance in
  data someone else encoded, `mem[_1 + 128]`, no place it keeps;
- none of a word that moves: a variable or a word of memory set to itself and
  more (a loop's pointer, the free memory's place); no array and no bytes whose
  first word is set to nothing that may be a length: a number no memory has room
  for (a call's selector), an address, a hash, a truth value, a list of bytes. Such
  a write is `mem[x] = 0xa9059cbb...`, `mem[x] = caller` always: the memory was a
  call's, an event's data before.
An element past the array's end - its index has the length itself, or its place
is one the free memory was put at - is the next object's word: `mem[...]`.

An array's words read or set together - what a loop that copies them is once it
is one line, an argument of a call, what a function returns - are a range of the
array, `Array(len=_103, data=_7[0 len _103])`, where the word before them is its
length: one the code compares its index with, or as many words as it says. Of an
array told by its index alone, past an array's end, of bytes, of a buffer they
stay `mem[...]`; one word is an element.

One place holds one thing after another: a call's data in one arm, a struct in
the other, a string past them. What is at a variable's place starts anew where
its first word is written and where the variable is set; each of these is told
by itself, from the accesses that may see it - past a join what either arm left,
at a loop's head what its lines leave too (`Contents`, line by line). A line says
an object only where all it may see there are of its kind: where one arm left a
buffer it is `mem[x]`, so that `x.length` is a length on every path that comes to
it. (A word of memory, a loop's variable or a constant place that says where an
object is holds one thing, as before: a first word set to what is no length,
even once, is no array's.)

What one name of an object shows holds for its others: a variable set to it, one
read from the place another was written to (from a word at a constant place, which
holds one thing after another: where nothing is written there between two reads). A
loop's variable is an object of its loop's: loops share their variables' names, one
after the other, and what is an array's place in one is a pointer that moves in the
next - and past that one, stopped, a place again (`LoopNames`; the printer says
which loop it is in). Anything else is `mem[...]`.

Where the code writes an object's place out at each access - the sum of what it
allocated before -, `name_bases` names the sum before the first line that says
it, `_501 = ceil32(cd[_param1 + 4]) + 384`, then `_501.field_256`: a SETVAR, set
in the block all its reads are in, where every variable the sum reads is set on
every path, no line from there to the last read changing what it reads
(`output/changes.hpp`: may_change). The sums tried are those the code itself
keeps as places (what it writes to a word of memory, or sets a variable to), and
the first word accessed of those of the same terms - told from a variable, only
past the end of its array: the next one's -, or the word before it, where that
first one is by an index tested against a count: an array whose length no line
shows; and such an array, its elements read, at a variable and a number where
nothing says the variable is an object's place (a sum of what was allocated
before that has a name, `_24 = _19 + 32 * n`, and `_24 + 480`). A name stays when
the text has an object of it, three accesses or more, two where one is an element
or words together.

Code that goes through words one after another keeps a pointer beside the index
it counts with: `s = _115 + 32` before the loop, `mem[s]` and `s = s + 32` in it
are what a source writes `tokens[i]`. `index_pointers` (`output/pointers.cpp`)
says the pointer by the index, `_115[idx]`, and both lines go. By induction:
each CONTINUE of the loop adds 1 to the index and the same constant k to the
pointer, no other line of it sets either, so at each line of it the pointer is
its start and k times what the index is past its own; no line of the loop
changes what the start reads (may_change), and nothing past the loop, nor its
test, reads the pointer - no line a path goes to from the loop before another
one that has the same name. Where the start is a variable and a number, or a
short sum read once or twice; so before the places are named, and again after.

The text's parser reads the forms (`text_parser.rl`: the paths of the storage,
from a word) and its interpreter runs them (`mem_place`), so text_check runs
every text that has some; `tools/readability.py` counts them as the memory they
are (`as_memory`), and matches an expectation that spells `mem[...]` with them.

A sum prints as the products the normal form spread over it
(`algebra/factor.cpp`): common factors taken out, groups of terms with one
cofactor, each the same integer polynomial. (r12) And the product of two sums
with a factor in common - `(t - L) * (t - L - 1)`, the square of a difference
-, whose terms share no factor that joins them again: the square is completed
(`roots`, over the integers: e^2 = P^2 - 4 Q checked term by term). A product
by a truth value is the choice it is where it stands alone or in parentheses,
`x if c else 0`, and where only its truth counts the conjunction, `x and c`.
Two sums of a product that start with a term taken away are each the other way
round: `(a - b) * (c - 5)` for `(-a + b) * (-c + 5)`.

## The signature database

`src/sigdb.hpp`: functions, events and errors by selector, from
panoramix's `abi_dump.xz`, built once into a file of our own format,
mapped and read in place (`Entry`, `Type`, `Field` are views into the
mapping). Version 2: a 136-byte header ("PANSIGDB", version, sections,
the dump's SHA-256, size, mtime, path), buckets `u32[2^B + 1]` by the
selector's top B bits (the entries' bit length - 4: 17 on panoramix's
dump), an index `{u32 selector, u32 record offset}`, the
records (kind, trust, an event's topic0, name, parameters' names and type
codes, indexed flags, the dump's type texts), a string pool. A type is a
prefix code: a byte for each elementary type, then arrays, tuples,
storage/memory/calldata references, named types. Opening is O(1): the
header and the sections' bounds; a bucket or a record is checked when a
lookup reads it.

**Trust.** A selector's entry is its best line: `verified` (it hashes to
the selector: python's fetch_sig), `repaired` (a variant does: IERC20 as
address, an enum as uint8, `T storage` without spaces...), else
`unverified`; among equals the last, as python. `Entry::known()` is
verified or repaired, and `event()` returns only those. The decompiler
names functions, params and storage variables from `known()` entries only
(`driver::function_name`, `traits.cpp`, `storage/analyse.cpp`,
`output/names.cpp`); the validation's AbiEncoder types calldata from any.
On panoramix's dump (the sigdb report): 1,535,063 lines; 1,146,310 entries
verified, 0 repaired, 388,708 unverified, 82,955 events; 51.3 MB (the
asm's file 97.7 MB), built in 3.7 s; 150-200 ns a lookup. The 388,708
unverified are all panoramix's placeholders `unknownXXXXXXXX(...)`,
236,019 with guessed types (used only to type the validation's calldata);
nothing needed repair: every real signature hashes, some only without
spaces (old libraries' `T storage`).

**A name that isn't the code's.** A selector is 4 bytes, the database names
1.5 million of them and keeps one signature each: some are another
function's. What the code does refuses them, never the text of a name:
- a call's (a custom error's) data must hold the head of the encoding of the
  signature's params (`output::abi_data_agrees`), and each constant word of
  it be one an encoding of its param has (`word_encodes`: a uint's or an
  address' high bits zero, an int's its sign, a bytesN's low bytes zero, a
  dynamic type's offset below 2^64). A creation's code given to a proxy is
  no call of `atInversebrah(int248,uint48[],...)`, whose selector is
  0x60806040. Words the code computes refute nothing;
- a function that asks for the calldata's size before anything else asks for
  its own params' (`traits::calldata_least`): 4 bytes and the head of the
  signature, or the signature is another's (`FunctionInfo::name_unfit`: no
  name, no params from it). In the two corpora 15,539 of the 15,542 such
  functions ask for their signature's size; the three others are collisions;
- a function that reads nothing of its calldata, whose signature has params,
  in a contract where every function of params asks for the size: a getter
  named after another function (`traits::refuse_unread_signatures`, before
  the getters name the storage).
The names of a signature's params are the database's whatever they say: it
has one entry a selector, and no code contradicts a name.

**Building** (`pancxx build-db`, the module's `build_signature_db`, `make
sigdb`): liblzma on a second thread, `sigdb_dump.rl` and `sigdb_type.rl`
(strict, and lenient for the repairs, `Builder::repair` trying up to 256
variants), the file written beside its place (`O_EXCL | O_NOFOLLOW`) and
renamed. It is $PANORAMIX_SIGDB, else $XDG_CACHE_HOME/panoramix/sigdb2.bin
or ~/.cache/panoramix/sigdb2.bin; `sigdb::get()` opens it once per
process, rebuilt first when its dump changed ($PANORAMIX_ABI_DUMP's, else
the recorded one: size and mtime, then SHA-256 by sha256-simd's code
chosen at run time), built when absent and $PANORAMIX_ABI_DUMP names a
dump. Without one, every function is unknown.

## Validation by execution

**The trace machine** (`src/exec/machine.hpp`, whose header defines the
IR's operational semantics) runs any stage's trace on `Word256`s. It is in
the library (lot 9 runs getters with it) and sees the world through a
`Host` (`validate::SessionHost` converts to intx; `SimpleHost` is in
memory). A call: dispatch by selector, else the fallback; the entry lines;
the non-payable check (`value_fails`); the body. It runs every line kind -
SETVAR, SETMEM, STORE, TSTORE, IF, WHILE, CONTINUE, BREAK, LABEL, GOTO,
LOGs, calls, creations, PRECOMPILED, INTERNAL (a fresh frame), LEAVE, the
halts, REQUIRE, ASSERT, MERGED_IF - storage forms through
`storage::locate`, SAFEMATH through lot 8's table, pure ops through
`alg::eval_op`; call results are records per id, `Name(PARAM, k)` the raw
calldata word at its offset. Outcomes: the four halts; Exhausted,
Undefined, Unsupported (inconclusive); Bug (a variable read before it is
set, a record never written...); byte elements without SIZED are counted.
Limits: 4 million steps, 16 MiB a byte string, 256 MiB of them, 32 MiB of
memory, 1024 nested INTERNAL calls (`MachineLimits`; lot 9's checks:
20000 steps, 1 MiB of memory).

**The evmone harness** (`validate/`). `SeededWorld` makes every value
keccak(seed, kind, key), empty or random, so answers don't depend on the
order of reads; `State` carries storage, balances, nonces and created
accounts along a sequence; `Session` is the one place where both sides
read the world and record effects, with the EVM's rules (value credited
first, light failures, a call to no code a success, precompiles
0x01-0x09 and 0x100 computed with evmone's code, CREATE addresses from
the nonce, SELFDESTRUCT per EIP-6780; not modelled: the caller paying,
address collisions, re-entrance). `EvmRunner`: evmone's baseline
interpreter, Osaka, 100M gas; GAS on both sides (evmone's local change,
the trace machine's `Host::gas()`, the text's `gas_remaining`) is the
Session's `gas()`: 30,000,000 at the first read, lower by 10 at every read
and by 1,000 at every external call (not a precompile's), creation and log -
a read moved past a call, merged with another or taken out of a loop gives
another value (a GAS right before a call is that call's gas, which neither
interpreter evaluates: no read). `compare()`:
same, different or inconclusive over the end, the storage diff and the
order of logs, calls, creations; exhausted is inconclusive. The calls:
selectors scanned (Ragel) and probed (the dispatcher run in evmone with a
tracer), 4 variants a selector, 3 fallback calls, values on 10%, callers
among the world's actors; `AbiEncoder` types the calldata of the selectors
the database knows (10% malformed on purpose). On the corpus (the
harness's report): 1121 contracts, 0 errors, deterministic; 45,307 calls
on the empty world, 45,311 on a random one.

**stagecheck** (`validate/stage_check.*`, `make stagecheck`): per
contract, with its own budget, context and watchdog, in parallel by
contract, one `driver::run_until` keeping every stage's traces, the
storage layout and the SafeMath table; the calls - sequences on the empty
world (each machine call from the state evmone's previous calls left) and
isolated calls on random worlds - by evmone and by the machine on each
stage. Per stage: the calls the same, different (end status, end data,
events, storage), the bugs, the unsized, the inconclusive (evmone, the
machine's limits, UNDEFINED, unsupported), and the first divergent stage.

**A world whose calls answer what is decoded, and calls whose arguments the
contract decodes** (`validate/abi_world.*`, `--abi` of stagecheck and
text_check; round 12). The random world draws the shape of each answer from the
whole call - no data, a word, a string once in ten -, and the calldata of a
function whose signature the database doesn't know is random words: a function
that decodes an array from its arguments, then three strings from what it
calls, is never run past its first checks, and no world ran T1's paths.
`AbiWorld` answers each function called (the selector of the input) in one
shape, whatever its target and its arguments; the values are the call's own,
the lengths of its strings the function's, so two contracts asked for their
version answer two strings of one length: a text that takes one for the other
says they are the same (of lengths drawn by the call it said they differ, as
the contract does: the bug ran and wasn't seen). The shape is
learned from the contract itself: each function first called gets the one - of
about twenty: a word (true, an amount, the caller, an account with code, the
block's time, the selector itself, the contract's own address...), several
words, a string, two, an array -
after which the run goes the furthest in evmone (the code it executes, then its
events, its gas). The arguments likewise: from a head of ones, each word of the
calldata a run loads is tried as a word, bytes, an array, a tuple (whose words
are tried in turn), then who calls, with what value; the calls of a function
become those tried that execute the most of its code between them. Only the
inputs are chosen so, alike for both sides: nothing is asked of the
decompiler, any calldata and any answer is a right one. Each call runs alone,
from the world's state, as it was learned. All of it twice, from the random
storage and from an empty one (`fresh`: a contract whose initializers run).

**text_check** (`validate/text_*`): `text_lexer.rl` scans the printed text
into tokens in logical lines; `text_parser.rl`, 11 machines (statements,
expressions by an operator-precedence machine with explicit stacks,
signatures, blocks by indentation), makes a `Program` with integer names
- a keyword among them where its reading can't go, as the signature
database names storage variables and params `delegate`, `log`, `call`: in
`def storage:`'s block (its own entry), at an operand (`not` the operator
before what starts one, `-`, `and`, `or`, `len` included: both readings go
on there), at a statement's start before `[`, `.field_N`, `.length`,
`.member`, `[all]`, `,`, `=`, `+=`, `-=`, `++`, and before `--` ending the
line (after `if`, `while`, `require`, `assert`, `return`, `log` and the
calls `--` starts an expression too: two tokens decide); `True` and
`False` never (at an operand the literal and a name print the same), nor
`not` before `--`;
`text_interp` runs a call as the text says, through a Session; what the
text doesn't say precisely (msize, an aborted line...) is unsupported - a
line the parser can't read too, kept as a statement that can't run where
the blocks need one (a block opener an if, a call's `with:` a call, its
`gas` and `args` lines going on it: else the blocks stopped there and the
functions after it had no body, their calls "different"). The
text doesn't print where an unknown function's params are in calldata
(the user's decision: the display stays the asm's; the place is
`ParamInfo::calldata_offset`): `--params DIR` reads that side information
from files `0xSELECTOR OFFSET[:TYPE] ...` made from a decompiler's JSON;
without it param i is read at 4 + 32 i and its calls are counted apart.

**Milestones**: M1 the raw traces (lots 1-5); M2 whiles and simplified (6,
7); M3 traits, storage, SafeMath, folded asts (8, 9, 10); M4 the printed
text reparsed, and the CLI and module's parity (10, 12). The reports'
numbers, each from its own run and build (typed calldata unless said):

| stage | report | contracts | calls | same | different | bugs | inconclusive (evm / exhausted / undefined) |
|---|---|---|---|---|---|---|---|
| raw | lot 11, first M1, untyped | 1119 | 90,150 | 89,805 | 0 | 0 | 309 / 28 / 8 |
| raw | lot 11, first M1 | 1119 | 90,150 | 89,776 | 0 | 0 | 318 / 40 / 16 |
| raw | lot 3 | 1121 | 90,618 | 90,244 | 0 | 0 | 318 / 40 / 16 |
| raw, whiles | lot 5, after issue 2, untyped | 1121 | 90,618 | 90,273 | 0 | 0 | 309 / 28 / 8 |
| raw + memory model | lot 4's corpus test | 1121 | 90,618 | 90,244 | 0 | 0 | 374 |
| whiles | lot 6 | 1121 | 90,618 | 90,244 | 0 | 0 | 318 / 40 / 16 |
| simplified | lot 7 | 1121 | 90,614 | 90,243 | 0 | 0 | 315 / 40 / 16 |
| analysed | lot 8 | 1121 | | | 0 | 0 | |
| folded | lot 8 | 395 | 47,725 | 47,560 | 0 | 0 | 117 / 40 / 8 |
| folded | lot 9, three samples | 30; 112; 112 | | 7,006; 8,880; 9,305 | 0 | 0 | 10; 32; 23 |
| folded | lot 12 | 30 | 7,016 | 6,961 | 0 | 0 | 55 / 0 / 0 |
| raw to folded | lot 10 (M3) | 230 | | 23,680 | 0 | 0 | 112 / 0 / 0 |

Lot 11's first run missed zx_Exchange and DNSSECImpl (past its 300 s then;
lot 5 made them fast). Lot 9's own test ran raw and rewritten traces on 8
storage worlds: 6,861, 8,561 and 9,105 calls the same, 0 different. M4:
the triage (text_check on the whole corpus with the asm's param side
information) had 45,299 calls of the printed texts, 6 different (3
contracts: triage issues 4 and 5), 0 lines unparsed - without the side
information 15 contracts differed, 12 only where params' places were
guessed; after the fixes, lot 10's text_check on 70 contracts had 0 lines
unparsed and 0 different (empty world: 5,102 calls, 5,067 the same, 7
unsupported, 28 inconclusive on evmone's side; random world: 5,106, 5,016,
37, 53), apart from 6 calls a world whose params' places were guessed, all
in the synthetic fuzz_3_94. Parity: lot 12's `cli_surface.py` (0 failures),
`pymod_surface.py` (161 checks, 0 failures), `driver_threads.py` (80
decompilations, 0 differences), 30 contracts with the same text and JSON
at -j 1, 2, 8; the triage's 1121 texts identical at -j 1 and the default,
136 contracts under ASan and UBSan with no report.

**The final whole-corpus run** (20 Oct, tree abd917c then d44fbe0, release build,
`stagecheck --stage folded --timeout 300`, seed 0, the empty world's sequence and a random
world, 4 calls per selector typed by the signature database): 1,121 contracts, none failed;
at every stage (raw, whiles, simplified, analysed, folded) 0 different, 0 bugs. Raw: 90,580
calls, 90,221 the same, 359 inconclusive (evm 311, exhausted 40, undefined 8); folded:
90,579 calls, 90,221 the same, 358 inconclusive; one contract stopped at the time limit
(safe_MockContract, on evmone's side). The 18 contracts whose text d44fbe0 changes,
rechecked: 2,564 calls, 0 different at every stage. The printed text of all 1,121 contracts
(`text_check`, the params' places from pancxx's own JSON for all 11,135 functions, none
guessed): 0 unparsed lines; empty world 45,307 calls, 45,241 the same, 0 different (24
unsupported, 42 evm inconclusive); random world 45,311 calls, 44,803 the same, 0 different
(243 unsupported - 220 of them storage bytes the random world fills with invalid encodings -
and 265 evm inconclusive). Unit tests: 317 cases, 241,362 assertions; the python tests
(surfaces, robustness, threads, the decoder's proof): 0 failures.

**Nothing assumed of the compiler** (7-8 Nov, the floors and the audit above; the npm
corpus of 861 contracts, `stagecheck --stage folded --timeout 300` in three parts, then
`text_check` with the params' places from pancxx's JSON): every stage 0 different, 0 bugs -
78,087 calls, 77,780 the same, 307 inconclusive (one contract stopped at the time limit, as
before); the printed texts: 0 unparsed lines, empty world 39,059 calls, 39,017 the same, 0
different; random world 39,063, 38,549 the same, 0 different. Unit tests: 351 cases, 242,698
assertions, 0 failures. The price of assuming nothing: copy loops left 5,579 in 247
contracts and `while` lines 9,568 (5,262 in 241 and 8,997 with python's `mem[64] >= 0x60`);
the floors as they stand don't win them back (`docs/alloc-floor.md`, Results). With the
floors read by every walk that decides about memory (8 Nov, merged with cxx23 at
b9a2df1c8e; the same checks): every stage 0 different, 0 bugs - 78,021 calls at the folded
stage, 77,732 the same, 289 inconclusive (one contract at the time limit); the texts: 0
unparsed lines, empty world 39,059 calls, 39,017 the same, random world 39,063, 38,549 the
same, 0 different; unit tests 377 cases, 246,764 assertions, 0 failures. Copy loops left
5,094 in 227 contracts, `while` lines 8,144, printed lines 573,577 (the assumption's texts:
5,262, 8,997, 545,648; cxx23's: 5,540, 9,151, 643,886).

**Proofs, not samples** (8 Nov; `algebra/identity.hpp`, `analysis/safemath.cpp`,
`storage/check.cpp`): SafeMath's abstraction of a site and a storage form against its access
were accepted where four random points (four random worlds) agreed. Counted before the
change: the random points alone decided 118 of the npm corpus' 3,460 SafeMath sites (40
contracts) and 888 of the source corpus sample's 17,481 (188 artifacts) - every one the same
normal form, a sum or a product whose terms a pass rebuilt with `mk_like` in their old order
(a storage form, an earlier SafeMath call put in it; twice `-1 * (32 * x)` for `-32 * x`);
the random worlds alone decided 70 storage forms (19 contracts) and 74 (46 artifacts) -
every one a hash solc computed at compile time (`keccak(n) + i`, `keccak(k . n)`, inside
another mapping's hash) against the form's SHA3. Both are proven now (`alg::same_value`: the
same normal form; the storage places once the hashes of constant bytes are computed and a
hash's DATA flattened), what isn't is refused. Nothing was lost: the texts the change moves
are 1 of 861 (643,886 -> 643,884 lines) and 20 of 2,200 (1,484,924 -> 1,484,844), all by
checks the random points had refused (a nested SafeMath call's operands in another order:
other random values) and the normal forms prove; raw storage accesses and storage
definitions unchanged. On those 21 contracts stagecheck (every stage) and text_check: 3,054
calls, 0 different. The npm corpus once more (stagecheck in three parts, text_check): every
stage 0 different, 0 bugs - 78,022 calls, 77,732 the same, 290 inconclusive (all evmone's but
8 undefined; gnosis130_MockContract stopped at the time limit, as before); the printed texts:
0 unparsed lines, empty world 39,059 calls, 39,017 the same, 0 different; random world
39,063, 38,549 the same, 0 different. Unit tests: 368 cases, 247,151 assertions, 0 failures.

**A bytes getter on boundary worlds** (8 Nov; `storage/getters.cpp`): a getter of a bytes or
string became `return name[all]` where the trace machine ran both alike on about 100
worlds - 13 lengths and up to 48 drawn around the trace's numbers, garbage past the length
on 12 of them, a few encodings no solc makes, no neighbouring slot set - and a turn at
another length went unseen (the unit test's: `''` at residue 13 past 64 bytes, or past
300,000 bytes, taken for `return stor0[all]`). Proving the copy instead (the trace returns
the ABI encoding whatever the bytes past the length hold) would have needed a proof engine
of 800 to 1,000 lines for what refusing would cost: 214 names in the npm corpus (105
contracts), 266 in the sample (143 artifacts). The check now runs the fixed set above, the
same verdict on every run. Counted on cxx23 with it merged (three times: 85e7ce3, 2491ac4
and 192290c), before and after: the npm corpus 293 getters checked, 226 accepted (108
contracts) and 67 refused, the same verdict for each, no text changed; the sample 442
checked, 299 accepted (170 artifacts) and 143 refused, the same verdict for each, no text
changed (RocketUpgradeOneDotFour's three builds moved between runs of either build: its
simplification meets its time limit). The price is the large worlds (every residue at 2^13
and 16,320 words, the original's run and the candidate's): about 0.05 s per accepted
getter - WETH 0.02 s -> 0.12 s; the texts' CPU time 87.6 s -> 93.7 s for the npm corpus
(+7%) and 279.7 s -> 308.8 s for the sample (+10%; +4% to +20% in the runs on a loaded
machine) - half what it was before Word256's conversions became byte swaps. On the 278
contracts with an accepted getter (108 + 170), on 192290c: stagecheck (every stage) 0
different, 0 bugs - 58,694 calls, 58,405 the same, 289 inconclusive (287 evmone's, 2
exhausted); text_check 0 unparsed lines, empty world 29,438 calls, 29,436 the same, 0
different; random world 29,438, 28,892 the same, 0 different (320 unsupported: a storage
bytes of an invalid encoding). Unit tests: 397 cases, 248,292 assertions, 0 failures.

**The source corpus** (`corpus/`, its tools `corpus/tools/build_corpus.py` and
`corpus/tools/compare_source.py`): the EVM programs of Immunefi's bug bounties with their
sources, compiled for several EVM versions by the compilers their projects ask; per
artifact the ABI's functions against the dispatcher, the storage layout against the storage
definitions, stagecheck and text_check, each function's size against its source's
statements, and the same contract across EVM versions.

**The same source across EVM versions** (8 Nov; the sample's 168 artifacts - five of the
projects' own contracts per project and build -, each function compared with the next EVM
version's of the same source and compiler, `compare_source.py`'s stability): where only the
compiler's means changed, the code should read the same. Shanghai -> cancun had 71.4% of
1,292 functions identical (63.4% of their lines changed): cancun's MCOPY is one line where
shanghai's copy is a loop, which the copy proof needs the length and the bases for - and the
forward memory pass lost them at every call (a call forgot every piece reading any call's
results, the free memory pointer moved by an earlier call's `return_data.size` among them),
at a write at `32 * len + 160` (a checked product the small words didn't take), and the
leftovers of a loop it couldn't convert kept a check from its SafeMath call; a copy in
words wrote ceil32(len) bytes where MCOPY writes len. After the changes of this date (small
words of a checked product, a call forgetting only its own results, a counting loop dropped
where it provably ends, SafeMath past a loop that ends and can't fail, cleanup_vars' exact
reads, a copy in words cut where the next line covers its tail): 75.2% identical, 54.2% of
the lines changed; solc's builds alone 79.9% -> 85.0% (london -> shanghai 95.6% -> 96.2%);
the sample's 6,673 functions 560,477 lines -> 523,996, `while` lines 7,513 -> 7,191. With
cxx23's storage copies (`STORAGE_RANGE`) merged and a bytes' decoded length read below
2^255: 75.3% (solc 85.1%), 519,791 lines, `while` lines 6,520; GnosisSafe's getStorageAt
reads `return Array(len=SafeMath.mul2(length, 32), data=stor[offset len length])` in every
build. The npm corpus (`loop_lines.py`): copy loops 5,579 in 247 contracts -> 5,413 in 236,
`while` lines 9,568 -> 9,021 (cxx23 with the storage copies alone: 5,540 and 9,151);
stagecheck and text_check 0 different on the 861. Left: Vyper 0.4's cancun builds keep the reentrancy lock in transient storage, the
storage slots after it move by one (Vyper shanghai -> cancun 47.5%, genuine); copies
between pointers loaded from memory or snapshots of the free memory pointer, which need the
floors of the values read from it and provenance (`docs/alloc-floor.md` parts 1 and 2); the
VM's temporaries numbered otherwise where a loop made more (`_18` / `_16`); a copy's trip
count whose end is made of a pointer, `max(p + 64, p + 32 n + 32)`: nothing bounds `p`
under `Top::Word`, and the memory model's bound would be wrong where the loop runs never
and the end wraps (what bounds `p` soundly is an access through it that ran, a fact the
loops' walk doesn't make).

**Vyper 0.3.1's dispatchers** (8 Nov): the source corpus' six distinct Vyper
0.3.1 bytecodes (Balancer's ChildChainStreamer, RewardsOnlyGauge, GaugeController,
VotingEscrow, LiquidityGaugeV5, PreseededVotingEscrowDelegation) came out as one
`_fallback` of 170 to 2,826 lines, as the asm's: the dispatcher copies the selector to
mem[28] and reads the word at 0, and the VM didn't know the copy's value
(`Facts::write_memory` kept one for 1 or 32 bytes only), so no test read as a selector's.
Now every function of their ABIs is found (12, 39, 38, 31, 57, 42), the one callvalue check
before the non-payable tests an entry line of those, the fallback `revert`; stagecheck the
same before and after (1,788 calls, every stage 0 different; at the folded stage 8 bugs in
RewardsOnlyGauge both times: lot 10's snapshot of a 96-byte return in a variable), text_check
0 different (4 and 25 lines unparsed in VotingEscrow and LiquidityGaugeV5: addresses past
160 bits printed `????...`, the asm's display). No text of the npm corpus changes.

**A call's return data wider than a word, read after another call** (8 Nov): lot 10's
snapshot put such a read in one variable - RewardsOnlyGauge's reward_data printed `_1 =
ext_call.return_data[0 len 96]`, then `return arg0, Bytes(96, _1), ...` -, where a variable
is a word for the trace machine and for the text's interpreter (8 bugs at the folded stage, 4
calls unsupported in each world). The read is now its words' snapshots, the read their
concatenation, as python's VM snapshots the stack's words: `_1 = ext_call.return_data[0]`,
`_2 = ...[32]`, `_3 = ...[64]`, `return arg0, _1, _2, _3, ext_call.return_data[0],
reward_integral[arg0]` (the asm's `return _param1, _9, _13, _14, ...`). A word the text reads
elsewhere keeps its one variable, and an event's data cut so into words gets its params'
names (`log DecreaseLiquidity(uint256 indexed tokenId=params.tokenId, ..., uint256
amount0=_1, uint256 amount1=_2)` where the text had `Bytes(64, _3)`). As before: a read past
1024 bytes, of a length that isn't a number, or whose words' offsets may wrap (none in the
texts of the npm corpus, the 150 Vyper and Yul bytecodes and the source corpus' comparison).
On the twelve contracts concerned (the source corpus' eight artifacts with such a snapshot,
NonfungiblePositionManager, the three Vyper 0.3.1 ones with `????`): stagecheck 4,744 calls,
every stage 0 different, bugs at the folded stage 9 -> 0 (MasterChefV3 had one); text_check 0
different, "bytes of more than 32 used as a number" 5 and 4 -> 0 (the empty and the random
world). On the 150 Vyper and Yul bytecodes: every stage 0 different, 0 bugs (30,164 calls);
text_check 0 different (empty world 15,082 calls, 15,071 the same, 4 unsupported, all
unparsed lines; random world 15,015 the same, 26 unsupported); one text changed
(RewardsOnlyGauge). On the npm corpus (merged with cxx23 at 5d782c735b): every stage 0
different, 0 bugs (78,122 calls, 77,809 the same at the folded stage, as before); text_check
0 unparsed lines, empty world 39,059 calls, 39,017 the same, random world 39,063, 38,549 the
same, 0 different (as before); one text changed (NonfungiblePositionManager, its three 64-byte
snapshots); loop counts the same.

The `????` addresses are true values: Vyper 0.3.1 reads its immutables at `codesize - k`
(`CODECOPY(0x80, CODESIZE - 0x100, 32)` for VotingEscrow's TOKEN), and an artifact's `.hex`
is the compiler's runtime code, without the data its constructor appends: the reads get the
code's own last bytes, as evmone does (`token()` returns 0x5161...a05260, the decompiler's
`const token`), and a call to such a word calls its low 160 bits, which the asm prints
`????...` too.

**The whole source corpus** (8 Nov, `corpus/results/full-2026-11-08/`): 37,946 artifacts
(17,872 distinct bytecodes) of 304 of the 306 repositories, solc 0.4.22 to 0.8.38 and Vyper
0.2.12 to 0.4.2, constantinople to osaka; compared, each project's largest own contract in
every build of it (895 artifacts). With the build of 0d986fed75: stagecheck 0 different; 3
calls different in one text (the SafeMath check moved into an `and`'s right side) and 33
lines unparsed in another (a storage variable named `delegate`); 42 ABI functions missing
(Vyper 0.3.1's dispatchers) - each fixed since (text_check's keywords read as names, Vyper
0.3.1's dispatchers above, SafeMath's checks in "Differences from the asm and python"). With
the final build (eafea47ccc: the 895 compared with 63d7037f25's, the 8 texts eafea47ccc
changes compared again, the 887 others decompiled again the same): every ABI function found
(27,129), stagecheck 238,647 calls the same, 0 different, 0 bugs (899 inconclusive);
text_check 0 different and 0 lines unparsed in both worlds (empty 119,654 the same, random
118,929; 41 and 93 unsupported: mostly a storage bytes of an invalid encoding, places a type
can't place, aborted lines - 209 in 29 texts -, msize).

## Hostile input

Whoever sends the bytecode chooses it: a server decompiling what it is
sent runs on an attacker's input. The asm's protections are kept:

| protection | limit | enforced by |
|---|---|---|
| a function's memory | PANORAMIX_MAX_MEMORY MiB, else the memory / (threads + 1), 1 GiB at least | the job's Budget: chunks, tables, memos, pmr containers charged first (MemoryLimit); `std::bad_alloc` a problem; the process lives on |
| the phases' memory | discovery: half a function's; contract: base + imports + one function's; storage: half of what is left; a fold: 1 GiB | `driver/pipeline.cpp`, `output/ast.cpp` |
| time | a function 180 s, the discovery 60 + 180 s, the post-processing 180 s, x PANORAMIX_TIMEOUT | the watchdog's `expire()`: Timeout at the next `check_stack()`/`poll()`, the asm's messages |
| the VM | 20000 nodes; 5000 with a wide frontier; 5000 for the dispatcher; 20 x 200 steps; 60 s | `should_quit()`: UNDEFINED(UNFINISHED), not a failure |
| the simplifier | 40 rounds; 60 s | the rounds stop |
| recursion | the stack's low bound + 1 MiB, 64 MiB stacks | `check_stack()`: DepthLimit |
| expressions | 150 nodes; a sum of 20000 terms, made of 2^16 | a VM variable; nothing inlined; SizeLimit (the pass that makes one leaves its trace as it was) |
| numbers | 2^20 bits of shift, exponent, mask | EvmInt: SizeLimit |
| bytes | constant strings 2^24 bytes; fresh zeroes 64 KiB; CODECOPY from the code 1024 bytes | `mem/memory.cpp` (MemoryLimit), `facts.cpp`, `vm_core.cpp` |
| code | 2^32 - 1 bytes; the CLI's input 256 MiB of text | `check_code_size()`; `io::max_input` (a refusal, not a cut) |
| the EVM stack | 1024 words | INVALID(STACK_OVERFLOW) |
| threads | 1024 | `parallel_for`, `run_pipeline` |
| the trace machine | steps, bytes, work, memory, depth | Exhausted (inconclusive) |
| --explain | 1 GiB | the rest cut, a line says so |
| a node's answer | 60 s in all, 10 s a wait, 256 MiB; no TLS | `fetch.hpp`, `net.hpp` |
| the database | sections checked at open, buckets and records at lookup; lines 256 MiB, types 64 deep, xz 1 GiB | `sigdb.cpp`; `O_EXCL \| O_NOFOLLOW` then rename |
| text from outside | escaped | `escape.rl`, `pretty_text`, `hex::escape`: no terminal escape, no forged line |
| signals, fork | async signals blocked in library threads; SIGPIPE ignored by the CLI; fork handlers | `platform_posix.cpp`, `io_posix.cpp` |

`tests/driver_robustness.py` and `cli_surface.py` port the asm's
`robustness.sh` and `security.sh`: 2000 nested ifs (4500 with `--full`),
a 20000-deep expression, a truncated push, security.sh's empty and
past-the-end copies, an absurd `-j`, a string constant of newlines and
`def` lines, returns of 16 MiB zero regions under a 128 MiB limit, a 1 MiB
limit (every function a problem, the text made, exit 0); with `--full`
the big contracts, 2400 selectors under a 0.004 timeout factor, functions
whose walks blow up, address-space limits, a fork during a decompilation.

The command line's `--max-memory MiB` and `--timeout factor` (`pancxx decompile`'s
options, AGENTS.md rule 8) are PANORAMIX_MAX_MEMORY's and PANORAMIX_TIMEOUT's values
for the run, and win over the variables (`env::set_overrides`, before the first
reading of the settings; the python module keeps the variables).

The environment: PANORAMIX_MAX_MEMORY (MiB; 0 none), PANORAMIX_TIMEOUT
(the factor; 0 or less none), PANORAMIX_COMPACT_MIB, PANORAMIX_SIGDB,
PANORAMIX_ABI_DUMP, XDG_CACHE_HOME and HOME (the database's directory;
HOME also the IPC sockets), WEB3_PROVIDER_URI and WEB3_HTTP_PROVIDER_URI
(the node), PANORAMIX_LOG, PANORAMIX_VM_CHECK, PANORAMIX_VM_STATS,
PANORAMIX_MEMWHY (the memory pass' report) and PANORAMIX_RESULTS (the calls'
results named). The
opt-in corpus tests read PANORAMIX_{VM,MEM,LOOPS,STORAGE}_CORPUS,
PANCXX_CORPUS (the decoder's), PANORAMIX_LOOPS_FUZZ,
PANORAMIX_SIMPLIFY_DUMP, PANORAMIX_SIMPLIFY_SCRATCH (each with `_LIMIT`,
`_SKIP`... of its own), PANORAMIX_TEST_ABI_DUMP, PANORAMIX_TEST_FULL,
PANORAMIX_TESTS_DIR.

## Testing

`make check` builds `$(B)/pancxx_test` (every `tests/*_test.cpp`,
`libvalidate.a`, `libevmone.a`, the library), runs it with `$(TEST_ARGS)`
(doctest's, e.g. `-tc='algebra*'`: a case's name starts with its suite's
prefix), then every `tests/*.py` as `python3 tests/X.py $(B)`; `make unit`
is the doctest binary alone. The suites: `core`; `evm` (the grammar's
classes against the op table, the CodeMap against a plain walk on random
codes and the corpus); `algebra`, `ranges` (soundness by evaluation and
sampling, the wrap cases undecided); `mem` (reads assembled from random
writes, run by the trace machine); `vm`; `loops` (6000 random raw traces,
each case run before and after); `simplify`; `traits`; `safemath`;
`storage`; `output`; `exec` (every op on hand-made traces); `stagecheck`
(the machine and evmone on hand-assembled bytecode); `driver` (one run's
stages, determinism at 1, 2, 8 threads, limits, waves); `sigdb`, `sha256`
(NIST vectors through every implementation the CPU has); the front ends';
`validate`; `text`, `text interp`; `fixtures` (`tests/fixtures`' Yul,
Vyper and hand-written contracts: every stage and the printed text against
evmone). The corpus suites do nothing unless
their variable names a corpus. The python tests: `cli_surface.py` (inputs,
options, messages, exit codes, a fetch from a node of its own, panasm's
answers when it is there), `pymod_surface.py` (both builds of the module),
`driver_robustness.py`, `driver_threads.py` (python threads decompiling at
once, each result compared with the contract decompiled alone),
`evm_dfa_proof.py`. Lot 10's last debug run of every suite: 312 cases (4
skipped), 241,362 assertions, 0 failures; `driver_robustness.py`: 27
checks, 0 failures.

The variants: `release` (the user's flags, `-fPIC` everywhere,
`-flto=auto` at the link, `NDEBUG` never defined); `debug` (`$(B)/debug/`,
`make debug`: `-O1 -g`, ASan and UBSan with `-fno-sanitize-recover=all`,
`_GLIBCXX_ASSERTIONS`, no LTO, no python tests); `pgo-gen` and `pgo-use`,
`make pgo`'s phases - `-fprofile-generate -fprofile-update=prefer-atomic`
builds `$(B)/pgo/pancxx`, `tools/corpus.py --train` runs it over
`$(CORPUS)` without time limits, `-fprofile-use
-fprofile-partial-training` rebuilds the same objects. The optimized
builds never use sanitizers: the Makefile stops if `-fsanitize` is in
their flags, `EXTRA_*` included. `make validate` builds the tools; `make
stagecheck` runs stagecheck over `$(CORPUS)`, niced, `-j $(JOBS)`; `make
bench` runs `tools/bench.py` over `$(CORPUS)`: the asm, `$(B)/pancxx` and
`$(B)/pgo/pancxx`, each with its own database.

## Front ends

**The command line** (`src/main.cpp`, `cli.rl`) has panasm's commands,
options, messages and exit codes:

    pancxx disasm <file.hex|->
    pancxx decode <file.hex|-|address|bytecode>
    pancxx decompile <file.hex|-|address|bytecode>[,...] [-j threads] [--function name]
           [--no-color] [--json] [-v level] [--verbose] [--explain] [--repr] [--returns]
    pancxx build-db <abi_dump.xz> [out.bin]
    pancxx --version

An input is tried as `-` (standard input), an address (0x and 40 hex
digits: fetched from a node, python's decompile_address), hex bytecode,
then a file of hex (regular, 256 MiB at most): a server running `pancxx
decompile <what it was sent>` never opens a path it was sent as bytecode.
A comma-separated list that isn't a file's name is decompiled in turn.
Exit codes: 0; 1 when an input can't be had or a decompilation fails
("decompilation failed: ..." on stderr); 2 for the usage. Messages escape
what comes from outside; the log is coloredlogs' format, the asm's lines.

**The python module** (`src/pymod.cpp`) is the former assembly port's `panoramix_asm`
module, named `panoramix_cxx`, without `_test`: `decompile(code, threads=0, function=None, color=True,
verbose=False, explain=False) -> str`, `decompile_bytecode(code,
only_func_name=None, ...) -> Decompilation(text, asm, json, explain)`,
`decompile_address`, `disasm`, `set_log_level`, `build_signature_db`,
`__version__`; `code` is bytes or hex. The GIL is released while the core
works; errors are ValueError, TypeError, ConnectionError (the fetch),
MemoryError, RuntimeError (a failed decompilation). It is built twice from
one source (`-DPAN_PYMODULE`) and exports `PyInit_*` only.

**The library's interface** (`src/decompile.hpp`) is C++ - the C API is
free and none is exported: `pan::decompile(bytes, DecompileOptions)`
(threads, only_function, color, verbose, explain, repr, returns, json,
asm_lines) gives a `Decompilation` (text, asm_lines, json, explain) or
throws `DecompileError` (with what --explain had printed); calls may run
at once from any threads. Also `disassemble`, `decode_report`, the log,
and `build_signature_db` (`sigdb.hpp`).

**The JSON** (`output/json.cpp`, our format) has python's
decompilation.json's keys (`problems`, `stor_defs`, `lang`, `functions`
with names, traits, text, params by calldata offset and trace, `safemath`,
`internal`). A trace is a table of its distinct nodes, operands first,
referred to by index: as big as its nodes, never as deep as it nests. The
module returns `json.loads` of it.

## Differences from the asm and python

Intended, stated by a report or the code, and checked by execution (the
stagechecks above: 0 different at every stage they ran):

- **const on one path only** (lot 8): only SETMEM and SETVAR lines before
  the RETURN, so a condition on the context (`require this.address ==
  SELF`) never hides a revert behind `const` - one function in the corpus
  (accoun060_BrokenBLSAccount's `proxiableUUID`, a const in the asm's).
- **Param types from solc >= 0.8's mask-form validation** (lot 8): `require
  not Mask(96, 160, x)` makes x an address where the asm says uint256 - 452
  functions.
- **SafeMath calls past checks that fail alike** (lot 8): past checks of
  other operations failing the same way (same panic, same revert data,
  both INVALID), an order no call can tell. 412 contracts have a `def
  SafeMath:` (the asm 425: 11 whose checks the simplifier proved redundant,
  6 whose message is built in memory, 2 sized-int or folder-variable cases;
  6 blocks the asm lacks).
- **SafeMath's checks folded only into a use every run evaluates** (8 Nov):
  python's candidates (and the asm's) took the checked result anywhere in
  the line using it, the second operand of an `and` or an `or` included;
  lot 7's short_circuits makes `if not x: v = 0 else: v = y` `v = x and y`,
  so the call ran the checks only where x isn't 0. ListaStakeManager's
  skipDelegateOrNot (solc 0.8.4) printed `_1 = maxBufferSize and
  SafeMath.sub(stor203, _param1) <= maxBufferSize` (the asm the same line),
  returning where the contract fails with Panic(0x11) (text_check: 3 calls
  different); the check now stays, `if stor203 < _param1: revert with
  Panic(17)`, and the use is raw arithmetic - the other checks of the
  function still fold. 6 texts of the npm corpus change so (TokenPaymaster,
  OneInchV5, four uniswap v4 tests: a check kept, the later lines' calls
  that came from it raw).
- **The storage SALL copy** (lot 9): a bytes read reads what solidity's
  copy to memory reads whatever the slot holds - short or long by the
  decoded length, exactly that many bytes - so a getter's rewrite can hold
  on any storage (it is checked on boundary worlds, `storage/getters.cpp`).
  Storage copy loops: 32 left in the corpus, the asm's 185.
- **Call results and gas reads kept apart in the text** (lot 10, triage
  issues 3 and 9): a call's result read where another call may have run
  since gets a variable, as python's VM snapshots did; where the asm, whose
  IR equates two gas reads, prints `return 0`, NoDelegateCallTest,
  HooksTest_2 and TickMathTest print `return SafeMath.sub(_1, gas_remaining)`.
  Since the review of November 2026 (its c00460, c00384, c00465, c00523,
  c00549, c00069, c00171, c00059, c00159) every gas read is a variable set
  where the code reads it (lot 5), not only those printed with another: a
  read was placed as early as the text allowed, out of its loop (multicall's
  gasUsed read as cumulative), after a call it preceded, or taken for loop
  invariant (Optimism's Burn.gas loop lost, a Panic printed instead). Over the corpus (lot 10's
  count) lines mixing two calls' results went from 894 in 60 contracts to
  0, lines printing two gas reads from 289 in 16 to 0; the 36 reads left
  (9 contracts) are lot 5's per-path dispatch, each branch its own call's.
- **One unfinished end per function** (lot 10, triage issue 1): the IR's
  UNDEFINED has a pc, so the folder kept apart the paths the VM gave up
  (the triage: 3028 leaves in 6 contracts, the asm 526; lot 5 showed its
  VM matches python's); `one_unfinished` (`ast_passes.cpp`) makes them one
  before folding, as python's equal lines were: "didn't finish" lines from
  2,278 to 136, zx_Staking's moveStake from 82 to 1 (the asm 1).
  COMPUTED_JUMP and AMBIGUOUS_CALL keep their pc.
- **The VM's per-path last call after merges** (lot 5): return data read
  after a merge of paths whose last calls differ is each path's call's;
  55 functions in 20 contracts used to stop there ("return data of a call
  that depends on the path"); the text prints `_19 = return_data.size` on
  each branch and the copy chosen by id.
- **Dead branches proven** (lots 3, 5, 7): ranges, chained facts and
  MAX/MIN decided 30,858 of the VM's conditions python's is_known couldn't
  (57% more than the facts' 54,458: lot 3's probe), cleanup_conds decides
  ifs under the path's conditions; most functions lacking one of the asm's
  revert strings, logs or calls (a revert string: 488 functions in 166
  contracts, the triage) lack a branch no execution takes (non-payable
  means callvalue 0, immutables are 0 in these bytecodes, a check
  repeated).
- **Sums never integers for free** (lots 2, 3): python read ADD as an
  integer (`x + 1 > x`); here that needs a proven no-wrap condition.
- **Loops** (lot 6): a loop whose exit code python inlined at the test
  (`while True`) is `while not test:` with the code after it (`while True`
  from 23% to 5% of the first 20 contracts' loops); a copy loop is a SETMEM
  only when provably the same (python's rule would rewrite 555 more of 4000
  random copy loops, 172 wrongly: behind `dubious`);
  `propagate_storage_in_loops` is exact for any step (made, as python's,
  for additive ones).
- **The EVM's stack limit** (lot 5): `INVALID(STACK_OVERFLOW)` past 1024
  words; python had no such check. **Python's floats** (lot 10): `2 ** -k`
  printed as a division.
- **The signature database**: a verified line beats a later unverified one,
  where python knew nothing; lines python can't read are skipped (neither
  occurs in panoramix's dump).
- **The timeout factor** (core): a positive PANORAMIX_TIMEOUT below 0.001
  still counts; a hex float (`0x10`) reads as 0, no limit (strtod: 16).

## Performance notes

By design: hash-consing (equality a word compare, memos keyed by pointer,
a walk that changes nothing allocates nothing, content flags instead of
walks); arenas (bump allocation, chunks reused unzeroed from a pool, huge
pages, a function's garbage gone with its context, compaction between the
simplifier's rounds); memo tables per context, without locks (normal
forms, ranges, `simplify_exp`, effect summaries, overlaps, loop summaries,
the passes' last input); the storage hash table generated at build time;
the O(1) signature database open; threads for the functions, the folds
and the texts. The reports' gains, each under load: the asm's subtree
summaries and the Link array took zx_Exchange's VM from 254 s to about 9 s
(lot 5); facts' bounds gathered only for what is asked took
`nested_ifs_2000`'s VM from 12 s to 0.18 s, `eval_bool` under 2% of the
VM's time (lot 3); the simplifier's memos took zx_Exchange's
simplification from 32.5 s to 9.6 s wall (lot 7); SafeMath on
`nested_ifs_2000` went from 31 s to 0.41 s (lot 8); the build-time hash
table took vy043_wallet from 24.5 to 9.4 ms and the corpus' median CPU per
contract from 23.6 to 10.4 ms, for 400 KB of binary (lot 9); at lot 10's
end (release, -j 1) nested_ifs_2000 took 1.5 s, Seaport15 6.0 s,
UniV4PoolManager 2.2 s. The RSS the database seemed to cost (median 29
against 17 MiB in the triage, its issue 12) is the page cache's large
folios, a whole folio mapped per fault, shared and clean (main's
measurement: 20 random page reads, 29.5 MiB of RssFile, RssAnon unchanged);
the asm shows the same (39.8 against 17.6 MiB on WETH), so benchmarks
compare both with their databases.

The triage's measurements (the whole corpus; 2 CPUs shared, load 6 to 13;
the asm and pancxx interleaved contract by contract at -j 1; CPU = user +
sys). Build A was HEAD 7cc5d27 with lot 8's traits, before storage and
SafeMath; build B, 75a7d08, with them:

| | asm | cxx A | cxx B |
|---|---|---|---|
| total CPU | 90.6 s / 86.7 s (runs A / B) | 69.9 s (0.77x) | 109.6 s (1.26x; 0.93x without nested_ifs_2000) |
| median per contract | 13.1 / 11.9 ms | 10.6 ms | 24.0 ms |
| p99 | 987 / 956 ms | 884 ms | 1012 ms |
| max | 15.5 s (zx_Exchange) | 12.3 s (zx_Exchange) | 31.2 s (nested_ifs_2000) |
| peak RSS | 397 MiB | 140 MiB | 139 MiB |

In run A, over the contracts of 50 ms or more, the ratio to the asm had a
median of 0.72 and a worst of 1.43 (uniswa410_ActionsRouter: the
simplifier, hash-consing and the algebra under it); the twenty worst were
mostly the simplifier's or the VM's merge walks, and part of A's gain on
zx_Exchange and zx_Staking came from paths given up (triage issue 1). B's
two regressions - SafeMath on nested ifs and the storage table built by
every process - were fixed after the triage (lots 8 and 9, above).

The free-memory floors (`docs/alloc-floor.md`) made every walk that decides
about memory move them line by line and decide positions with them: the
861 texts took 1.48 times the user time of the tree before them (84.1 s
against 56.7 s, interleaved, one contract at a time). Remembering what the
walks decide brought it to 1.08 times (61.2 s), every text the same: the
path facts hash-consed per context (a list rebuilt the same is the same
cells, its identity a memo key), the floors' transfer and the conditions a
line keeps memoized by line and facts, each value's linear readings read
once by the decisions about positions (`SideState`), XInt's products by 1
and -1, and the bytes getter's check copying its worlds' storage words at
once (`exec::Host::sload_run`).

**The final benchmark against the asm** (8 Nov, cxx23 63d7037f25). Setup:
- `make bench` over the 861 contracts of `tools/fetch_corpus.sh`, 3 runs: the binaries take
  turns contract by contract in a rotating order, one contract at a time, `-j 1`; CPU =
  user + sys, the mean of the runs; the machine otherwise idle.
- The PGO build (`make pgo`) was trained over 592 other contracts, so the benchmark doesn't
  measure its training set: one solc build per project and compiler of the source corpus,
  its distinct Vyper bytecodes, and the Yul fixtures.
- The PGO build prints the same 861 texts as the release build, byte for byte.
- Each contract's numbers: `docs/bench-2026-11-08.tsv`.

| | asm | cxx | cxx PGO |
|---|---|---|---|
| total CPU | 55.3 s (± 0.9 between runs) | 61.4 s (1.11x) | 54.3 s (0.98x) |
| without 0x032_Exchange | 47.1 s | 47.3 s (1.00x) | 42.3 s (0.90x) |
| median per contract | 6.4 ms | 6.4 ms | 5.8 ms (0.91x) |
| p90 / p99 | 72 / 1284 ms | 106 / 1210 ms | 95 / 1078 ms |
| max (0x032_Exchange) | 8.2 s | 14.2 s | 12.0 s |
| user / sys | 39.6 / 15.7 s | 57.3 / 4.2 s | 50.1 / 4.1 s |
| peak RSS / median | 370 / 23 MiB | 327 / 28 MiB | 386 / 27 MiB |

By the asm's time per contract:

| asm's time per contract | contracts | cxx | cxx PGO |
|---|---|---|---|
| under 50 ms | 735 | 1.54x (10.6 against 6.9 s) | 1.44x |
| 50 to 300 ms | 90 | 1.18x | 1.05x |
| 300 ms and more | 36 | 1.02x | 0.88x |

Per contract (asm 50 ms or more, 126 contracts): the PGO build's ratio to the asm has a
median of 0.99, from 0.34 to 2.13. The PGO build is faster than the asm on 440 of the 861
contracts.

What the extra time is:
- **0x032_Exchange** accounts for 5.9 of the release build's 6.1 extra seconds. In the
  profiles of `docs/alloc-floor.md` (made before the memos), half of its time was the
  memory pass's decisions about positions, which the free-memory floors prove where the
  asm assumed.
- **The small contracts' extra** is 3.7 s over 735 contracts, 5 ms each. It isn't broken
  down here. In the same profiles, the check of the bytes getters against storage worlds
  (lot 9, not the asm's) took most of the time of the small contracts it was measured on:
  73% of openze300_ERC721, 91% of uniswa410_MockHooks.
