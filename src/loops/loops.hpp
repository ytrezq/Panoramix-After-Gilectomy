// Loops (lot 6; python whiles.py and the loop part of simplify.py -
// parse_counters, extract_setmems, while_touches_mem, while_uses_mem,
// loop_to_setmem, loop_to_setmem_from_storage, propagate_storage_in_loops,
// replace_while_var; asm whiles.s, loops.s).
//
// 1. make_whiles: the VM's raw trace (vm.hpp: LABEL(Name(LOOP_ID, k),
//    setvars) at a loop's head, the lines after it its body, GOTO(Name(LOOP_ID,
//    k), setvars) back to it) as WHILE(cond, body, Name(LOOP_ID, k), setvars)
//    lines whose body goes on to the next iteration with CONTINUE(Name(LOOP_ID,
//    k), setvars) (ir.md 4.4: the setvars simultaneous; a body that ends
//    without a CONTINUE leaves the loop). The exit test (python to_while): the
//    first IF after the label one of whose branches loops back while the other
//    leaves; the lines before it (checks, reads) rotated - run before the loop
//    with the start values and again before each CONTINUE with the next ones -
//    only when that is equivalent (they set no loop variable, no value of the
//    setvars reads what they change, no jump or loop in them; a call in them
//    copied with its id, as python did); the exit branch's merge setvars
//    renamed away (python exit_values) only when that is equivalent - two of
//    them that hold the same word read as one, those the loop doesn't change
//    set before the loop (a search's `idx = len` before `while i < len`) - or
//    the exit branch run after the loop when no path of the body falls off it; a
//    loop whose only way out is a check whose branch ends the run (python:
//    while True) as `while not check`, that branch after it, a nested loop
//    after the check too (an outer loop's counter tested at its head). Otherwise the loop is
//    `while True` (BOOL(1)) with its exits inside: the general form, always
//    equivalent to the LABEL / GOTO it replaces. Nested labels: each its
//    loop. A GOTO with no LABEL of its loop around it, a LABEL / GOTO malformed:
//    Unsupported (python failed the function).
// 2. summary: what a WHILE line does, per node, memoized - its variables,
//    every name it may set, its effects (lot 7's effects.hpp), the memory it
//    may write and read, its paths (breaks, continues) and its induction.
// 3. induction: the loop's counter (python parse_counters, as a proof rather
//    than a shape): start, constant step, bound, comparison; the trip count
//    and the values after the loop only when proven (the counter can't wrap
//    on its way to the bound, nothing the loop changes read by the bound, a
//    start past it 0 trips; the values after the loop: no break, nothing the
//    loop changes read by them).
// 4. rewrites, each sound by construction (and checked by execution, M2):
//    loop_to_setmem (only with the trip count proven, a copy only when its
//    source and destination can't overlap the wrong way - else behind
//    `dubious`), propagate_storage_in_loops (an exact change of variables:
//    v' = v - sha3(...) at its start, every read and write of it moved),
//    rename_var (python replace_while_var, for lot 7's readability).
//
// Values: on cx(). Errors: the Budget's (MemoryLimit, Timeout, DepthLimit);
// make_whiles also Unsupported (above); the rest never (a rewrite that can't
// leaves its input).
#pragma once

#include <optional>
#include <vector>

#include "core/base.hpp"
#include "core/contract.hpp"
#include "core/smallvec.hpp"  // Tri
#include "core/value.hpp"
#include "simplify/effects.hpp"

namespace pan::loops {

// ---- 1. label / goto -> while / continue ------------------------------------------

struct WhilesOptions {
    // look for the exit test (false: every loop `while True`, the plain form)
    bool exit_test = true;
    // rotate the lines before the exit test (python to_while's path), when
    // equivalent (false: such a loop is `while True`)
    bool rotate = true;
    // the most statements (any depth: an IF and its branches', a check one, a
    // SETVAR none; a check the iteration can't change none, a memory write
    // the next lines hash none) a rotation copies, once before the loop and
    // once before each CONTINUE: past it the loop is `while True`, its exit
    // test inside - a test at the end of the iteration would print the whole
    // first iteration before the loop
    u32 max_rotated = 2;
    // a test at the end of the iteration that is a test of the next one's
    // values (its counters stepping by constants), holding at the first:
    // made the loop's condition at its head, nothing copied (the do-while a
    // compiler makes of a loop, its test moved to the end behind a guard; a
    // range loop) - else rotated, or `while True`
    bool head_test = true;
    // the exit branch's values that the loop doesn't change set before the
    // loop, where its breaks set them too (a search's result: `idx = len;
    // found = 0` before `while i < len`) - else, unless they're loop
    // variables (renamed), `while True`
    bool hoist = true;
};

// The trace with its LABEL / GOTO made WHILE / CONTINUE (python whiles.make;
// not python make_whiles' simplify_trace: lot 7's). `loops`: the function's
// LoopInfo (FunctionInfo::loops) - the entries of the loops that are gone (a
// LABEL nothing loops back to: its setvars made plain SETVARs) removed. A
// trace with no LABEL / GOTO: itself.
Value make_whiles(Value trace, std::vector<LoopInfo>& loops, const WhilesOptions& opts = {});
// fn.trace through make_whiles (its loops updated)
void whiles_function(FunctionInfo& fn, const WhilesOptions& opts = {});
// The whiles stage of a contract's functions (stagecheck, lot 12): out = in
// with each trace through make_whiles; a function that failed before
// (problem) copied as it is; one whose make_whiles fails (an Error) gets no
// trace and problem = 0. Timeout (Abort) goes through.
void whiles_stage(const std::vector<FunctionInfo>& in, std::vector<FunctionInfo>& out,
                  const WhilesOptions& opts = {});

// what make_whiles made, on this thread (the tools, the tests)
struct WhilesStats {
    u64 labels = 0;      // LABELs made loops
    u64 exit_test = 0;   // `while cond`: an exit test found...
    u64 rotated = 0;     //   with lines rotated (run before the loop and each CONTINUE)
    u64 renamed = 0;     //   with the exit's merge variables renamed (python exit_values)
    u64 exit_after = 0;  //   with the exit branch run after the loop (no break)
    u64 check_exit = 0;  //   its exit a check (the code that ends the run after the loop)
    u64 head_test = 0;   //   its test at the end of the iteration, of the next one's values, made the head's
    u64 hoisted = 0;     //   with the exit's values set before the loop (its breaks set them too)
    u64 while_true = 0;  // `while True`
    u64 late_head = 0;   //   made `while cond` by head_tests (after lot 7)
    u64 too_big = 0;     //   (an exit test whose rotation would copy more than max_rotated lines)
    u64 no_loop = 0;     // nothing loops back: plain SETVARs
};
WhilesStats& whiles_stats() noexcept;

// A `while True` whose first line is its exit test once lot 7 simplified it
// (the lines make_whiles found before the test gone: memory written and
// never read, reads inlined), on a simplified trace:
//
//   WHILE(1, [IF(c, X, Y); L...], id, S)   ->   WHILE(not c, [Y; L...], id, S); X
//
// where no path of Y; L... falls off the body (the loop left only by the
// test), X has no CONTINUE of the loop and ends the run - or the IF is the
// body's only line: X then left the loop, as it does after it. Two tests at
// the head whose branches are the same lines that end the run, SETVARs
// between them, are first one test (`while a and b`: the SETVARs' values in
// the second, none read by X, none reading memory). (r12) And: the checks no
// iteration changes that stand before the test, before the loop; an exit that
// only fails, a counter's end; two loops the code comes back to at one place.
// late: the forms that are the text's alone (the walk of what memory holds
// knows more of the ones before) - a loop that breaks too, X after it behind
// the test read again; the variables set before the test after it; the exits
// that run the lines after the loop themselves (exit_tails).
// The trace itself when nothing changes.
Value head_tests(Value trace, bool late = false);

// (r12, flags.cpp) A loop whose test is a flag the lines before it and those
// at the end of each iteration set to the test of the values its variables
// start and go on with, as that test at its head: `f = s and d >= x[s]; while
// f: ...; f = <the same of next[s]>; s = next[s]` is `while s and d >= x[s]: ...; s
// = next[s]`. The trace itself when nothing changes.
Value flag_tests(Value trace);

// (r12, twins.cpp) The variables of a loop equal at every head, one of them:
// a counter kept twice. The final text's alone. The trace itself when nothing
// changes.
Value equal_variables(Value trace);

// (r12, turned.cpp) A loop whose test the code makes for the next iteration at
// the end of each, and for the first one before the loop, what it reads of the
// element with it: `for (i = 0; i < n; ++i)` with `e = a[i]` at the head of its
// body. The final text's alone (head_tests, late). The trace itself when
// nothing changes.
Value turned_back(Value trace);

// ---- 3. induction variables -----------------------------------------------------------

// the loop goes on while `counter cmp bound` holds (unsigned words)
enum class Cmp : u8 { Lt, Le, Gt, Ge, Ne };

struct Induction {
    Value var;          // the counter: a variable of the loop (its WHILE's setvars)
    Value start;        // its value as the loop starts (its setvar's)
    Value step;         // what every CONTINUE of the loop adds to it: an int in [-2^255, 2^255), not 0
    Value offset;       // an int: the condition compares var + offset (mod 2^256) with the bound (0 mostly)
    Cmp cmp = Cmp::Lt;  // the loop goes on while `var + offset cmp bound`
    Value bound;        // loop invariant: nothing the loop changes is read in it
    // The proven part (NIL when not proven):
    //  - trips: how many times the body runs when the loop is left by its
    //    condition, for every value of what start and bound are made of: the
    //    counter can't wrap on its way to the bound (from the bound's range),
    //    and a start past the bound counts 0 (a MAX in it: lot 7 drops it
    //    where the ranges decide it);
    //  - last: the counter's value once the condition fails (start + step *
    //    trips);
    //  - endvars: LIST of SETVAR(v, e), every loop variable v that every
    //    CONTINUE moves by the same loop-invariant amount, e its value once
    //    the loop is left - made of the values before the loop (start values,
    //    the bound) that the loop doesn't change (e is the same evaluated
    //    after the loop as before it) - valid after the WHILE line only: set
    //    when no path of the body leaves the loop to what follows it but the
    //    condition (no break) and trips is proven; a variable whose e the
    //    loop would change is left out.
    Value trips;
    Value last;
    Value endvars;
    //  - endvars_mem: the same for the variables whose e reads memory the
    //    loop writes (the loop changes nothing else e reads): e is their
    //    value after the loop only where its writes are proven to leave
    //    what e reads - the caller's decision, with the floors (a loop
    //    writing an array from `mem[64] + 100` on leaves the word at 64:
    //    its variable is `mem[64] + 100 + 32 * n` after it).
    Value endvars_mem;
};
// the loop's counter (python parse_counters), memoized per node; nullopt
// when the condition isn't a comparison of a loop variable stepped by a
// constant with something the loop doesn't change
std::optional<Induction> induction(Value while_line);
// (r12) how many times the body runs when the loop is left by its condition,
// under facts, a counter that moves the place of a write of each iteration
// not wrapping (Top::Memory); NIL when it isn't proven
Value trips_under(Value while_line, const alg::Facts* facts);
// (r12) the induction where the loop's bound is read from memory that nothing
// but its own writes may change - the length of the array it walks -: bound is
// that read, for the caller to tell from those writes with its floors (NIL:
// nothing the loop does may change it)
std::optional<Induction> induction_reading(Value while_line, const alg::Facts* facts, Value& bound);

// ---- 2. loop summaries -------------------------------------------------------------------

struct LoopSummary {
    Value id;       // Name(LOOP_ID, k)
    Value vars;     // LIST of the loop's variables (its WHILE's setvars' names), in setvars order
    // LIST of every name the loop may set (its setvars, its CONTINUEs', the
    // body's SETVARs, PRECOMPILED and INTERNAL results, nested loops'), in
    // compare() order; NIL: none
    Value written;
    // the whole loop's effects (its condition, body and setvars: lot 7's
    // simplify::summary of the WHILE line)
    simplify::EffectSummary effects;
    // The memory any iteration may write (read): RANGEs, NIL for none. Each
    // range holds the bytes an iteration writes there for SOME value of the
    // variables the loop sets (`written`: read as free atoms) - to be written
    // with value NIL into a mem::MemState at the loop's head after what the
    // loop changes was forgotten there (forget_name of `written`, the
    // effects' other writes) - or, when the induction proves trips and the
    // range moves by the same constant D at every CONTINUE (its length loop
    // invariant), one range over all the iterations made of the values before
    // the loop: RANGE(p0, D k + n) (D >= 0) or RANGE(p0 - |D| k, |D| k + n),
    // p0 its start, k = trips - 1 (writes) or trips (reads: the condition's
    // too). *_any: a
    // write (read) the ranges don't bound (a SETMEM of no RANGE, an
    // INTERNAL, a LEAVE...).
    Value mem_writes, mem_reads;
    bool mem_writes_any = false, mem_reads_any = false;
    // The same over the paths that go on: those that end in the body (halt,
    // fail, leave - an iteration that reverts) left out, the others kept
    // (their CONTINUEs, BREAKs, a fall off the body, an outer loop's
    // CONTINUE; a nested loop whole): what the loop may change at its head
    // (every iteration's start) and after it - cont_effects the effects,
    // cont_writes the memory as mem_writes has it (a hull where it can be).
    simplify::EffectSummary cont_effects;
    Value cont_writes;
    bool cont_writes_any = false;
    // LIST of the loop's variables set only by its setvars and its
    // CONTINUEs (none of the body's lines, no nested loop's) - the ones
    // whose steps may be shown never to go down (simplify/floor.hpp); NIL:
    // none
    Value stepped;
    // the paths of the body
    bool breaks = false;           // one ends without a CONTINUE of this loop: the loop is left for what follows it
    bool breaks_id = false;        // a BREAK of this loop in it (not a fall off the body)
    bool continues_outer = false;  // a CONTINUE of an enclosing loop in it
    u32 continues = 0;             // the CONTINUEs of this loop in it
    std::optional<Induction> ind;  // induction(while_line)
};
// The summary of a WHILE line (InternalError for anything else), memoized
// per node; the reference holds until the context's next compaction.
const LoopSummary& summary(Value while_line);

// May some iteration of the loop write (read) a byte of `range` (a RANGE)?
// (python while_touches_mem, while_uses_mem): True / None / False, False
// only when no iteration can, for every value of what they're made of.
Tri may_write(Value while_line, Value range);
Tri may_read(Value while_line, Value range);

// ---- 4. rewrites ---------------------------------------------------------------------------

struct RewriteOptions {
    // python's rewrites not proven sound here (a copy loop whose source and
    // destination may overlap made one SETMEM): off unless execution
    // confirms them (lot 7's SimplifyOptions::dubious)
    bool dubious = false;
    // the lines that run before the trace (the dispatcher's: SETMEMs and
    // checks, EntryCondition::entry_lines): the floors and the writes the
    // walk starts from (loops_to_setmems)
    Value entry_lines{};
    // (r12) the loops of a few trips run through where their iterations print
    // no more lines than the loop (unroll.cpp): the simplifier's, which keeps
    // the shorter of the two texts
    bool unroll = false;
    // (r12) the final text's, once every pass has run: the copy loops alone,
    // whose places may read as names by then (the word of memory they come
    // from, which the loop might have written, apart). One whose source and
    // destination nothing tells apart is made the write of what it leaves, each
    // word read once those before it are written (WORDWISE, mem/memory.hpp). A
    // value a loop leaves is set only where something reads it - in the line
    // after it, when that is the only one.
    bool in_words = false;
    // (r12) in the entry lines' place, an internal function's trace: what every
    // call of it has
    const CallFacts* called = nullptr;
};

// python loop_to_setmem: a loop whose body is SETMEM(RANGE(p, 32), v) then
// a CONTINUE, p moving by +-32 every iteration, v 0 or a MEM / CALLDATALOAD
// moving with it, as one SETMEM of the range it covers then the endvars -
// only with the induction's trips and endvars proven (and, for a copy, its
// source and destination not overlapping the wrong way, unless dubious).
// A TRACE of the lines replacing it, or while_line itself.
// (facts, r12: what holds where the loop starts)
Value loop_to_setmem(Value while_line, const RewriteOptions& opts = {}, const alg::Facts* facts = nullptr);
// (r8) A loop that copies L bytes of memory in words - loop_to_setmem's
// shape, a counter of bytes from 0 in steps of 32 while below L, the source
// and the destination moving up with it, its induction proven (under facts,
// and lot 4's memory model for the counter's wrap): where it reads (src),
// where it writes (dst) and L, made of the values where the loop starts.
// Whether or not source and destination overlap - the caller's decision:
// after the loop the first L bytes at dst are those at src before it where
// no iteration reads one of them that an earlier iteration wrote (dst at or
// below src, or at least L past it); the bytes past them, fewer than 32,
// are whatever the last word read. nullopt: not such a loop.
struct WordCopyLoop {
    Value src, dst, len;
};
std::optional<WordCopyLoop> word_copy(Value while_line, const alg::Facts* facts = nullptr);
// every WHILE of the trace (any depth) through loop_to_setmem (python
// rewrite_trace(trace, loop_to_setmem)); the trace itself when nothing
// changes
Value loops_to_setmems(Value trace, const RewriteOptions& opts = {});
// (r12, powers.cpp) every loop of the trace that computes a power by
// squaring - `while n > 1: (checks of b) a = a b where n is odd; b = b b; n =
// n / 2`, whatever its base, start and checks - closed: the lines after it read
// the power it computes, its checks and theirs of the overflow as bounds of the
// exponent (or of the base) it fails from; loops_to_setmems runs it first.
// The trace itself when nothing changes.
Value powers(Value trace);
// python propagate_storage_in_loops: a loop variable that starts at
// sha3(...) + k (the start of a storage array) made to start at k and read
// as itself + sha3(...) everywhere it's read and written (an exact change
// of variables, whatever its steps; what follows the loop reads it moved
// back). The trace itself when nothing changes.
Value propagate_storage_in_loops(Value trace);
// (r12, joins.cpp) two writes side by side that copy bytes side by side - a
// copy's first element or last partial word written apart from it - one write.
// partial: the partial word as the code writes it, through a mask, too
// (partial_word: not where msize is read)
Value joined_copies(Value trace, bool partial = false);
// (r12, joins.cpp) a word written with the first bytes of another and its own
// last ones, by a mask of 256**k - 1 (k at most 32, under the facts), as the
// write of those first bytes; NIL: another line. (It touches fewer bytes: not
// where msize is read.)
Value partial_word(Value line, const alg::Facts* facts = nullptr);
// python replace_while_var: trace with the variable `from` renamed `to`
// everywhere (its reads, its SETVARs, the setvars of WHILE / CONTINUE /
// LABEL / GOTO); the trace itself when it has none
Value rename_var(Value trace, Value from, Value to);

}  // namespace pan::loops
