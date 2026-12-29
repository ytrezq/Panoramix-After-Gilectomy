// (r12) What memory holds inside a copy, at a place the copied words say, or
// an index says.
//
// An ABI decoder copies what a call returned to p, `mem[p len
// return_data.size]`, and reads in it where its own words point: o at p, the
// fields of a struct at `p + o + k`, a string's length n at `p + o + mem[p +
// o + 32]`, its n bytes past it, an array's element at `p + o + 32 * i + 32`
// - each test on the way as sums (`o <= 2^64 - 1`, `return_data.size - o >='
// 352`, `i < n`). The memory's state knows the copy, and compared such a place
// with it by the ranges alone: undecided. Read as inequalities of integers the
// tests place it (algebra/entail.hpp follows_le): `mem[p + o + 32]` is
// `ext_call.return_data[o + 32]`, no memory. A copy of the calldata, of an
// array's slots alike, and the rows of words a loop filled (rows.hpp).
#pragma once

#include <functional>
#include <vector>

#include "algebra/facts.hpp"
#include "core/value.hpp"
#include "mem/memory.hpp"

namespace pan::simplify {

// The bytes of range where they are inside a copy st knows, by facts (made
// when asked: the tests of the path, where the accesses that ran were), not at
// a constant place of a copy of the calldata (the memory pass' own); NIL when
// they are in none for sure. open(w): these bytes w, the calldata's or a
// call's, are to stay memory's (the memory pass' kept_place).
Value in_copy(Value range, const mem::MemState& st, const std::function<alg::Facts()>& facts,
              const std::function<bool(Value)>& open);

// the variables a test of the trace bounds below 2^64 (Value::raw()), sorted
std::vector<u64> bounded_names(Value trace);

// f(x) for each expression that cond bounds below 2^64 where it holds, or
// where it doesn't
void small_by(Value cond, const std::function<void(Value)>& f);

}  // namespace pan::simplify
