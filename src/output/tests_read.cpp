// A test where it is read (round 12): the last rewrite of an ast, after
// one_name.
//
// The paths of an `if` that only meet to say whether a condition holds are a
// variable set by a short circuit, and the next line its one reader:
//
//     _2 = not transactionHash or allowReentrantRequests
//     require _2
//
// The source has the condition in its test, `require not transactionHash or
// allowReentrantRequests`. It is written there; a chain of them, `_6 = a and
// b`, `_7 = _6 and c`, `require _7`, is one condition.
//
// And a word an arm works out for a `return` right after it, `_24 = kind ==
// sha3('..')`, `return bool(_24)`, is returned: `return kind == sha3('..')`;
// so are several, `_15 = 0`, `_17 = 0`, `return _15, _17`, and the words of a
// revert's data.
//
// Exact: the variable is read once in the ast, by the line after the one that
// sets it, before anything else that line evaluates (its test, the first
// operand of the short circuit it sets): the value is evaluated there next,
// with nothing run between, and read as it was - whole, or by its truth. The
// path ends with a return: no line reads the variable after it, whoever else
// does elsewhere; its other words fail in none of their parts where this one
// may. A line that would print long keeps the variable, a name for a part of
// it.
#include <algorithm>
#include <unordered_map>
#include <vector>

#include "algebra/construct.hpp"
#include "core/budget.hpp"
#include "core/context.hpp"
#include "core/smallvec.hpp"
#include "mem/memory.hpp"
#include "output/output.hpp"

namespace pan::output {

namespace {

constexpr usize kMaxWidth = 140;  // the characters of the line, its indentation with them

class TestsRead {
public:
    explicit TestsRead(const TraceContext& ctx) : ctx_(ctx) {}

    Value run(Value ast)
    {
        count(ast);
        if (ctx_.fn)
            count(ctx_.fn->entry.entry_lines);
        return block(ast, 1);
    }

private:
    // how many places the text reads each variable at
    void count(Value v)
    {
        if (v.is_name(NameKind::TMP)) {
            ++reads_[v.raw()];
            return;
        }
        if (!(v.is_expr() || v.is_list()) || !v.has_flags(F_VAR))
            return;
        check_stack();
        poll();
        for (u32 k = v.is(Op::SETVAR, 2) ? 1 : 0; k < v.size(); ++k)
            count(v[k]);
    }
    bool once(Value v) const
    {
        const auto n = reads_.find(v.raw());
        return v.is_name(NameKind::TMP) && n != reads_.end() && n->second == 1;
    }
    // v is a condition: a short circuit, a comparison (not a choice of two:
    // `if a if c else b:`)
    static bool condition(Value v)
    {
        return v.is(Op::LAND) || v.is(Op::LOR) || v.is(Op::FAND) || v.is(Op::FOR) || (v.is_expr() && !v.is(Op::XOR) && !v.is(Op::MUL) && alg::is_bool(v));
    }
    // c with e for the variable v where c evaluates it first, NIL where it
    // doesn't
    static Value first(Value c, Value v, Value e)
    {
        if (c == v)
            return e;
        if (c.is(Op::ISZERO, 1)) {
            const Value x = first(c[0], v, e);
            return x.nil() ? x : alg::iszero(x);
        }
        if (c.is(Op::BOOL, 1)) {
            const Value x = first(c[0], v, e);
            return x.nil() ? x : alg::to_bool(x);
        }
        if (c.is(Op::LAND, 2) || c.is(Op::LOR, 2)) {
            const Value x = first(c[0], v, e);
            return x.nil() ? x : mk(c.op(), x, c[1]);
        }
        return Value();
    }
    // the line l, the next one after `v = e`, with e in its test; NIL where v
    // isn't read there so, or the line would be long
    Value joined(Value set, Value l, u32 depth) const
    {
        if (!set.is(Op::SETVAR, 2))
            return Value();
        if (l.is(Op::RETURN, 1) || l.is(Op::REVERT, 1))
            return returned(set, l, depth);
        if (!once(set[0]) || !condition(set[1]))
            return Value();
        const bool sets = l.is(Op::SETVAR, 2) && (l[1].is(Op::LAND, 2) || l[1].is(Op::LOR, 2));
        const bool tests = l.is(Op::IF, 3) || l.is(Op::MERGED_IF, 3) || l.is(Op::REQUIRE) || l.is(Op::ASSERT, 1);
        if (!sets && !tests)
            return Value();
        const u32 at = sets ? 1 : 0;
        const Value c = first(l[at], set[0], set[1]);
        if (c.nil() || print_exp(c, ctx_).size() + 4 * usize(depth) > kMaxWidth)
            return Value();
        SmallVec<Value, 4> ops;
        for (u32 k = 0; k < l.size(); ++k)
            ops.push_back(k == at ? c : l[k]);
        const Value r = mk_like(l, ops.span());
        cx().pcs.inherit(r, l);
        return r;
    }
    // `v = e`, then a return (or a revert) of words one of which is v: e there
    Value returned(Value set, Value l, u32 depth) const
    {
        const Value v = set[0], e = set[1], data = l[0];
        // (some bytes of memory or of the calldata are no word: v's 32 bytes
        // aren't theirs)
        if (!v.is_name(NameKind::TMP) || mem::is_bytes(e))
            return Value();
        const std::span<const Value> words = data.is(Op::DATA) ? data.args() : std::span<const Value>(&data, 1);
        SmallVec<Value, 8> ops;
        u32 read = 0;
        for (const Value w : words) {
            const Value x = w.is(Op::SIZED, 2) && w[0] == Value::small(32) ? first(w[1], v, e) : Value();
            // (within an expression, a name for what it is made of)
            if (x.nil() && holds(w, v))
                return Value();
            read += !x.nil();
            ops.push_back(x.nil() ? w : mk(Op::SIZED, w[0], x));
        }
        if (read == 0 || (read > 1 && !e.is_int() && !e.is_name()))
            return Value();
        if (words.size() > 1 && holds(e, Op::SAFEMATH) && std::any_of(words.begin(), words.end(), [](Value w) { return holds(w, Op::SAFEMATH); }))
            return Value();
        const Value r = mk(l.op(), data.is(Op::DATA) ? mk(Op::DATA, ops.span()) : ops[0]);
        if (print_trace(mk_trace({r}), ctx_).size() + 4 * usize(depth) > kMaxWidth)
            return Value();
        cx().pcs.inherit(r, l);
        return r;
    }
    static bool holds(Value e, Value x)
    {
        if (e == x)
            return true;
        check_stack();
        return (e.is_expr() || e.is_list()) && std::any_of(e.begin(), e.end(), [&](Value a) { return holds(a, x); });
    }
    static bool holds(Value e, Op op)
    {
        if (!e.is_expr())
            return false;
        check_stack();
        return e.op() == op || std::any_of(e.begin(), e.end(), [&](Value a) { return holds(a, op); });
    }
    Value block(Value t, u32 depth)
    {
        check_stack();
        std::vector<Value> out;
        out.reserve(t.size());
        for (const Value line : t.args()) {
            poll();
            Value l = line;
            // (what this line reads of the one before: a chain of them, the
            // last one has all; the words of a return, each set by a line)
            while (!out.empty()) {
                const Value r = joined(out.back(), l, depth);
                if (r.nil())
                    break;
                out.pop_back();
                l = r;
            }
            out.push_back(l);
        }
        for (Value& l : out) {
            if (!l.is_expr() || !l.has_flags(F_VAR))
                continue;
            SmallVec<Value, 4> ops;
            bool changed = false;
            for (const Value c : l.args()) {
                const Value n = c.is_trace() ? block(c, depth + 1) : c;
                changed |= n != c;
                ops.push_back(n);
            }
            if (!changed)
                continue;
            const Value n = mk_like(l, ops.span());
            cx().pcs.inherit(n, l);
            l = n;
        }
        return out.size() == t.size() && std::equal(out.begin(), out.end(), t.begin()) ? t : mk_trace(std::span<const Value>(out));
    }

    const TraceContext& ctx_;
    std::unordered_map<u64, u32> reads_;
};

}  // namespace

Value tests_read(Value ast, const TraceContext& ctx)
{
    return ast.is_trace() && (ast.flags() & F_VAR) ? TestsRead{ctx}.run(ast) : ast;
}

}  // namespace pan::output
