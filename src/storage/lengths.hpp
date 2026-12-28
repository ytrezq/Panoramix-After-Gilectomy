// The length of a bytes decoded by two arms, as the length it is.
//
// A bytes (or a string) keeps its length in its slot's word s: s / 2 when its
// bit 0 is set (a long one, its data at keccak(slot)), (s & 0xff) / 2 when it
// is not. An if on the bit whose two arms set one variable to these, nothing
// else,
//
//   if s & 1: v = s >> 1  else: v = (s >> 1) & 0x7f
//
// is v = LENGTH(slot) for every word s - the two cases of its definition
// (exec/machine.cpp, bytes_length; storage.hpp, SBL) -, s read once for all:
// no line between the test and the arms' reads writes the slot. The check the
// code makes of it after, `(s & 1) == (v < 32)`, stays.
#pragma once

#include "core/value.hpp"

namespace pan::storage::detail {

// trace, its reads narrow (Narrow): STORAGE(1, 0, slot) the bit 0
Value join_lengths(Value trace);

}  // namespace pan::storage::detail
