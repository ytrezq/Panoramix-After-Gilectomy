// Loops of a small number of trips, run through (round 12, T19): the
// iterations one after the other in the loop's place - exact, the same
// statements in the same order, the loop's test (decided at each) left out.
//
// The number of trips: the induction's (a counter stepping by a constant to
// its bound, their difference a number), or the test evaluated - every
// variable it depends on starts at a number and gets, at each CONTINUE, the
// same value made of such variables (`n = n / 2` from 2: one trip).
//
// One trip (run_through, `once`): always - a loop the code runs once is a
// block of it. Its CONTINUEs, wherever they are, give the variables their
// values and go on after the loop, as a path that falls off the body does.
//
// A few trips: what comes out is longer where the memory they write stays as
// it is, much shorter where it gets known (the encoding of a two-element
// array: its words, then the call's arguments): both forms are the code's, so
// the simplifier makes both and keeps the shorter (simplify.cpp,
// Driver::unrolled). Here: loops whose iterations printed one after the
// other are no more lines than the loop, each iteration the same way (no
// break), no call, log or read of the gas in it (a numbered result is one
// line's). The variables the body itself sets get names of their own in each
// iteration but the last (whose values what follows reads).
#include "loops/loops.hpp"

#include <algorithm>
#include <optional>
#include <vector>

#include "algebra/construct.hpp"
#include "algebra/eval.hpp"
#include "core/budget.hpp"
#include "core/context.hpp"
#include "core/memo.hpp"
#include "loops/internal.hpp"
#include "simplify/effects.hpp"
#include "simplify/internal.hpp"

namespace pan::loops {

using namespace detail;

namespace {

bool in(std::span<const Value> xs, Value x) { return std::find(xs.begin(), xs.end(), x) != xs.end(); }

// the CONTINUEs of the loop `id` in v (lines, any depth but a nested loop's:
// `nested` true where one is there)
void continues(Value v, Value id, SmallVec<Value, 8>& out, bool& nested) {
    if (!has_jump_to(v, id)) return;
    check_stack();
    for (Value l : v.args()) {
        if (l.is(Op::CONTINUE, 2) && l[0] == id) {
            if (!in(out, l)) out.push_back(l);
        } else if (l.is(Op::WHILE)) {
            nested |= has_jump_to(l, id);
        } else if (l.is_expr()) {
            for (Value a : l.args())
                if (a.is_list()) continues(a, id, out, nested);
        }
    }
}

// how often the loop runs its body, at most `most` - its test evaluated,
// iteration by iteration; nullopt when it isn't made of numbers
std::optional<i64> evaluated_trips(Value w, std::span<const Value> conts, i64 most) {
    const Value sv = w[3];
    SmallVec<Value, 8> need, names;
    setvar_names(sv, names);
    // the variables the test depends on, through their steps
    for (Value v : names)
        if (reads_name(w[0], v)) need.push_back(v);
    if (need.empty() || conts.empty()) return std::nullopt;
    SmallVec<Value, 8> now, step;
    for (usize i = 0; i < need.size(); ++i) {
        const Value v = need[i], s = setvar_of(sv, v);
        if (s.nil() || !s.is_int() || sets_name_in_body(w, v)) return std::nullopt;
        Value next;
        for (Value c : conts) {
            const Value e = setvar_of(c[1], v), x = e.nil() ? v : e;
            if (!next.nil() && next != x) return std::nullopt;
            next = x;
        }
        for (Value u : names)
            if (reads_name(next, u) && !in(need, u)) need.push_back(u);
        now.push_back(s);
        step.push_back(next);
    }
    for (i64 k = 0; k <= most; ++k) {
        Subst s;
        for (usize i = 0; i < need.size(); ++i) s.add(need[i], now[i]);
        const auto c = alg::eval_const(s(w[0]));
        if (!c) return std::nullopt;
        if (c->is_zero()) return k;
        SmallVec<Value, 8> next;
        for (usize i = 0; i < need.size(); ++i) {
            const auto x = alg::eval_const(s(step[i]));
            if (!x) return std::nullopt;
            next.push_back(x->to_value());
        }
        now = next;
    }
    return std::nullopt;
}

// the lines the body prints, but the loop's own steps; past `cap`, more
u32 printed(Value lines, u32 cap) {
    if (!lines.is_list()) return 0;
    check_stack();
    u32 n = 0;
    for (Value l : lines.args()) {
        if (n > cap) return n;
        if (l.is(Op::CONTINUE)) continue;
        ++n;
        if (l.is(Op::IF, 3) || l.is(Op::MERGED_IF, 3)) {
            const u32 a = printed(l[1], cap), b = printed(l[2], cap);
            n += a + b + (a && b ? 1 : 0);
        } else if (l.is(Op::WHILE, 4)) {
            n += printed(l[1], cap) + 1 + 2 * u32(l[3].size());
        }
    }
    return n;
}

// One iteration: list's lines from `from` on with each CONTINUE of `id` its
// values given (all at once: in an order that does), every path through it -
// one that falls off the body's end too - to the end of `out`. False where a
// path would have to be printed twice, or the values can't be given in order.
bool iteration(Value list, u32 from, Value id, SmallVec<Value, 32>& out) {
    check_stack();
    for (u32 i = from; i < list.size(); ++i) {
        const Value l = list[i];
        if (!has_jump_to(l, id)) {
            out.push_back(l);
            continue;
        }
        if (l.is(Op::CONTINUE, 2)) {
            SmallVec<Value, 8> next;
            if (!one_by_one(l[1], next)) return false;
            for (Value x : next) {
                cx().pcs.inherit(x, l);
                out.push_back(x);
            }
            return true;
        }
        if (!l.is(Op::IF, 3)) return false;
        // (what follows the if goes with the branch that goes on to it)
        const bool more = i + 1 < list.size();
        const bool a = falls_through(l[1]), b = falls_through(l[2]);
        if (more && a && b) return false;
        SmallVec<Value, 32> arm[2];
        for (int k = 0; k < 2; ++k) {
            Value lines = l[u32(k + 1)];
            if (more && (k == 0 ? a : b)) {
                SmallVec<Value, 32> all(lines.args());
                for (u32 j = i + 1; j < list.size(); ++j) all.push_back(list[j]);
                lines = mk_trace(all.span());
            }
            if (!iteration(lines, 0, id, arm[k])) return false;
        }
        const Value r = mk(Op::IF, l[0], mk_trace(arm[0].span()), mk_trace(arm[1].span()));
        cx().pcs.inherit(r, l);
        out.push_back(r);
        return true;
    }
    return true;
}

// the loop's starts as lines: all at once is one by one (none reads a
// variable of the loop, each set once)
bool starts(Value w, SmallVec<Value, 32>& out) {
    SmallVec<Value, 8> names;
    const Value sv = w[3];
    for (Value x : sv.args()) {
        if (!x.is(Op::SETVAR, 2) || in(names, x[0])) return false;
        names.push_back(x[0]);
    }
    for (Value x : sv.args())
        if (reads_any(x[1], names.span())) return false;
    for (Value x : sv.args()) {
        cx().pcs.inherit(x, w);
        out.push_back(x);
    }
    return true;
}

// ---- the names of the copies ----------------------------------------------------------------

void ids_of(Value v, std::vector<u32>& tmps, u32& loop, u32& loop_id, MemoSet<Value>& seen) {
    if (v.is_name(NameKind::TMP)) {
        tmps.push_back(v.name_id());
        return;
    }
    if (v.is_name(NameKind::LOOP)) {
        loop = std::max(loop, v.name_id());
        return;
    }
    if (v.is_name(NameKind::LOOP_ID)) {
        loop_id = std::max(loop_id, v.name_id());
        return;
    }
    if (!(v.is_expr() || v.is_list()) || !(v.has_flags(F_VAR) || v.has_flags(F_LOOPCTL)) || !seen.add(v)) return;
    check_stack();
    for (Value a : v.args()) ids_of(a, tmps, loop, loop_id, seen);
}

// The names an iteration sets: those its lines set (a nested loop's
// variables too), but one a line may read before the iteration sets it (the
// value of the iteration before: `stale`)
struct Sets {
    SmallVec<Value, 16> set, stale;

    void reads(Value e, std::span<const Value> have) {
        const simplify::EffectSummary& s = simplify::summary(e);
        if (!(s.reads & simplify::S_VARS)) return;
        if ((s.reads_any & simplify::S_VARS) || s.var_reads.nil()) {
            all_stale = true;
            return;
        }
        for (Value x : s.var_reads.args())
            if (!in(have, x) && !in(stale, x)) stale.push_back(x);
    }
    void note(Value x, SmallVec<Value, 16>& have) {
        if (!in(set, x)) set.push_back(x);
        if (!in(have, x)) have.push_back(x);
    }
    // the lines in order; have: what is surely set before each
    void walk(Value list, SmallVec<Value, 16>& have) {
        if (!list.is_list()) return;
        check_stack();
        for (Value l : list.args()) {
            poll();
            if (l.is(Op::SETVAR, 2)) {
                reads(l[1], have);
                note(l[0], have);
            } else if (l.is(Op::IF, 3)) {
                reads(l[0], have);
                SmallVec<Value, 16> a = have, b = have;
                walk(l[1], a);
                walk(l[2], b);
                SmallVec<Value, 16> both;
                const bool fa = falls_through(l[1]), fb = falls_through(l[2]);
                for (Value x : a)
                    if (!fb || in(b, x)) both.push_back(x);
                if (!fa) both = b;
                have = both;
            } else if (l.is(Op::WHILE, 4)) {
                const Value sv = l[3];
                for (Value x : sv.args())
                    if (x.is(Op::SETVAR, 2)) reads(x[1], have);
                for (Value x : sv.args())
                    if (x.is(Op::SETVAR, 2)) note(x[0], have);
                reads(l[0], have);
                SmallVec<Value, 16> body = have;
                walk(l[1], body);
                loops.push_back(l[2]);
            } else {
                reads(l, have);
            }
        }
    }
    SmallVec<Value, 8> loops;
    bool all_stale = false;
};

}  // namespace

CopyNames::CopyNames(Value trace) : trace_(trace) {}

void CopyNames::learn() {
    if (known_) return;
    known_ = true;
    MemoSet<Value> seen;
    ids_of(trace_, used_, loop_, loop_id_, seen);
    const simplify::RunFlags& f = simplify::run_flags();
    if (f.entry_lines.is_list()) ids_of(f.entry_lines, used_, loop_, loop_id_, seen);
    used_.insert(used_.end(), f.installed_tmps.begin(), f.installed_tmps.end());
    std::sort(used_.begin(), used_.end());
    used_.erase(std::unique(used_.begin(), used_.end()), used_.end());
}

Value CopyNames::make(Value like) {
    learn();
    switch (like.name_kind()) {
        case NameKind::TMP:
            while (std::binary_search(used_.begin(), used_.end(), next_)) ++next_;
            return Value::name(NameKind::TMP, next_++);
        case NameKind::LOOP: return Value::name(NameKind::LOOP, ++loop_);
        case NameKind::LOOP_ID: return Value::name(NameKind::LOOP_ID, ++loop_id_);
        default: return Value();
    }
}

bool detail::sets_name_in_body(Value w, Value name) {
    // (its CONTINUEs' setvars give the next iteration's value: not the body's)
    SmallVec<Value, 64> todo{w[1]};
    MemoSet<Value> seen;
    while (!todo.empty()) {
        poll();
        const Value x = todo.back();
        todo.pop_back();
        if (!(x.is_list() || (x.is_expr() && has(x.op(), LINE))) || !seen.add(x)) continue;
        if (x.is(Op::CONTINUE, 2) && x[0] == w[2]) continue;
        if (x.is(Op::SETVAR, 2) && x[0] == name) return true;
        if (x.is(Op::PRECOMPILED, 4) && x[1] == name) return true;
        if (x.is(Op::INTERNAL, 3) && reads_name(mk_list(std::span<const Value>({x[2]})), name)) return true;
        for (Value a : x.children()) todo.push_back(a);
    }
    return false;
}

bool detail::run_through(Value w, const alg::Facts* facts, CopyNames& names, bool few, SmallVec<Value, 32>& out) {
    out.clear();
    if (!w.is(Op::WHILE, 4) || !w[1].is_list() || !w[3].is_list()) return false;
    const Value body = w[1], id = w[2];
    // (the test left out: it must do nothing)
    if (!simplify::summary(w[0]).pure() || w[0].has_flags(F_MSIZE)) return false;
    const LoopSummary& s = summary(w);
    if (s.breaks_id) return false;
    SmallVec<Value, 8> conts;
    bool nested = false;
    continues(body, id, conts, nested);
    if (nested || conts.empty()) return false;
    std::optional<i64> trips;
    if (const auto ind = induction_at(w, alg::Top::Word, facts, nullptr); ind && ind->trips.is_small() && ind->trips.small_val() >= 0)
        trips = ind->trips.small_val();
    if (!trips) trips = evaluated_trips(w, conts.span(), kMostTrips);
    if (!trips || *trips > (few ? kMostTrips : 1)) return false;
    const i64 n = *trips;
    if (!starts(w, out)) return false;
    if (n == 0) return true;
    SmallVec<Value, 32> once;
    if (!iteration(body, 0, id, once)) return false;
    if (n == 1) {
        out.append(once.span());
        return true;
    }
    // each iteration goes on to the next one, whatever its path
    if (s.breaks || s.continues_outer) return false;
    const simplify::EffectSummary& e = simplify::summary(body);
    if ((e.reads & simplify::S_GAS) || (e.writes & (simplify::S_LOG | simplify::S_CALLRES | simplify::S_ACCOUNT)) ||
        (e.control & (simplify::C_UNDEFINED | simplify::C_CALLS_OUT | simplify::C_LEAVES | simplify::C_HALTS)))
        return false;
    const u32 vars = u32(w[3].size()), cap = 64;
    const u32 lines = printed(body, cap);
    if (u32(n) * lines > lines + 2 + 2 * vars) return false;
    Sets sets;
    {
        SmallVec<Value, 16> have;
        const Value sv = w[3];
        for (Value x : sv.args()) have.push_back(x[0]);
        sets.walk(body, have);
    }
    SmallVec<Value, 8> own;
    setvar_names(w[3], own);
    const Value iter = mk_trace(once.span());
    for (i64 k = 0; k < n; ++k) {
        if (k + 1 == n || sets.set.empty()) {
            out.append(iter.args());
            continue;
        }
        Renamer ren;
        if (!sets.all_stale)
            for (Value x : sets.set)
                if (!in(own, x) && !in(sets.stale, x)) {
                    const Value y = names.make(x);
                    if (!y.nil()) ren.add(x, y);
                }
        // (a nested loop: its id too, where every line that names it has a
        // variable for the renamer to come by; else left the same)
        for (Value l : sets.loops) ren.add(l, names.make(l));
        const Value copy = ren.empty() ? iter : ren(iter);
        for (Value x : copy.args()) out.push_back(x);
    }
    return true;
}

}  // namespace pan::loops
