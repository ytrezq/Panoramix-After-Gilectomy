// Lot 6's own helpers, shared by its files (not a public API).
#pragma once

#include <functional>
#include <optional>
#include <span>
#include <unordered_map>
#include <vector>

#include "core/base.hpp"
#include "core/context.hpp"
#include "core/memo.hpp"
#include "core/smallvec.hpp"
#include "algebra/ranges.hpp"  // Top
#include "core/value.hpp"
#include "loops/loops.hpp"
#include "mem/memory.hpp"
#include "simplify/effects.hpp"

namespace pan::alg {
class Facts;  // algebra/facts.hpp
}

namespace pan::loops::detail {

// ---- what a trace does ------------------------------------------------------------------

// a GOTO or CONTINUE of the loop `id` somewhere in v (a line or a trace, any
// depth: IF branches, WHILE bodies)
bool has_jump_to(Value v, Value id);
// a path of the trace may get to its end (python whiles.falls_through): its
// last line may go on (an IF: one of its branches may; not a halt, LEAVE,
// UNDEFINED, GOTO, CONTINUE, BREAK)
bool falls_through(Value trace);
// the line may go on to the line after it
bool line_falls_through(Value line);
// every path through the branch ends in it (a halt, a failure...) and it
// holds no loop control: an IF with such a branch is a check on the way
bool is_check_branch(Value branch);
// a check branch whose every path ends in a failure (REVERT, INVALID): the
// run goes nowhere from it (a check of an overflow, a bound, a cast...)
bool fails(Value branch);

// the names of a LIST of SETVAR lines, and their values (in order)
void setvar_names(Value setvars, SmallVec<Value, 8>& out);
void setvar_values(Value setvars, SmallVec<Value, 8>& out);
// the value a LIST of SETVARs gives the name, NIL when it gives none
Value setvar_of(Value setvars, Value name);

// v reads the variable `name` (a SETVAR's target is not a read)
bool reads_name(Value v, Value name);
// v reads one of the names
bool reads_any(Value v, std::span<const Value> names);
// the lines of v (any depth) that set `name`: SETVAR lines and setvars of
// WHILE / CONTINUE / LABEL / GOTO, PRECOMPILED and INTERNAL results
bool sets_name(Value v, Value name);
// the nodes of v, counted up to cap
u32 node_count(Value v, u32 cap);

// ---- rewriting ---------------------------------------------------------------------------

// a name and what it becomes (SmallVec holds trivially copyable values)
struct NamePair {
    Value name, value;
};

// The reads of variables replaced by expressions, all at once (python
// replace_vars): SETVAR targets left as they are; the pure operations made
// over again through the algebra's constructors (normal forms), the rest
// with mk_like; lines keep their pcs. One memo per Subst.
class Subst {
public:
    Subst() = default;
    void add(Value name, Value value) { map_.push_back(NamePair{name, value}); }
    bool empty() const { return map_.empty(); }
    Value operator()(Value v);

private:
    const Value* find(Value name) const;
    SmallVec<NamePair, 8> map_;
    Memo<Value, Value> memo_;
};

// The names renamed everywhere: their reads and the places that set them
// (SETVAR targets, setvars, results). A rename of a name is the same name
// for every occurrence; lines keep their pcs.
class Renamer {
public:
    void add(Value from, Value to) { map_.push_back(NamePair{from, to}); }
    bool empty() const { return map_.empty(); }
    Value operator()(Value v);

private:
    SmallVec<NamePair, 4> map_;
    Memo<Value, Value> memo_;
};

// a new trace from lines
inline Value trace_of(std::span<const Value> lines) { return mk_trace(lines); }

// ---- the induction, with what the path knows ------------------------------------------------

// induction() with the proofs of the trip count under wrap_top and the
// path's facts (not memoized), and the values of every loop variable once
// the loop is left by its condition, evaluated where it starts (finals:
// NIL unless all are linear, the trips proven and no break). With
// deferred_bound, a bound read from memory only the loop's memory writes
// could change is taken as the same in every iteration and returned there
// (NIL otherwise): the caller shows those writes miss what it reads. unsure
// (r12): set where the test is a signed one that isn't known to be the unsigned
// one - what is returned then says of the loop its counter, step and bound only
// (without it: nothing is returned).
std::optional<Induction> induction_at(Value w, alg::Top wrap_top, const alg::Facts* facts, Value* finals,
                                      Value* deferred_bound = nullptr, bool* unsure = nullptr);

// ---- what an iteration moves ----------------------------------------------------------------

// the loop's effects but its own variables' writes (what the induction
// accounts for); ok false when they can't be told apart (names anywhere)
simplify::EffectSummary but_vars(const simplify::EffectSummary& e, std::span<const Value> names, bool& ok);
// e with the loop's variables (names) replaced by the values setvars gives
// them (all at once; those it doesn't give left as they are)
Value at(Value e, std::span<const Value> names, Value setvars);
// what an expression made of the loop's variables and of what the loop
// doesn't change (others: but_vars' effects) moves by at a CONTINUE whose
// setvars these are: an int, when it moves by a constant
std::optional<Value> move_of(Value p, std::span<const Value> names, Value cont_setvars,
                             const simplify::EffectSummary& others);

// ---- a walk with the path's facts, loop by loop (walk.cpp) ---------------------------------------

// the list a list is in: its line at `at`, a WHILE (part 1: its body), or an
// IF (part 1, 2: its branch)
struct Around {
    const Around* up;
    const SmallVec<Value, 32>* lines;
    usize at;
    u32 part;
    bool loop() const { return (*lines)[at].is(Op::WHILE); }
};

// v reads one of the names (its summary: cheap for a line)
bool reads_one(Value v, std::span<const Value> names);
// a line of the trace t but the loop w (one of its lines) reads the name
bool read_elsewhere(Value t, Value w, Value name);
// a line that may run after the list that holds the loop lines[i] - after
// what holds it, or (within a loop around it) before it, the next
// iteration's - reads one of the names; the list's own lines after the loop
// are the caller's
bool read_outside(std::span<const Value> names, const SmallVec<Value, 32>& lines, usize i, const Around* up);

// What each loop of a trace leaves to the lines after it (live.cpp): the
// variables read on some path from its end before that path sets them again
class Live {
public:
    explicit Live(Value trace);
    // a line may read what the loop (its WHILE line) leaves in the variable
    bool after(Value loop, Value name) const { return reads(after_, loop, name); }
    // one past the line that follows the loop in its list may
    bool later(Value loop, Value name) const { return reads(later_, loop, name); }

private:
    struct Names {
        std::vector<Value> of;  // (sorted)
        bool any = false;       // (every one)
        void add(Value n);
        void add(const Names& o);
        void add_reads(Value v);
        void set(Value setvars);  // before the SETVARs of the list, all at once
        bool operator==(const Names&) const = default;
    };
    Names list(Value t, const Names& out);
    Names line(Value l, const Names& out);
    static bool reads(const std::unordered_map<u64, Names>& m, Value loop, Value name);
    std::unordered_map<u64, Names> heads_, after_, later_;  // by loop id; by WHILE line
    std::vector<u64> open_;  // the loops the walk is in
};

// Every loop of a trace, the inner ones first, with what the path knows where
// it starts (the conditions of the ifs it is in, of the checks passed, each
// forgotten once a line may change what it reads)
class LoopWalk {
public:
    Value trace(Value t) { return trace(t, alg_facts(), nullptr); }

protected:
    ~LoopWalk() = default;
    // the loop lines[i], in the list `up` says: true when the lines changed,
    // the walk then going on at line i again - or at next_, where lines before
    // the loop went
    virtual bool loop(SmallVec<Value, 32>& lines, usize i, const alg::Facts& facts, const Around* up) = 0;
    static constexpr usize kSame = ~usize(0);
    usize next_ = kSame;

private:
    static const alg::Facts& alg_facts();
    Value trace(Value t, const alg::Facts& facts, const Around* up);
};

// ---- loops of a few trips (unroll.cpp) ---------------------------------------------------------

// The SETVARs of a LIST of them as lines, in an order that sets them all at
// once (a value read before a name it reads is set: a name's SETVAR after
// every other one reading it); false when there's none (a cycle, a name set
// twice).
bool one_by_one(Value setvars, SmallVec<Value, 8>& out);

// a line of the loop's body but its CONTINUEs' setvars sets the name
bool sets_name_in_body(Value w, Value name);

// names no variable of the trace has, for the copies of a loop's body
class CopyNames {
public:
    explicit CopyNames(Value trace);
    Value make(Value like);  // one of the same kind; NIL: not a kind a line sets

private:
    void learn();
    Value trace_;
    bool known_ = false;
    std::vector<u32> used_;  // the trace's TMP ids, sorted
    u32 next_ = 1, loop_ = 0, loop_id_ = 0;
};

// the most trips a loop is run through
inline constexpr i64 kMostTrips = 8;

// The loop's iterations one after the other, in out, where it runs its body
// once or never - or (few) a few times, when they print no more lines than
// the loop does; false where it isn't such a loop
bool run_through(Value w, const alg::Facts* facts, CopyNames& names, bool few, SmallVec<Value, 32>& out);

// ---- the lines before a loop ------------------------------------------------------------------

// The lines before a loop, as a walk made them: those of its trace so far
// (own) and, behind them, those before the branch it is in (up) - a list
// each IF's branch is, the lines after an `if ...: revert` the else's: the
// writes before the test are the writes where the loop starts
struct Lines {
    const Lines* up = nullptr;
    std::span<const Value> own;
};
// what they are known to have written in memory where it starts
mem::MemState written_before(const Lines& before, const alg::Facts* facts);

// ---- a test of the next iteration's, read at the head (flags.cpp, turned.cpp) ------------------

// two truth values the same: their negations' normal form (a number's
// truth is its bits': `t / 2` and `Mask(255, 1, t)`)
bool same_truth(Value a, Value b);

// An expression with the values the variables go on with (setvars) made the
// variables again: one stepping by a number a step back wherever it is read,
// another's value the variable where it is that value (or the bits of it).
// Whether the variables at those values give the expression again is the
// caller's to check. but: a variable left out
class Undone {
public:
    explicit Undone(Value setvars, Value but = {});
    Value operator()(Value e);

private:
    static constexpr u32 kMark = 0xfffff000;  // (no variable of a trace has an id this high)
    Value marked(Value e);

    SmallVec<Value, 8> from_, marks_;
    Subst back_, unmark_;
    Memo<Value, Value> memo_;
};

// The loop `while True` w whose first line is its exit test, as lines: the
// checks before it, `while <the test>`, the exit's lines after it (HeadTests,
// late); empty where it stays as it is. whole: the trace it is of
void headed(Value whole, Value w, SmallVec<Value, 32>& out);

// ---- a packed array copied out of the storage (packed.cpp) ---------------------------------------

// a loop that may be one, by its lines alone
bool packed_shape(Value w);
// The loop's elements as one write, `mem[p len 32 * n] = uint32[](packed
// stor[base len n])`, ind its counter's trips: NIL where its numbers don't say
// so, or where read_after says that a line after it reads the variables of the
// slot or of the byte. first: the first element is the line before the loop
// (line_before), written with the others - that line goes
Value packed_copy(Value w, const Induction& ind, Value line_before, const std::function<bool(Value)>& read_after, bool& first);

// ---- the path's facts -------------------------------------------------------------------------

// the facts that still hold after the line: those reading what it changes
// dropped (rewrite.cpp: loops_to_setmems' walk)
alg::Facts forget_line(const alg::Facts& facts, Value line);

// ---- a loop that checks what it copies (checked_copies.cpp) -------------------------------------

// (r12) A loop whose body is checks - each fails or goes on -, one write of a
// word of memory and the variables they read, as two: the loop without the
// write (checks), and the loop of the write alone (copy: what to_setmem may
// make one line of), to run after it. The same as w where the first reads no
// byte the second writes (reads_apart). nullopt: not such a loop.
struct CheckedCopy {
    Value checks, copy;
};
std::optional<CheckedCopy> checked_copy(Value w);
// no iteration of the loop reads a byte of range, by the facts
bool reads_apart(Value loop, Value range, const alg::Facts* facts);
// the loop (CheckedCopy::checks) without the variables that only their own
// steps read - where the write went -, each set after it, in after, to what
// it ends with (finals: SETVARs of every variable's last value)
Value without_idle(Value loop, std::span<const Value> finals, SmallVec<Value, 8>& after);

}  // namespace pan::loops::detail
