// The simplifier (lot 7; python simplify.py minus the loops, rewriter.py,
// postprocess.py; asm simplify.s, simplify_exp.s, simplify_vars.s,
// cleanup.s, conds.s, rewriter.s, postprocess.s, trace_util.s): a
// function's trace (the VM's, after lot 6's whiles) made readable without
// changing what it does - every pass keeps ir.md section 4's semantics, and
// the result runs in lot 11's trace machine with the same effects as the
// bytecode (M2).
//
//  - simplify_exp: the local rules of python simplify_exp (masks, shifts,
//    truth values, comparisons decided by ranges, byte elements, data
//    concatenation...) as a bottom-up rewrite of hash-consed nodes, a switch
//    on the op, memoized per node until the algebra's context changes
//    (alg::set_variables clears the caches).
//  - the dataflow cleanups: cleanup_vars (a variable's value inlined where it
//    is read, when single-use or cheap and nothing between changes what it
//    reads: effects.hpp; MAX_EXP_SIZE), cleanup_mems (memory reads resolved
//    against the writes that reach them, lot 4's MemState; writes no read
//    uses removed) - one forward walk each, not python's quadratic passes.
//  - the other passes of python's _simplify_trace, in its order.
//
// Raw traces (LABEL / GOTO, before lot 6) are accepted: a LABEL is a loop's
// head - what the lines after it (its body, run again) change is forgotten
// there - and its structure is left as it is.
//
// Values: on cx(); the trace's variables are installed in the algebra
// (alg::set_variables) by simplify_trace for its run and cleared after.
#pragma once

#include <span>
#include <vector>

#include "core/base.hpp"
#include "core/budget.hpp"
#include "core/contract.hpp"
#include "core/value.hpp"

namespace pan::simplify {

// --- --explain: the stages python's simplify_trace explains (lot 10 makes
// them text; it shows a stage when the trace changed) -------------------------
enum class ExplainStage : u8 {
    SimplifyExpressions,       // "simplify expressions"
    CleanupVariables,          // "cleanup variables"
    CleanupMems,               // "cleanup mems"
    PrecompiledResults,        // "results of precompiled contracts"
    Minimums,                  // "minimums"
    SplitSetmemsStorages,      // "split setmems & storages"
    CleanupVars,               // "cleanup vars"
    ReplaceStorageWithLength,  // "replace storage with length"
    CleanupUnusedIfs,          // "cleanup unused ifs"
    ConvertLoopsToSetmems,     // "convert loops to setmems" (lot 6's loop_to_setmem)
    MoveLoopIndexes,           // "move loop indexes outside of loops" (lot 6's)
    Heuristics,                // "using heuristics to clean up some things"
    FinalCleanup,              // "final setmem/condition cleanup"
    CleaningStorages,          // "cleaning up storages slightly"
    NicerNames,                // "adding nicer variable names"
};

// what --explain observes (lot 10's StageObserver implements or adapts it)
class ExplainHook {
public:
    virtual void stage(ExplainStage stage, Value trace) = 0;

protected:
    ~ExplainHook() = default;
};

struct SimplifyOptions {
    u32 max_rounds = limits::SIMPLIFY_ROUNDS;  // python's 40
    // the step timeout (python's timeout: rounds stop, the last cleanup_mems
    // skipped - the trace is less simplified, not wrong); 0:
    // scaled_timeout(limits::WHILES_TIMEOUT_NS) (60 s); < 0: none. The job's
    // own deadline (the watchdog: Timeout) is the Budget's.
    i64 timeout_ns = 0;
    // the passes after the rounds (max_to_add, ABI arrays, readability...)
    bool final_passes = true;
    // python's rewrites known to be unsound (rewriter.postprocess_trace's
    // `len % 32` branches assumed equal, replace_var into setmems past
    // clobbers): off unless execution confirms them
    bool dubious = false;
    // compact the context between rounds past its threshold (python's
    // PANORAMIX_COMPACT_MIB): only when the caller owns the context - every
    // Value it still holds besides the trace is in compact_roots (updated in
    // place); off: never compacted
    bool compact = false;
    std::span<Value> compact_roots{};
    usize compact_threshold = 0;  // the context's usage past which it compacts (0: core's compact_threshold)
    // what runs before the trace (EntryCondition::entry_lines: the
    // dispatcher's SETMEMs and checks), and whether the memory is zeroes
    // before them (a call's start: not an internal function's) - what the
    // trace's memory reads may be filled from
    Value entry_lines{};
    bool fresh_memory = false;
    // an internal function's: what every call of it has (core/contract.hpp;
    // simplify_function's, from the context's contract), null: nothing known
    const CallFacts* called = nullptr;
    // the passes run (debugging: a pass left out to find which one breaks a
    // trace); all by default
    u32 passes = ~0u;
};

// SimplifyOptions::passes
inline constexpr u32 P_EXPS = 1u << 0;         // simplify_exps
inline constexpr u32 P_VARS = 1u << 1;         // cleanup_vars
inline constexpr u32 P_MEMS = 1u << 2;         // cleanup_mems
inline constexpr u32 P_PRECOMPILED = 1u << 3;  // precompiled_results
inline constexpr u32 P_MIN_IFS = 1u << 4;      // min_ifs
inline constexpr u32 P_SPLIT = 1u << 5;        // split_lines
inline constexpr u32 P_LENGTH = 1u << 6;       // replace_bytes_or_string_length
inline constexpr u32 P_CONDS = 1u << 7;        // cleanup_conds
inline constexpr u32 P_FINAL = 1u << 8;        // max_to_add, fix_storages, readability...
inline constexpr u32 P_LOOPS = 1u << 9;        // lot 6's loops_to_setmems, propagate_storage_in_loops
inline constexpr u32 P_THREAD = 1u << 10;      // thread_failures, before the rounds
inline constexpr u32 P_PRODUCTS = 1u << 11;    // whole_products, once the rounds change nothing
inline constexpr u32 P_RETELL = 1u << 12;      // the variables' values told to the algebra again between the rounds

// the time each pass took on this thread (profiling: the dump test prints
// them), by P_* bit index (10: summaries' combine, 11: the rest)
struct SimplifyStats {
    u64 ns[12] = {};
    u64 runs[12] = {};
    u64 capped = 0;  // the passes that left their trace as it was: an expression past the algebra's caps (SizeLimit)
};
SimplifyStats& simplify_stats() noexcept;

// ---- expressions ------------------------------------------------------------------

// e with the local rules applied to a fixpoint, any depth (python
// simplify_exp through replace_f): its value unchanged for every value of
// its leaves (and of the trace's variables: set_variables). Memoized per
// node until the context's caches are cleared.
Value simplify_exp(Value e);

// About the characters these expressions print with, a line's parts one after
// the other (vars.cpp's Widths, nearer to the text: what decides that a line
// prints past readability's long lines).
u64 shown_width(std::span<const Value> es);

// ---- the driver -------------------------------------------------------------------

// The trace simplified (python simplify_trace): variable_values and
// small_words installed in the algebra (alg::set_variables) for the run,
// then at most opts.max_rounds rounds of the passes until nothing changes
// (or the step timeout), then the final passes; the context compacted
// between rounds past its threshold (the trace, kept). Errors: the
// Budget's (MemoryLimit, Timeout, DepthLimit); Unsupported and SizeLimit
// never (a pass that can't, or that makes an expression past the algebra's
// caps, leaves its input).
Value simplify_trace(Value trace, const SimplifyOptions& opts = {}, ExplainHook* explain = nullptr);
// fn.trace simplified (simplify_trace, its entry lines and fresh memory
// from fn), on cx()
void simplify_function(FunctionInfo& fn, const SimplifyOptions& opts = {}, ExplainHook* explain = nullptr);
// The simplified stage of a contract's functions (stagecheck, lot 12): out
// = in with each trace simplified; a function that failed before (problem)
// is copied as it is; one whose simplification fails (an Error) gets no
// trace and problem = 0. Timeout (Abort) goes through.
void simplify_stage(const std::vector<FunctionInfo>& in, std::vector<FunctionInfo>& out,
                    const SimplifyOptions& opts = {});

// The writes of memory among entry_lines (a function's EntryCondition::
// entry_lines: the dispatcher's) that the trace after them may read - before
// it writes those bytes itself -, a LIST of the SETMEM lines: what the text
// shows of them. The trace: simplify_trace's, or a later stage's.
Value entry_writes_read(Value entry_lines, Value trace);

// ---- the passes (each: a trace in, the trace out - itself when unchanged) ----------

// every expression of the trace through simplify_exp (python replace_f)
Value simplify_exps(Value trace);
// variables inlined where they are read and set lines nobody reads dropped
// (python cleanup_vars, with a def-use index)
Value cleanup_vars(Value trace);
// (r12) the variables every assignment sets to one number, as the number
Value constant_names(Value trace);
// (r12, slot_keys.cpp) the words of the storage hashed into a slot that a variable
// holds, each a variable set right before it
Value name_slot_keys(Value trace);
// memory reads replaced by what the writes before them wrote, writes nobody
// reads dropped (python cleanup_mems / replace_mem, with lot 4's MemState);
// not in a trace that reads msize (what a run touches would change it)
Value cleanup_mems(Value trace);
// (a final pass, display only) a write of bytes in two parts or more that
// a range of memory holds where it is - a copy the rounds resolved into
// what it copies - written as the copy of that range, `mem[p len n] =
// mem[q len n]`: the bytes printed by the lines that made them and by the
// lines that read the copy, not a third time; not where msize is read
Value copies_from_sources(Value trace);
// (r12) the trace with the reads of memory that a variable set to them still
// holds, and the reads of a part of such a word, written as the variable: the
// last step over memory, after name_values
Value held_reads(Value trace);
// the first word a precompile returned read as its result variable
Value precompiled_results(Value trace);
// `if a > b: v = b else: v = a` -> `v = min(a, b)`
Value min_ifs(Value trace);
// lot 4's split_setmem / split_store on every line
Value split_lines(Value trace);
// (r12) The stores of the fields of a slot, side by side, that make the whole word
// of a value the trace has elsewhere - a registry's id, made of a hash and a type: the
// key of its record, and the element pushed on the list of the ids (c01055) -, as the
// store of that value: what split_lines took apart, a word of no fields of its own,
// which has one name then (name_values). For the naming: the rounds read fields.
Value whole_stores(Value trace);
// solidity's `(s & (256 * iszero(s & 1) - 1)) / 2` of a slot -> LENGTH(slot)
Value replace_bytes_or_string_length(Value trace);
// ifs / whiles whose condition is decided removed, conditions known in a
// branch applied (python cleanup_conds, apply_constraint)
Value cleanup_conds(Value trace);
// python postprocess.cleanup_mul_1: mul 1 and mask leftovers
Value cleanup_mul_1(Value trace);
// `max(2 + x, 3 + y)` -> `2 + max(x, 1 + y)` (python algebra.max_to_add)
Value max_to_add(Value trace);
// ABI arrays in DATA -> ARR(len, ...) (python rewriter.postprocess_exp)
Value postprocess_exps(Value trace);
// (r6 47) d, a DATA, read as postprocess_exps reads the bytes the printer
// decodes: its ABI arrays ARR(len, ...) parts; d itself when it isn't one
Value abi_arrays(Value d);
// a field of storage moved left as the field shifted (python fix_storages)
Value fix_storages(Value trace);
// _msize for msize maxes, loop variables renumbered, maxes in compare()
// order (python readability, canonise_max)
Value readability(Value trace);
// the values written out several times that read better named (the last
// final pass, display only): a long sum of positions - the base of a buffer
// allocated past others, ceil32(len_1) + ceil32(len_2) + 32 * n + 192 - and
// a hash of memory the trace doesn't know get a variable set right before
// the line that first reads them, read there and wherever it still holds
// that value (cleanup_vars' kills); one read only: the value put back
// (conds: cleanup_conds before the last of its passes, the words' - the
// checks a check decides are dropped on the reads as the trace has them)
Value name_values(Value trace, bool conds);
inline Value name_values(Value trace) { return name_values(trace, true); }
// (r12) the copies of a variable, `_4 = _21` where the last walk of the memory reads
// the word `_4` was set to as the variable that holds it: their readers read `_21`,
// one name for one value, and the line goes
Value copies_out(Value trace);
// (r12) the names made for words of memory (name_values, held_reads) that one line
// alone reads by now, the one after them, put back in it (run_flags(): word_tmps):
// once the last conditions are decided, the other line a word was named for may read
// nothing (`if not _13: revert`, then the truth of _13, 1)
Value put_back_words(Value trace);
// (r9) each variable whose assignments all copy one name set once by a line
// no loop holds, read as that name, its SETVARs dropped (at the end of
// name_values)
Value merge_copies(Value trace);
// (r12, coalesce.cpp) the variables one of which is a copy of the other, neither
// set while the other is still to be read for something else, read as one
// name, the copy's line gone (the last step of simplify_trace, once the
// algebra has forgotten the variables' values)
Value coalesce_names(Value trace);
// (r12) the trace with the variables of a loop that start alike and that every
// CONTINUE sets alike one name (simplify/coalesce.cpp); the trace itself when
// no loop has two such
Value merge_loop_twins(Value trace);
// (r12) the trace with the assignments both arms of an if end with once,
// after the if (simplify/coalesce.cpp); raw: those that read memory too
Value share_ends(Value trace, bool raw = false);
// (r11, conds.cpp) the ends an encoder's ifs leave: a merge variable read
// only as the end of ranges from one base, their length (RebaseEnds); an if
// on a count's alignment, `if not n % 32: A else: B`, whose arm B written
// with what it knows (n % 32 isn't 0) is A where n % 32 is 0: B so written,
// on both paths; a revert or a return at a join whose data ends at a merge
// variable, in each arm (sink_tail). cleanup_conds runs it first.
Value align_ifs(Value trace);

// (r7) the paths a join merged whose own values (the numbers they set)
// decide the tests after the join into a revert or an invalid that no other
// path may still get to: that revert moved to the end of each, the lines of
// the continuation they run on the way with it (memory writes, variables
// of their own names); the continuation kept for the others (a jump
// threading: thread.cpp)
Value thread_failures(Value trace, Value entry_lines);

// `if c: v = a else: v = b` as `v = c and a` / `c or b` (LAND / LOR) where
// the branches only set one variable to what c decides (python
// postprocess.short_circuits; run by lot 10's make_ast before the folder)
Value short_circuits(Value trace);

}  // namespace pan::simplify
