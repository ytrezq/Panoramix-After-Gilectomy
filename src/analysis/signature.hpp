// Whether the signature the database gives a selector is a function's own
// (round 12). A selector is 4 bytes and the database names 1.5 million of
// them: a signature may be another function's. What the code decodes says so:
// the size of the calldata it asks before anything else.
#pragma once

#include <optional>
#include <span>

#include "core/base.hpp"
#include "core/contract.hpp"
#include "core/value.hpp"

namespace pan::sigdb {
class Database;
class Entry;
}  // namespace pan::sigdb

namespace pan::traits {

// The least size of the calldata a function's lines go on with, by the test
// they begin with (past lines that only write memory or variables, and a test
// of the call's value): a comparison of calldatasize, plus a constant, with
// a constant, one side of which only fails. nullopt: they begin with none.
std::optional<u64> calldata_least(Value body);

// The bytes of the head of the ABI encoding of a signature's params.
u64 head_bytes(const sigdb::Entry& entry);

// Whether `entry` may be the signature of a function of this body: not where
// the body asks at once for a calldata of another size than the selector and
// the head of the signature's params - what a decoder of these params asks
// for (of the 15,542 functions of the readability corpora that begin with
// such a test, 3 ask for another size than their signature's, each a
// collision).
bool signature_fits(Value body, const sigdb::Entry& entry);

// The functions of a contract (analysed) whose signature has params the code
// neither reads nor asks the calldata's size for, in a contract that asks it
// in every other function of params: not their signature (fn.name_unfit), and
// no params - a public variable's getter named after a function of five.
void refuse_unread_signatures(std::span<FunctionInfo> functions, const sigdb::Database* db);

}  // namespace pan::traits
