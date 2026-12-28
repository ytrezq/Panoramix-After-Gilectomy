// A walk of a trace's loops with the path's facts (internal.hpp LoopWalk),
// and what may read a variable after a loop.
#include "loops/internal.hpp"

#include <algorithm>

#include "algebra/facts.hpp"
#include "core/budget.hpp"
#include "core/context.hpp"
#include "simplify/effects.hpp"

namespace pan::loops::detail {

// What the lines before a loop are known to have written where it starts:
// their SETMEMs back to the first line that writes memory otherwise (an
// outer list's too: the branch's trace starts where the IF's does), the
// other lines' changes forgotten as they come
mem::MemState written_before(const Lines& before, const alg::Facts* facts) {
    mem::MemState st(false, facts);
    // (the lines that count, the last one first)
    SmallVec<Value, 32> back;
    for (const Lines* b = &before; b; b = b->up) {
        usize j = b->own.size();
        while (j > 0 && (b->own[j - 1].is(Op::SETMEM, 2) || !(simplify::summary(b->own[j - 1]).writes & simplify::S_MEM))) {
            back.push_back(b->own[j - 1]);
            --j;
        }
        if (j > 0) break;
    }
    for (usize k = back.size(); k-- > 0;) {
        const Value l = back[k];
        if (l.is(Op::SETMEM, 2)) {
            st.write(l[0], l[1]);
            continue;
        }
        const simplify::EffectSummary& s = simplify::summary(l);
        if (s.writes) st.forget_if([&](Value x) { return !x.nil() && simplify::changes(s, simplify::summary(x)); });
    }
    return st;
}

bool reads_one(Value v, std::span<const Value> names) {
    const simplify::EffectSummary& s = simplify::summary(v);
    if (!(s.reads & simplify::S_VARS)) return false;
    if (s.reads_any & simplify::S_VARS) return reads_any(v, names);
    if (!s.var_reads.nil())
        for (Value x : s.var_reads.args())
            if (std::find(names.begin(), names.end(), x) != names.end()) return true;
    return false;
}

namespace {

bool has_node(Value t, Value w) {
    if (t == w) return true;
    if (!(t.is_list() || (t.is_expr() && has(t.op(), LINE))) || !t.has_flags(F_LOOPCTL)) return false;
    check_stack();
    for (Value a : t.children())
        if (has_node(a, w)) return true;
    return false;
}

}  // namespace

bool read_elsewhere(Value t, Value w, Value name) {
    if (t == w) return false;
    if (!(t.is_list() || (t.is_expr() && has(t.op(), LINE))) || !has_node(t, w)) return reads_name(t, name);
    check_stack();
    for (Value a : t.children())
        if (read_elsewhere(a, w, name)) return true;
    return false;
}

bool read_outside(std::span<const Value> names, const SmallVec<Value, 32>& lines, usize i, const Around* up) {
    auto within_loop = [](const Around* o) {
        for (; o; o = o->up)
            if (o->loop()) return true;
        return false;
    };
    const bool again = within_loop(up);
    for (usize k = 0; again && k < i; ++k)
        if (reads_one(lines[k], names)) return true;
    for (const Around* o = up; o; o = o->up) {
        const SmallVec<Value, 32>& around = *o->lines;
        const bool more = within_loop(o->up);
        for (usize k = more ? 0 : o->at + 1; k < around.size(); ++k)
            if (k != o->at && reads_one(around[k], names)) return true;
        const Value l = around[o->at];
        if ((o->loop() || more) && reads_one(l[0], names)) return true;
        if (!o->loop() && more && reads_one(l[3 - o->part], names)) return true;
    }
    return false;
}

const alg::Facts& LoopWalk::alg_facts() {
    static const alg::Facts none;
    return none;
}

Value LoopWalk::trace(Value t, const alg::Facts& start, const Around* up) {
    if (!t.is_list() || !t.has_flags(F_LOOPCTL)) return t;
    check_stack();
    alg::Facts facts = start;
    SmallVec<Value, 32> lines(t.args());
    bool changed = false;
    for (usize i = 0; i < lines.size(); ++i) {
        poll();
        const Value l = lines[i];
        if (!l.is_expr()) continue;
        switch (l.op()) {
            case Op::IF:
            case Op::MERGED_IF: {
                const Around in_a{up, &lines, i, 1}, in_b{up, &lines, i, 2};
                const Value c = l[0], a = trace(l[1], facts.with(c, true), &in_a), b = trace(l[2], facts.with(c, false), &in_b);
                const Value r = mk_like(l, std::span<const Value>({c, a, b}));
                if (r != l) {
                    cx().pcs.inherit(r, l);
                    lines[i] = r;
                    changed = true;
                }
                const bool a_ends = simplify::ends(a), b_ends = simplify::ends(b);
                if (a_ends != b_ends) facts = facts.with(c, b_ends);
                facts = forget_line(facts, r);
                break;
            }
            case Op::WHILE: {
                const Around here{up, &lines, i, 1};
                const alg::Facts in = forget_line(facts, l);
                const Value b = trace(l[1], in.with(l[0], true), &here);
                if (b != l[1]) {
                    const Value w = mk(Op::WHILE, l[0], b, l[2], l[3]);
                    cx().pcs.inherit(w, l);
                    lines[i] = w;
                    changed = true;
                }
                if (loop(lines, i, facts, up)) {
                    changed = true;
                    i = (next_ == kSame ? i : next_) - 1;
                    next_ = kSame;
                    continue;
                }
                facts = in;
                break;
            }
            default: facts = forget_line(facts, l); break;
        }
    }
    return changed ? mk_trace(lines.span()) : t;
}

}  // namespace pan::loops::detail
