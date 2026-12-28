// Whether a line may change what an expression reads (round 12; internal):
// simplify::affects, line by line where an if or a loop as a whole sets more
// places than a summary lists - past kMaxPlaces (effects.hpp) it says any.
// An if, a loop does what the lines in it do, those of both branches, of its
// variables' starts, and nothing else: none of them changes the expression,
// it doesn't.
#pragma once

#include "core/budget.hpp"
#include "simplify/effects.hpp"

namespace pan::output::detail {

inline bool may_change(Value line, Value expr)
{
    if (line.is_list()) {
        for (const Value l : line.args())
            if (may_change(l, expr))
                return true;
        return false;
    }
    if (!simplify::affects(line, expr))
        return false;
    const bool branches = line.is(Op::IF, 3) || line.is(Op::MERGED_IF, 3);
    if (!branches && !line.is(Op::WHILE, 4))
        return true;
    check_stack();
    poll();
    return simplify::affects(line[0], expr) || may_change(line[1], expr) || may_change(line[branches ? 2 : 3], expr);
}

}  // namespace pan::output::detail
