// The writes of whole slots as the writes of their fields (lot 9 only;
// stores.cpp; round 12).
#pragma once

#include "core/value.hpp"

namespace pan::storage::detail {

// The trace with each STORE of a whole slot that rebuilds the slot's other
// fields around those it sets - `stor18 = _param1 << 168 | stor18 >> 176 <<
// 176 | uint168(stor18)` - as the STOREs of the fields it sets
// (mem::split_store), where that needs the tests of the path before it: an
// enum's `_param1 < 3`, a bool's, without which the bits put in the slot may
// reach the next field's. (What no test decides is lot 7's, in its rounds.)
// And without the STOREs of bits a variable took of the slot that no line
// wrote since, of the value the last STORE of the same bits put there: they
// are there. A variable only the lines so rewritten read goes too.
Value split_stores(Value trace);

}  // namespace pan::storage::detail
