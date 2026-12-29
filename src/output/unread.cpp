// The lines nothing reads (round 12), once the ast's names are the text's:
// after one_name.
//
// The code reads the storage, a call's data, a place's size for more than the
// source says - an operand computed again, a check whose result is known -, and
// the names the last passes give read some of these words elsewhere: `_158 =
// totalSupply` that no line reads (1,800 of them in the readability corpora's
// texts). A line that sets a variable no line of the function reads says
// nothing: it goes, and the if that has no other line.
//
// Exact: evaluating the value does nothing but read - no check that may fail
// (a call of the contract's checked arithmetic stays, whoever reads it), no gas
// read, no memory read where the size of the memory is one. Not in a function
// that was cut (UNDEFINED): what would have read the variable isn't there.
#include "core/budget.hpp"
#include "core/contract.hpp"
#include "core/memo.hpp"
#include "output/output.hpp"
#include "storage/held.hpp"

namespace pan::output {

namespace {

// the variables the lines of v set, but those of `kept`; false: some of its
// lines were cut
bool set_in(Value v, const MemoSet<Value>& kept, MemoSet<Value>& vars, MemoSet<Value>& seen)
{
    if (v.is(Op::UNDEFINED))
        return false;
    if (!(v.is_expr() || v.is_list()) || !seen.add(v))
        return true;
    check_stack();
    poll();
    if (v.is(Op::SETVAR, 2)) {
        if (v[0].is_name(NameKind::TMP) && !kept.contains(v[0]))
            vars.add(v[0]);
        return true;
    }
    for (const Value a : v.children())
        if (!set_in(a, kept, vars, seen))
            return false;
    return true;
}

// the variables in v
void names_in(Value v, MemoSet<Value>& names)
{
    if (v.is_name(NameKind::TMP)) {
        names.add(v);
        return;
    }
    if (!(v.is_expr() || v.is_list()) || !v.has_flags(F_VAR))
        return;
    check_stack();
    for (const Value a : v.children())
        names_in(a, names);
}

}  // namespace

Value without_unread(Value ast, const TraceContext& ctx)
{
    if (!ast.is_trace() || !ast.has_flags(F_VAR))
        return ast;
    // (the lines before the body are its text too)
    MemoSet<Value> vars, kept, seen;
    if (ctx.fn && !ctx.fn->entry.entry_lines.nil())
        names_in(ctx.fn->entry.entry_lines, kept);
    return set_in(ast, kept, vars, seen) ? storage::detail::without_unread(ast, vars) : ast;
}

}  // namespace pan::output
