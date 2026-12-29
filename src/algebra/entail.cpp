// (r12) Comparisons of positions by the path's tests: see entail.hpp.
#include "algebra/entail.hpp"

#include <array>
#include <memory>
#include <numeric>
#include <vector>

#include "algebra/linear.hpp"
#include "core/budget.hpp"
#include "core/context.hpp"
#include "core/errors.hpp"
#include "core/evmint.hpp"
#include "core/smallvec.hpp"

namespace pan::alg {

namespace {

using i128 = __int128;

// constant + sum(coeff * word(term)), over the integers: small coefficients,
// a few terms, each word at most 2^65 - so no sum of them leaves an i128
struct Sum {
    struct Term {
        Value term;
        i64 coeff;
    };
    static constexpr usize kMaxTerms = 12;
    static constexpr i64 kMaxCoeff = i64(1) << 32, kMaxConstant = i64(1) << 62;

    i128 constant = 0;
    SmallVec<Term, 8> terms;

    static std::optional<Sum> of(Value v) {
        const Linear l = linear(v);
        if (!l.constant.is_small() || l.terms.size() > kMaxTerms) return std::nullopt;
        Sum s;
        s.constant = l.constant.small_val();
        if (s.constant > kMaxConstant || s.constant < -kMaxConstant) return std::nullopt;
        for (const LinTerm& t : l.terms) {
            if (!t.coeff.is_small()) return std::nullopt;
            const i64 c = t.coeff.small_val();
            if (c > kMaxCoeff || c < -kMaxCoeff) return std::nullopt;
            s.terms.push_back({t.term, c});
        }
        return s;
    }
    i64 coeff_of(Value t) const {
        for (const Term& x : terms)
            if (x.term == t) return x.coeff;
        return 0;
    }
    // this - m * o; false where it isn't small any more
    bool subtract(const Sum& o, i64 m) {
        constant -= i128(m) * o.constant;
        if (constant > kMaxConstant || constant < -kMaxConstant) return false;
        for (const Term& t : o.terms) {
            const i128 by = -i128(m) * t.coeff;
            bool found = false;
            for (Term& x : terms) {
                if (x.term != t.term) continue;
                const i128 c = i128(x.coeff) + by;
                if (c > kMaxCoeff || c < -kMaxCoeff) return false;
                x.coeff = i64(c);
                found = true;
                break;
            }
            if (found) continue;
            if (by > kMaxCoeff || by < -kMaxCoeff) return false;
            terms.push_back({t.term, i64(by)});
        }
        SmallVec<Term, 8> kept;
        for (const Term& x : terms)
            if (x.coeff != 0) kept.push_back(x);
        terms = kept;
        return terms.size() <= kMaxTerms;
    }
};

class Prover {
public:
    Prover(Value base, const Facts& facts) : facts_(facts), q_(&facts_) {
        for (const LinTerm& t : linear(base).terms) base_.push_back(t.term);
    }

    // (a and b can't wrap: every word they are made of below 2^64, or 2^64
    // rounded up to - also one both have, which says nothing of their
    // difference -, a at least 0; asked for one pair after another: what the
    // tests of the path say is gathered once)
    bool prove(const Sum& a, const Sum& b, const Sum& goal) {
        const bool fit = nonneg(a) && interval(b);
        if (fit && nonneg(goal)) return true;
        if (!gathered_) gather();
        gathered_ = true;
        if (!fit && !(nonneg(a) && interval(b))) return false;
        if (nonneg(goal)) return true;
        const usize told = tests_.size();
        tried_ = 0;
        roundings(goal);
        const bool follows = by_tests(goal, kMaxTests);
        tests_.resize(told);
        return follows;
    }

private:
    static constexpr u32 kMaxTests = 2;    // (the tests one proof uses)
    static constexpr u32 kMaxTried = 256;  // (the sums looked at)

    // t is below 2^64 as a word of a position of memory is: one of the
    // place's, or one the contract is given that is checked before every
    // position made of it
    bool of_position(Value t) const {
        for (Value o : base_)
            if (o == t) return true;
        const bool given = t.is(Op::CALLDATALOAD, 1) || t.is(Op::RETURNDATA_BYTES, 3) || t.is_name(NameKind::PARAM);
        return given && !unchecked(t);
    }
    // y, where the word r is y rounded down to a multiple of 2^k (`ceil32(n)`: n
    // + 31, k 5)
    struct Rounded {
        Sum of;
        i64 k;
    };
    static std::optional<Rounded> rounded(Value r) {
        if (!r.is(Op::MASK_SHL, 4) || !r[0].is_small() || !r[1].is_small() || r[2] != Value::small(0)) return std::nullopt;
        const i64 k = r[1].small_val();
        if (k < 1 || k > 16 || r[0].small_val() + k != 256) return std::nullopt;
        auto y = Sum::of(r[3]);
        if (!y) return std::nullopt;
        return Rounded{std::move(*y), k};
    }
    // the interval of the integer of s; nullopt where a word of it may be
    // 2^64 or more - but one that is rounded down, no more than its sum may be:
    // `ceil32(n)` is 2^64 for an n of 2^64 - 1
    struct Interval {
        i128 lo, hi;
    };
    std::optional<Interval> word(Value t) {
        static const EvmInt top = EvmInt::pow2(64);
        const Range w = q_.range(t, of_position(t) ? memory_top() : Top::Word);
        if (w.lo.sign() < 0 || !(w.lo < top)) return std::nullopt;
        Interval r{i128(*w.lo.to_u64()), w.hi < top ? i128(*w.hi.to_u64()) : -1};
        for (const Below& b : below_)
            if (b.word == t && (r.hi < 0 || b.most < r.hi)) r.hi = b.most;
        if (r.hi >= 0) return r;
        const auto y = rounded(t);
        if (!y) return std::nullopt;
        check_stack();
        const auto in = interval(y->of);
        if (!in || in->lo < 0 || in->hi > i128(1) << 65) return std::nullopt;
        return Interval{std::max<i128>(in->lo - ((i64(1) << y->k) - 1), 0), in->hi};
    }
    std::optional<Interval> interval(const Sum& s) {
        Interval r{s.constant, s.constant};
        for (const Sum::Term& t : s.terms) {
            const auto w = word(t.term);
            if (!w) return std::nullopt;
            r.lo += (t.coeff > 0 ? w->lo : w->hi) * t.coeff;
            r.hi += (t.coeff > 0 ? w->hi : w->lo) * t.coeff;
        }
        return r;
    }
    bool nonneg(const Sum& s) {
        const auto r = interval(s);
        return r && r->lo >= 0;
    }

    // the tests of the path as sums that are at least 0 - first the words
    // below something that is below 2^64 (an index below a length)
    void gather() {
        SmallVec<Fact, 32> v;
        facts_.to_vector(v);
        for (const bool bounds : {true, false}) {
            bounds_ = bounds;
            for (usize i = v.size(); i-- > 0;)
                if (v[i].kind == FactKind::Cond) test(v[i].a, true, 0);
        }
    }
    void test(Value c, bool holds, u32 depth) {
        while (c.is(Op::ISZERO, 1) || c.is(Op::BOOL, 1)) {
            holds ^= c.is(Op::ISZERO, 1);
            c = c[0];
        }
        if (!c.is_expr() || depth > 3) return;
        // (an AND that isn't 0: none of its operands is; an OR that is: all)
        if (c.is(holds ? Op::AND : Op::OR)) {
            for (Value e : c.args()) test(e, holds, depth + 1);
            return;
        }
        if (c.size() != 2) return;
        Value x = c[0], y = c[1];
        bool strict = false, sign = false;
        switch (c.op()) {
            case Op::SLT: sign = true; [[fallthrough]];
            case Op::LT: strict = true; break;
            case Op::SGT: sign = true; [[fallthrough]];
            case Op::GT: strict = true; std::swap(x, y); break;
            case Op::SLE: sign = true; [[fallthrough]];
            case Op::LE: break;
            case Op::SGE: sign = true; [[fallthrough]];
            case Op::GE: std::swap(x, y); break;
            default: return;
        }
        // (x < y doesn't hold: y <= x)
        if (!holds) {
            std::swap(x, y);
            strict = !strict;
        }
        const auto sx = Sum::of(x), sy = Sum::of(y);
        if (!sx || !sy) return;
        if (bounds_) {
            if (sign || sx->constant != 0 || sx->terms.size() != 1 || sx->terms[0].coeff != 1) return;
            if (const auto r = interval(*sy); r && r->lo >= 0) {
                below_.push_back({sx->terms[0].term, r->hi - (strict ? 1 : 0)});
            } else if (const Range w = q_.range(y, Top::Word); w.lo.sign() >= 0 && w.hi < EvmInt::pow2(64)) {
                // (what it is a sum of may be anything: a test bounds the sum)
                below_.push_back({sx->terms[0].term, i128(*w.hi.to_u64()) - (strict ? 1 : 0)});
            }
            return;
        }
        const auto rx = interval(*sx), ry = interval(*sy);
        // (each side the integer it reads as: below 2^255 in size, and not
        // negative where the words are compared as they are)
        if (!rx || !ry || (!sign && (rx->lo < 0 || ry->lo < 0))) return;
        Sum d = *sy;
        if (!d.subtract(*sx, 1)) return;
        d.constant -= strict ? 1 : 0;
        if (d.terms.empty()) return;
        // (integers: 32 * n - 32 * i - 1 >= 0 is 32 * n - 32 * i - 32 >= 0)
        i64 g = 0;
        for (const Sum::Term& t : d.terms) g = std::gcd(g, t.coeff);
        if (g > 1) {
            i128 rest = d.constant % g;
            if (rest < 0) rest += g;
            d.constant -= rest;
        }
        tests_.push_back(std::move(d));
    }

    // y rounded down to a multiple of 2^k is at most y and at least y - 2^k + 1:
    // of each such word of s (`ceil32(n)`: n + 31 rounded down), as tests
    void roundings(const Sum& s) {
        for (const Sum::Term& t : s.terms) {
            const Value r = t.term;
            const auto y = rounded(r);
            if (!y || !nonneg(y->of)) continue;
            Sum up;
            up.constant = (i64(1) << y->k) - 1;
            up.terms.push_back({r, 1});
            Sum down = y->of;
            if (up.subtract(y->of, 1)) tests_.push_back(std::move(up));
            Sum one;
            one.terms.push_back({r, 1});
            if (down.subtract(one, 1)) tests_.push_back(std::move(down));
        }
    }

    bool by_tests(const Sum& goal, u32 left) {
        for (const Sum& t : tests_)
            for (const Sum::Term& x : goal.terms) {
                const i64 c = t.coeff_of(x.term);
                if (c == 0 || (c > 0) != (x.coeff > 0) || x.coeff % c != 0) continue;
                if (++tried_ > kMaxTried) return false;
                poll();
                Sum rest = goal;
                if (!rest.subtract(t, x.coeff / c)) continue;
                if (nonneg(rest) || (left > 1 && by_tests(rest, left - 1))) return true;
            }
        return false;
    }

    const Facts facts_;
    RangeQuery q_;
    bool gathered_ = false;
    SmallVec<Value, 8> base_;  // (the words the place is made of)
    struct Below {
        Value word;
        i128 most;
    };
    std::vector<Below> below_;
    bool bounds_ = false;
    std::vector<Sum> tests_;
    u32 tried_ = 0;
};

}  // namespace

// What was asked, by the three words and the conditions - the reads of a copy come
// back at every walk -, and what the last lists of conditions say (Prover), each for
// a base: the context's, as the ranges they read.
struct ProverState final : ModuleState {
    struct Told {
        u64 facts = 0, base = 0;
        std::unique_ptr<Prover> prover;
    };
    Memo<Key2, u8> known;  // (the LIST of the words, the conditions' identity) -> 1: no, 2: yes
    std::array<Told, 4> told;
    u32 next = 0;
    void clear_caches() override {
        known.clear();
        for (Told& t : told) t = Told{};
    }
};

bool follows_le(Value a, Value b, Value base, const Facts& facts) {
    const auto sa = Sum::of(a), sb = Sum::of(b);
    if (!sa || !sb) return false;
    Sum goal = *sb;
    if (!goal.subtract(*sa, 1)) return false;
    // (the floors say nothing here)
    const Facts tests = facts.without_floors();
    const Key2 key{mk_list({a, b, base}).raw(), tests.identity()};
    if (const u8* k = cx().state<ProverState>().known.find(key)) return *k == 2;
    const auto prover = [&]() -> Prover& {
        ProverState& st = cx().state<ProverState>();
        for (ProverState::Told& t : st.told)
            if (t.prover && t.facts == tests.identity() && t.base == base.raw()) return *t.prover;
        ProverState::Told& t = st.told[st.next++ % st.told.size()];
        t = ProverState::Told{tests.identity(), base.raw(), std::make_unique<Prover>(base, tests)};
        return *t.prover;
    };
    try {
        const bool follows = prover().prove(*sa, *sb, goal);
        cx().state<ProverState>().known.put(key, follows ? 2 : 1);
        return follows;
    } catch (const DepthLimit&) {
        for (ProverState::Told& t : cx().state<ProverState>().told) t = ProverState::Told{};  // (one of them half told)
        return false;
    }
}

bool small_by_tests(Value x, const Facts& facts) {
    static const EvmInt top = EvmInt::pow2(64);
    RangeQuery q(&facts);
    const auto says = [&](const auto& self, Value c, bool holds, u32 depth) -> bool {
        while (c.is(Op::ISZERO, 1) || c.is(Op::BOOL, 1)) {
            holds ^= c.is(Op::ISZERO, 1);
            c = c[0];
        }
        if (!c.is_expr() || depth > 3) return false;
        // (an AND that isn't 0: none of its operands is; an OR that is: all)
        if (c.is(holds ? Op::AND : Op::OR)) {
            for (Value e : c.args())
                if (self(self, e, holds, depth + 1)) return true;
            return false;
        }
        if (c.size() != 2) return false;
        const bool less = c.is(Op::LT) || c.is(Op::LE), more = c.is(Op::GT) || c.is(Op::GE);
        if (!less && !more) return false;
        // (the side that is at most the other one)
        const u32 at = less == holds ? 0 : 1;
        return c[at] == x && c[1 - at] != x && q.range(c[1 - at], Top::Word).hi < top;
    };
    SmallVec<Fact, 32> v;
    facts.to_vector(v);
    for (const Fact& f : v)
        if (f.kind == FactKind::Cond && says(says, f.a, true, 0)) return true;
    return false;
}

}  // namespace pan::alg
