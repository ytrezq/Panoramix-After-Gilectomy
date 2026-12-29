// The free-memory floors along a walk of a trace (docs/alloc-floor.md, part
// 1): for a word at a constant address A that the code writes, an
// expression F of values available at the point with word(mem[A]) >=
// word(F) on every run reaching it. They live in the path facts
// (alg::FactKind::Floor), where the decisions about positions read them
// (alg::floored: mem[A] as F + d, d >= 0). Nothing here presumes what the
// word is for: no compiler's conventions, only the trace's writes.
//
// The walks that keep path facts (the forward memory pass, the loops' copy
// conversion) move them with these, so they can't disagree:
//  - floor_transfer after each line;
//  - floor_join where an IF's branches meet;
//  - floor_loop at a loop's head.
// Soundness, by induction on the trace: a floor is only made equal to a
// value the word was given (or a value proven below it); it is kept only
// across lines that provably don't change the word nor what the floor
// reads; at a join it is lowered to a value proven at most both branches'.
#pragma once

#include <span>

#include "algebra/facts.hpp"
#include "core/contract.hpp"
#include "core/value.hpp"

namespace pan::simplify {

// The facts after `line` ran (its reads as the line has them, evaluated
// before it): the floors it may change dropped, a word written at a
// constant address given its new floor, a variable set to a floored word
// (plus what it adds) the floor of that (_12 = mem[64]: _12 >= F, for as
// long as _12 and what F reads stay); the other facts as they are (the
// caller forgets those).
alg::Facts floor_transfer(const alg::Facts& facts, Value line);

// (r12) after (floor_transfer(before, line)) where the line sets a variable
// to the word at a constant address - a pointer the code takes from the free
// word -: the variable at least the word's floor as it is, made of the
// variables it reads (`_196 = mem[64]` at least `_61 + 288`), where
// floor_transfer's is what those are at least plus the rest: the relation of
// a buffer to the one before it kept.
alg::Facts floor_pointer(const alg::Facts& after, const alg::Facts& before, Value line);

// (r12) after (floor_transfer(before, line)) where the line sets a variable
// to a sum some of whose terms read memory, and nothing else says what it is
// at least: at least its other terms (`_11 = 2 * ceil32(n) + mem[p]` at least
// 2 * ceil32(n)), where the comparison proves it - what a write through a name
// the sum got can't reach.
alg::Facts floor_rest(const alg::Facts& after, const alg::Facts& before, Value line);

// Where two paths meet (an IF whose branches both go on): `into` with the
// floors that hold on both, each the first of F_then, F_else, F_before that
// is proven at most both branches' floors (alg::le, Top::Memory, each
// branch's facts); `into`'s own floors dropped first.
alg::Facts floor_join(const alg::Facts& into, const alg::Facts& before, const alg::Facts& then_facts,
                      const alg::Facts& else_facts);

// At the head of a loop (WHILE, LABEL, LOOP_PATH), for every iteration: the
// floors none of its iterations may change on the paths that go on (its
// summary's cont_writes, decided with the floors before it) - they hold at
// the head, throughout those paths, and after the loop. The other facts
// must hold in every iteration (what the loop may change forgotten first).
alg::Facts floor_loop(const alg::Facts& facts, Value loop_line);
// The same over every path of the loop, those that end in it too (its
// summary's mem_writes): the floors that hold at every point of the loop.
alg::Facts floor_loop_all(const alg::Facts& facts, Value loop_line);
// The head's floors (floor_loop's, or floor_loop_all's) with those of the
// variables the loop's body sets - each at least its floor wherever the
// iteration set it, none read before it's set, the floor made of what the
// loop doesn't change: for the decisions about what the loop's lines write
// (its summary, whose ranges read them after they're set), not past it.
alg::Facts floor_loop_inside(const alg::Facts& facts, Value loop_line, bool all_paths = false);

// (r12) Past the loop, the head's floors (floor_loop's) with what its test,
// false there, says of a variable of the loop: at least its bound (test: the
// loop's as the walk reads it, NIL: as it stands).
alg::Facts floor_exit(const alg::Facts& head, Value loop_line, Value test = Value());

// (r12) What a write of memory that ran says of the words given to it, as
// conditions that hold past it: as many bytes as it writes, and where it writes
// some for sure its start, are below 2^64 - the run paid for the memory up to
// there (docs/alloc-floor.md). Only what facts don't bound: a length, a place
// made of a word given unchecked - `mem[576 len 32 * n] = call.data[...]`, n any
// word of the calldata: what is placed past it, `32 * n + 576`, is past it -,
// and a length that is a difference: `32 * n - 32` bytes written, n is at least 1.
void access_bounds(Value line, const alg::Facts& facts, SmallVec<Value, 2>& out);
// The line is a write that may say so (without the facts: a word given unchecked
// in its place or its length, a length that is a difference).
bool has_access_bounds(Value line);

// (r8) The words' floors before a loop as hypotheses for its head: those of
// facts (words at constant addresses only), what the loop changes but
// memory weakened out of them. Not proven: for a walk that verifies them at
// every way back to the head (the forward memory pass's verified_head).
alg::Facts floor_loop_candidates(const alg::Facts& facts, Value loop_line);

// The floors that hold at every point of `line` (before it and within it):
// the decisions about what a compound line (an IF, a loop) writes - its
// summary - are made with them. A plain line's are the facts' (it reads
// before it writes); a WHILE's floor_loop_all's; an IF's those none of its
// writes may change (a TRACE's alike); none for a LABEL or a LOOP_PATH.
alg::Facts floors_through(const alg::Facts& facts, Value line);

// The floors after `v` (a line, or a TRACE / LIST of lines) ran from facts:
// floor_transfer line by line, an IF's branches walked and joined (one that
// ends left out), a loop's head floors after it (floor_loop). The facts
// other than floors as given; they must hold before `v`, and serve its
// first line only: an IF's branches are walked with the floors alone (no
// line forgets the others here).
alg::Facts floor_walk(const alg::Facts& facts, Value v);

// What a floor's value is at least where facts hold (the lower end of its
// range, its own floors read: Top::Memory); 0 when that says nothing.
i64 least_value(Value floor, const alg::Facts& facts);

// ---- internal functions (simplify/internals.hpp proves what c says) ----
// the floors where the function c is about starts: what each call of it has
alg::Facts called_floors(const CallFacts& c);
// facts - what the INTERNAL line leaves of those before it - with what each
// return of its function has: the words' floors, its results'
alg::Facts returned_floors(const alg::Facts& facts, Value line, const CallFacts& c);

// base with its floors replaced by those of src
alg::Facts floors_from(const alg::Facts& base, const alg::Facts& src);

// The facts but the conditions `line` may change (what they read: python's
// forget, by the effect summaries); the other facts as they are. Remembered
// per line and facts (the walks of a loop's body meet the same ones).
alg::Facts kept_conditions(const alg::Facts& facts, Value line);

// The conditions of a path, as the walks of the memory passes carry them (the
// forward one's, mems.cpp; those before each line for the backward one,
// deadwrites.cpp): c with cond (holds) or its negation, kMaxConds at most (the
// oldest dropped: fewer facts are as sound); a constant says nothing (where it
// is false the branch never runs, and a false fact decides anything)
inline constexpr usize kMaxConds = 48;
alg::Facts with_cond(const alg::Facts& c, Value cond, bool holds);
// (r12) What holds past an if both arms of which go on: the conditions before
// it that it leaves (kept), and those that hold at the end of either arm (ct,
// ce) - a length each of them checked before it copied the string: the pointer
// past that string, on either path.
alg::Facts both_hold(alg::Facts kept, const alg::Facts& ct, const alg::Facts& ce);
// r with the facts of conds
alg::Facts facts_with(alg::Facts r, const alg::Facts& conds);
// facts with what the accesses of ranges, that ran, say of them: each as long
// as less than 2^64, and where it is of some byte for sure its start below it
alg::Facts accessed(alg::Facts facts, std::span<const Value> ranges);
inline alg::Facts accessed(alg::Facts facts, std::initializer_list<Value> ranges) {
    return accessed(std::move(facts), std::span<const Value>(ranges.begin(), ranges.size()));
}

// the word at the constant address a may have a floor in the current
// scope (FloorScope below; outside every scope, any word): a word the trace
// reads at a constant address or gives a value that isn't a constant
bool scope_word(u64 a);
// (r12) the variable is no place in the current scope, nor a part of one: the
// scope's trace sets it, and no floor of it decides anything (false outside a
// scope, and of a name that trace doesn't set)
bool scope_no_place(Value name);

// (r12) trace with the reads of the words that hold one word wherever it reads
// them as that word (bounds.hpp LeastValue::exact): a field of an object given
// another's place once, `mem[mem[_12 + 64] + 32]` where every read of `mem[_12
// + 64]` comes past `mem[_12 + 64] = _12 + 128` and no write reaches it, is
// `mem[_12 + 160]`
Value told_exactly(Value trace);
// (r12) whether the least values say anything of the trace
bool least_known(Value trace);

// The words whose floors may decide something in a pass over `trace` (a
// function's): floored() reads a word's floor only where an expression
// reads the word, and the walks decide about the trace's expressions (and
// floors made of them) - so while the scope lives, floors are made only for
// the words the trace reads at a constant address (fewer facts: as sound).
// Outside every scope (the tests), every word's.
class FloorScope {
public:
    // (more: the addresses of other words to make floors for; least, r12: with
    // the least values of the trace, bounds.hpp, too, where the run asks for
    // them - RunFlags::least_values)
    explicit FloorScope(Value trace, std::span<const u64> more = {}, bool least = true);
    ~FloorScope();
    FloorScope(const FloorScope&) = delete;
    FloorScope& operator=(const FloorScope&) = delete;
};

}  // namespace pan::simplify
