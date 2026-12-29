// (r12) The array a loop fills (array_fills.hpp).
//
// Proof. A turn that goes on to the next one ends at a CONTINUE of the loop.
// The line is one of the body's own (not in a branch), and no CONTINUE of the
// loop comes before it: each such turn ran it. Its place is a sum of the
// loop's variables, each moved by the same number at every CONTINUE and set by
// no other line, and of words the loop doesn't change; those moves add up to
// 32: at the turn t (from 0) the place is `start + 32 * t`. The loop left by
// its test had `count` turns, each of them ended by a CONTINUE.
#include "simplify/array_fills.hpp"

#include <optional>
#include <utility>

#include "algebra/construct.hpp"
#include "algebra/linear.hpp"
#include "core/budget.hpp"
#include "core/memo.hpp"
#include "loops/loops.hpp"
#include "simplify/effects.hpp"

namespace pan::simplify {

namespace {

class Turns {
public:
    explicit Turns(Value loop) : id_(loop[2]) {
        body(loop[1]);
        ok_ = ok_ && !steps_.empty();
    }
    // every CONTINUE of the loop sets n to n plus this number, no other line
    // of the body sets it (0: none sets it)
    std::optional<i64> moved(Value n) const {
        if (!ok_ || set_.contains(n)) return std::nullopt;
        std::optional<i64> r;
        for (Value sets : steps_) {
            i64 d = 0;
            for (Value x : sets.args())
                if (x.is(Op::SETVAR, 2) && x[0] == n) {
                    const Value by = alg::sub(x[1], n);
                    if (!by.is_int()) return std::nullopt;
                    // (a word: 2^256 - 1 is -1)
                    if (by.is_small()) d = by.small_val();
                    else if (const Value back = alg::sub(n, x[1]); back.is_small()) d = -back.small_val();
                    else return std::nullopt;
                }
            if (r && *r != d) return std::nullopt;
            r = d;
        }
        return r;
    }
    // v has a CONTINUE of the loop
    bool goes_on(Value v) const {
        if (!(v.is_list() || v.is_expr())) return false;
        check_stack();
        if (v.is(Op::CONTINUE) && v.size() > 0 && v[0] == id_) return true;
        if (v.is_list()) {
            for (Value l : v.args())
                if (goes_on(l)) return true;
            return false;
        }
        if (v.is(Op::IF, 3) || v.is(Op::MERGED_IF, 3)) return goes_on(v[1]) || goes_on(v[2]);
        if (v.is(Op::WHILE, 4)) return goes_on(v[1]);
        return false;
    }

private:
    void body(Value t) {
        if (!t.is_list()) return;
        check_stack();
        for (Value l : t.args()) {
            poll();
            if (l.is(Op::CONTINUE)) {
                if (l.size() < 2 || !l[1].is_list()) ok_ = false;
                else if (l[0] == id_) steps_.push_back(l[1]);
                else sets(l[1]);
            } else if (l.is(Op::IF, 3) || l.is(Op::MERGED_IF, 3)) {
                body(l[1]);
                body(l[2]);
            } else if (l.is(Op::WHILE, 4)) {
                sets(l[3]);
                body(l[1]);
            } else if (l.is(Op::LABEL) || l.is(Op::GOTO) || l.is(Op::LOOP_PATH)) {
                ok_ = false;
            } else {
                const EffectSummary& s = summary(l);
                if (s.writes_any & S_VARS) ok_ = false;
                if ((s.writes & S_VARS) && !s.var_writes.nil())
                    for (Value n : s.var_writes.args()) set_.add(n);
            }
        }
    }
    void sets(Value list) {
        if (!list.is_list()) return;
        for (Value x : list.args())
            if (x.is(Op::SETVAR, 2)) set_.add(x[0]);
    }

    Value id_;
    bool ok_ = true;
    std::vector<Value> steps_;  // (the setvars of its CONTINUEs)
    MemoSet<Value> set_;        // (the variables other lines of the body set)
};

}  // namespace

std::vector<ArrayFill> array_fills(Value loop) {
    std::vector<ArrayFill> out;
    if (!loop.is(Op::WHILE, 4) || !loop[1].is_list() || !loop[3].is_list()) return out;
    const Turns turns(loop);
    std::optional<loops::Induction> ind;
    for (Value l : loop[1].args()) {
        poll();
        if (turns.goes_on(l)) break;
        if (!(l.is(Op::SETMEM, 2) && l[0].is(Op::RANGE, 2) && l[0][1] == Value::small(32)) || l[0][0].is_int()) continue;
        // the place: a sum of the loop's variables and of words it doesn't change
        const alg::Linear p = alg::linear(l[0][0]);
        i64 by = 0;
        bool ok = true;
        std::vector<Value> parts{p.constant};
        for (const alg::LinTerm& t : p.terms) {
            Value at = t.term;
            if (at.is_name() && !at.is_name(NameKind::PARAM)) {
                const std::optional<i64> d = turns.moved(at);
                if (!d || !t.coeff.is_small() || t.coeff.small_val() > 64 || t.coeff.small_val() < -64 || *d > 4096 || *d < -4096) {
                    ok = false;
                    break;
                }
                by += t.coeff.small_val() * *d;
                for (Value x : loop[3].args())
                    if (x.is(Op::SETVAR, 2) && x[0] == t.term) at = x[1];
            } else {
                const EffectSummary& s = summary(at);
                if (s.reads_any || (s.reads & ~(S_CALLDATA | S_CTX | S_STORAGE)) || ((s.reads & S_STORAGE) && affects(loop, at))) {
                    ok = false;
                    break;
                }
            }
            parts.push_back(alg::mul(t.coeff, at));
        }
        if (!ok || by != 32) continue;
        if (!ind) {
            ind = loops::induction(loop);
            if (!ind || ind->trips.nil()) return out;
        }
        out.push_back(ArrayFill{alg::add(std::span<const Value>(parts)), ind->trips, l});
    }
    return out;
}

}  // namespace pan::simplify
