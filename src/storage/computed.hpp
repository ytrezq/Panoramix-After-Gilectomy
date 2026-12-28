// The slots the code computes of constants alone, as the numbers they are
// (lot 9 only; computed.cpp; round 12): the base of a namespace - the hash of
// a text, minus one, hashed again, its last byte cleared -, the slot that is
// the hash of a text, the complement of one. Where a compiler folds them the
// code has the number; where it doesn't, the same slot is a hash at each
// access, and no mapping, no struct, no variable was at a mask of a hash.
//
// Why the number may stand for the expression: every byte hashed is known,
// and keccak and the operations are functions. A variable in it counts as
// its value where every line that sets it sets that one constant.
//
// What is a mapping's element or an array's data (a hash of a word: the
// paths', paths.cpp) stays - `hasRole[sha3('MINTER_ROLE')]` -, and the key
// that is a text's hash alone does.
#pragma once

#include <span>
#include <utility>
#include <vector>

#include "core/evmint.hpp"
#include "core/value.hpp"

namespace pan::storage::detail {

class ComputedSlots {
public:
    // t with those slots as numbers, in the slots of its accesses
    Value trace(Value t);
    // what the code computes a slot from: the expression, plus what the slot is
    // past it (a member's); NIL: none
    Value origin(const Word256& slot) const;

private:
    std::vector<std::pair<Word256, Value>> found_;  // (the number, the expression)
};

}  // namespace pan::storage::detail
