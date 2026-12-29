// (r12) The least values of a function: what its variables, and the words of
// memory it reads places from, are at least wherever they are read - proven
// once for the whole trace, by one induction over all its assignments and
// all its writes of memory (docs/alloc-floor.md, "The least values of a
// function").
//
// The floors (simplify/floor.hpp) are facts of a path: made by a line, kept
// by the lines after it, joined, taken through a loop's head - and gone where
// one of those steps can't say. A pointer read then (`_12 = mem[64]`) is any
// word, the write through it may be of the word at 64 itself, and nothing
// placed through memory is known again to the end of the function. The least
// values need no path: the pointer is at least what the words written at 64
// are, on every path that gets to the read.
#pragma once

#include <vector>

#include "core/value.hpp"

namespace pan::simplify {

// A key - a variable (alg::var_floor_key), or the read of a word of memory,
// MEM(RANGE(P, 32)) - and what its word is at least wherever the trace reads
// it: a sum of a constant and of words nothing changes (the calldata's, the
// context's, the results of calls made once) - an expression the same at every
// point of the function (NIL: nothing). near: the same by the variables a run
// sets once, the ones set before it: `_12 + 256`.
// exact: what the word read is, wherever the trace reads it (NIL: not known, or
// not one word) - a sum of the same, in the place of the read.
// turn: near, exact are by variables that a loop's body sets at each of its
// turns, or the key's place is: they hold of words read in one turn.
struct LeastValue {
    Value key, least, near, exact;
    bool turn = false;
};

// Those of `trace` (a function's, its entry lines run before it), the trivial
// ones left out, each after those its near reads; none where the induction
// doesn't end within its rounds.
std::vector<LeastValue> least_values(Value trace, Value entry_lines);

}  // namespace pan::simplify
