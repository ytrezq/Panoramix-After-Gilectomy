// (r12) What a loop that copies words, each checked on the way, leaves in
// memory.
//
// A decoder takes an array word by word, testing each:
//
//   while idx < end:
//       require cd[idx] == address(cd[idx])
//       mem[s] = cd[idx]
//       s = s + 32; idx = idx + 32
//
// Without its test the loop is a copy of bytes, and one write takes its place
// (loops.hpp loop_to_setmem). With it the loop stays - the test may revert -,
// and what it wrote was unknown after it: every element read back, `mem[p + 32
// * i]`, raw memory. Yet past a loop only its test at the head leaves, each
// iteration went on: every check on its way held, and it did what the loop
// without them does. So the memory is what that loop's one write makes it:
// `mem[p len 32 * n] = call.data[q len 32 * n]`; a word written cleaned
// (`address(cd[idx])`) where the test says it is the word itself is that word.
#pragma once

#include <optional>
#include <vector>

#include "algebra/facts.hpp"
#include "core/value.hpp"
#include "mem/memory.hpp"

namespace pan::simplify {

// The write of memory the WHILE line amounts to for what follows it, made of
// the values before the loop: its range, and the bytes copied there - the
// calldata's, or memory's (a MEM: as it is before the loop, which writes over
// none of it before reading it). {NIL, NIL} when it isn't such a loop: a
// break, another effect, a trip count not proven. facts: what holds before it.
mem::MemWrite filled_words(Value loop, const alg::Facts* facts);

// The variables of the WHILE line that every CONTINUE of it moves by a number
// (none of the body's lines sets them), each as what it is by the one that
// moves by one: at the head and at every line of the body `s = s0 + 32 * (i -
// i0)` (mod 2^256), s0 and i0 where they start - a pointer through an array as
// the array's place and an index. The starts are made of nothing the loop
// changes. None when no variable moves by one. below: that one below the most
// it can be, where it starts at a number: an iteration costs 8 gas for its jump
// back alone, gas is a number of 64 bits, so there are fewer than 2^61 (NIL:
// it starts elsewhere).
struct InStep {
    Value name, value, below = Value();
};
// (rows.cpp) v (a line, a list) has a CONTINUE of the loop id; what every
// CONTINUE of the loop adds to its variable n, when it is one number
bool continues(Value v, Value id);
std::optional<i64> moved_by(Value loop, Value n);
void in_step(Value loop, std::vector<InStep>& out);

}  // namespace pan::simplify
