// What the variables of a slot hold where an access reads it (lot 9 only;
// held.cpp; round 12). The code keeps a mapping's element's slot in a
// variable - `_24 = keccak(token . 9)`, then stor[_24], stor[_24 + 2] -; the
// slot's path is the one of the hash wherever the variable still holds it.
#pragma once

#include <span>
#include <vector>

#include "core/memo.hpp"
#include "core/value.hpp"
#include "simplify/effects.hpp"

namespace pan::storage::detail {

// the first _N past every one of the traces'
u32 next_name(std::span<const Value> traces);

// What a line (the lines in it too, any depth: a loop's body, its setvars)
// may change, asked of many values at once.
class LineWrites {
public:
    explicit LineWrites(Value line);
    bool any() const noexcept { return summary_.writes != 0; }
    // the line may set the variable (NIL: none asked), or change what
    // `reads` reads
    bool changes(Value variable, Value reads) const;

private:
    simplify::EffectSummary summary_;
    // the variables it sets, where they are more than a summary lists
    bool many_ = false;
    MemoSet<Value> names_;
};

// t without the lines that set a variable of `vars` nothing in t reads, to a
// value whose reading does nothing (no failure, no gas read, no memory read
// where t reads the memory's size); without the ifs that did nothing else.
Value without_unread(Value t, const MemoSet<Value>& vars);

// The variables of the slots of a contract's accesses, each access's own: a
// function's trace is given back with every variable that is a place - a
// hash, a sum over one, such a variable's copy - at an access, in that
// access' slot, as a name of its own (a tag) for the expression the variable
// equals there. The analysis reads a slot through the tags (Parser,
// OrderFinder, Checker: the tag's value), prints a key or a raw slot as the
// variable (untagged). Never in a trace the analysis gives back.
//
// Why the expression may stand for the variable: the walk is forward, on the
// structured trace; the variable was set to that expression on every path to
// the access, and no line since - on any of them, a loop's body counted
// whole at its head - may change what the expression reads (the variables in
// it, the memory, the storage...: simplify/effects.hpp) nor set the
// variable: evaluated at the access, it is the word it was where the
// variable took it.
class Held {
public:
    // (the tags' names: past every _N of these traces)
    explicit Held(std::span<const Value> traces);

    // t with its accesses' slots tagged - but where one of the variables
    // `raw` is one: it stays (keys.hpp's memory_slots). marks: t has slots
    // marked among its values, LOC(slot) (keys.hpp's carry_keys): those too
    Value tagged(Value t, const MemoSet<Value>* raw = nullptr, bool marks = false);
    // A function's tagged trace with the hashes and the sums its variables
    // `slots` are set to, the numbers those of `numbers` are, marked as the
    // slots they are: LOC(slot), tagged with what the variables in it hold
    // there. (Its tags are new ones: count() before and after.)
    Value marked(Value t, const MemoSet<Value>& slots, const MemoSet<Value>& numbers, const MemoSet<Value>* raw = nullptr);
    // the names the traces have by now, all under `next`: no later tag's
    void past(u32 next);
    // v with each tag as the variable it stands for
    Value untagged(Value v);

    bool any() const noexcept { return !tags_.empty(); }
    // the tags made so far (a function's are those made by its tagged())
    u32 count() const noexcept { return u32(tags_.size()); }
    Value tag(u32 i) const noexcept { return Value::name(NameKind::TMP, first_ + i); }
    // the expression a tag's variable equals where the tag is (it may hold
    // other tags: their variables' values there); NIL: not a tag
    Value value(Value name) const noexcept;
    Value variable(Value name) const noexcept;
    // whether what a tag holds is computed from a hash (a path may start at
    // it); else a word plus a constant (a pointer moved to a member)
    bool hashed(Value name) const noexcept;
    // e with the tags that hold a word plus a constant as that sum, the
    // others as they are: the place a member's slot is counted from
    Value unmoved(Value e) const;
    // t - its accesses rewritten, no tag left in it - without the lines that
    // set the variables of the tags [from, to) nothing in it reads any more:
    // their accesses are printed as the places they are
    Value without_unread(Value t, u32 from, u32 to) const;

private:
    struct Tag {
        Value variable, value;
        bool hashed = false;
        // what the value reads, with what the values of its own tags do (a
        // LIST: effects' summary of it)
        Value reads;
    };
    struct Fact {
        Value variable, value, reads;
        bool hashed = false;
        bool pinned = false;  // (one value the whole call long: no line changes it)
    };
    using Facts = std::vector<Fact>;

    const Tag* tag_of(Value name) const noexcept;
    Value make_tag(const Fact& f);
    const Fact* fact(const Facts& env, Value var) const noexcept;

    Value start(Value trace, const MemoSet<Value>* raw);
    Value walk(Value trace, Facts& env);
    Value line(Value l, Facts& env);
    Value mark(Value set, const Facts& env);
    Value mark_all(Value sets, const Facts& env);
    Value exp(Value e, const Facts& env, Memo<Value, Value>& memo);
    Value slot(Value e, const Facts& env);
    Value part(Value p, const Facts& env);
    void set(Value var, Value e, Facts& env);
    void kill(Facts& env, Value line);
    void pin(Value trace, Facts& env);

    u32 first_ = 0;  // the first tag's id
    const MemoSet<Value>* raw_ = nullptr;  // the variables of this trace that stay
    bool marks_ = false;                   // this trace has slots marked among its values
    const MemoSet<Value>*slots_ = nullptr, *numbers_ = nullptr;  // marked()'s variables
    std::vector<Tag> tags_;
    Memo<Key2, u32> index_;  // (variable, value) -> its tag's index + 1
    Memo<Value, Value> untagged_;
};

}  // namespace pan::storage::detail
