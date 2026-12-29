// The folder and the ast (lot 10, internal): fold.cpp, ast.cpp.
#pragma once

#include <optional>
#include <vector>

#include "core/value.hpp"

namespace pan::output {
struct TraceContext;  // output.hpp
}

namespace pan::output::detail {

// how the printer lays an if out (lines.cpp): the line ends its path; a
// branch that only fails, as a check's word (`require`, `assert`; null: it
// is none); a branch that leaves the loop it ends the body of (add_breaks)
bool ends_path(Value line) noexcept;
const char* check_word(Value branch) noexcept;
bool breaks_after(Value branch, bool add_breaks) noexcept;

// python's folder.fold on cx(): the trace folded, or itself when it can't
Value fold_trace(Value trace);

// what the IR's numbering says (ast_passes.cpp): the id of a call line
// (CALL...CREATE2, PRECOMPILED), the call a result read is of (CALL_SUCCESS,
// CREATE_ADDRESS, RETURNDATASIZE k, RETURNDATA_BYTES(k, ...)); n fresh _N of
// a trace
std::optional<u32> call_line_id(Value l) noexcept;
std::optional<u32> result_id(Value v) noexcept;
std::vector<Value> fresh_tmps(Value trace, usize n);
// does v have a SAFEMATH (an expression that may fail)
bool may_fail(Value v);
// (the printer's long line: lines.cpp cuts a list past it, simplify's naming
// names what a line repeats past it - kLongLine there)
constexpr usize kLongLine = 240;
// the widest of the lines l prints at depth, as the printer writes them (an
// if: its own line, with what the test's keyword may add)
usize line_width(Value l, u32 depth, const TraceContext& ctx);

// make_ast's passes (ast_passes.cpp), on cx(), each with its input's effects:
// the entry's checks and the SETMEMs the body may read, then the body
Value with_entry(Value entry_lines, Value trace);
// a call's results read where another call may have been made since: a
// variable set right after the call (python's VM snapshot, `_1 = ...`)
Value snapshot_call_results(Value trace);
// an if whose branches are the same but for their calls' ids: its lines
Value merge_same_branches(Value ast);
// a gas read the next line uses once (and no other) printed in that line
// (output.hpp inline_gas_reads)
Value gas_inline(Value trace);
// a word of memory a name holds for the one read lot 8, or the fold, left it
// - of a line right after it - read in that line (output.hpp inline_word_reads)
Value word_inline(Value trace, Value before, const TraceContext& ctx);
// every UNDEFINED(UNFINISHED, pc) one line (the smallest pc's): python's has
// no pc, its folder merges the paths that end so
Value one_unfinished(Value trace);
// after the fold: an if without else, the last line of its block, whose
// other side leaves the block for an abort (the folder shared it with the
// paths cut elsewhere), and whose body may go on: `if not c:` that abort,
// then its body, one level up - each cut path ends where it is cut
Value abort_guards(Value ast);

}  // namespace pan::output::detail
