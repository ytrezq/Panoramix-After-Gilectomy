// The words of slots of several variables that a variable of the code holds,
// as the variables of the slot (lot 9 only; parts.cpp; round 12): a compiler
// reads a packed slot once, `_25 = stor[3]`, and takes its fields of it,
// `address(_25 >> 64)`, `uint8(_25 >> 24)`. Where each use takes bits of one
// variable of the slot, the fields are what is read: `_25 = stor3_64`, `_61 =
// stor3_24`, no word.
//
// Why: bits [a, b) of a word set to `_25` are those of `x`, `_25` set to any
// of its values x; the fields are read by the line that read the word, one
// after the other, nothing between them.
#pragma once

#include <span>

#include "core/value.hpp"
#include "storage/regroup.hpp"

namespace pan::storage::detail {

// trace with those variables; rg: the slots' variables; next: the first name
// no trace has (those made here are from it on: past them after)
Value split_words(Value trace, const Regroup& rg, u32& next);

}  // namespace pan::storage::detail
