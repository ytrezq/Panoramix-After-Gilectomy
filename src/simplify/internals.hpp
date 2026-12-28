// What every call of an internal function has, and every return of one
// (docs/alloc-floor.md, "Internal functions"): the words of memory at
// constant addresses, the arguments, the results that are at least a number
// there - the free memory pointer's floor, first of all -, and the classes of
// state a run of the function may read and write.
//
// An internal function's trace is made alone: nothing known where it starts
// - what its callers left in memory -, and its callers' traces nothing past
// a call of it - an INTERNAL line may write anywhere. Both are known once
// every trace is made: these are all the calls there are.
#pragma once

#include <span>
#include <vector>

#include "core/call_facts.hpp"
#include "core/contract.hpp"

namespace pan::simplify {

// Proven from the contract's traces, on the current context (theirs):
// functions, those the dispatcher runs, with their entry lines; internals,
// those the INTERNAL lines call, by FunctionInfo::entry_pc. One record per
// internal function, in their order; none at all where a function has no
// trace, or a trace stops at a path not followed (UNDEFINED): what it calls
// past there isn't known.
std::vector<CallFacts> prove_calls(std::span<const FunctionInfo> functions, std::span<const FunctionInfo> internals);

}  // namespace pan::simplify
