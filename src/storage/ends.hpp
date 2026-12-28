// The ranges of slots a loop writes up to an end, as their two ends.
//
// `for (p = first; p < end; ++p) sstore(p, 0)` - the rest of an array's data
// cleared when it gets shorter - is STORE_RANGE(first, n, 0), the number of
// its turns n = max(first, end) - first (loops/rewrite.cpp), modulo 2^256
// whatever the two are. With first and end slots of one array, the text says
// the elements: name[i ..< j], the slots from the i-th element's up to the
// j-th's, that one not, none when it is no further: n by definition, however
// the sums of a hash and an index wrap. SLOTS_TO(first, end) is that number.
#pragma once

#include "core/value.hpp"

namespace pan::storage::detail {

// SLOTS_TO(first, end) as the expression a loop's rewriting makes of it
Value slots_between(Value first, Value end);

// trace, the counts of its STORE_RANGEs that are one with its end named
Value name_ends(Value trace);

}  // namespace pan::storage::detail
