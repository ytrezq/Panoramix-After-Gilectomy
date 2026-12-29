// (r12) What a loop that fills arrays leaves in memory: rows of words made of
// an index.
//
//   while i < n:
//       _p = mem[64]; mem[64] = _p + 96
//       mem[_p] = cd[q + 96 * i]; mem[_p + 32] = 0; mem[_p + 64] = 7
//       mem[a + 32 * i + 32] = _p
//
// Every place this loop writes moves by a number at each iteration, none is
// written twice, and what goes there is a function of the index: past the loop
// the word at a + 32 + 32 * i is p0 + 96 * i for every i < n, the one at p0 +
// 96 * i the calldata's. One such family of words is a fact of the memory
// (mem::MemState::place, its stride the number): a read at p0 + 96 * j + 32
// with j below n is that function of j - `arr[j].field`.
#pragma once

#include <vector>

#include "algebra/facts.hpp"
#include "core/value.hpp"

namespace pan::simplify {

// The len bytes at start + by * i for every i below the trips: by > 0, or 0 -
// at the one place start, whatever the iteration. bytes: what is there, made of
// the values before the loop and of mem::row_index(), read as i; NIL: not known.
struct Row {
    Value start;
    i64 by = 0, len = 0;
    Value bytes;
};
struct Rows {
    Value trips;
    std::vector<Row> writes;
};
// All that the WHILE line writes to memory in its iterations (those that go
// on), no byte of a row (by > 0) written twice - but by a later line of the
// iteration at the very place of an earlier one, left out then; false when it
// isn't so for sure. facts: what holds before the loop.
bool rows_of(Value loop, const alg::Facts* facts, Rows& out);

// no byte of the row r, trips times, is one of the row (or place) w's
bool apart(const Row& r, const Row& w, Value trips, const alg::Facts* facts);

}  // namespace pan::simplify
