// Comparisons and truth values: see compare.hpp. The numbers are the
// ranges' (ranges.hpp: RangeQuery); here the logic over them - the facts'
// conditions, BOOL / ISZERO / OR / AND, a known x < a deciding x < b, max /
// min, conditions read as bounds.
#include "algebra/compare.hpp"

#include <algorithm>

#include "algebra/construct.hpp"
#include "algebra/eval.hpp"
#include "algebra/facts.hpp"
#include "core/budget.hpp"
#include "core/context.hpp"
#include "core/intops.hpp"
#include "core/memo.hpp"

namespace pan::alg {

namespace {

// a comparison as a < b (strict) or a <= b, unsigned or signed
struct Cmp {
    Value a, b;
    bool strict, sign;
};

// cond (holds: as it is; else its negation) as a comparison
std::optional<Cmp> as_cmp(Value cond, bool holds) {
    while (cond.is(Op::ISZERO, 1) || cond.is(Op::BOOL, 1)) {
        if (cond.is(Op::ISZERO)) holds = !holds;
        cond = cond[0];
    }
    if (!cond.is_expr() || cond.size() != 2) return std::nullopt;
    const Value x = cond[0], y = cond[1];
    bool sign = false;
    switch (cond.op()) {
        case Op::SLT: sign = true; [[fallthrough]];
        case Op::LT: return holds ? Cmp{x, y, true, sign} : Cmp{y, x, false, sign};
        case Op::SGT: sign = true; [[fallthrough]];
        case Op::GT: return holds ? Cmp{y, x, true, sign} : Cmp{x, y, false, sign};
        case Op::SLE: sign = true; [[fallthrough]];
        case Op::LE: return holds ? Cmp{x, y, false, sign} : Cmp{y, x, true, sign};
        case Op::SGE: sign = true; [[fallthrough]];
        case Op::GE: return holds ? Cmp{y, x, false, sign} : Cmp{x, y, true, sign};
        default: return std::nullopt;
    }
}

// an expression too deep for the stack (DepthLimit, never a Timeout): what
// holds without deciding
template <class F, class R>
R guarded(F&& f, R fallback) {
    try {
        return f();
    } catch (const DepthLimit&) {
        return fallback;
    }
}

bool is_cmp_op(Op op) noexcept {
    switch (op) {
        case Op::LT: case Op::GT: case Op::SLT: case Op::SGT: case Op::EQ:
        case Op::LE: case Op::GE: case Op::SLE: case Op::SGE:
            return true;
        default:
            return false;
    }
}

// the decisions of one question: the facts' bounds gathered once (the
// RangeQuery), the facts' conditions
class Decider {
public:
    // about: what the questions will be about (RangeQuery: the facts' bounds on them)
    Decider(const Facts* facts, Top top, std::span<const Value> about)
        : facts_(facts && !facts->empty() ? facts : nullptr),
          q_(facts_, about, is_memory(top) && facts_ && facts_->any_floor()),
          top_(top) {}

    RangeQuery& q() { return q_; }

    // a < b / a <= b by the ranges, MAX / MIN taken apart, then by the
    // facts' comparisons
    Tri cmp(const Cmp& c, u32 depth = 0) {
        Tri t = c.sign ? (c.strict ? q_.slt(c.a, c.b, top_) : q_.sle(c.a, c.b, top_))
                       : (c.strict ? q_.lt(c.a, c.b, top_) : q_.le(c.a, c.b, top_));
        if (t != Tri::None) return t;
        if (!c.sign && depth < 3) {
            t = minmax(c, depth + 1);
            if (t != Tri::None) return t;
        }
        if (!facts_) return Tri::None;
        if (chain(c)) return Tri::True;
        // its negation: b <= a (a < b), b < a (a <= b)
        if (chain(Cmp{c.b, c.a, !c.strict, c.sign})) return Tri::False;
        return Tri::None;
    }

    // an unsigned comparison with a MAX or a MIN, by its operands (python
    // lt_op: below the largest is below all of them...): exact for words
    Tri minmax(const Cmp& c, u32 depth) {
        check_stack();
        // any / all of the operands' comparisons
        auto any_of = [&](Value m, bool left) {
            bool all_false = true;
            for (Value e : m.args()) {
                Tri t = cmp(left ? Cmp{e, c.b, c.strict, false} : Cmp{c.a, e, c.strict, false}, depth);
                if (t == Tri::True) return Tri::True;
                if (t != Tri::False) all_false = false;
            }
            return all_false ? Tri::False : Tri::None;
        };
        auto all_of = [&](Value m, bool left) {
            bool all_true = true;
            for (Value e : m.args()) {
                Tri t = cmp(left ? Cmp{e, c.b, c.strict, false} : Cmp{c.a, e, c.strict, false}, depth);
                if (t == Tri::False) return Tri::False;
                if (t != Tri::True) all_true = false;
            }
            return all_true ? Tri::True : Tri::None;
        };
        Tri t = Tri::None;
        // a <(=) MAX(b...): one of them; MIN(a...) <(=) b: one of them
        if (c.b.is(Op::MAX) && (t = any_of(c.b, false)) != Tri::None) return t;
        if (c.a.is(Op::MIN) && (t = any_of(c.a, true)) != Tri::None) return t;
        // MAX(a...) <(=) b: all of them; a <(=) MIN(b...): all of them
        if (c.a.is(Op::MAX) && (t = all_of(c.a, true)) != Tri::None) return t;
        if (c.b.is(Op::MIN) && (t = all_of(c.b, false)) != Tri::None) return t;
        return Tri::None;
    }

    Tri decide_op(Op op, Value a, Value b) {
        switch (op) {
            case Op::LT: return cmp(Cmp{a, b, true, false});
            case Op::GT: return cmp(Cmp{b, a, true, false});
            case Op::LE: return cmp(Cmp{a, b, false, false});
            case Op::GE: return cmp(Cmp{b, a, false, false});
            case Op::SLT: return cmp(Cmp{a, b, true, true});
            case Op::SGT: return cmp(Cmp{b, a, true, true});
            case Op::SLE: return cmp(Cmp{a, b, false, true});
            case Op::SGE: return cmp(Cmp{b, a, false, true});
            case Op::EQ: {
                Tri t = q_.eq(a, b, top_);
                if (t != Tri::None || !facts_) return t;
                // a < b or b < a known: not equal
                if (chain(Cmp{a, b, true, false}) || chain(Cmp{b, a, true, false})) return Tri::False;
                return Tri::None;
            }
            default:
                return Tri::None;
        }
    }

    // python eval_bool(cond, known, symbolic=True) and is_known
    Tri eval(Value c) {
        check_stack();
        if (c.is_int()) return tri(!word_of(c).is_zero());
        if (c.is_bool()) return tri(c.is_true());
        if (!c.is_expr() && !c.is_leaf() && !c.is_name()) return Tri::None;
        if (auto w = eval_const(c)) return tri(!w->is_zero());
        if (facts_) {
            Tri m = facts_->match(c);
            if (m != Tri::None) return m;
        }
        return beyond(c);
    }

    // what python's eval_bool and is_known don't decide: through BOOL /
    // ISZERO / OR / AND, the comparisons, the ranges
    Tri beyond(Value c) {
        if (c.is_expr()) {
            switch (c.op()) {
                case Op::BOOL:
                    return eval(c[0]);
                case Op::ISZERO:
                    return tri_not(eval(c[0]));
                case Op::OR: {
                    // not 0 when one of them isn't
                    bool all_false = true;
                    for (Value e : c.args()) {
                        Tri t = eval(e);
                        if (t == Tri::True) return Tri::True;
                        if (t != Tri::False) all_false = false;
                    }
                    if (all_false) return Tri::False;
                    break;
                }
                case Op::AND: {
                    // 0 when one of them is; of truth values, not 0 when all are true
                    bool all_true = true;
                    for (Value e : c.args()) {
                        Tri t = eval(e);
                        if (t == Tri::False) return Tri::False;
                        if (t != Tri::True || !is_bool(e)) all_true = false;
                    }
                    if (all_true) return Tri::True;
                    break;
                }
                case Op::LAND: {
                    // python's `and`: a when it's 0, else b
                    Tri a = eval(c[0]);
                    if (a == Tri::False) return Tri::False;
                    Tri b = eval(c[1]);
                    if (a == Tri::True) return b;
                    if (b == Tri::False) return Tri::False;
                    break;
                }
                case Op::LOR: {
                    Tri a = eval(c[0]);
                    if (a == Tri::True) return Tri::True;
                    Tri b = eval(c[1]);
                    if (a == Tri::False) return b;
                    if (b == Tri::True) return Tri::True;
                    break;
                }
                default:
                    if (is_cmp_op(c.op()) && c.size() == 2) {
                        Tri t = decide_op(c.op(), c[0], c[1]);
                        if (t != Tri::None) return t;
                    }
                    break;
            }
        }
        return q_.nonzero(c, top_);
    }

    // cond with the sub-conditions decided made 1 / 0 (truth: only its truth
    // matters there)
    Value decide(Value c, bool truth) {
        check_stack();
        if (!c.is_expr()) return c;
        Tri t = eval(c);
        if (t == Tri::False) return Value::small(0);
        if (t == Tri::True && (truth || is_bool(c))) return Value::small(1);
        switch (c.op()) {
            case Op::BOOL: {
                Value x = decide(c[0], true);
                return x == c[0] ? c : to_bool(x);
            }
            case Op::ISZERO: {
                Value x = decide(c[0], true);
                return x == c[0] ? c : iszero(x);
            }
            case Op::OR:
            case Op::AND: {
                // an OR's truth is its operands'; an AND's only its truth
                // values' (a word operand counts by its value: AND(2, 1) is
                // 0 - is_bool(c) says the AND is a truth value, not that
                // every operand is)
                const bool is_or = c.is(Op::OR);
                SmallVec<Value, 8> args;
                bool changed = false;
                for (Value e : c.args()) {
                    Value x = decide(e, truth && (is_or || is_bool(e)));
                    changed |= x != e;
                    args.push_back(x);
                }
                if (!changed) return c;
                return c.is(Op::OR) ? bor(args.span()) : band(args.span());
            }
            default:
                return c;
        }
    }

private:
    // c proven from one fact's comparison and the ranges: a R1 y known and y
    // R2 b, or x R1 b known and a R2 x
    bool chain(const Cmp& c) {
        bool found = false;
        facts_->each_newest_first([&](const Fact& f) {
            if (f.kind != FactKind::Cond) return true;
            poll();
            Value k = f.a.is(Op::BOOL, 1) ? f.a[0] : f.a;
            if (proves(k, true, c)) {
                found = true;
                return false;
            }
            if (k.is(Op::AND))  // (an AND that isn't 0: none of them is)
                for (Value e : k.args())
                    if (proves(e, true, c)) {
                        found = true;
                        return false;
                    }
            // (r12: an OR that is 0: all of them are)
            if (const Value o = k.is(Op::ISZERO, 1) ? k[0] : Value(); o.is(Op::OR))
                for (Value e : o.args())
                    if (proves(e, false, c)) {
                        found = true;
                        return false;
                    }
            return true;
        });
        return found;
    }
    // b as y plus a constant from 1 up: that constant; 0: it isn't
    static i64 past_by(Value y, Value b) {
        if (!b.is(Op::ADD) || !b[0].is_small()) return 0;
        const std::span<const Value> tb = b.args().subspan(1);
        std::span<const Value> ty(&y, 1);
        i64 k = b[0].small_val();
        if (y.is(Op::ADD)) {
            ty = y.args();
            if (ty[0].is_small()) {
                if (__builtin_sub_overflow(k, ty[0].small_val(), &k)) return 0;
                ty = ty.subspan(1);
            }
        }
        return k > 0 && std::equal(ty.begin(), ty.end(), tb.begin(), tb.end()) ? k : 0;
    }
    bool proves(Value fact, bool holds, const Cmp& c) {
        auto fc = as_cmp(fact, holds);
        if (!fc) return false;
        const i64 past = fc->a != c.a && fc->b != c.b && !c.sign && !fc->sign && is_memory(top_) ? past_by(fc->b, c.b) : 0;
        if (fc->a != c.a && fc->b != c.b && !past) return false;
        // (r12) of two words below 2^255 - places, lengths - the signed
        // comparison is the unsigned one: `require offset + 31 <' end`, that the
        // word read at offset is within what a call returned
        if (fc->sign != c.sign && (q_.range_bits(fc->a, top_) > 255 || q_.range_bits(fc->b, top_) > 255)) return false;
        auto ranges_le = [&](Value x, Value y, bool strict) {
            Tri t = c.sign ? (strict ? q_.slt(x, y, top_) : q_.sle(x, y, top_))
                           : (strict ? q_.lt(x, y, top_) : q_.le(x, y, top_));
            if (t == Tri::True) return true;
            // (r12: positions, read with the floors: 96 is at most `_13`,
            // which is at least 128)
            if (c.sign || !is_memory(top_) || !facts_->any_floor()) return false;
            const Value fx = floored(x, *facts_), fy = floored(y, *facts_);
            return (fx != x || fy != y) && (strict ? q_.lt(fx, fy, top_) : q_.le(fx, fy, top_)) == Tri::True;
        };
        // the second step must be strict when c is and the fact isn't
        const bool need = c.strict && !fc->strict;
        if (fc->a == c.a && (fc->b == c.b ? !need : ranges_le(fc->b, c.b, need))) return true;
        if (fc->b == c.b && fc->a != c.a && ranges_le(c.a, fc->a, need)) return true;
        // (r12) x < y is x + 1 <= y, and x <= y - 1: neither sum wraps
        if (fc->strict && !c.strict && (fc->a == c.a || fc->b == c.b) &&
            (fc->a == c.a ? ranges_le(add(fc->b, Value::small(-1)), c.b, false) : ranges_le(c.a, add(fc->a, Value::small(1)), false)))
            return true;
        // (r12) b a constant past the fact's, y + k, where y is bounded so
        // that the sum doesn't wrap: a <= x <= y < y + k - the words a
        // pointer checked against the one it was made from (`if p > 2^64 - 1
        // or p < _13: revert`, p = `_13 + floor32(n) + 32`) writes at p + 4
        // (the facts' bounds of y as it is written: alg::range would read it
        // through its variables' floors, the bound of the sum no more its own)
        if (!c.sign && !fc->sign && is_memory(top_))
            if (const i64 k = past ? past : past_by(fc->b, c.b)) {
                const Value y = fc->b;
                if (RangeQuery(facts_, {&y, 1}).range(y, top_).hi + EvmInt(k) <= word_max() && ranges_le(c.a, fc->a, false)) return true;
            }
        return false;
    }

    const Facts* facts_;
    RangeQuery q_;
    Top top_;
};

}  // namespace

// ---- integers ----------------------------------------------------------------------

Tri ge_zero(const Linear& l, Top top, const Facts* facts) {
    Range r = int_range(l, top, facts);
    if (r.lo.sign() >= 0) return Tri::True;
    if (r.hi.sign() < 0) return Tri::False;
    return Tri::None;
}

Tri gt_zero(const Linear& l, Top top, const Facts* facts) {
    Range r = int_range(l, top, facts);
    if (r.lo.sign() > 0) return Tri::True;
    if (r.hi.sign() <= 0) return Tri::False;
    return Tri::None;
}

namespace {

// python lt_op / le_op: below the largest of a max is below all of them...
Tri int_cmp(Value a, Value b, bool strict, Top top, RangeQuery& q) {
    check_stack();
    if (a.is_int() && b.is_int()) {
        const int c = int_cmp(a, b);
        return tri(strict ? c < 0 : c <= 0);
    }
    // (a MAX's integer is the largest word of its operands: an operand
    // compared by its integer only when that is its word)
    auto word_like = [&](Value t) { return t.is_int() ? int_sign(t) >= 0 : q.int_range(t, top).is_word(); };
    if (a.is(Op::MAX)) {
        bool all = true;
        for (Value t : a.args()) {
            if (!word_like(t)) return Tri::None;
            Tri r = int_cmp(t, b, strict, top, q);
            if (r == Tri::False) return Tri::False;
            if (r != Tri::True) all = false;
        }
        return all ? Tri::True : Tri::None;
    }
    if (b.is(Op::MAX)) {
        bool all_false = true;
        for (Value t : b.args()) {
            if (!word_like(t)) return Tri::None;
            Tri r = int_cmp(a, t, strict, top, q);
            if (r == Tri::True) return Tri::True;
            if (r != Tri::False) all_false = false;
        }
        return all_false ? Tri::False : Tri::None;
    }
    const SignRange s = q.int_diff_sign(a, b, top);
    if (strict ? s.pos() : s.nonneg()) return Tri::True;
    if (strict ? s.nonpos() : s.neg()) return Tri::False;
    return Tri::None;
}

}  // namespace

// docs/alloc-floor.md: the decisions about positions (Top::Memory) read
// mem[A] as F + d where the facts floor it (Facts::floored). A question the
// floors leave open is asked again as it was, with the other facts: reading
// a variable as its floor plus d loses what a condition about the variable
// itself says (require rds + p >= p + n + 32, with p's floor: p is then F +
// d in the question, not in the fact) - each answer holds, the floors only
// add facts.
// (r12) Before that: the question with the least values of the function in
// the place of the variables and words read (lowered: each at least that,
// wherever the function reads it), none of the path's facts asked - the same
// pairs come back at every line and every walk, so what they get is
// remembered (LeastMemo). What it leaves open is asked as it was, with the
// floors and the conditions of the path.
struct LeastMemo final : ModuleState {
    Memo<Key3, Tri> made;
    void clear_caches() override { made.clear(); }
};

// op: which question it is (a memo's key)
template <class F>
Tri least_decision(u64 op, Value fa, Value fb, Top top, F&& decide) {
    const Value la = lowered(fa), lb = lowered(fb);
    if (la == fa && lb == fb) return Tri::None;
    const Key3 key{la.raw(), lb.raw(), op << 8 | u64(top)};
    LeastMemo& m = cx().state<LeastMemo>();
    if (const Tri* got = m.made.find(key)) return *got;
    const Tri t = decide(la, lb, nullptr);
    m.made.put(key, t);
    return t;
}
template <class F>
Tri floored_decision(u64 op, Value a, Value b, Top top, const Facts* facts, F&& decide) {
    if (!(is_memory(top) && floors_on(facts))) return decide(a, b, facts);
    const Value fa = floored(a, *facts), fb = floored(b, *facts);
    if (least_values_on())
        if (const Tri t = least_decision(op, fa, fb, top, decide); t != Tri::None) return t;
    const Tri t = decide(fa, fb, facts);
    return t != Tri::None || (fa == a && fb == b) ? t : decide(a, b, facts);
}

Tri int_lt(Value a, Value b, Top top, const Facts* facts) {
    return floored_decision(1, a, b, top, facts, [&](Value x, Value y, const Facts* f) {
        const Value ab[2] = {x, y};
        RangeQuery q(f, ab, is_memory(top) && f && f->any_floor());
        return guarded([&] { return int_cmp(x, y, true, top, q); }, Tri::None);
    });
}

Tri int_le(Value a, Value b, Top top, const Facts* facts) {
    return floored_decision(2, a, b, top, facts, [&](Value x, Value y, const Facts* f) {
        const Value ab[2] = {x, y};
        RangeQuery q(f, ab, is_memory(top) && f && f->any_floor());
        return guarded([&] { return int_cmp(x, y, false, top, q); }, Tri::None);
    });
}

// ---- words -------------------------------------------------------------------------

namespace {
Tri decide_words(Op op, Value a, Value b, Top top, const Facts* facts) {
    const Value ab[2] = {a, b};
    Decider d(facts, top, ab);
    return guarded([&] { return d.decide_op(op, a, b); }, Tri::None);
}
}  // namespace

Tri decide_cmp(Op op, Value a, Value b, Top top, const Facts* facts) {
    if (!is_cmp_op(op)) return Tri::None;
    return floored_decision(u64(op) + 3, a, b, top, facts,
                            [&](Value x, Value y, const Facts* f) { return decide_words(op, x, y, top, f); });
}

Tri decide_by_path(Op op, Value a, Value b, const Facts& facts) {
    if (!is_cmp_op(op)) return Tri::None;
    const WithoutLeastValues none;
    const Value fa = floored(a, facts), fb = floored(b, facts);
    const Tri t = decide_words(op, fa, fb, memory_top(), &facts);
    return t != Tri::None || (fa == a && fb == b) ? t : decide_words(op, a, b, memory_top(), &facts);
}
Tri decide_by_least(Op op, Value a, Value b, const Facts& facts) {
    if (!is_cmp_op(op) || !least_values_on()) return Tri::None;
    return least_decision(u64(op) + 3, floored(a, facts), floored(b, facts), memory_top(),
                          [&](Value x, Value y, const Facts* f) { return decide_words(op, x, y, memory_top(), f); });
}

Tri lt(Value a, Value b, Top top, const Facts* facts) { return decide_cmp(Op::LT, a, b, top, facts); }
Tri le(Value a, Value b, Top top, const Facts* facts) { return decide_cmp(Op::LE, a, b, top, facts); }
Tri eq(Value a, Value b, Top top, const Facts* facts) { return decide_cmp(Op::EQ, a, b, top, facts); }
Tri slt(Value a, Value b, Top top, const Facts* facts) { return decide_cmp(Op::SLT, a, b, top, facts); }
Tri sle(Value a, Value b, Top top, const Facts* facts) { return decide_cmp(Op::SLE, a, b, top, facts); }

// ---- max / min ---------------------------------------------------------------------

namespace {

std::optional<Value> pick(Value a, Value b, bool max, Decider& d) {
    // python max_op: le(a, b) decides; else le(b, a)
    Tri t = d.decide_op(Op::LE, a, b);
    if (t == Tri::True) return max ? b : a;
    if (t == Tri::False) return max ? a : b;
    t = d.decide_op(Op::LE, b, a);
    if (t == Tri::True) return max ? a : b;
    if (t == Tri::False) return max ? b : a;
    return std::nullopt;
}

}  // namespace

std::optional<Value> max_of(Value a, Value b, Top top, const Facts* facts) {
    if (a == b) return a;
    const Value ab[2] = {a, b};
    Decider d(facts, top, ab);
    return guarded([&] { return pick(a, b, true, d); }, std::optional<Value>());
}

std::optional<Value> min_of(Value a, Value b, Top top, const Facts* facts) {
    if (a == b) return a;
    const Value ab[2] = {a, b};
    Decider d(facts, top, ab);
    return guarded([&] { return pick(a, b, false, d); }, std::optional<Value>());
}

namespace {

Value reduce_minmax_(Value v, Top top, const Facts* facts) {
    const bool is_max = v.is(Op::MAX);
    Decider d(facts, top, {&v, 1});
    // an operand that can't be the result: one at most (least) another
    SmallVec<Value, 8> kept;
    for (Value e : v.args()) {
        poll();
        bool dominated = false;
        for (Value k : kept) {
            Tri t = is_max ? d.decide_op(Op::LE, e, k) : d.decide_op(Op::LE, k, e);
            if (t == Tri::True) {
                dominated = true;
                break;
            }
        }
        if (dominated) continue;
        SmallVec<Value, 8> next;
        for (Value k : kept) {
            Tri t = is_max ? d.decide_op(Op::LE, k, e) : d.decide_op(Op::LE, e, k);
            if (t != Tri::True) next.push_back(k);
        }
        next.push_back(e);
        kept = next;
    }
    if (kept.size() == v.size()) return v;
    if (kept.size() == 1) return kept[0];
    return is_max ? max(kept.span()) : min(kept.span());
}

}  // namespace

Value reduce_minmax(Value v, Top top, const Facts* facts) {
    if (!(v.is(Op::MAX) || v.is(Op::MIN)) || v.size() < 2) return v;
    return guarded([&] { return reduce_minmax_(v, top, facts); }, v);
}

// ---- truth values -------------------------------------------------------------------

namespace {
inline thread_local EvalStats tl_eval_stats PAN_TLS;
}

EvalStats& eval_stats() noexcept { return tl_eval_stats; }

Tri eval_bool(Value cond, const Facts* facts) {
    EvalStats& s = tl_eval_stats;
    ++s.calls;
    if (cond.is_int() || cond.is_bool()) {
        ++s.constant;
        return tri(cond.is_bool() ? cond.is_true() : !word_of(cond).is_zero());
    }
    if (!cond.is_expr() && !cond.is_leaf() && !cond.is_name()) {
        ++s.undecided;
        return Tri::None;
    }
    return guarded(
        [&] {
            // python's: the constants, then the facts' conditions
            if (auto w = eval_const(cond)) {
                ++s.constant;
                return tri(!w->is_zero());
            }
            if (facts && !facts->empty()) {
                Tri m = facts->match(cond);
                if (m != Tri::None) {
                    ++s.matched;
                    return m;
                }
            }
            Decider d(facts, Top::Word, {&cond, 1});
            Tri t = d.beyond(cond);
            ++(t == Tri::None ? s.undecided : s.beyond);
            return t;
        },
        Tri::None);
}

Value is_zero(Value cond, const Facts* facts) {
    Tri t = eval_bool(cond, facts);
    if (t == Tri::True) return Value::small(0);
    if (t == Tri::False) return Value::small(1);
    return iszero(cond);
}

Value decide(Value cond, const Facts* facts) {
    Decider d(facts, Top::Word, {&cond, 1});
    return guarded([&] { return d.decide(cond, true); }, cond);
}

// ---- conditions as bounds ------------------------------------------------------------

namespace {

void bounds_into(Value cond, bool neg, CondBounds& res, u32 depth) {
    check_stack();
    while (cond.is(Op::ISZERO, 1) || cond.is(Op::BOOL, 1)) {
        if (cond.is(Op::ISZERO)) neg = !neg;
        cond = cond[0];
    }
    const EvmInt& top = word_max();
    auto push = [&](Value x, const EvmInt& lo, const EvmInt& hi) {
        if (hi < lo) return;
        res.push_back(CondBound{x, lo.value(), hi.value()});
    };
    if (cond.is_int() || cond.is_bool() || cond.is_none() || cond.nil()) return;
    if (cond.is(Op::AND) && !neg && depth < 4) {
        // an AND that isn't 0: none of them is (truth values: all true)
        for (Value e : cond.args()) bounds_into(e, false, res, depth + 1);
        return;
    }
    if (cond.is(Op::OR) && neg && depth < 4) {
        // an OR that is 0: all of them are
        for (Value e : cond.args()) bounds_into(e, true, res, depth + 1);
        return;
    }
    if (!cond.is_expr() || cond.size() != 2 || !is_cmp_op(cond.op())) {
        // a word: not 0 / 0
        if (neg)
            push(cond, EvmInt(0), EvmInt(0));
        else
            push(cond, EvmInt(1), top);
        // (r12: a call that succeeded returned what it always returns then -
        // set_fixed_results, the precompiles' outputs of one size)
        if (!neg && cond.is_leaf() && cond.op() == Op::CALL_SUCCESS)
            if (const i64 n = fixed_result(i64(cond.leaf_n())); n >= 0)
                push(Value::leaf(Op::RETURNDATASIZE, cond.leaf_n()), EvmInt(n), EvmInt(n));
        return;
    }
    Op op = cond.op();
    Value a = cond[0], b = cond[1];
    if (a.is_int() && !b.is_int()) {
        // c < x is x > c
        std::swap(a, b);
        switch (op) {
            case Op::LT: op = Op::GT; break;
            case Op::GT: op = Op::LT; break;
            case Op::LE: op = Op::GE; break;
            case Op::GE: op = Op::LE; break;
            case Op::SLT: op = Op::SGT; break;
            case Op::SGT: op = Op::SLT; break;
            case Op::SLE: op = Op::SGE; break;
            case Op::SGE: op = Op::SLE; break;
            default: break;
        }
    }
    // (r12) x - c <= x, c a constant from 1 up: the difference doesn't wrap (it
    // would be 2^256 + x - c, more than x), so x is at least c - the test of a
    // checked subtraction, a count going down before `mem[p + 31 + x] = ...`
    if (!a.is_int() && !b.is_int()) {
        Value low, high;  // (what cond says: low <= high)
        if (op == Op::LE || op == Op::GE) {
            if (!neg) low = op == Op::LE ? a : b, high = op == Op::LE ? b : a;
        } else if (op == Op::GT || op == Op::LT) {
            if (neg) low = op == Op::GT ? a : b, high = op == Op::GT ? b : a;
        }
        if (!low.nil() && low.is(Op::ADD, 2) && low[0].is_small() && low[0].small_val() < 0 && low[1] == high)
            push(high, EvmInt(-low[0].small_val()), top);
        return;
    }
    if (!b.is_int() || a.is_int() || a.is_bool()) return;
    const EvmInt c = word_of(b).to_int();
    switch (op) {
        case Op::SLT: case Op::SGT: case Op::SLE: case Op::SGE: {
            // signed: as unsigned, of a value below 2^255 and a constant below 2^255
            static const EvmInt two255 = EvmInt::pow2(255);
            if (!(c < two255) || !(range(a).hi < two255)) return;
            op = op == Op::SLT ? Op::LT : op == Op::SGT ? Op::GT : op == Op::SLE ? Op::LE : Op::GE;
            break;
        }
        default:
            break;
    }
    if (neg) {
        switch (op) {
            case Op::EQ:
                // x != c: an interval only at the ends
                if (c.is_zero()) push(a, EvmInt(1), top);
                if (c == top) push(a, EvmInt(0), top - EvmInt(1));
                return;
            case Op::LT: op = Op::GE; break;
            case Op::GE: op = Op::LT; break;
            case Op::GT: op = Op::LE; break;
            case Op::LE: op = Op::GT; break;
            default: break;
        }
    }
    EvmInt lo, hi;
    switch (op) {
        case Op::LT: lo = EvmInt(0); hi = c - EvmInt(1); break;
        case Op::LE: lo = EvmInt(0); hi = c; break;
        case Op::GT: lo = c + EvmInt(1); hi = top; break;
        case Op::GE: lo = c; hi = top; break;
        case Op::EQ: lo = c; hi = c; break;
        default: return;
    }
    if (hi < lo) return;
    push(a, lo, hi);
    // (r12) x + k in [lo, hi] is x in [lo - k, hi - k], where that is an
    // interval of words: an array of one element less than another, `require n -
    // 1 <= 2^64 - 1`, has n at least 1 (0 - 1 is 2^256 - 1)
    if (a.is(Op::ADD, 2) && a[0].is_int()) {
        EvmInt k(a[0]);
        if (!(k < EvmInt::pow2(255))) k = k - EvmInt::pow2(256);
        const EvmInt lx = lo - k, hx = hi - k;
        if (lx.sign() >= 0 && !(top < hx)) push(a[1], lx, hx);
    }
    if (a.is(Op::MIN)) {
        // each of them is at least what the smaller one is
        for (Value x : a.args())
            if (!x.is_int()) push(x, lo, top);
    }
}

}  // namespace

CondBounds cond_bounds(Value cond) {
    CondBounds res;
    try {
        bounds_into(cond, false, res, 0);
    } catch (const DepthLimit&) {
        // (each bound found holds on its own)
    }
    return res;
}

// ---- apply_constraint ---------------------------------------------------------------

namespace {

// (remembered: every piece of the known memory is asked at every condition)
struct MinMaxState final : ModuleState {
    Memo<Value, bool> has;
};
bool has_minmax(Value v, MinMaxState& st) {
    if (!v.is_expr()) return false;
    if (v.is(Op::MIN) || v.is(Op::MAX)) return true;
    if (const bool* r = st.has.find(v)) return *r;
    check_stack();
    bool r = false;
    for (Value a : v.args()) r = r || has_minmax(a, st);
    st.has.put(v, r);
    return r;
}

Value constrain(Value v, const Facts& f, Memo<Value, Value>& memo) {
    check_stack();
    if (!v.is_expr()) return v;
    if (const Value* r = memo.find(v)) return *r;
    SmallVec<Value, 8> args;
    bool changed = false;
    for (Value a : v.args()) {
        Value x = constrain(a, f, memo);
        changed |= x != a;
        args.push_back(x);
    }
    Value r = changed ? apply(v.op(), args.span()) : v;
    if (r.is(Op::MIN) || r.is(Op::MAX)) r = reduce_minmax(r, Top::Word, &f);
    memo.put(v, r);
    return r;
}

}  // namespace

Value apply_constraint(Value exp, Value cond) {
    if (!has_minmax(exp, cx().state<MinMaxState>())) return exp;
    Facts f = Facts().with_cond(cond);
    Memo<Value, Value> memo;
    return guarded([&] { return constrain(exp, f, memo); }, exp);
}

namespace {

// apply_facts': what an expression has for the facts to decide, and what it
// is with them, by their identity - every pass asks every line again
struct ApplyState final : ModuleState {
    Memo<Value, bool> asks;
    Memo<Key2, Value> made;
    void clear_caches() override {
        asks.clear();
        made.clear();
    }
};

// a MIN, a MAX or the size of return data in v: nothing else is asked
bool asks(Value v, ApplyState& st) {
    if (v.is_leaf()) return v.op() == Op::RETURNDATASIZE;
    if (!v.is_expr()) return false;
    if (v.is(Op::MIN) || v.is(Op::MAX)) return true;
    if (const bool* r = st.asks.find(v)) return *r;
    check_stack();
    bool r = false;
    for (Value a : v.args()) r = r || asks(a, st);
    st.asks.put(v, r);
    return r;
}

Value with_facts(Value v, const Facts& f, ApplyState& st) {
    if (!asks(v, st)) return v;
    if (v.is_leaf()) {
        const auto b = f.bounds(v);
        return b && b->is_point() ? b->lo.value() : v;
    }
    const Key2 key{v.raw(), f.identity()};
    if (const Value* r = st.made.find(key)) return *r;
    check_stack();
    SmallVec<Value, 8> args;
    bool changed = false;
    for (Value a : v.args()) {
        const Value x = with_facts(a, f, st);
        changed |= x != a;
        args.push_back(x);
    }
    Value r = changed ? apply(v.op(), args.span()) : v;
    if (r.is(Op::MIN) || r.is(Op::MAX)) r = reduce_minmax(r, Top::Word, &f);
    st.made.put(key, r);
    return r;
}

}  // namespace

Value apply_facts(Value exp, const Facts& facts) {
    if (!facts.any_bound()) return exp;
    // (words: the floors, of places, say nothing of them)
    return guarded([&] { return with_facts(exp, facts.without_floors(), cx().state<ApplyState>()); }, exp);
}

}  // namespace pan::alg
