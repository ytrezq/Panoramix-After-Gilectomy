// (r12) The array a loop fills, one element at each turn - what `new
// Struct[](n)` compiles to, each element given the place of a struct of its
// own:
//
//   s = _14 + 32; i = n
//   while i:
//       _18 = mem[64]
//       mem[64] = _18 + 608
//       ...
//       mem[s] = _18
//       s = s + 32; i = i - 1
//
// Once its test ends the loop - no break left it -, every one of the `count`
// words from `start` on is what the line `write` wrote there at one of the
// turns: the line is run at each of them, at a place 32 bytes past the turn
// before's.
#pragma once

#include <vector>

#include "core/value.hpp"

namespace pan::simplify {

struct ArrayFill {
    Value start;  // where the first element is: evaluated before the loop
    Value count;  // how many there are: how often the body runs (loops::induction)
    Value write;  // the line of the body, a SETMEM of 32 bytes
};

// the arrays the WHILE line fills; empty where a turn may write none, or how
// many turns there are isn't proven
std::vector<ArrayFill> array_fills(Value loop);

}  // namespace pan::simplify
