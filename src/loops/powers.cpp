// Powers by squaring (round 12, T23; DESIGN.md "Loops and whiles"): a loop
// that squares its base and halves its exponent, multiplying what it
// gathers by the base where the exponent is odd,
//
//   WHILE(n > 1, { checks of b; n odd: a' = a b, n even: a' = a;
//                  CONTINUE(b = b b, a = a', n = n >> 1) }, {b = B, a = A, n = E})
//
// is a power, read as one where it is left: the recurrence read off the
// body whatever its shape (its paths run symbolically), not the text of a
// compiler.
//
// The proof. At every head, mod 2^256, a b^n = A B^E: at the start; and an
// iteration keeps it, n = 2 m: a (b b)^m, n = 2 m + 1: (a b) (b b)^m. The
// loop halves n, so it ends: left at n = 1 (`while n > 1`, E at least 1), a b
// is A B^E; at n = 0 (`while n`), a is. That is the product's value, always.
//
// What its checks do is a function of one word where the other is a number:
//
//  - B and A numbers: iteration k (from 0) starts with b = B^(2^k) mod
//    2^256, a number whatever E, and runs where E has the bits for it: E >=
//    2^(k+1) (`n > 1`), E >= 2^k (`n`). A check reads b alone: the first k
//    where one fails (computed, square after square) says the loop fails
//    exactly where E is at least 2^(k+1), 2^k. Below, it is left with b =
//    B^(2^k) and a = A B^(E mod 2^k), k the last bit of E (`n > 1`): numbers
//    for each E, and a test of a and b after the loop (`a > M / b`: the
//    product past M) has a truth for each E of the finitely many that leave
//    the loop - all of them computed; where they are false up to a number
//    and true from it on, the test is `E >= that number`. (10 ** e checked:
//    the loop fails from e = 128 on, the test after it from 78 on; where the
//    path knows e >= 78, both always.)
//  - E a number, A = 1, B at least 1 (the path's facts): the iterations are
//    counted, b = B^(2^k) in the k-th, and a check of the square against a
//    number M (b > M / b, b b / b != b, b > c) fails exactly where B^(2^(k+1)) >
//    M as integers, nothing having wrapped before it (each check before it
//    passed with M < 2^256, a <= b all along): where B is more than the root of
//    M; the test after the loop, a b > M, where B is more than M's E-th root.
//
// The lines after the loop then read E (or B): the product as the power,
// the tests as the bounds above; the loop's own failure is the test before
// them, once where the test after the loop has the same lines. Not where
// anything reads a, b or n otherwise after the loop, nor where the loop's
// body does anything else.
#include "loops/loops.hpp"

#include <algorithm>
#include <bit>
#include <optional>
#include <vector>

#include "algebra/compare.hpp"
#include "algebra/construct.hpp"
#include "algebra/eval.hpp"
#include "algebra/facts.hpp"
#include "algebra/ranges.hpp"
#include "core/budget.hpp"
#include "core/context.hpp"
#include "core/evmint.hpp"
#include "core/memo.hpp"
#include "loops/internal.hpp"
#include "simplify/effects.hpp"

namespace pan::loops {

using namespace detail;

namespace {

Value small(i64 x) { return Value::small(x); }

bool in(std::span<const Value> xs, Value x) { return std::find(xs.begin(), xs.end(), x) != xs.end(); }

// v reads nothing but variables, these alone
bool reads_only(Value v, std::span<const Value> names) {
    const simplify::EffectSummary& s = simplify::summary(v);
    if (!s.pure() || (s.reads & ~simplify::S_VARS) || (s.reads_any & simplify::S_VARS)) return false;
    if (!s.var_reads.nil())
        for (Value x : s.var_reads.args())
            if (!in(names, x)) return false;
    return true;
}

// ---- the recurrence ---------------------------------------------------------------------

struct Squaring {
    Value b, a, n;             // the loop's variables: the base, what it gathers, the exponent
    Value b0, a0, n0;          // where they start
    bool to_one = false;       // it goes on while n > 1 (false: while n isn't 0)
    SmallVec<Value, 4> checks;  // an iteration fails where one of these holds (of b alone, as it starts)
    Value out;                 // what a failing check runs (NIL: no check)
    SmallVec<Value, 8> names;  // b, a, n and what the body sets
};

class BodyReader {
public:
    explicit BodyReader(Value w) : w_(w) {}

    std::optional<Squaring> read() {
        if (!w_.is(Op::WHILE, 4) || !w_[1].is_list() || !w_[3].is_list() || w_[3].size() != 3) return std::nullopt;
        const Value sv = w_[3];
        for (Value x : sv.args()) {
            if (!x.is(Op::SETVAR, 2) || !x[0].is_name() || in(vars_, x[0])) return std::nullopt;
            vars_.push_back(x[0]);
        }
        for (Value x : sv.args())
            if (reads_any(x[1], vars_.span())) return std::nullopt;
        // the exponent: the one variable the condition reads
        const Value cond = w_[0];
        for (Value v : vars_)
            if (reads_name(cond, v)) {
                if (!n_.nil()) return std::nullopt;
                n_ = v;
            }
        if (n_.nil() || !reads_only(cond, std::span<const Value>(&n_, 1))) return std::nullopt;
        Squaring q;
        if (holds_from(cond, 2) && fails_at(cond, 0) && fails_at(cond, 1)) q.to_one = true;
        else if (!holds_from(cond, 1) || !fails_at(cond, 0)) return std::nullopt;
        SmallVec<Frame, 8> todo;
        todo.push_back(Frame{w_[1], 0});
        if (!run(todo, SmallVec<NamePair, 8>(), -1) || !done_[0] || !done_[1]) return std::nullopt;
        // n halved; the one squared the base; the other times it where n is odd
        const Value half = alg::shr(small(1), n_);
        SmallVec<Value, 2> two;
        for (usize i = 0; i < 3; ++i) {
            if (vars_[i] != n_) two.push_back(vars_[i]);
            else if (next_[0][i] != half || next_[1][i] != half) return std::nullopt;
        }
        for (int k = 0; k < 2 && q.b.nil(); ++k) {
            const Value b = two[k], a = two[1 - k], bb = alg::mul(b, b);
            if (next(0, b) == bb && next(1, b) == bb && next(0, a) == a && next(1, a) == alg::mul(a, b)) {
                q.b = b;
                q.a = a;
            }
        }
        if (q.b.nil()) return std::nullopt;
        for (Value c : checks_)
            if (!reads_only(c, std::span<const Value>(&q.b, 1))) return std::nullopt;
        q.n = n_;
        q.b0 = setvar_of(sv, q.b);
        q.a0 = setvar_of(sv, q.a);
        q.n0 = setvar_of(sv, q.n);
        q.checks = checks_;
        q.out = out_;
        q.names = SmallVec<Value, 8>(vars_.span());
        q.names.append(inner_.span());
        if (!out_.nil() && reads_any(out_, q.names.span())) return std::nullopt;
        return q;
    }

private:
    struct Frame {
        Value list;
        u32 next;
    };

    Value next(int parity, Value v) const {
        for (usize i = 0; i < vars_.size(); ++i)
            if (vars_[i] == v) return next_[parity][i];
        return Value();
    }
    // the condition where n is k; for every n from k on
    bool fails_at(Value cond, i64 k) const {
        Subst s;
        s.add(n_, small(k));
        const auto v = alg::eval_const(s(cond));
        return v && v->is_zero();
    }
    bool holds_from(Value cond, i64 k) const {
        const alg::Facts from = alg::Facts().with_cond(mk(Op::GE, n_, small(k)));
        return alg::eval_bool(cond, &from) == Tri::True;
    }
    // c tests n's low bit: 1 where c holds for an odd n, 0 for an even one, -1: another test
    int parity(Value c) const {
        int odd = 1;
        for (;;) {
            if (c.is(Op::ISZERO, 1)) {
                odd = 1 - odd;
                c = c[0];
            } else if (c.is(Op::BOOL, 1)) {
                c = c[0];
            } else if (c.is(Op::EQ, 2) && (c[0].is_int() || c[1].is_int())) {
                const Value k = c[0].is_int() ? c[0] : c[1], x = c[0].is_int() ? c[1] : c[0];
                if (k == small(0)) odd = 1 - odd;
                else if (k != small(1)) return -1;
                c = x;
            } else {
                break;
            }
        }
        if (c == alg::mask(1, 0, 0, n_) || (c.is(Op::MOD, 2) && c[0] == n_ && c[1] == small(2))) return odd;
        return -1;
    }

    // the body's lines run once, from todo's (the innermost list last), with
    // what the body has set so far (env: of the variables as the iteration
    // starts) and n's low bit where a test on the way says it (-1: not yet);
    // false where they do anything but check, set names and go on
    bool run(SmallVec<Frame, 8> todo, SmallVec<NamePair, 8> env, int bit) {
        check_stack();
        for (;;) {
            poll();
            while (!todo.empty() && todo.back().next == todo.back().list.size()) todo.pop_back();
            if (todo.empty()) return false;  // (off the body's end: a break)
            Frame& f = todo.back();
            const Value l = f.list[f.next++];
            if (!l.is_expr()) return false;
            Subst now;
            for (const NamePair& p : env) now.add(p.name, p.value);
            switch (l.op()) {
                case Op::SETVAR: {
                    if (l.size() != 2 || !l[0].is_name() || in(vars_.span(), l[0])) return false;
                    const Value e = now(l[1]);
                    if (!reads_only(e, vars_.span())) return false;
                    if (!in(inner_.span(), l[0])) inner_.push_back(l[0]);
                    bool found = false;
                    for (NamePair& p : env)
                        if (p.name == l[0]) p.value = e, found = true;
                    if (!found) env.push_back(NamePair{l[0], e});
                    continue;
                }
                case Op::IF:
                case Op::MERGED_IF: {
                    if (l.size() != 3 || !l[1].is_list() || !l[2].is_list()) return false;
                    const Value c = now(l[0]);
                    if (!reads_only(c, vars_.span())) return false;
                    if (const int odd = parity(c); odd >= 0) {
                        for (int side = 1; side <= 2; ++side) {
                            const int b = side == 1 ? odd : 1 - odd;
                            if (bit >= 0 && bit != b) continue;
                            SmallVec<Frame, 8> on = todo;
                            on.push_back(Frame{l[side == 1 ? 1u : 2u], 0});
                            if (!run(on, env, b)) return false;
                        }
                        return true;
                    }
                    const bool t = failure(l[1]), e = failure(l[2]);
                    // (a check on one parity's path alone: not a bound of e)
                    if (t == e || bit >= 0) return false;
                    const Value x = t ? l[1] : l[2];
                    if (!out_.nil() && out_ != x) return false;
                    out_ = x;
                    checks_.push_back(t ? c : alg::iszero(c));
                    todo.push_back(Frame{t ? l[2] : l[1], 0});
                    continue;
                }
                case Op::CONTINUE: {
                    if (l.size() != 2 || l[0] != w_[2] || !l[1].is_list()) return false;
                    for (int b = 0; b < 2; ++b) {
                        if (bit >= 0 && bit != b) continue;
                        for (usize i = 0; i < vars_.size(); ++i) {
                            const Value v = setvar_of(l[1], vars_[i]);
                            const Value x = v.nil() ? vars_[i] : now(v);
                            if (done_[b] && next_[b][i] != x) return false;
                            next_[b][i] = x;
                        }
                        done_[b] = true;
                    }
                    return true;
                }
                default: return false;
            }
        }
    }
    // a branch that only fails, reading no gas (the gas left there isn't the
    // gas left where the loop starts)
    static bool failure(Value x) {
        return x.size() != 0 && fails(x) && !(simplify::summary(x).reads & simplify::S_GAS);
    }

    Value w_, n_, out_;
    SmallVec<Value, 4> vars_;
    SmallVec<Value, 8> inner_;
    SmallVec<Value, 4> checks_;
    Value next_[2][3];
    bool done_[2] = {false, false};
};

// ---- what it leaves -----------------------------------------------------------------------

// the largest r with r^k <= m (m >= 0, k >= 1)
EvmInt root(const EvmInt& m, u32 k) {
    if (k == 1) return m;
    EvmInt lo(0), hi = EvmInt::pow2(m.bit_length() / k + 1);
    while (hi - lo > EvmInt(1)) {  // lo^k <= m < hi^k
        const EvmInt mid = (lo + hi) >> 1;
        (mid.pow(k) <= m ? lo : hi) = mid;
    }
    return lo;
}

// The loop closed: what is left of it, made of its variables as they start -
// the number where it is one, else the variable set to it once (`sets`: the
// loop's own setvars, now lines; what a later line changes in what they read
// doesn't reach the power then)
class Closed {
public:
    Closed(const Squaring& q, const alg::Facts& facts) : q_(q), facts_(facts) {
        b_ = started(q.b, q.b0);
        a_ = started(q.a, q.a0);
        n_ = started(q.n, q.n0);
        product = alg::mul(a_, alg::exp(b_, n_));
    }

    SmallVec<Value, 4> sets;     // SETVARs
    Value product;               // a b (to_one), a where the loop is left
    Value fails = small(0);      // where its checks fail: a condition; 1: always; 0: never

    bool close() {
        // (E = 0: `while n > 1` leaves a b at A B)
        if (q_.to_one && !at_least(q_.n0, 1)) return false;
        if (q_.b0.is_int() && q_.a0.is_int()) return of_exponent();
        if (q_.n0.is_int() && q_.a0 == small(1) && q_.to_one) return of_base();
        return q_.checks.empty();  // (the product alone: no test of a, b)
    }

    // a truth value of a, b and n where the loop is left, as one of what
    // they start with: NIL where it isn't a bound
    Value truth(Value c) {
        if (exponent_) return truth_of_exponent(c);
        if (base_) return truth_of_base(c);
        return Value();
    }

private:
    Value started(Value v, Value start) {
        if (start.is_int()) return start;
        sets.push_back(mk(Op::SETVAR, v, start));
        return v;
    }
    bool at_least(Value e, i64 k) const { return alg::range(e, alg::Top::Word, &facts_).lo >= EvmInt(k); }

    // ---- B and A numbers: everything by E

    bool of_exponent() {
        const alg::Range r = alg::range(q_.n0, alg::Top::Word, &facts_);
        exponent_ = true;
        Word256 x = Word256::from_value(q_.b0);
        std::optional<u32> at;
        for (u32 k = 0; k <= 256 && !at; ++k) {
            squares_.push_back(x);
            for (Value c : q_.checks) {
                Subst s;
                s.add(q_.b, x.to_value());
                const auto v = alg::eval_const(s(c));
                if (!v) return false;
                if (!v->is_zero()) at = k;
            }
            const Word256 y = pan::mul(x, x);
            if (y == x) break;  // (0, 1: the same from there on)
            x = y;
        }
        lo_ = r.lo;
        hi_ = r.hi;
        if (at) {
            const u32 bits = *at + (q_.to_one ? 1 : 0);
            const EvmInt from = EvmInt::pow2(bits);
            if (from <= lo_) fails = small(1);
            else if (from <= hi_) fails = alg::cmp(Op::GE, n_, from.value());
            if (from <= hi_) hi_ = from - EvmInt(1);
        }
        return true;
    }
    Value truth_of_exponent(Value c) {
        if (hi_ > EvmInt(kMaxExponents)) return Value();
        const Word256 B = Word256::from_value(q_.b0), A = Word256::from_value(q_.a0);
        const u64 lo = u64(lo_.to_i64()), hi = u64(hi_.to_i64());
        std::optional<u64> turn;
        bool first = false, last = false;
        for (u64 e = lo; e <= hi; ++e) {
            poll();
            const u32 bits = u32(std::bit_width(e));
            const u32 k = q_.to_one ? bits - 1 : bits;
            const u64 gathered = q_.to_one ? e - (u64(1) << k) : e;
            Subst s;
            s.add(q_.b, squares_[std::min<usize>(k, squares_.size() - 1)].to_value());
            s.add(q_.a, pan::mul(A, pan::exp(B, Word256::of(gathered))).to_value());
            s.add(q_.n, small(q_.to_one ? 1 : 0));
            const auto v = alg::eval_const(s(c));
            if (!v) return Value();
            const bool t = !v->is_zero();
            if (e == lo) first = last = t;
            if (t != last) {
                if (turn) return Value();  // (no one bound)
                turn = e;
                last = t;
            }
        }
        if (!turn) return small(first ? 1 : 0);
        return alg::cmp(first ? Op::LT : Op::GE, n_, small(i64(*turn)));
    }

    // ---- E a number, A = 1: everything by B

    bool of_base() {
        const EvmInt e(q_.n0);
        if (e < EvmInt(1) || e > EvmInt(kMaxExponents)) return false;
        if (!at_least(q_.b0, 1)) return false;
        base_ = true;
        e_ = u32(e.to_i64());
        const u32 trips = u32(std::bit_width(u32(e_))) - 1;
        // (nothing wraps before a check fails: where an iteration has none,
        // its square may)
        exact_ = trips == 0 || !q_.checks.empty();
        std::optional<EvmInt> most;
        for (Value c : q_.checks) {
            const auto m = above(c, q_.b, q_.b);
            if (!m || !m->holds) return false;
            // (the last iteration's square is the most any squares)
            const EvmInt r = root(m->most, trips == 0 ? 1 : 1u << trips);
            if (!most || r < *most) most = r;
        }
        if (trips != 0 && most) fails = bound(*most, true);
        return true;
    }
    Value truth_of_base(Value c) {
        if (!exact_) return Value();
        const auto m = above(c, q_.a, q_.b);
        if (!m) return Value();
        return bound(root(m->most, e_), m->holds);
    }
    // B > most (over), or not
    Value bound(const EvmInt& most, bool over) const {
        const alg::Range r = alg::range(q_.b0, alg::Top::Word, &facts_);
        if (r.hi <= most) return small(over ? 0 : 1);
        if (r.lo > most) return small(over ? 1 : 0);
        return alg::cmp(over ? Op::GT : Op::LE, b_, most.value());
    }

    // c says that the product x y (as integers, x and y at least 1) is more
    // than a number: x > M / y; M / y < x; x y / y != x (M the largest word);
    // x > c where x is y (M = (c + 1)^2 - 1); `holds` false: that it isn't
    struct Above {
        EvmInt most;
        bool holds;
    };
    static std::optional<Above> above(Value c, Value x, Value y) {
        bool holds = true;
        for (;;) {
            if (c.is(Op::ISZERO, 1)) {
                holds = !holds;
                c = c[0];
            } else if (c.is(Op::BOOL, 1)) {
                c = c[0];
            } else {
                break;
            }
        }
        if (!c.is_expr() || c.size() != 2) return std::nullopt;
        Value big = c[0], less = c[1];
        bool strict = true;
        switch (c.op()) {
            case Op::GT: break;
            case Op::LT: std::swap(big, less); break;
            // (big <= less: not big > less)
            case Op::LE: holds = !holds; break;
            case Op::GE: std::swap(big, less), holds = !holds; break;
            case Op::EQ: strict = false; break;
            default: return std::nullopt;
        }
        if (!strict) {
            // x y / y == x: it doesn't wrap
            const Value p = alg::mul(x, y);
            for (int s = 0; s < 2; ++s) {
                const Value d = c[u32(s)], z = c[u32(1 - s)];
                if (d.is(Op::DIV, 2) && d[0] == p && ((d[1] == y && z == x) || (d[1] == x && z == y)))
                    return Above{word_max(), !holds};
            }
            return std::nullopt;
        }
        if (less.is(Op::DIV, 2) && less[0].is_int() && ((big == x && less[1] == y) || (big == y && less[1] == x)))
            return Above{EvmInt(less[0]).word(), holds};
        if (x == y && big == x && less.is_int()) {
            const EvmInt k = EvmInt(less).word() + EvmInt(1);
            const EvmInt most = k * k - EvmInt(1);
            // (a bound past a word's root lets the square wrap)
            if (most > word_max()) return std::nullopt;
            return Above{most, holds};
        }
        return std::nullopt;
    }

    static constexpr i64 kMaxExponents = 1024;

    const Squaring& q_;
    const alg::Facts& facts_;
    Value b_, a_, n_;  // B, A, E: a number, or the variable set to it
    bool exponent_ = false, base_ = false;
    std::vector<Word256> squares_;  // B^(2^k)
    EvmInt lo_, hi_;                // the exponents that leave the loop
    u32 e_ = 0;
    bool exact_ = false;
};

// The lines after the loop read with it closed: the product a b (as two
// factors of a product), a where it is the power, a truth value of a, b and
// n alone; ok false where they read them otherwise
class After {
public:
    After(const Squaring& q, Closed& c) : q_(q), c_(c) {}
    bool ok = true;

    Value operator()(Value v) {
        if (v.is_name()) {
            if (!in(q_.names.span(), v)) return v;
            if (!q_.to_one && v == q_.a) return c_.product;
            ok = false;
            return v;
        }
        if (!ok || !(v.is_expr() || v.is_list()) || !v.has_flags(F_VAR)) return v;
        if (const Value* r = memo_.find(v)) return *r;
        check_stack();
        const Value r = make(v);
        memo_.put(v, r);
        return r;
    }

private:
    Value make(Value v) {
        const bool line = v.is_expr() && has(v.op(), LINE);
        const Value head[] = {q_.b, q_.a, q_.n};
        if (v.is_expr() && !line && alg::is_bool(v) && reads_only(v, head) && reads_one(v, head))
            if (const Value t = c_.truth(v); !t.nil()) return t;
        if (q_.to_one && v.is(Op::MUL)) {
            u32 bs = 0, as = 0;
            SmallVec<Value, 8> rest;
            for (Value x : v.args()) {
                if (x == q_.b) ++bs;
                else if (x == q_.a) ++as;
                else rest.push_back((*this)(x));
            }
            if (bs == 1 && as == 1) {
                rest.push_back(c_.product);
                return alg::mul(rest.span());
            }
        }
        SmallVec<Value, 8> args;
        bool changed = false;
        for (u32 i = 0; i < v.size(); ++i) {
            const Value a = v[i];
            // (set again: its reads after that are another value's)
            if (v.is(Op::SETVAR, 2) && i == 0) {
                if (in(q_.names.span(), a)) ok = false;
                args.push_back(a);
                continue;
            }
            const Value x = (*this)(a);
            changed |= x != a;
            args.push_back(x);
        }
        if (!changed) return v;
        const Value r = v.is_expr() && alg::is_pure(v.op()) ? alg::apply(v.op(), args.span()) : mk_like(v, args.span());
        if (line) cx().pcs.inherit(r, v);
        return r;
    }

    const Squaring& q_;
    Closed& c_;
    Memo<Value, Value> memo_;
};

// ---- the walk -----------------------------------------------------------------------------

class PowerWalk final : public LoopWalk {
public:
    // a loop of the trace is one (before the walk that carries the facts)
    static bool any(Value t) {
        SmallVec<Value, 64> todo{t};
        MemoSet<Value> seen;
        while (!todo.empty()) {
            poll();
            const Value x = todo.back();
            todo.pop_back();
            if (!(x.is_list() || (x.is_expr() && has(x.op(), LINE))) || !x.has_flags(F_LOOPCTL) || !seen.add(x)) continue;
            if (x.is(Op::WHILE, 4) && BodyReader(x).read()) return true;
            for (Value a : x.children()) todo.push_back(a);
        }
        return false;
    }

private:
    bool loop(SmallVec<Value, 32>& lines, usize i, const alg::Facts& facts, const Around* up) override {
        const auto q = BodyReader(lines[i]).read();
        return q && close(*q, facts, lines, i, up);
    }
    // the loop lines[i] and the lines after it, closed: the lines in their
    // place put in lines; false where they aren't
    static bool close(const Squaring& q, const alg::Facts& facts, SmallVec<Value, 32>& lines, usize i, const Around* up) {
        const std::span<const Value> names = q.names.span();
        if (read_outside(names, lines, i, up)) return false;
        Closed c(q, facts);
        if (!c.close()) return false;
        SmallVec<Value, 32> out(std::span<const Value>(lines.data(), i));
        const Value w = lines[i];
        if (c.fails == small(1)) {
            for (Value x : q.out.args()) out.push_back(x);
            lines = out;
            return true;
        }
        After after(q, c);
        SmallVec<Value, 32> rest;
        for (usize k = i + 1; k < lines.size() && after.ok; ++k) rest.push_back(after(lines[k]));
        if (!after.ok) return false;
        SmallVec<Value, 32> after_it;
        if (c.fails != small(0) && !(!rest.empty() && covers(rest[0], c.fails, q.out))) {
            const Value chk = mk(Op::IF, c.fails, q.out, mk_trace(std::span<const Value>()));
            cx().pcs.inherit(chk, w);
            after_it.push_back(chk);
        }
        for (Value l : rest) {
            // (a test the loop decided)
            if (l.is(Op::IF, 3) && l[0].is_int()) {
                const Value b = l[0] == small(0) ? l[2] : l[1];
                for (Value x : b.args()) after_it.push_back(x);
                if (simplify::ends(b)) break;
                continue;
            }
            after_it.push_back(l);
        }
        for (Value set : c.sets) {
            bool read = false;
            for (Value l : after_it) read = read || reads_one(l, std::span<const Value>(&set.args()[0], 1));
            if (!read) continue;
            cx().pcs.inherit(set, w);
            out.push_back(set);
        }
        out.append(after_it.span());
        lines = out;
        return true;
    }
    // the check l runs `out` wherever `cond` holds
    static bool covers(Value l, Value cond, Value out) {
        if (!l.is(Op::IF, 3)) return false;
        for (int side = 1; side <= 2; ++side) {
            if (l[u32(side)] != out) continue;
            const Value c = side == 1 ? l[0] : alg::iszero(l[0]);
            const alg::Facts f = alg::Facts().with_cond(cond);
            if ((c.is_int() && c != small(0)) || alg::eval_bool(c, &f) == Tri::True) return true;
        }
        return false;
    }
};

}  // namespace

Value powers(Value trace) {
    if (!trace.is_list() || !trace.has_flags(F_LOOPCTL) || !PowerWalk::any(trace)) return trace;
    return PowerWalk().trace(trace);
}

}  // namespace pan::loops
