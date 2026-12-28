// A sum of the normal form with its common factors taken out, for the text
// (package P9 of the review: construct.hpp distributes the products of sums,
// so x * (a - b) is the sum x * a - x * b, and (a + b) * (c + d) four
// products). The plan is a display: its value is the sum's for every value
// of the leaves, mod 2^256 - a * b + a * c is a * (b + c) in the ring of
// integers mod 2^256 -, nothing is divided or compared (no division, no
// comparison distributes: only + and * are regrouped, a difference being
// the sum of -1 times it).
//
// What is taken out, the greedy way (no search: bounded, deterministic - by
// the terms' order and the structural order of values, never by text):
//  - what every term has: the factors common to all (a * x + a * y:
//    a * (x + y)), a constant they share where it reads better than the
//    terms (10**18 * a - 10**18 * b: 10**18 * (a - b); a power of two past
//    2^32, printed as a shift: (a << 128) - (b << 128) is (a - b) << 128);
//  - else the factor most terms have, then the one most of the others have...
//    each group printed f * (its cofactors); groups whose cofactors are the
//    same sum up to a constant are one ((a + b) * (c + d): a * (c + d) +
//    b * (c + d)), and the terms that are a multiple of a group's cofactors
//    join it (x * (a - b) + 10 * (a - b): (x + 10) * (a - b));
//  - then the terms sharing a big constant (the same as above).
// Two sums of one product that start with a term taken away are each shown
// the other way round, (a - b) * (c - 5) for (-a + b) * (-c + 5).
// Makes no value: the printer runs it on its threads.
#pragma once

#include <optional>
#include <vector>

#include "core/base.hpp"
#include "core/evmint.hpp"
#include "core/smallvec.hpp"
#include "core/value.hpp"

namespace pan::alg {

struct Factored {
    // k * f1 * ... * fm * (sum s1) * ... - each sub-sum one factor
    struct Item {
        EvmInt k{1};             // the coefficient, as printed (signed)
        SmallVec<Value, 4> fs;   // factors: values of the sum's terms
        SmallVec<u32, 2> subs;   // sub-sums (indexes of `sums`), each of two items or more
        bool subs_first = false;  // the sub-sums printed before the factors ((a + b) * f)
    };
    struct Sum {
        std::vector<Item> items;  // in the order printed: the terms', a constant last
    };
    std::vector<Sum> sums;  // sums[0]: the whole (one item: a product)
};

// e, an ADD of the normal form (a constant first, then terms k * f1 * ...
// or a value), factored: nullopt when no factor or big constant is common
// to two of its terms (or the sum is too long to try: past 256 terms, a
// term of more than 32 factors).
std::optional<Factored> factor_sum(Value e);

}  // namespace pan::alg
