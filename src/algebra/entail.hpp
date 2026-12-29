// (r12) A comparison of two positions by the tests of the path, read as
// integers.
//
// A decoder tests where an offset of the data points before it reads there,
// each test on sums: `if p + o + 31 >=' p + L: revert`, `if L - o <' 352:
// revert`, `if p + o + 32 * n + 32 > p + L: revert` (p where the bytes start,
// L how many they are, o and n words of them). compare.hpp's comparisons
// use a test where it shares a side with what is asked, or bounds one
// expression by a number; `p + o + 64 <= p + L` follows from none of those
// so. Here a test is an inequality of integers: where no side of `x < y` can
// wrap - every word it is made of is below 2^64 - each is the integer of its
// linear form (linear.hpp), signed or not, and the test says I(y) - I(x) - 1
// >= 0. What is asked, I(b) - I(a) >= 0, follows when it is such a
// difference, or a few times one plus another, plus what the ranges say is
// at least 0.
#pragma once

#include "algebra/facts.hpp"
#include "algebra/ranges.hpp"
#include "core/value.hpp"

namespace pan::alg {

// a <= b, neither of them wrapping (every word they are made of below 2^64,
// each the integer of its linear form), by the conditions of facts and the
// ranges (with the bounds the conditions give): true where it is proven.
// base: a position of memory both start from - where bytes lie, a and b in
// them -: its words are a position's (memory_top()). Any other word is below
// 2^64 only where its range, a test, or a check before every position made of
// it (set_variables' small words) says so: what a and b add to the place are
// offsets a caller or a called contract gives.
bool follows_le(Value a, Value b, Value base, const Facts& facts);

// x is below 2^64 by two tests of facts: x <= y, and y at most 2^64 - 1 - an
// allocation's, `if p + n < p or p + n > 2^64 - 1: revert`, says it of p.
bool small_by_tests(Value x, const Facts& facts);

}  // namespace pan::alg
