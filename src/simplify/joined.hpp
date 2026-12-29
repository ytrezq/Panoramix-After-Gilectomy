// (r12) What the two arms of an if that both go on leave at the places of
// their merge variables, for the memory pass' forward walk (mems.cpp).
//
// Where two paths meet, the walk knows of memory what both hold at one place
// (MemState::meet). A buffer, a struct, the bytes a call returned that each
// path made at a place of its own and gave to one variable - `p = 96` on one
// path, `p = mem[64]` and what is written there on the other; the same
// struct filled at the end of two calls - is at no one place: each read
// through the variable was raw memory. Yet at `p + k` both paths hold
// something they know. So, for each variable the arms end with, at the values
// a_t and a_e:
//
//  - the bytes that the one arm holds at a_t + k and the other at a_e + k
//    alike are what memory holds at `p + k` past the join, on both paths
//    (Joined::facts, kept beside the state's pieces: MemState::place). Alike:
//    the same expression, its variables and the state it reads being those of
//    the end of each path - what they are past the join on that path -; or the
//    same once what an arm's test makes 0 is 0 (`if not return_data.size`: the
//    length's word at 96 is zero, the data no byte), where the arm left what
//    the test reads as it was;
//  - a word both know but each with a value of its own is a variable set to it
//    at the end of each arm (Joined::names; one the arms already end with, or
//    a new one), where some line of the trace reads the word through the
//    variable: `p.gas = a` / `p.gas = 0`, then `mem[p + 32]` is that variable;
//    A fact says too which of the words that hold pointers (the free pointer)
//    its bytes end at or below on both paths, past the buffers each path
//    allocated: what is written there later isn't at p + k.
//  - of two variables whose difference is the same on both paths one is the
//    other plus that (Joined::shifts): the end of a buffer, its next free
//    byte, the head of the encoding inside it - `mem[p len q - p + 32]` is a
//    range of a length the walk knows.
//
// Exact by construction: every statement is of the values at the end of each
// path, which are the values past the join on that path. The variables set at
// an arm's end hold what the arm's last lines gave them where nothing after
// changes what those values read (arm_ends); a variable it finds no such
// value of is itself, which is its value there too.
#pragma once

#include <functional>
#include <utility>
#include <vector>

#include "algebra/facts.hpp"
#include "core/memo.hpp"
#include "core/value.hpp"
#include "mem/memory.hpp"

namespace pan::simplify {

// (r12) What the tests before a write say of its place (mems.cpp place_by_tests), of a
// write that was made, of an array one path has and the other hasn't (join_arms), of
// the pointer's word in a chain of joins. Off: their texts are still to be read.
inline constexpr bool kToldPlaces = false;

// How the lines of a trace read memory through its variables - and through
// those set to one plus a constant (`_676 = _663`, a join inside an arm of
// another: what is read at _676 + 32 is what is at _663 + 32) -: made once
// per walk of the trace
class PlaceReads {
public:
    explicit PlaceReads(Value trace);
    // a range of memory starts at the name plus something
    bool place(Value name) const { return places_.contains(name); }
    // a range of memory reads the name - where it starts, how long it is
    bool in_range(Value name) const { return ranges_.contains(name); }
    // some line reads a byte of the 32 at the name plus `at`, by a range that
    // starts at the name plus a constant (of a length not known: any after it)
    bool word(Value name, i64 at) const;

private:
    struct Read {
        Value name;
        i64 at;
        i64 len;  // (-1: not known)
        bool operator==(const Read&) const = default;
    };
    struct Copy {
        Value name, of;  // (a SETVAR: name = of + add)
        i64 add;
    };
    void walk(Value v);
    void names_in(Value v, MemoSet<Value>& out, MemoSet<Value>& seen);
    MemoSet<Value> seen_, places_, ranges_, seen_ranges_;
    std::vector<Read> reads_;
    std::vector<Copy> copies_;
};

// the end of an arm: its lines (walked), what is known of memory there, what
// its path made 0 by the if's test and left so (NIL: nothing), and the names
// the walk made in it (no line outside it sets or reads one)
struct ArmEnd {
    Value list;
    const mem::MemState* st = nullptr;
    Value zero;
    std::function<bool(Value)> own;
};

struct Joined {
    struct Fact {
        Value range, bytes;  // memory holds bytes at range past the join
        Value below;         // (the read of a pointer's word its end is at most, on both paths; NIL: none)
        bool alike = false;  // (the same bytes on both paths, not a name each arm sets)
    };
    struct Name {
        Value name, in_then, in_else;  // the variable, the word it is at the end of each arm
        bool then_set = false, else_set = false;  // (not so yet: a SETVAR to put there)
    };
    struct Shift {
        Value name, base, add;  // name is base + add past the join
    };
    // (mem/why.hpp's report: what one arm holds at a variable's place that the
    // other doesn't know - `other` NIL - or holds otherwise)
    struct Miss {
        Value range, bytes, other;
    };
    std::vector<Fact> facts;
    std::vector<Name> names;
    std::vector<Shift> shifts;
    std::vector<Miss> misses;
};

// the variables the lines that end an arm set, each with the value it has there -
// the one it was given last, where nothing after changes what that reads (those
// without one left out)
std::vector<std::pair<Value, Value>> arm_ends(Value list);

// (after: the lines past the if, whose sets of a variable end what a name is
// good for; pointers: the words at constant places that hold pointers; fresh:
// a new variable)
Joined join_arms(const ArmEnd& t, const ArmEnd& e, std::span<const Value> after, const PlaceReads& reads,
                 std::span<const u64> pointers, const std::function<Value()>& fresh);

}  // namespace pan::simplify
