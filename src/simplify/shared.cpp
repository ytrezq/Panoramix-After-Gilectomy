// (r12) One call, one log for two paths: where branches meet again, the code
// may go on with one instruction for the calls - the events - of both. A
// call whose function each branch wrote in its data, a log whose first topic
// each branch set: past the join the function is a word of memory, the
// topic a variable, and neither is named (`call a.mem[p len 4]`, `log _189:
// ...`). Printed at the end of each branch instead, each copy reads its own
// branch's data, and is named.
//
// Exact: `if c: A else: B`, then lines L, is `if c: A, L else: B, L` - each
// path runs the lines it ran, in the same order, once; A and B both go on
// (none ends, jumps nor leaves before L). The call keeps its number in both
// copies: they exclude one another, and what the lines past the if read of
// its results is the results of the one that ran. The search below - what
// each path leaves in the call's data, with the floors known at the
// branches' ends - only chooses where it is worth it.
#include "algebra/construct.hpp"
#include "core/context.hpp"
#include "mem/memory.hpp"
#include "simplify/effects.hpp"
#include "simplify/internal.hpp"

namespace pan::simplify {

namespace {

// the lines before the shared one that are copied with it, the paths that
// get to it, at most
constexpr u32 kMaxBefore = 4, kMaxPaths = 8;

bool is_int(Value v, i64 x) { return v.is_small() && v.small_val() == x; }

bool reads_name(Value e, Value v) {
    if (e == v) return true;
    if (!(e.is_expr() || e.is_list()) || !e.has_flags(F_VAR)) return false;
    check_stack();
    for (Value a : e.args())
        if (reads_name(a, v)) return true;
    return false;
}

// what tells the calls, the events of one line apart where the line doesn't
// say it: the four bytes of memory a call's function is read from, a
// variable for a log's first topic; NIL: another line
Value shared_part(Value y) {
    Value v;
    switch (y.op()) {
        case Op::CALL:
        case Op::CALLCODE: v = y[4]; break;
        case Op::DELEGATECALL:
        case Op::STATICCALL: v = y[3]; break;
        case Op::LOG1:
        case Op::LOG2:
        case Op::LOG3:
        case Op::LOG4: return y[1].is_name(NameKind::TMP) ? y[1] : Value();
        default: return Value();
    }
    return v.is(Op::MEM, 1) && v[0].is(Op::RANGE, 2) && is_int(v[0][1], 4) ? v : Value();
}

// an if one branch of which is empty, the other ending
bool is_check(Value y) {
    return y[1].is_list() && y[2].is_list() &&
           ((y[1].size() == 0 && ends(y[2])) || (y[2].size() == 0 && ends(y[1])));
}

class AtEnd {
public:
    explicit AtEnd(const alg::Facts& floors) : floors_(floors) {}

    // What e is, read past the lines [from, to) of t, on each path through
    // them that goes on, in what holds before them: the variables they set
    // and the words of memory they write put in their places. False where
    // one changes what e reads in another way, or past kMaxPaths paths.
    bool run(Value t, u32 from, u32 to, Value e, SmallVec<Value, 8>& out) {
        check_stack();
        for (u32 i = to; i-- > from && !e.is_int();) {
            poll();
            const Value l = t[i];
            if (l.is(Op::SETVAR, 2)) {
                const Value f[1] = {l[0]}, o[1] = {l[1]};
                if (reads_name(e, l[0])) e = alg::normalize(substitute(e, f, o));
                continue;
            }
            if (!changes_it(l, e)) continue;
            if (l.is(Op::SETMEM, 2)) {
                bool ok = true;
                e = through_write(e, l, ok);
                if (!ok) return false;
                e = alg::normalize(e);
                continue;
            }
            if (!l.is(Op::IF, 3) || !l[1].is_list() || !l[2].is_list()) return false;
            for (u32 b = 1; b <= 2; ++b) {
                if (ends(l[b])) continue;
                SmallVec<Value, 8> in;
                if (!run(l[b], 0, l[b].size(), e, in)) return false;
                for (Value x : in)
                    if (!run(t, from, i, x, out)) return false;
            }
            return true;
        }
        out.push_back(e);
        return out.size() <= kMaxPaths;
    }

private:
    bool changes_it(Value l, Value e) const { return changes(summary(l), summary(e), &floors_); }

    // e with its reads of the bytes the write w wrote as what it wrote: a
    // word, or a number's first bytes; not ok where it may have written
    // them otherwise
    Value through_write(Value e, Value w, bool& ok) const {
        if (!ok || !e.is_expr() || !e.has_flags(F_MEM)) return e;
        check_stack();
        if (e.is(Op::MEM, 1) && e[0].is(Op::RANGE, 2)) {
            const Value p = through_write(e[0][0], w, ok), n = e[0][1], q = w[0][0], m = w[0][1];
            if (!ok) return e;
            const Value r = p == e[0][0] ? e : mk(Op::MEM, mem::make_range(p, n));
            if (!changes_it(w, r)) return r;
            const Value v = w[1].is(Op::SIZED, 2) && w[1][0] == m ? w[1][1] : Value();
            ok = p == q && n.is_small() && m.is_small() && n.small_val() <= m.small_val() && m.small_val() <= 32 &&
                 !v.nil() && (n == m || v.is_int());
            if (!ok || n == m) return ok ? v : e;
            const i64 below = 8 * (m.small_val() - n.small_val());
            return alg::mask(8 * n.small_val(), below, -below, v);
        }
        SmallVec<Value, 8> args;
        bool changed = false;
        for (Value a : e.args()) {
            const Value b = through_write(a, w, ok);
            changed |= b != a;
            args.push_back(b);
        }
        return changed && ok ? mk_like_checked(e, args.span()) : e;
    }

    const alg::Facts& floors_;
};

}  // namespace

// The if x = list[from - 1], both branches of which go on, with the lines of
// the list from `from` to a shared call or log at the end of each branch
// (used: how many), where the paths through the branches give it different
// functions, different events, each a number; NIL elsewhere
Value split_shared(Value x, Value list, u32 from, const alg::Facts& then_floors, const alg::Facts& else_floors,
                   u32& used) {
    if (!x.is(Op::IF, 3) || !x[1].is_list() || !x[2].is_list() || ends(x[1]) || ends(x[2])) return Value();
    Value what;
    u32 n = from;
    for (;; ++n) {
        if (n >= list.size() || n - from > kMaxBefore) return Value();
        const Value y = list[n];
        if (y.is(Op::SETVAR, 2) || y.is(Op::SETMEM, 2) || (y.is(Op::IF, 3) && is_check(y))) continue;
        what = shared_part(y);
        break;
    }
    if (what.nil()) return Value();
    SmallVec<Value, 8> joined, values;
    if (!AtEnd(then_floors).run(list, from, n, what, joined) || joined.size() != 1 || joined[0].is_int()) return Value();
    if (!AtEnd(then_floors).run(x[1], 0, x[1].size(), joined[0], values) ||
        !AtEnd(else_floors).run(x[2], 0, x[2].size(), joined[0], values))
        return Value();
    bool differ = false;
    for (Value v : values) {
        if (!v.is_int()) return Value();
        differ |= v != values[0];
    }
    if (!differ) return Value();
    used = n + 1 - from;
    const auto with_lines = [&](Value branch) {
        SmallVec<Value, 32> lines(branch.args());
        for (u32 k = from; k <= n; ++k) lines.push_back(list[k]);
        return mk_trace(lines.span());
    };
    return mk_like(x, std::span<const Value>({x[0], with_lines(x[1]), with_lines(x[2])}));
}

}  // namespace pan::simplify
