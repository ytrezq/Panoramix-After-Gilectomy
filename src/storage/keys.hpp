// The variables of slots as variables of the keys the slots are made of
// (lot 9 only; keys.cpp; round 12).
#pragma once

#include "core/memo.hpp"
#include "core/value.hpp"

namespace pan::storage::detail {

// The trace with each variable that is the slot of an element of one mapping
// (or array) wherever the trace sets it - of whichever element: another at
// each turn of a loop, on each path; the key read from a storage written
// since - as a variable of the element's key (its index), the slot made of
// it where it is read:
//
//   _731 = keccak(stor7[caller] . 4)        _731 = stor7[caller]
//   stor[_731 + 1] = stor[_731 + 1] + x     stor[keccak(_731 . 4) + 1] = ...
//
// the element stor4[_731], not raw words past a pointer. Only for variables
// some access reads that held.hpp's walk has no place for, or whose key is
// long to write at each access; and that nothing but slots read.
//
// Exact: every SETVAR of the variable sets it to T[k], T one expression with
// one hole; the line sets it to k then, evaluated at the same point; a read
// of it becomes T[variable] - k's value is the one taken there, and what T
// reads beside it is unchanged from each SETVAR that may reach the read to
// the read (the walk below: every line that may change it makes the variable
// one no T stands for, until it is set again).
Value carry_keys(Value trace);

// The variables of a trace (carry_keys') set to a slot hashed with bytes of
// the memory, no word a variable could take - `_23 = sha3(mem[p len n], 2)` -
// that several lines read: at each access the key would be written out.
MemoSet<Value> memory_slots(Value trace);

}  // namespace pan::storage::detail
