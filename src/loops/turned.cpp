// A loop whose test the code makes for the next iteration at the end of each
// (round 12, T20; DESIGN.md "Loops and whiles"): `for (i = 0; i < n; ++i)` over
// the elements of an array, its first test before the loop, the element loaded
// with the test,
//
//   if 0 >= n: X(0)                             i = 0
//   e = a[0]; i = 0                             while i < n:
//   while C(e):                                     e = a[i]
//       B                                ->         if not C(e): break
//       if i + 1 >= n: X(i + 1)                     B
//       e = a[i + 1]; i = i + 1; continue           i = i + 1; continue
//                                               if i >= n: X(i)
//
// - as the source tests it, at its head. In the final text alone (nothing reads
// what memory holds after it).
//
// The same runs. x the loop's variables, x' the values a CONTINUE goes on with:
//  - every way back to the head stands behind a test that is G(x'), one G for
//    all of them (Undone, checked by putting x' back), and where it doesn't
//    hold the code runs X(x'), one X for all; G reads nothing that is set
//    between the test and the head. G holds where the loop starts, by what the
//    path knows. So at every head G(x) holds, and testing it there instead of
//    before going back runs the same lines: a way back whose test fails goes
//    back, fails it at the head and runs X with the variables at x'. (A
//    variable that x' changes is read after the loop only by an X that ends the
//    run: a way out of B leaves them as they were.)
//  - a variable whose value at every head is F of the others - F(x') what each
//    way back gives it, F at the starts what it starts with, the element a[i] - is
//    set there, after the test: between the way back and the head nothing runs
//    but the test, so F reads the same state. So is a variable of the trace the
//    lines before the loop and those before each way back set to F, nothing
//    between them and the head reading it. One the loop's test alone reads is
//    read there as F.
//  - lines after the loop that only fail, which its own test alone gets to (`while
//    a[i]: ...; revert`), are that test's: a check in the body.
//  - the test before the loop, `if 0 >= n: X(0)`, where it is G's at the starts,
//    X's lines, and only variables are set after it, is the loop's first: it goes.
// `i != n`, i stepping by 1 from below n, is `i < n` (by induction over the
// heads: i <= n there, n itself where it ends).
#include "loops/loops.hpp"

#include <algorithm>

#include "algebra/compare.hpp"
#include "algebra/construct.hpp"
#include "algebra/facts.hpp"
#include "algebra/linear.hpp"
#include "core/budget.hpp"
#include "core/context.hpp"
#include "loops/internal.hpp"
#include "simplify/effects.hpp"
#include "simplify/simplify.hpp"

namespace pan::loops {

using namespace detail;

namespace {

Value small(i64 x) { return Value::small(x); }

bool in(std::span<const Value> xs, Value x) { return std::find(xs.begin(), xs.end(), x) != xs.end(); }

// nothing but reads, the same whenever they are made: no gas, no msize
bool steady(Value e) {
    const simplify::EffectSummary& s = simplify::summary(e);
    return s.pure() && !(s.reads & (simplify::S_GAS | simplify::S_MSIZE)) && !(s.reads_any & simplify::S_VARS);
}

bool same_value(Value a, Value b) { return a == b || simplify::simplify_exp(a) == simplify::simplify_exp(b); }

// a way back to the head: the test of the next iteration it stands behind
// (true where it goes back), the lines run where that fails, the variables
// set between the test and it, the values it goes on with
struct Way {
    Value test, exit, sets, next;
};

class TurnWalk final : public LoopWalk {
public:
    explicit TurnWalk(Value whole) : whole_(whole) {}

private:
    bool loop(SmallVec<Value, 32>& lines, usize i, const alg::Facts& facts, const Around*) override {
        const Value w = lines[i];
        if (!w[1].is_list() || !w[3].is_list() || !w[1].has_flags(F_LOOPCTL)) return false;
        const Value starts = w[3];
        SmallVec<Value, 8> names;
        setvar_names(starts, names);
        for (Value x : starts.args())
            if (!x.is(Op::SETVAR, 2) || reads_any(x[1], names.span()) || !steady(x[1])) return false;
        id_ = w[2];
        ways_.clear();
        const Value body = back(w[1], true);
        if (body.nil() || ways_.empty()) return false;
        // ---- G and X
        const Way& first = ways_[0];
        Undone undone(first.next);
        Value g = alg::to_bool(undone(first.test));
        const Value x = undone(first.exit);
        if (!steady(g) || !reads_any(g, names.span())) return false;
        for (Value n : read_names(g))
            if (!in(names.span(), n) && sets_name_in_body(w, n)) return false;
        for (const Way& k : ways_)
            if (!same_truth(at(g, names.span(), k.next), k.test) || at(x, names.span(), k.next) != k.exit) return false;
        if (alg::eval_bool(at(g, names.span(), starts), &facts) != Tri::True) return false;
        g = below(g, names.span(), starts, w, facts);
        // (X goes on after the loop: a variable the way back changes isn't read there)
        if (falls_through(x))
            for (Value n : names)
                if (steps(n) && read_elsewhere(whole_, w, n)) return false;
        // ---- the variables set at the head
        SmallVec<Value, 8> heads, gone;  // SETVARs; the loop's variables among them
        SmallVec<usize, 8> dead;         // the lines before the loop that set the others
        if (!carried(w, lines, i, names.span(), starts, heads, dead)) return false;
        for (Value n : names)
            if (const Value f = derived(n, names.span(), starts, w, gone.span()); !f.nil() && !reads_name(g, n) && !reads_name(x, n)) {
                heads.push_back(mk(Op::SETVAR, n, f));
                gone.push_back(n);
            }
        // ---- the loop
        Value c = w[0];
        const bool forever = c.is_true() || (c.is(Op::BOOL, 1) && c[0] == small(1)) || c == small(1);
        // (a test of a counter's end at the head already, after G's: the loop as
        // the code has it)
        if (!forever && counter(c, names.span())) return false;
        // (one the test alone reads: in it)
        if (!forever)
            for (usize k = heads.size(); k-- > 0;) {
                const Value n = heads[k][0];
                bool elsewhere = !reads_name(c, n) || reads_name(body, n) || read_elsewhere(whole_, w, n);
                for (Value h : heads) elsewhere = elsewhere || reads_name(h[1], n);
                if (elsewhere) continue;
                Subst s;
                s.add(n, heads[k][1]);
                c = s(c);
                for (usize j = k; j + 1 < heads.size(); ++j) heads[j] = heads[j + 1];
                heads.pop_back();
            }
        SmallVec<Value, 32> on(heads.span());
        const Value again = without(body, gone.span());
        if (forever) {
            on.append(again.args());
        } else {
            // (what comes after the loop only fails, got to by this test alone: a
            // check in the body, X after the loop)
            const Value after = mk_trace(lines.span().subspan(i + 1));
            const bool check = after.size() != 0 && fails(after) && !falls_through(again) && !falls_through(x);
            const Value t = mk(Op::IF, alg::iszero(c), check ? after : mk_trace(std::span<const Value>()), again);
            cx().pcs.inherit(t, w);
            on.push_back(t);
        }
        const Value head = mk(Op::IF, alg::iszero(g), x, mk_trace(on.span()));
        cx().pcs.inherit(head, w);
        SmallVec<Value, 8> kept;
        for (Value s : starts.args())
            if (!in(gone.span(), s[0])) kept.push_back(s);
        const Value turned = mk(Op::WHILE, mk(Op::BOOL, small(1)), mk_trace(std::span<const Value>(&head, 1)), id_, mk_list(kept.span()));
        cx().pcs.inherit(turned, w);
        SmallVec<Value, 32> out;
        headed(whole_, turned, out);
        if (out.empty()) return false;
        // ---- the lines around it
        SmallVec<Value, 32> r;
        const usize before = guard(lines, i, g, x, names.span(), starts, kept.span(), dead.span());
        for (usize k = 0; k < i; ++k)
            if (k != before && std::find(dead.begin(), dead.end(), k) == dead.end()) r.push_back(lines[k]);
        next_ = r.size();
        r.append(out.span());
        // (an X that ends the run: nothing after it)
        if (!simplify::ends(mk_trace(out.span())))
            for (usize k = i + 1; k < lines.size(); ++k) r.push_back(lines[k]);
        lines = r;
        return true;
    }

    // the names an expression reads
    static std::span<const Value> read_names(Value e) {
        const simplify::EffectSummary& s = simplify::summary(e);
        return s.var_reads.nil() ? std::span<const Value>() : s.var_reads.args();
    }
    // a way back gives the variable another value
    bool steps(Value n) const {
        for (const Way& k : ways_)
            if (const Value v = setvar_of(k.next, n); !v.nil() && v != n) return true;
        return false;
    }

    // variables set, then the way back
    bool plain(Value arm) const {
        if (!arm.is_list() || arm.size() == 0) return false;
        for (u32 k = 0; k + 1 < arm.size(); ++k)
            if (!arm[k].is(Op::SETVAR, 2) || !steady(arm[k][1])) return false;
        const Value l = arm[arm.size() - 1];
        return l.is(Op::CONTINUE, 2) && l[0] == id_ && l[1].is_list();
    }
    void way(Value test, Value exit, std::span<const Value> sets, Value cont) {
        ways_.push_back(Way{test, exit, mk_list(sets), cont[1]});
    }
    // The list with each way back alone, without the test it stood behind and
    // what was set between them (noted in ways_); last: the list's end is the
    // body's (a path that gets there leaves the loop). NIL: a way back stands
    // behind no such test.
    Value back(Value list, bool last) {
        check_stack();
        SmallVec<Value, 32> out;
        for (u32 k = 0; k < list.size(); ++k) {
            poll();
            const Value l = list[k];
            if (!has_jump_to(l, id_)) {
                out.push_back(l);
                continue;
            }
            if (l.is(Op::CONTINUE, 2)) {
                // the check before it, one of its branches a way out
                usize t = out.size();
                while (t > 0 && out[t - 1].is(Op::SETVAR, 2)) --t;
                if (t == 0 || !out[t - 1].is(Op::IF, 3) || !l[1].is_list()) return Value();
                const Value g = out[t - 1];
                const u32 x = g[2].size() == 0 && !falls_through(g[1]) ? 1 : g[1].size() == 0 && !falls_through(g[2]) ? 2 : 0;
                if (!x) return Value();
                for (usize j = t; j < out.size(); ++j)
                    if (!steady(out[j][1])) return Value();
                way(x == 1 ? alg::iszero(g[0]) : alg::to_bool(g[0]), g[x], out.span().subspan(t), l);
                SmallVec<Value, 32> r(out.span().subspan(0, t - 1));
                r.push_back(l);
                return mk_trace(r.span());
            }
            if (!l.is(Op::IF, 3)) return Value();
            // the test whose one branch goes back, the lines run where it fails
            for (u32 s = 1; s < 3; ++s) {
                const Value a = l[s], o = l[3 - s];
                if (!plain(a) || has_jump_to(o, id_)) continue;
                SmallVec<Value, 32> exit(o.args());
                if (falls_through(o)) {
                    for (u32 j = k + 1; j < list.size(); ++j) exit.push_back(list[j]);
                    const Value e = mk_trace(exit.span());
                    if (has_jump_to(e, id_) || (falls_through(e) && !last)) continue;
                }
                way(s == 1 ? alg::to_bool(l[0]) : alg::iszero(l[0]), mk_trace(exit.span()), a.args().subspan(0, a.size() - 1), a[a.size() - 1]);
                out.push_back(a[a.size() - 1]);
                return mk_trace(out.span());
            }
            Value arm[2];
            for (u32 s = 0; s < 2; ++s) {
                arm[s] = has_jump_to(l[s + 1], id_) ? back(l[s + 1], last && k + 1 == list.size()) : l[s + 1];
                if (arm[s].nil()) return Value();
            }
            const Value r = mk(Op::IF, l[0], arm[0], arm[1]);
            cx().pcs.inherit(r, l);
            out.push_back(r);
        }
        return mk_trace(out.span());
    }

    // c compares a variable that each way back steps by a constant with what
    // reads none of the loop's
    bool counter(Value c, std::span<const Value> names) const {
        while (c.is(Op::ISZERO, 1) || c.is(Op::BOOL, 1)) c = c[0];
        if (!c.is_expr() || c.size() != 2) return false;
        switch (c.op()) {
            case Op::LT: case Op::GT: case Op::LE: case Op::GE:
            case Op::SLT: case Op::SGT: case Op::SLE: case Op::SGE:
            case Op::EQ: break;
            default: return false;
        }
        for (u32 s = 0; s < 2; ++s) {
            if (!in(names, c[s]) || reads_any(c[1 - s], names)) continue;
            bool by = true;
            for (const Way& k : ways_) {
                const Value to = setvar_of(k.next, c[s]);
                by = by && !to.nil() && alg::const_diff(to, c[s]);
            }
            if (by) return true;
        }
        return false;
    }

    // G `v != n` or `v < n` with v stepping by 1 from below n, n nothing the
    // loop changes: `v < n`
    Value below(Value g, std::span<const Value> names, Value starts, Value w, const alg::Facts& facts) const {
        Value e = g;
        bool holds = true;
        while (e.is(Op::ISZERO, 1) || e.is(Op::BOOL, 1)) {
            holds ^= e.is(Op::ISZERO, 1);
            e = e[0];
        }
        if (!e.is(Op::EQ, 2) || holds) return g;
        for (u32 s = 0; s < 2; ++s) {
            const Value v = e[s], n = e[1 - s];
            if (!in(names, v) || reads_any(n, names) || simplify::affects(w, n)) continue;
            for (const Way& k : ways_)
                if (const Value to = setvar_of(k.next, v); to.nil() || alg::const_diff(to, v) != small(1)) return g;
            const Value lt = alg::cmp(Op::LT, v, n);
            if (alg::eval_bool(at(lt, names, starts), &facts) == Tri::True) return lt;
        }
        return g;
    }

    // The variables of the trace set between each test and its way back, as
    // lines at the head, in their order: each the F the lines before the loop
    // set it to as well (in dead: those lines). False where one isn't.
    bool carried(Value w, const SmallVec<Value, 32>& lines, usize i, std::span<const Value> names, Value starts, SmallVec<Value, 8>& heads,
                 SmallVec<usize, 8>& dead) const {
        const Value sets = ways_[0].sets;
        for (const Way& k : ways_)
            if (k.sets.size() != sets.size()) return false;
        SmallVec<Value, 8> ns;
        for (Value l : sets.args()) {
            if (!l[0].is_name(NameKind::TMP) || in(ns.span(), l[0])) return false;
            ns.push_back(l[0]);
        }
        Undone undone(ways_[0].next);
        for (u32 j = 0; j < sets.size(); ++j) {
            const Value n = sets[j][0], f = undone(sets[j][1]);
            if (!steady(f)) return false;
            for (Value v : read_names(f)) {
                // (one of these set before it, or nothing an iteration sets)
                const auto it = std::find(ns.begin(), ns.end(), v);
                if (it != ns.end() ? usize(it - ns.begin()) >= j : !in(names, v) && sets_name_in_body(w, v)) return false;
            }
            for (const Way& k : ways_) {
                if (k.sets[j][0] != n || !same_value(at(f, names, k.next), k.sets[j][1])) return false;
                if (reads_name(k.test, n) || reads_name(k.exit, n)) return false;
            }
            // the line before the loop that sets it
            usize b = i;
            bool found = false;
            for (; b-- > 0 && !found;) {
                if (lines[b].is(Op::SETVAR, 2) && lines[b][0] == n) {
                    found = true;
                    break;
                }
                if (!lines[b].is(Op::SETVAR, 2) || reads_name(lines[b], n)) return false;
            }
            if (!found || reads_name(starts, n) || !same_value(at(f, names, starts), lines[b][1])) return false;
            for (usize k = b + 1; k < i; ++k)
                if (simplify::affects(lines[k], lines[b][1])) return false;
            heads.push_back(mk(Op::SETVAR, n, f));
            dead.push_back(b);
        }
        return true;
    }

    // F where the loop's variable n is F of the others at every head: NIL
    // where it isn't known to be
    Value derived(Value n, std::span<const Value> names, Value starts, Value w, std::span<const Value> gone) const {
        const Value next = setvar_of(ways_[0].next, n);
        if (next.nil() || next == n || next.is_int() || alg::const_diff(next, n)) return Value();
        SmallVec<Value, 8> others;
        const Value given = ways_[0].next;
        for (Value l : given.args())
            if (l[0] != n) others.push_back(l);
        const Value f = Undone(mk_list(others.span()))(next);
        if (!steady(f) || !reads_any(f, names) || f.is_name()) return Value();
        for (Value v : read_names(f))
            if (v == n || in(gone, v) || (!in(names, v) && sets_name_in_body(w, v))) return Value();
        for (const Way& k : ways_)
            if (const Value v = setvar_of(k.next, n); v.nil() || !same_value(at(f, names, k.next), v)) return Value();
        return same_value(at(f, names, starts), setvar_of(starts, n)) ? f : Value();
    }

    // the lines without the variables `gone` in what each way back gives
    Value without(Value v, std::span<const Value> gone) const {
        if (gone.empty() || !has_jump_to(v, id_)) return v;
        check_stack();
        SmallVec<Value, 32> out;
        for (Value l : v.args()) {
            Value r = l;
            if (l.is(Op::CONTINUE, 2) && l[0] == id_) {
                SmallVec<Value, 8> kept;
                const Value given = l[1];
                for (Value s : given.args())
                    if (!in(gone, s[0])) kept.push_back(s);
                r = mk(Op::CONTINUE, id_, mk_list(kept.span()));
            } else if (l.is(Op::IF, 3) && has_jump_to(l, id_)) {
                r = mk(Op::IF, l[0], without(l[1], gone), without(l[2], gone));
            }
            if (r != l) cx().pcs.inherit(r, l);
            out.push_back(r);
        }
        return mk_trace(out.span());
    }

    // e reads memory at a place that isn't a number: one a run that fails the
    // first test may not pay for
    static bool dear(Value e) {
        if (!e.has_flags(F_MEM)) return false;
        const simplify::EffectSummary& s = simplify::summary(e);
        if ((s.reads_any & simplify::S_MEM) || s.mem_reads.nil()) return true;
        for (Value r : s.mem_reads.args())
            if (!r.is(Op::RANGE, 2) || !r[0].is_small() || !r[1].is_small()) return true;
        return false;
    }
    // the line before the loop that is its first test: `if not G(starts):
    // X(starts)`, variables alone set between them, none by a read that this
    // test guards (kept: the values the loop starts with still) (i: none)
    static usize guard(const SmallVec<Value, 32>& lines, usize i, Value g, Value x, std::span<const Value> names, Value starts,
                       std::span<const Value> kept, std::span<const usize> dead) {
        SmallVec<Value, 8> set;
        for (Value s : kept)
            if (dear(s[1])) return i;
        for (usize k = i; k-- > 0;) {
            const Value l = lines[k];
            if (l.is(Op::SETVAR, 2)) {
                if (std::find(dead.begin(), dead.end(), k) != dead.end()) continue;
                if (!steady(l[1]) || dear(l[1])) return i;
                set.push_back(l[0]);
                continue;
            }
            if (!l.is(Op::IF, 3) || x.size() == 0) return i;
            const Value none = at(alg::iszero(g), names, starts), lines_x = at(x, names, starts);
            if (reads_any(none, set.span()) || reads_any(lines_x, set.span())) return i;
            const bool a = l[2].size() == 0 && l[1] == lines_x && same_truth(l[0], none);
            const bool b = l[1].size() == 0 && l[2] == lines_x && same_truth(alg::iszero(l[0]), none);
            return a || b ? k : i;
        }
        return i;
    }

    Value whole_, id_;
    std::vector<Way> ways_;
};

}  // namespace

Value turned_back(Value trace) {
    if (!trace.is_list() || !trace.has_flags(F_LOOPCTL)) return trace;
    return TurnWalk(trace).trace(trace);
}

}  // namespace pan::loops
