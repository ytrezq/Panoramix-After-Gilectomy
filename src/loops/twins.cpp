// The variables of a loop that hold the same value at every head (round 12,
// T20): one of them - `u = 0; w = 0; while ...: ... u = u + 1; w = w + 1`, a
// counter that the code keeps twice, the length of what it wrote and the place
// of the next one. In the final text alone.
//
// Two variables that start with one value and go on, on every way back to the
// head, with values that are the same once the two are taken for one are equal at
// every head (by induction over the heads), so wherever they are read: only the
// loop sets them. The classes of equal ones are found from the starts, split
// while a way back gives two members different values.
#include "loops/loops.hpp"

#include <algorithm>
#include <vector>

#include "algebra/construct.hpp"
#include "core/budget.hpp"
#include "core/context.hpp"
#include "core/memo.hpp"
#include "loops/internal.hpp"
#include "simplify/effects.hpp"

namespace pan::loops {

using namespace detail;

namespace {

bool in(std::span<const Value> xs, Value x) { return std::find(xs.begin(), xs.end(), x) != xs.end(); }

class Twins {
public:
    explicit Twins(Value trace) : whole_(trace) { loops(trace); }
    bool none() const { return gone_.empty(); }
    Value run() { return ren_(without(whole_)); }

private:
    void loops(Value t) {
        if (!(t.is_list() || (t.is_expr() && has(t.op(), LINE))) || !t.has_flags(F_LOOPCTL) || !seen_.add(t)) return;
        check_stack();
        poll();
        if (t.is(Op::WHILE, 4)) equal_in(t);
        for (Value a : t.children()) loops(a);
    }
    void continues(Value v, Value id, SmallVec<Value, 8>& out) const {
        if (v.is(Op::CONTINUE, 2)) {
            if (v[0] == id && !in(out.span(), v)) out.push_back(v);
            return;
        }
        if (!(v.is_list() || (v.is_expr() && has(v.op(), LINE))) || !has_jump_to(v, id)) return;
        check_stack();
        for (Value a : v.children()) continues(a, id, out);
    }
    // the lines of the trace that set the name: the loop's own setvars, its
    // CONTINUEs' (n, counted to 2: each node once)
    void setters(Value t, Value name, MemoSet<Value>& seen, u32& n) const {
        if (n > 1 || !(t.is_list() || (t.is_expr() && has(t.op(), LINE))) || !seen.add(t)) return;
        check_stack();
        if (!sets_name(t, name)) return;
        if (t.is(Op::WHILE, 4)) {
            if (!setvar_of(t[3], name).nil()) ++n;
            setters(t[1], name, seen, n);
            return;
        }
        if (t.is(Op::CONTINUE, 2)) return;  // (its loop's: counted there)
        if (!t.is_list() && !t.is(Op::IF, 3) && !t.is(Op::MERGED_IF, 3)) {
            n += 2;
            return;
        }
        for (Value a : t.children()) setters(a, name, seen, n);
    }

    void equal_in(Value w) {
        const Value starts = w[3];
        if (!starts.is_list() || starts.size() < 2) return;
        SmallVec<Value, 8> names, ways;
        setvar_names(starts, names);
        for (Value x : starts.args())
            if (!x.is(Op::SETVAR, 2) || reads_any(x[1], names.span())) return;
        continues(w[1], w[2], ways);
        if (ways.empty()) return;
        // the class of each: the index of its first member
        const usize n = names.size();
        SmallVec<usize, 8> of;
        for (usize i = 0; i < n; ++i) {
            usize k = 0;
            while (k < i && starts[u32(k)][1] != starts[u32(i)][1]) ++k;
            of.push_back(k);
        }
        for (bool split = true; split;) {
            split = false;
            bool any = false;
            Subst one;
            for (usize i = 0; i < n; ++i)
                if (of[i] != i) one.add(names[i], names[of[i]]), any = true;
            if (!any) return;
            auto next = [&](Value way, usize i) {
                const Value v = setvar_of(way[1], names[i]);
                return one(v.nil() ? names[i] : v);
            };
            SmallVec<usize, 8> now;
            for (usize i = 0; i < n; ++i) {
                usize k = of[i];
                for (; k < i; ++k) {
                    if (of[k] != of[i] || now[k] != k) continue;
                    bool same = true;
                    for (Value way : ways) same = same && next(way, i) == next(way, k);
                    if (same) break;
                }
                now.push_back(k);
                split = split || k != of[i];
            }
            of = now;
        }
        for (usize i = 0; i < n; ++i) {
            if (of[i] == i || in(gone_.span(), names[i])) continue;
            // (set by this loop alone, both)
            bool own = true;
            for (Value x : {names[i], names[of[i]]}) {
                u32 k = 0;
                MemoSet<Value> seen;
                setters(whole_, x, seen, k);
                own = own && k == 1;
            }
            if (!own) continue;
            gone_.push_back(names[i]);
            ren_.add(names[i], names[of[i]]);
        }
    }

    Value kept(Value setvars) const {
        SmallVec<Value, 8> r;
        for (Value x : setvars.args())
            if (!in(gone_.span(), x[0])) r.push_back(x);
        return r.size() == setvars.size() ? setvars : mk_list(r.span());
    }
    Value without(Value t) {
        if (!t.is_list() || !t.has_flags(F_LOOPCTL)) return t;
        if (const Value* r = memo_.find(t)) return *r;
        check_stack();
        SmallVec<Value, 32> out;
        for (Value l : t.args()) {
            Value r = l;
            if (l.is(Op::CONTINUE, 2)) r = mk(Op::CONTINUE, l[0], kept(l[1]));
            else if (l.is(Op::WHILE, 4)) r = mk(Op::WHILE, l[0], without(l[1]), l[2], kept(l[3]));
            else if (l.is(Op::IF, 3) || l.is(Op::MERGED_IF, 3)) r = mk_like(l, std::span<const Value>({l[0], without(l[1]), without(l[2])}));
            if (r != l) cx().pcs.inherit(r, l);
            out.push_back(r);
        }
        const Value r = mk_trace(out.span());
        memo_.put(t, r);
        return r;
    }

    Value whole_;
    MemoSet<Value> seen_;
    SmallVec<Value, 16> gone_;
    Renamer ren_;
    Memo<Value, Value> memo_;
};

}  // namespace

Value equal_variables(Value trace) {
    if (!trace.is_list() || !trace.has_flags(F_LOOPCTL)) return trace;
    Twins t(trace);
    return t.none() ? trace : t.run();
}

}  // namespace pan::loops
