// Lot 3 (algebra B): value ranges, comparisons, truth values, path facts.
// Soundness by sampling: for random expressions over random leaves (edge
// words included), the concrete value lies in range(); a decided comparison
// holds on every sample; a decision under facts holds on every sample where
// the facts do. Wrap cases (x + 1 > x with x = 2^256 - 1) stay undecided.
#include <doctest/doctest.h>
#include <gmpxx.h>

#include <random>
#include <string>
#include <vector>

#include "algebra/compare.hpp"
#include "algebra/construct.hpp"
#include "algebra/eval.hpp"
#include "algebra/facts.hpp"
#include "algebra/linear.hpp"
#include "algebra/ranges.hpp"
#include "core/budget.hpp"
#include "core/context.hpp"
#include "core/dump.hpp"
#include "core/errors.hpp"
#include "core/evmint.hpp"

using namespace pan;
namespace A = pan::alg;

namespace {

struct Fixture {
    Budget budget{Budget::Limits{}};
    std::unique_ptr<Context> ctx;
    std::optional<ContextScope> scope;
    Fixture() {
        init();
        budget.attach_thread();
        ctx = Context::create(budget);
        scope.emplace(*ctx);
    }
    ~Fixture() {
        scope.reset();
        ctx.reset();
        budget.detach_thread();
    }
};

Value pow2(u32 k) { return EvmInt::pow2(k).value(); }
EvmInt I(const Word256& w) { return w.to_int(); }
std::string hexw(const Word256& w) {
    static const char* d = "0123456789abcdef";
    std::string s = "0x";
    for (int i = 3; i >= 0; --i)
        for (int j = 60; j >= 0; j -= 4) s += d[(w.limb[i] >> j) & 15];
    return s;
}
std::string str(const EvmInt& x) {
    if (const mpz_class* z = x.big()) return z->get_str(16);
    return std::to_string(x.to_i64());
}
std::string str(const A::Range& r) { return "[" + str(r.lo) + ", " + str(r.hi) + "]"; }
const char* tstr(Tri t) { return t == Tri::True ? "True" : t == Tri::False ? "False" : "None"; }

// The leaves' values within what the ranges assume of an execution: the
// BOUNDED leaves below 2^64, addresses below 2^160, mem[64] at least 0x60
// (the free memory pointer), truth values 0 / 1, STORAGE(size, off, slot) a
// field of a word of the slot; anything else a word of (seed, its hash) -
// edge words included (RandomEnv's). Given leaves: a value in their range.
struct TestEnv final : A::Env {
    u64 seed;
    u64 state_seed;  // the reads of state (F_VOLATILE): another moment, another state
    std::vector<std::pair<Value, std::pair<EvmInt, EvmInt>>> ranges;  // leaf -> [lo, hi]
    std::vector<std::pair<Value, Word256>> fixed;                       // name -> its value
    explicit TestEnv(u64 s) : seed(s), state_seed(s) {}

    static Word256 in_range(const EvmInt& lo, const EvmInt& hi, const Word256& w) {
        // lo, hi, lo + 1, hi - 1, or lo + (w mod (hi - lo + 1))
        EvmInt span = hi - lo + EvmInt(1);
        switch (w.limb[1] % 6) {
            case 0: return Word256::from_int(lo);
            case 1: return Word256::from_int(hi);
            case 2: return Word256::from_int(hi - lo >= EvmInt(1) ? lo + EvmInt(1) : lo);
            case 3: return Word256::from_int(hi - lo >= EvmInt(1) ? hi - EvmInt(1) : hi);
            default: return Word256::from_int(lo + pymod(w.to_int(), span));
        }
    }

    std::optional<Word256> value(Value v, A::Evaluator& ev) override {
        for (auto& [x, w] : fixed)
            if (x == v) return w;
        // (a loop's variable moves as the state does)
        const u64 sd = v.has_flags(F_VOLATILE) || v.is_name(NameKind::LOOP) ? state_seed : seed;
        for (auto& [x, r] : ranges)
            if (x == v) return in_range(r.first, r.second, A::RandomEnv::word_for(sd ^ 0x77, v.hash()));
        if (v.is(Op::STORAGE, 3) && v[0].is_small() && v[1].is_small() && v[0].small_val() >= 0 &&
            v[1].small_val() >= 0) {
            auto slot = ev.try_eval(v[2]);
            if (!slot) return std::nullopt;
            u64 h = 0x51ed2701;
            for (u64 l : slot->limb) h = h * 0x9e3779b97f4a7c15ull ^ l;
            Word256 s = A::RandomEnv::word_for(sd ^ 0x5707a6e, h);
            i64 size = v[0].small_val(), off = v[1].small_val();
            if (off >= 256) return Word256{};
            return pan::band(pan::shr(Word256::of(u64(off)), s), A::mask_word(size, 0));
        }
        Word256 w = A::RandomEnv::word_for(sd, v.hash());
        if (info(v.op()).sort == Sort::Bool) return Word256::of(w.limb[0] & 1);
        if (v.is_leaf()) {
            switch (v.op()) {
                case Op::CALLDATASIZE: case Op::RETURNDATASIZE: case Op::CODESIZE: case Op::MSIZE: case Op::GAS:
                    return Word256::of(w.limb[0]);
                case Op::ADDRESS: case Op::CALLER: case Op::ORIGIN: case Op::COINBASE: case Op::CREATE_ADDRESS:
                    return pan::band(w, A::mask_word(160, 0));
                default:
                    break;
            }
        }
        if (v.is_name(NameKind::MSIZE_VAR)) return Word256::of(w.limb[0]);
        if (v.is(Op::MEM, 1) && v[0] == V("(range 64 32)") && w < Word256::of(0x60)) return Word256::of(0x60 + w.limb[0] % 64);
        return w;
    }
};

Word256 ev(Value v, TestEnv& env) {
    A::Evaluator e(env);
    return e(v);
}

// random expressions (raw: normalized by the caller), lot 2's distributions
struct Gen {
    std::mt19937_64 rng;
    int max_depth = 3;
    explicit Gen(u64 seed, int depth = 3) : rng(seed), max_depth(depth) {}
    u64 next() { return rng(); }
    u64 below(u64 n) { return next() % n; }
    bool chance(u64 num, u64 den) { return below(den) < num; }

    Value rint() {
        static const i64 small_list[] = {0, 1, 2, 3, 4, 5, 7, 8, 16, 31, 32, 64, 96, 128, 160, 224, 248, 251,
                                         253, 255, 256, 257, 288, 300, -1, -4, -8, -32, -256, -255};
        switch (below(9)) {
            case 0: case 1: case 2: case 3:
                return mk_int(small_list[below(std::size(small_list))]);
            case 4: case 5:
                return mk_int(i64(below(601)) - 300);
            case 6: {
                u32 k = u32(below(257));
                EvmInt v = EvmInt::pow2(k) - EvmInt(i64(below(2)));
                if (chance(1, 4)) v = -v;
                return Word256::from_int(v).to_value();
            }
            case 7: {
                u32 s = u32(below(257)), o = u32(below(257));
                EvmInt m = EvmInt::mask(s, o).mod_2exp(256);
                if (chance(1, 3)) m = (~m).mod_2exp(256);
                return m.value();
            }
            default: {
                Word256 w{{next(), next(), next(), next()}};
                return w.to_value();
            }
        }
    }

    Value ratom() {
        switch (below(18)) {
            case 0: return mk(Op::CALLDATALOAD, mk_int(4));
            case 1: return mk(Op::CALLDATALOAD, mk_int(36));
            case 2: return mk(Op::CALLDATALOAD, mk(Op::ADD, mk_int(4), mk(Op::CALLDATALOAD, mk_int(4))));
            case 3: return Value::leaf(Op::CALLVALUE);
            case 4: return Value::leaf(Op::CALLDATASIZE);
            case 5: return Value::leaf(Op::CALLER);
            case 6: return Value::name(NameKind::TMP, 1);
            case 7: return Value::name(NameKind::TMP, 2);
            case 8: return Value::leaf(Op::RETURNDATASIZE, 1);
            case 9: return mk(Op::STORAGE, mk_int(256), mk_int(0), mk_int(5));
            case 10: return mk(Op::STORAGE, mk_int(160), mk_int(0), mk_int(3));
            case 11: return mk(Op::STORAGE, mk_int(8), mk_int(160), mk_int(3));
            case 12: return mk(Op::MEM, mk(Op::RANGE, mk_int(64), mk_int(32)));
            case 13: return mk(Op::SHA3, mk_int(1));
            case 14: return Value::leaf(Op::CALL_SUCCESS, 1);
            case 15: return Value::leaf(Op::GAS);
            case 16: return Value::name(NameKind::MSIZE_VAR, 0);
            default: return Value::name(NameKind::LOOP, 7);
        }
    }

    Value leafish() { return chance(1, 3) ? rint() : ratom(); }

    Value rshift(int depth) {
        if (chance(1, 8)) return rexp(depth + 1);
        if (chance(1, 10)) return rint();
        return mk_int(i64(below(300)));
    }

    Value rfield(int which) {
        static const i64 sizes[] = {1, 8, 16, 32, 64, 96, 160, 224, 248, 251, 253, 255, 256};
        static const i64 offs[] = {0, 0, 0, 3, 5, 8, 16, 32, 96, 160};
        static const i64 shls[] = {0, 0, 0, 1, 3, 5, 32, 96, -3, -5, -32, -96, 8, 16};
        switch (which) {
            case 0: return mk_int(sizes[below(std::size(sizes))]);
            case 1: return mk_int(offs[below(std::size(offs))]);
            default: return mk_int(shls[below(std::size(shls))]);
        }
    }

    Value rexp(int depth = 0) {
        if (depth > max_depth || chance(3, 10)) return leafish();
        auto sub = [&] { return rexp(depth + 1); };
        switch (below(32)) {
            case 0: case 1: case 2: case 3: {
                u32 n = 2 + u32(below(3));
                std::vector<Value> a;
                for (u32 i = 0; i < n; ++i) a.push_back(chance(1, 3) ? rint() : sub());
                return mk(Op::ADD, a);
            }
            case 4: case 5: {
                if (chance(2, 3)) return mk(Op::MUL, rint(), sub());
                return mk(Op::MUL, sub(), sub());
            }
            case 6: return mk(Op::SUB, sub(), sub());
            case 7: return mk(Op::DIV, sub(), chance(1, 2) ? rint() : sub());
            case 8: return mk(Op::SDIV, sub(), chance(1, 2) ? rint() : sub());
            case 9: return mk(Op::MOD, sub(), chance(1, 2) ? rint() : sub());
            case 10: return mk(Op::SMOD, sub(), chance(1, 2) ? rint() : sub());
            case 11: return mk(chance(1, 2) ? Op::ADDMOD : Op::MULMOD, sub(), sub(), sub());
            case 12: return mk(Op::EXP, chance(1, 2) ? rint() : sub(), chance(1, 2) ? rshift(depth) : sub());
            case 13: {
                static const i64 bs[] = {0, 1, 3, 15, 19, 30, 31, 32, -1};
                Value b = chance(4, 5) ? mk_int(bs[below(std::size(bs))]) : sub();
                return mk(Op::SIGNEXTEND, b, sub());
            }
            case 14: case 15: {
                static const Op cmps[] = {Op::LT, Op::GT, Op::SLT, Op::SGT, Op::EQ, Op::LE, Op::GE, Op::SLE, Op::SGE};
                Value a = sub(), b = chance(1, 5) ? a : sub();
                return mk(cmps[below(9)], a, b);
            }
            case 16: return mk(Op::ISZERO, sub());
            case 17: {
                Value m = chance(1, 2) ? rint() : sub();
                return chance(1, 2) ? mk(Op::AND, sub(), m) : mk(Op::AND, m, sub());
            }
            case 18: return mk(Op::OR, sub(), sub());
            case 19: return mk(Op::XOR, sub(), sub());
            case 20: return mk(Op::NOT, sub());
            case 21: return mk(Op::BYTE, chance(4, 5) ? mk_int(i64(below(34))) : sub(), sub());
            case 22: return mk(Op::SHL, rshift(depth), sub());
            case 23: return mk(Op::SHR, rshift(depth), sub());
            case 24: return mk(Op::SAR, rshift(depth), sub());
            case 25: return mk(Op::CLZ, sub());
            case 26: case 27: return mk(Op::MASK_SHL, rfield(0), rfield(1), rfield(2), sub());
            case 28: return mk(chance(1, 2) ? Op::MAX : Op::MIN, sub(), sub());
            case 29: return mk(chance(1, 2) ? Op::LAND : Op::LOR, sub(), sub());
            default: {
                // ceil32 / floor32 shapes around a value (the mask readings)
                Value x = chance(1, 2) ? ratom() : sub();
                switch (below(4)) {
                    case 0: return mk(Op::MASK_SHL, mk_int(251), mk_int(5), mk_int(0), mk(Op::ADD, mk_int(31), x));
                    case 1: return mk(Op::MASK_SHL, mk_int(251), mk_int(5), mk_int(0), x);
                    case 2: return mk(Op::ADD, x, mk(Op::MUL, mk_int(-1), mk(Op::MASK_SHL, mk_int(5), mk_int(0), mk_int(0), x)));
                    default: return mk(Op::MASK_SHL, mk_int(248), mk_int(0), mk_int(8), x);
                }
            }
        }
    }

    // b made from a: a itself moved by a constant, a mask of it, a sum with
    // it, or another expression
    Value related(Value a) {
        switch (below(7)) {
            case 0: return A::add(a, rint());
            case 1: return A::add(a, mk_int(i64(below(64)) - 32));
            case 2: return A::mask(251, 5, 0, A::add(a, mk_int(31)));
            case 3: return A::mask(251, 5, 0, a);
            case 4: return A::add(a, A::normalize(rexp(2)));
            case 5: return A::normalize(rexp());
            default: return A::sub(A::normalize(rexp(2)), a);
        }
    }
};

constexpr u64 kSeeds[] = {1, 2, 3, 0x9e37, 77, 1234567, 42, 0xdead, 5, 6, 7, 8, 9, 10, 11, 12};

bool holds(Op op, const Word256& a, const Word256& b) {
    const Word256 xs[2] = {a, b};
    auto r = A::eval_op(op, std::span<const Word256>(xs, 2));
    return r && !r->is_zero();
}

}  // namespace

// ------------------------------------------------------------------ soundness

TEST_CASE("ranges: random expressions evaluate within their range") {
    Fixture f;
    Gen g(20261019);
    int bad = 0, cases = 0, narrow = 0;
    for (int i = 0; i < 5000 && bad < 6; ++i) {
        Value e = A::normalize(g.rexp());
        A::Range r = A::range(e);
        CHECK_MESSAGE(r.is_word(), dump(e), " ", str(r));
        if (!(r == A::Range::word())) ++narrow;
        for (u64 s : kSeeds) {
            TestEnv env(s);
            Word256 w = ev(e, env);
            ++cases;
            if (!r.contains(I(w))) {
                ++bad;
                FAIL_CHECK("outside its range: ", dump(e), " = ", hexw(w), " not in ", str(r), " (seed ", s, ")");
                break;
            }
        }
    }
    CHECK(bad == 0);
    MESSAGE("ranges: ", cases, " evaluations, ", narrow, " of 5000 ranges narrower than a word");
}

TEST_CASE("ranges: decided comparisons hold on every sample") {
    Fixture f;
    Gen g(77001);
    int bad = 0, decided = 0, total = 0;
    static const Op ops[] = {Op::LT, Op::LE, Op::EQ, Op::SLT, Op::SLE, Op::GT, Op::GE, Op::SGT, Op::SGE};
    for (int i = 0; i < 4000 && bad < 6; ++i) {
        Value a = A::normalize(g.rexp(1));
        Value b = g.related(a);
        if (g.chance(1, 2)) std::swap(a, b);
        for (Op op : ops) {
            ++total;
            Tri t = A::decide_cmp(op, a, b);
            if (t == Tri::None) continue;
            ++decided;
            for (u64 s : kSeeds) {
                TestEnv env(s);
                const bool h = holds(op, ev(a, env), ev(b, env));
                if (h != (t == Tri::True)) {
                    ++bad;
                    FAIL_CHECK("wrong decision ", std::string(tstr(t)), " of ", std::string(op_name(op)), " ", dump(a), " ", dump(b), " (seed ", s,
                               ": ", hexw(ev(a, env)), " ", hexw(ev(b, env)), ")");
                    break;
                }
            }
        }
        // the differences' ranges
        A::Range d = A::word_diff(a, b);
        for (u64 s : kSeeds) {
            TestEnv env(s);
            EvmInt x = I(ev(b, env)) - I(ev(a, env));
            if (!d.contains(x)) {
                ++bad;
                FAIL_CHECK("word_diff ", dump(a), " ", dump(b), " = ", str(x), " not in ", str(d));
                break;
            }
        }
    }
    CHECK(bad == 0);
    MESSAGE("comparisons: ", decided, " of ", total, " decided");
}

TEST_CASE("ranges: python's integers (int_range, int_diff_sign) hold on every sample") {
    Fixture f;
    Gen g(4242);
    int bad = 0;
    // the integer of a linear form: constant + sum(coeff * word(term))
    auto integer = [](Value v, TestEnv& env) {
        A::Linear l = A::linear(v);
        EvmInt x(l.constant);
        for (usize i = 0; i < l.terms.size(); ++i) x = x + l.coeff_int(i) * I(ev(l.terms[i].term, env));
        return x;
    };
    for (int i = 0; i < 3000 && bad < 6; ++i) {
        Value a = A::normalize(g.rexp(2));
        Value b = g.related(a);
        A::Range ra = A::int_range(A::linear(a));
        A::SignRange s = A::int_diff_sign(a, b);
        for (u64 seed : kSeeds) {
            TestEnv env(seed);
            EvmInt ia = integer(a, env), ib = integer(b, env);
            if (!ra.contains(ia)) {
                ++bad;
                FAIL_CHECK("int_range ", dump(a), " = ", str(ia), " not in ", str(ra));
                break;
            }
            int sd = (ib - ia).sign();
            if ((s.pos() && sd <= 0) || (s.nonneg() && sd < 0) || (s.neg() && sd >= 0) || (s.nonpos() && sd > 0)) {
                ++bad;
                FAIL_CHECK("int_diff_sign ", dump(a), " ", dump(b), " sign ", sd);
                break;
            }
        }
    }
    CHECK(bad == 0);
}

TEST_CASE("ranges: decisions under facts hold wherever the facts do") {
    Fixture f;
    Gen g(99);
    std::mt19937_64 rng(5);
    // leaves with known ranges, and the conditions that say so
    const Value x = V("(calldataload 4)"), y = V("(calldataload 36)"), z = V("tmp1"), w = V("(storage 256 0 5)");
    int bad = 0, decided = 0, total = 0, samples_used = 0;
    for (int round = 0; round < 400 && bad < 6; ++round) {
        std::vector<std::pair<Value, std::pair<EvmInt, EvmInt>>> rs;
        A::Facts facts;
        auto bound_leaf = [&](Value leaf) {
            // one of: x < c, x <= c, x > c, x >= c, x == c (c small or near 2^256)
            static const i64 cs[] = {1, 2, 10, 32, 100, 255, 1000, 1 << 20};
            EvmInt c = rng() % 5 == 0 ? word_max() - EvmInt(i64(rng() % 40)) : EvmInt(cs[rng() % std::size(cs)]);
            Value cv = c.value();
            switch (rng() % 5) {
                case 0: rs.push_back({leaf, {EvmInt(0), c - EvmInt(1)}}); facts = facts.with_cond(A::cmp(Op::LT, leaf, cv)); break;
                case 1: rs.push_back({leaf, {EvmInt(0), c}}); facts = facts.with_cond(A::cmp(Op::LE, leaf, cv)); break;
                case 2:
                    rs.push_back({leaf, {c, word_max()}});
                    facts = facts.with_cond(A::iszero(A::cmp(Op::LT, leaf, cv)));
                    break;
                case 3:
                    if (c == word_max()) c = c - EvmInt(1);
                    rs.push_back({leaf, {c + EvmInt(1), word_max()}});
                    facts = facts.with_cond(A::cmp(Op::GT, leaf, c.value()));
                    break;
                default: rs.push_back({leaf, {c, c}}); facts = facts.with_cond(A::cmp(Op::EQ, leaf, cv)); break;
            }
        };
        for (Value leaf : {x, y, z, w})
            if (rng() % 3) bound_leaf(leaf);
        // a relational fact sometimes (checked by rejection)
        Value rel;
        if (rng() % 3 == 0) {
            rel = A::cmp(rng() % 2 ? Op::LT : Op::LE, rng() % 2 ? x : A::add(x, mk_int(i64(rng() % 5))), y);
            facts = facts.with_cond(rel);
        }
        for (int q = 0; q < 12; ++q) {
            // queries over the leaves
            Value a = std::vector<Value>{x, y, z, w}[rng() % 4];
            Value b;
            switch (rng() % 6) {
                case 0: b = A::add(a, mk_int(i64(rng() % 7) - 3)); break;
                case 1: b = mk_int(i64(rng() % 300)); break;
                case 2: b = std::vector<Value>{x, y, z, w}[rng() % 4]; break;
                case 3: b = A::add(std::vector<Value>{x, y, z, w}[rng() % 4], mk_int(i64(rng() % 40))); break;
                case 4: b = A::mask(251, 5, 0, A::add(a, mk_int(31))); break;
                default: b = A::normalize(g.rexp(1)); break;
            }
            if (rng() % 3 == 0) a = A::add(a, mk_int(i64(rng() % 33)));
            static const Op ops[] = {Op::LT, Op::LE, Op::EQ, Op::GT, Op::GE, Op::SLT, Op::SGE};
            Op op = ops[rng() % std::size(ops)];
            Value cond = A::cmp(op, a, b);
            if (rng() % 4 == 0) cond = A::iszero(cond);
            if (rng() % 5 == 0) cond = A::bor(cond, A::cmp(Op::LT, a, mk_int(i64(rng() % 50))));
            ++total;
            Tri t = A::eval_bool(cond, &facts);
            if (t == Tri::None) continue;
            ++decided;
            for (u64 s = 0; s < 48; ++s) {
                TestEnv env(s * 7919 + u64(round));
                env.ranges = rs;
                if (!rel.nil() && ev(rel, env).is_zero()) continue;  // the facts don't hold there
                ++samples_used;
                const bool h = !ev(cond, env).is_zero();
                if (h != (t == Tri::True)) {
                    ++bad;
                    FAIL_CHECK("wrong decision ", std::string(tstr(t)), " of ", dump(cond), " under facts (seed ", s, ")");
                    break;
                }
            }
        }
    }
    CHECK(bad == 0);
    MESSAGE("facts: ", decided, " of ", total, " decided, ", samples_used, " samples");
}

// ------------------------------------------------------------------ the wrap

TEST_CASE("ranges: sums that may wrap decide nothing") {
    Fixture f;
    const Value x = V("(calldataload 4)"), s0 = V("(storage 256 0 0)");
    // x + 1 > x: false for x = 2^256 - 1
    CHECK(A::lt(x, A::add(x, mk_int(1))) == Tri::None);
    CHECK(A::eval_bool(A::cmp(Op::GT, A::add(x, mk_int(1)), x)) == Tri::None);
    CHECK(A::eval_bool(A::cmp(Op::LT, x, A::add(x, mk_int(1)))) == Tri::None);
    // python's own unsoundness: stor0 <= stor0 + 1
    CHECK(A::le(s0, A::add(s0, mk_int(1))) == Tri::None);
    CHECK(A::eval_bool(A::cmp(Op::LE, s0, A::add(s0, mk_int(1)))) == Tri::None);
    // x - 1 < x: false for x = 0
    CHECK(A::lt(A::sub(x, mk_int(1)), x) == Tri::None);
    // never equal, whatever wraps: a difference that is a constant
    CHECK(A::eq(x, A::add(x, mk_int(1))) == Tri::False);
    CHECK(A::eq(A::add(x, mk_int(5)), A::add(x, mk_int(5))) == Tri::True);
    // ceil32(x) >= x: false for x past 2^256 - 32 (it wraps to 0)
    Value c32 = A::mask(251, 5, 0, A::add(x, mk_int(31)));
    CHECK(A::le(x, c32) == Tri::None);
    // but ceil32(x) - x is in [0, 31] as a word
    CHECK(A::range(A::sub(c32, x)) == A::Range::of(EvmInt(0), EvmInt(31)));
    // the integer of x + 1 isn't a word; its word is any word
    CHECK(A::range(A::add(x, mk_int(1))) == A::Range::word());
    CHECK(A::int_range(A::add(x, mk_int(1))) == A::Range::of(EvmInt(1), two_256()));
    CHECK(!A::is_word(A::add(x, mk_int(1))));
}

TEST_CASE("ranges: sums that can't wrap decide") {
    Fixture f;
    const Value cds = V("calldatasize"), x = V("(calldataload 4)");
    CHECK(A::range(cds) == A::Range::bits(64));
    CHECK(A::range(A::add(cds, mk_int(1))) == A::Range::of(EvmInt(1), EvmInt::pow2(64)));
    CHECK(A::lt(cds, A::add(cds, mk_int(1))) == Tri::True);
    CHECK(A::lt(A::add(cds, mk_int(1)), cds) == Tri::False);
    CHECK(A::le(cds, A::mask(251, 5, 0, A::add(cds, mk_int(31)))) == Tri::True);
    CHECK(A::eval_bool(A::cmp(Op::GT, A::add(cds, mk_int(32)), cds)) == Tri::True);
    // x - 1 where x >= 1 is known: below x
    A::Facts k = A::Facts().with_cond(A::iszero(A::iszero(x)));
    CHECK(A::lt(A::sub(x, mk_int(1)), x, A::Top::Word, &k) == Tri::True);
    // x + 1 > x where x < 10 is known
    A::Facts k10 = A::Facts().with_cond(A::cmp(Op::LT, x, mk_int(10)));
    CHECK(A::eval_bool(A::cmp(Op::GT, A::add(x, mk_int(1)), x), &k10) == Tri::True);
    CHECK(A::range(A::add(x, mk_int(1)), A::Top::Word, &k10) == A::Range::of(EvmInt(1), EvmInt(10)));
    // a negative constant: the word of x - 5 where x >= 5
    A::Facts k5 = A::Facts().with_cond(A::iszero(A::cmp(Op::LT, x, mk_int(5))));
    CHECK(A::range(A::sub(x, mk_int(5)), A::Top::Word, &k5) == A::Range::of(EvmInt(0), word_max() - EvmInt(5)));
    // -x where x >= 1: 2^256 - x
    CHECK(A::range(A::neg(x), A::Top::Word, &k) == A::Range::of(EvmInt(1), word_max()));
}

// ------------------------------------------------------------------ the shapes

TEST_CASE("ranges: leaves, masks and the other operations") {
    Fixture f;
    CHECK(A::range(V("caller")) == A::Range::bits(160));
    CHECK(A::range(V("(mask_shl 160 0 0 (calldataload 4))")) == A::Range::bits(160));
    CHECK(A::range(V("(lt (calldataload 4) 5)")) == A::Range::bits(1));
    CHECK(A::range(V("(storage 8 160 3)")) == A::Range::bits(8));
    CHECK(A::range(V("(mod (calldataload 4) 32)")) == A::Range::of(EvmInt(0), EvmInt(31)));
    CHECK(A::range(V("(div calldatasize 32)")) == A::Range::of(EvmInt(0), (EvmInt::pow2(64) - EvmInt(1)) >> 5));
    CHECK(A::range(V("(byte 3 (calldataload 4))")) == A::Range::bits(8));
    CHECK(A::range(V("(clz (calldataload 4))")) == A::Range::of(EvmInt(0), EvmInt(256)));
    // floor32 of a 64-bit word: monotone
    CHECK(A::range(A::mask(251, 5, 0, V("calldatasize"))) ==
          A::Range::of(EvmInt(0), EvmInt::pow2(64) - EvmInt(32)));
    // 8 * uint8(x)
    CHECK(A::range(A::mask(8, 0, 3, V("(calldataload 4)"))) == A::Range::of(EvmInt(0), EvmInt(255 * 8)));
    // a product of two small words
    CHECK(A::range(A::mul(V("(mask_shl 8 0 0 (calldataload 4))"), V("(mask_shl 8 0 0 (calldataload 36))"))) ==
          A::Range::of(EvmInt(0), EvmInt(255 * 255)));
    // exp
    CHECK(A::range(A::exp(mk_int(2), V("(mask_shl 3 0 0 (calldataload 4))"))) == A::Range::of(EvmInt(1), EvmInt(128)));
    // max / min of ranges
    CHECK(A::range(A::max({V("(mask_shl 8 0 0 caller)"), mk_int(1000)})) == A::Range::of(EvmInt(1000), EvmInt(1000)));
    // the word at 0x40: nothing assumed (docs/alloc-floor.md part 3)
    CHECK(A::range(V("(mem (range 64 32))")) == A::Range::word());
    // range_bits
    CHECK(A::range_bits(V("calldatasize")) == 64);
    CHECK(A::range_bits(V("(add 1 calldatasize)")) == 65);
    CHECK(A::range_bits(mk_int(0)) == 0);
    CHECK(A::max_value_bits(V("caller")) == 160);
}

TEST_CASE("ranges: python's integers") {
    Fixture f;
    const Value x = V("(calldataload 4)");
    CHECK(A::int_range(A::sub(x, mk_int(1))) == A::Range::of(EvmInt(-1), word_max() - EvmInt(1)));
    CHECK(!A::is_word(A::sub(x, mk_int(1))));
    CHECK(A::is_word(V("calldatasize")));
    CHECK(A::shift_sign(mk_int(0)) == 0);
    CHECK(A::shift_sign(V("calldatasize")) == 1);
    CHECK(A::shift_sign(A::neg(V("calldatasize"))) == -1);
    CHECK(A::shift_sign(A::sub(V("calldatasize"), mk_int(5))) == std::nullopt);
    CHECK(A::ge_zero(A::linear(A::sub(V("calldatasize"), mk_int(5)))) == Tri::None);
    CHECK(A::ge_zero(A::linear(A::add(V("calldatasize"), mk_int(5)))) == Tri::True);
    CHECK(A::gt_zero(A::linear(A::neg(V("calldatasize")))) == Tri::False);
    // python lt_op on sums: x < x + 1 as integers (no wrap there)
    CHECK(A::int_lt(x, A::add(x, mk_int(1))) == Tri::True);
    CHECK(A::int_le(A::add(x, mk_int(1)), x) == Tri::False);
    // below the largest of a max
    CHECK(A::int_lt(V("(mask_shl 8 0 0 caller)"), A::max({mk_int(300), V("calldatasize")})) == Tri::True);
}

TEST_CASE("ranges: the variables and the memory top") {
    Fixture f;
    const Value t1 = V("tmp1"), t2 = V("tmp2"), l7 = V("loop7");
    std::vector<std::pair<Value, Value>> vals = {
        {t1, mk_int(5)}, {t1, mk_int(10)}, {t2, A::add(t1, mk_int(1))}, {l7, mk_int(0)}, {l7, A::add(l7, mk_int(1))}};
    std::vector<Value> small = {V("(calldataload 36)")};
    A::set_variables(vals, small);
    CHECK(A::range(t1) == A::Range::of(EvmInt(5), EvmInt(10)));
    CHECK(A::range(t2) == A::Range::of(EvmInt(6), EvmInt(11)));
    CHECK(A::range(l7) == A::Range::word());  // cyclic: a loop's counter
    // (tmp2 = tmp1 + 1, but tmp1 has two values: set in a loop, it may have
    // moved since tmp2 was - not substituted; python's ranges can't either)
    CHECK(A::lt(t1, t2) == Tri::None);
    CHECK(A::eval_bool(A::cmp(Op::LT, t1, mk_int(11))) == Tri::True);
    // the memory top: unchecked words aren't below 2^64, the small ones are
    CHECK(A::unchecked(V("(calldataload 4)")));
    CHECK(!A::unchecked(V("(calldataload 36)")));
    CHECK(A::unchecked(A::add(V("(calldataload 4)"), mk_int(4))));
    CHECK(!A::unchecked(V("(storage 256 0 1)")));
    CHECK(A::memory_range(V("(storage 256 0 1)")) == A::Range::bits(64));
    CHECK(A::memory_range(V("(calldataload 4)")) == A::Range::word());
    CHECK(A::memory_range(V("(calldataload 36)")) == A::Range::bits(64));
    CHECK(A::memory_range(A::add(V("(storage 256 0 1)"), mk_int(32))) ==
          A::Range::of(EvmInt(32), EvmInt::pow2(64) + EvmInt(31)));
    CHECK(A::range(A::add(V("(storage 256 0 1)"), mk_int(32))) == A::Range::word());
    CHECK(A::lt(V("(storage 256 0 1)"), A::add(V("(storage 256 0 1)"), mk_int(32)), A::Top::Memory) == Tri::True);
    // a mask of -x: not clamped
    CHECK(A::memory_range(A::mask(5, 0, 0, A::neg(V("(storage 256 0 1)")))) == A::Range::bits(5));
    // a compaction keeps the variables (their values imported)
    {
        std::vector<std::pair<Value, Value>> v2 = {{t1, mk_int(5)}, {t2, V("(add 1 calldatasize)")}};
        A::set_variables(v2, {});
        Value roots[1] = {t1};
        cx().compact(roots);
        CHECK(A::range(t1) == A::Range::of(EvmInt(5), EvmInt(5)));
        CHECK(A::range(t2) == A::Range::of(EvmInt(1), EvmInt::pow2(64)));
    }
    A::clear_variables();
    CHECK(A::range(t1) == A::Range::word());
}

// ------------------------------------------------------------------ truth, max, min

TEST_CASE("ranges: eval_bool, is_zero, decide") {
    Fixture f;
    const Value x = V("(calldataload 4)"), y = V("(calldataload 36)");
    CHECK(A::eval_bool(mk_int(5)) == Tri::True);
    CHECK(A::eval_bool(V("(iszero 0)")) == Tri::True);
    CHECK(A::eval_bool(V("caller")) == Tri::None);
    CHECK(A::eval_bool(A::cmp(Op::LT, V("caller"), pow2(160))) == Tri::True);
    CHECK(A::eval_bool(A::cmp(Op::GT, V("calldatasize"), pow2(64))) == Tri::False);
    // python's rule: x < 10 known decides x < 20
    A::Facts k = A::Facts().with_cond(A::cmp(Op::LT, x, mk_int(10)));
    CHECK(A::eval_bool(A::cmp(Op::LT, x, mk_int(20)), &k) == Tri::True);
    CHECK(A::eval_bool(A::cmp(Op::LT, x, mk_int(5)), &k) == Tri::None);
    CHECK(A::eval_bool(A::cmp(Op::GT, x, mk_int(15)), &k) == Tri::False);
    CHECK(A::eval_bool(A::cmp(Op::EQ, x, mk_int(15)), &k) == Tri::False);
    CHECK(A::eval_bool(A::iszero(A::cmp(Op::LT, x, mk_int(10))), &k) == Tri::False);
    CHECK(k.is_known(A::cmp(Op::LT, x, mk_int(10))) == Tri::True);
    // a relational fact: x < y known, so x < y + 1 where y + 1 can't wrap (y < 2^255)
    A::Facts r = A::Facts().with_cond(A::cmp(Op::LT, x, y)).with_cond(A::cmp(Op::LT, y, pow2(255)));
    CHECK(A::eval_bool(A::cmp(Op::LT, x, A::add(y, mk_int(1))), &r) == Tri::True);
    CHECK(A::eval_bool(A::cmp(Op::LE, x, y), &r) == Tri::True);
    CHECK(A::eval_bool(A::cmp(Op::EQ, x, y), &r) == Tri::False);
    CHECK(A::eval_bool(A::cmp(Op::GE, x, y), &r) == Tri::False);
    // facts of an AND: each of them
    A::Facts both = A::Facts().with_cond(A::band(A::cmp(Op::LT, x, mk_int(3)), A::cmp(Op::GT, y, mk_int(7))));
    CHECK(A::eval_bool(A::cmp(Op::LT, x, mk_int(3)), &both) == Tri::True);
    CHECK(A::eval_bool(A::cmp(Op::GT, y, mk_int(5)), &both) == Tri::True);
    // a nonzero word known
    A::Facts nz = A::Facts().with_cond(x);
    CHECK(A::eval_bool(A::iszero(x), &nz) == Tri::False);
    CHECK(A::eval_bool(A::cmp(Op::GT, x, mk_int(0)), &nz) == Tri::True);
    // is_zero, decide
    CHECK(A::is_zero(A::cmp(Op::LT, x, mk_int(20)), &k) == mk_int(0));
    CHECK(A::is_zero(A::cmp(Op::LT, x, mk_int(5)), &k) == A::iszero(A::cmp(Op::LT, x, mk_int(5))));
    Value c = A::bor(A::cmp(Op::LT, x, mk_int(5)), A::cmp(Op::GT, x, mk_int(50)));
    CHECK(A::decide(c, &k) == A::cmp(Op::LT, x, mk_int(5)));
    CHECK(A::decide(c, nullptr) == c);
    CHECK(k.decided(A::cmp(Op::LT, x, mk_int(20))) == mk_int(1));
    // what decided them
    A::EvalStats s0 = A::eval_stats();
    CHECK(A::eval_bool(mk_int(3)) == Tri::True);
    CHECK(A::eval_bool(A::cmp(Op::LT, x, mk_int(10)), &k) == Tri::True);  // the fact itself
    CHECK(A::eval_bool(A::cmp(Op::LT, x, mk_int(11)), &k) == Tri::True);  // python's x < a rule: matched
    CHECK(A::eval_bool(A::cmp(Op::LE, x, mk_int(11)), &k) == Tri::True);  // the ranges
    CHECK(A::eval_bool(A::cmp(Op::LT, x, mk_int(5)), &k) == Tri::None);
    A::EvalStats s1 = A::eval_stats();
    CHECK(s1.calls - s0.calls == 5);
    CHECK(s1.constant - s0.constant == 1);
    CHECK(s1.matched - s0.matched == 2);
    CHECK(s1.beyond - s0.beyond == 1);
    CHECK(s1.undecided - s0.undecided == 1);
}

TEST_CASE("ranges: review 2026-11-02 F3 - decide keeps the truth of an AND with a non-bool operand") {
    Fixture f;
    const Value y = V("(calldataload 4)"), p = V("(calldataload 36)"), q = V("(calldataload 68)");
    // (y | 2) & (p < q): a bitwise AND of a word never 0 and a truth value -
    // 0 whenever y is even, whatever p < q. is_bool(AND) holds (one operand
    // is a truth value) but the AND's truth isn't its operands' truths.
    const Value nz = A::bor(y, mk_int(2));
    const Value lt = A::cmp(Op::LT, p, q);
    const Value c = A::band(nz, lt);
    REQUIRE(c == mk(Op::AND, nz, lt));
    REQUIRE(A::eval_bool(nz) == Tri::True);
    REQUIRE(A::eval_bool(c) == Tri::None);
    const Value d = A::decide(c, nullptr);
    // the truth of the decided condition is the condition's on every sample
    int bad = 0;
    for (u64 s = 1; s <= 64 && bad < 4; ++s) {
        TestEnv env(s);
        env.fixed.push_back({y, Word256::of(s % 4)});  // even and odd y
        const bool before = !ev(c, env).is_zero(), after = !ev(d, env).is_zero();
        if (before != after) {
            ++bad;
            MESSAGE("seed ", s, ": ", dump(c), " is ", before, " but decide gave ", dump(d), " = ", after);
        }
    }
    CHECK(bad == 0);
    CHECK(d == c);
    // the same AND under a fact that decides the truth value: the AND of the
    // rest, the word operand kept
    A::Facts k = A::Facts().with_cond(A::cmp(Op::LT, p, mk_int(10))).with_cond(A::cmp(Op::GT, q, mk_int(20)));
    CHECK(A::decide(c, &k) == A::band(nz, mk_int(1)));
    // of truth values only, an AND is decided operand by operand
    const Value b = A::band(A::cmp(Op::LT, y, mk_int(5)), lt);
    CHECK(A::decide(b, &k) == A::cmp(Op::LT, y, mk_int(5)));
    // an OR's truth is its operands': a word operand that isn't 0 decides it
    CHECK(A::decide(A::bor(nz, lt), nullptr) == mk_int(1));
}

TEST_CASE("ranges: max, min, cond_bounds, apply_constraint") {
    Fixture f;
    const Value cds = V("calldatasize"), rds = V("(returndatasize 1)"), x = V("(calldataload 4)");
    CHECK(A::max_of(cds, A::add(cds, mk_int(1))) == A::add(cds, mk_int(1)));
    CHECK(A::min_of(cds, A::add(cds, mk_int(1))) == cds);
    CHECK(A::max_of(x, A::add(x, mk_int(1))) == std::nullopt);
    CHECK(A::reduce_minmax(A::max({cds, A::add(cds, mk_int(1)), mk_int(3)})) == A::max({A::add(cds, mk_int(1)), mk_int(3)}));
    CHECK(A::reduce_minmax(A::max({V("(mask_shl 8 0 0 caller)"), mk_int(256)})) == mk_int(256));
    CHECK(A::reduce_minmax(A::min({V("(mask_shl 8 0 0 caller)"), mk_int(256)})) == V("(mask_shl 8 0 0 caller)"));
    // a comparison with a MAX / MIN by its operands
    const Value y = V("(calldataload 36)");
    CHECK(A::le(x, A::max({x, y})) == Tri::True);
    CHECK(A::lt(A::max({x, y}), x) == Tri::False);
    CHECK(A::le(A::min({x, y}), y) == Tri::True);
    CHECK(A::lt(x, A::min({x, y})) == Tri::False);
    CHECK(A::lt(A::max({V("(mask_shl 8 0 0 caller)"), V("(mask_shl 16 0 0 caller)")}), pow2(16)) == Tri::True);
    CHECK(A::le(x, A::max({y, A::add(cds, mk_int(1))})) == Tri::None);
    // cond_bounds
    A::CondBounds b = A::cond_bounds(A::cmp(Op::LT, x, mk_int(10)));
    REQUIRE(b.size() == 1);
    CHECK(b[0].x == x);
    CHECK(b[0].range() == A::Range::of(EvmInt(0), EvmInt(9)));
    b = A::cond_bounds(A::iszero(A::cmp(Op::LT, x, mk_int(10))));
    REQUIRE(b.size() == 1);
    CHECK(b[0].range() == A::Range::of(EvmInt(10), word_max()));
    b = A::cond_bounds(A::cmp(Op::GT, mk_int(10), x));
    REQUIRE(b.size() == 1);
    CHECK(b[0].range() == A::Range::of(EvmInt(0), EvmInt(9)));
    b = A::cond_bounds(A::cmp(Op::SLT, cds, mk_int(10)));
    REQUIRE(b.size() == 1);
    CHECK(b[0].range() == A::Range::of(EvmInt(0), EvmInt(9)));
    CHECK(A::cond_bounds(A::cmp(Op::SLT, x, mk_int(10))).empty());  // x may be negative
    CHECK(A::cond_bounds(A::cmp(Op::LT, x, mk_int(0))).empty());
    b = A::cond_bounds(A::iszero(x));
    REQUIRE(b.size() == 1);
    CHECK(b[0].range() == A::Range::of(EvmInt(0), EvmInt(0)));
    // (`min(32, x) >= 32` is made `x >= 32`; as it is, a bound of both)
    b = A::cond_bounds(A::cmp(Op::GE, A::min({mk_int(32), rds}), mk_int(32)));
    REQUIRE(b.size() == 1);
    CHECK(b[0].x == rds);
    CHECK(b[0].range() == A::Range::of(EvmInt(32), word_max()));
    b = A::cond_bounds(mk(Op::GE, A::min({mk_int(32), rds}), mk_int(32)));
    REQUIRE(b.size() == 2);
    CHECK(b[0].x == A::min({mk_int(32), rds}));
    CHECK(b[1].x == rds);
    CHECK(b[1].range() == A::Range::of(EvmInt(32), word_max()));
    // apply_constraint: min(32, returndatasize) is 32 once returndatasize >= 32
    Value m = A::min({mk_int(32), rds});
    CHECK(A::apply_constraint(m, A::iszero(A::cmp(Op::LT, rds, mk_int(32)))) == mk_int(32));
    CHECK(A::apply_constraint(A::add(m, mk_int(4)), A::iszero(A::cmp(Op::LT, rds, mk_int(32)))) == mk_int(36));
    CHECK(A::apply_constraint(m, A::cmp(Op::LT, rds, mk_int(10))) == rds);
    CHECK(A::apply_constraint(m, A::cmp(Op::LT, x, mk_int(10))) == m);
}

// ------------------------------------------------------------------ the facts

TEST_CASE("ranges: path facts") {
    Fixture f;
    const Value x = V("(calldataload 4)"), s = V("(storage 256 0 1)");
    A::Facts k = A::Facts().with_fresh().with_rdzero();
    CHECK(k.fresh());
    CHECK(k.rdzero());
    k = k.with(A::cmp(Op::LT, x, mk_int(100)), true).with(A::cmp(Op::LT, s, mk_int(7)), false);
    CHECK(k.size() == 4);
    CHECK(k.bounds(x) == A::Range::of(EvmInt(0), EvmInt(99)));
    CHECK(k.bounds(s) == A::Range::of(EvmInt(7), word_max()));
    CHECK(k.upper_bound(x) == EvmInt(99));
    CHECK(k.bound(x) == EvmInt(99));
    CHECK(k.bound(V("calldatasize")) == EvmInt::pow2(64) - EvmInt(1));
    CHECK(k.bound(V("(calldataload 36)")) == std::nullopt);
    // forget: storage reads go, the rest stays
    A::Facts g = k.forget(A::Forget::Storage);
    CHECK(g.size() == 3);
    CHECK(!g.bounds(s));
    CHECK(g.bounds(x) == A::Range::of(EvmInt(0), EvmInt(99)));
    CHECK(g.forget(A::Forget::Storage) == g);
    A::Facts v = k.forget(A::Forget::Volatile);
    CHECK(!v.rdzero());
    CHECK(v.fresh());
    // the memory
    A::Facts m = A::Facts().with_fresh();
    CHECK(m.read_memory(mk_int(0)) == mk_int(0));
    m = m.write_memory(mk_int(64), mk_int(32), mk_int(0x80));
    CHECK(m.read_memory(mk_int(64)) == mk_int(0x80));
    CHECK(m.known_zeroes(mk_int(0), mk_int(64)));
    CHECK(!m.known_zeroes(mk_int(0), mk_int(96)));
    m = m.write_memory(mk_int(80), mk_int(32), x);
    CHECK(m.read_memory(mk_int(80)) == x);
    // the 0x80 was in the low bytes, overwritten by x's high ones
    CHECK(m.read_memory(mk_int(64)) == A::mask(128, 128, -128, x));
    // a write somewhere unknown: memory facts dropped
    A::Facts u = m.write_memory(x, mk_int(32), mk_int(1));
    CHECK(u.read_memory(mk_int(80)).nil());
    // a write at a bounded place: only that range
    A::Facts b = A::Facts().with_fresh().with_cond(A::cmp(Op::LT, x, mk_int(4)));
    b = b.write_memory(mk_int(0), mk_int(32), mk_int(7));
    b = b.write_memory(A::add(mk_int(256), A::mul(mk_int(32), x)), mk_int(32), mk_int(1));
    CHECK(b.read_memory(mk_int(0)) == mk_int(7));
    CHECK(b.read_memory(mk_int(256)).nil());
    // review t02 (c00765): a write at a place past 2^48, or of a size bounded
    // past it, is a write that may go anywhere - it recursed without end
    A::Facts far = m.write_memory(mk_int(i64(1) << 50), mk_int(32), mk_int(1));
    CHECK(far.read_memory(mk_int(80)).nil());
    A::Facts big = A::Facts().with_fresh().with_cond(A::cmp(Op::LT, x, mk_int(i64(1) << 56)));
    big = big.write_memory(mk_int(0), mk_int(32), mk_int(7)).write_memory(mk_int(64), x, mk_int(1));
    CHECK(big.read_memory(mk_int(0)).nil());
    // equality and sharing
    A::Facts c1 = k.with_cond(x), c2 = k.with_cond(x);
    CHECK(c1 == c2);
    CHECK(!(c1 == k));
    SmallVec<A::Fact, 32> vec;
    c1.to_vector(vec);
    CHECK(A::Facts::from(vec.span()) == c1);
    CHECK(A::Facts::from(vec.span()).bounds(x) == A::Range::of(EvmInt(1), EvmInt(99)));
    // var_bits
    A::Facts vb = A::Facts().with_var_bits(V("tmp4"), 8);
    CHECK(vb.var_bits(V("tmp4")) == 8u);
    CHECK(A::range(V("tmp4"), A::Top::Word, &vb) == A::Range::bits(8));
    CHECK(A::lt(V("tmp4"), A::add(V("tmp4"), mk_int(1)), A::Top::Word, &vb) == Tri::True);
}

TEST_CASE("ranges: a variable set before the state changed (lot 7's stETH case)") {
    Fixture f;
    // tmp8 = mem[64] (a snapshot of the free memory pointer); later the
    // pointer moves: tmp8 + 64 and mem[64] + 36 differ by no constant
    const Value t8 = V("tmp8"), fmp = V("(mem (range 64 32))");
    std::vector<std::pair<Value, Value>> vals = {{t8, fmp}};
    A::set_variables(vals, {});
    const Value a = A::add(t8, mk_int(64)), b = A::add(fmp, mk_int(36));
    CHECK(!A::word_diff(a, b).is_point());
    CHECK(A::lt(b, a) == Tri::None);
    CHECK(A::le(a, b) == Tri::None);
    CHECK(A::eq(a, b) == Tri::None);
    CHECK(A::eval_bool(A::cmp(Op::LT, b, a)) == Tri::None);
    // its range: the value's, whatever it reads (nothing assumed of mem[64]:
    // docs/alloc-floor.md part 3)
    CHECK(A::range(t8) == A::Range::word());
    // a fact of here about mem[64] says nothing of the snapshot
    A::Facts k = A::Facts().with_cond(A::cmp(Op::LT, fmp, mk_int(1000)));
    CHECK(A::range(fmp, A::Top::Word, &k) == A::Range::of(EvmInt(0), EvmInt(999)));
    CHECK(A::range(t8, A::Top::Word, &k) == A::Range::word());
    CHECK(A::eval_bool(A::cmp(Op::LT, t8, mk_int(1000)), &k) == Tri::None);
    // a value that reads no state is the variable's value: tmp9 = cd[4] + 1
    const Value t9 = V("tmp9"), x = V("(calldataload 4)");
    std::vector<std::pair<Value, Value>> v2 = {{t8, fmp}, {t9, A::add(x, mk_int(1))}};
    A::set_variables(v2, {});
    CHECK(A::lt(x, t9) == Tri::None);  // x + 1 may wrap
    A::Facts kx = A::Facts().with_cond(A::cmp(Op::LT, x, mk_int(50)));
    CHECK(A::lt(x, t9, A::Top::Word, &kx) == Tri::True);
    CHECK(A::range(t9, A::Top::Word, &kx) == A::Range::of(EvmInt(1), EvmInt(50)));
    // tmp5 = loop7 + 1 set in a loop's body: once loop7 moved, no loop7 + 1
    const Value t5 = V("tmp5"), l7 = V("loop7");
    std::vector<std::pair<Value, Value>> v3 = {
        {l7, mk_int(0)}, {l7, A::add(l7, mk_int(1))}, {t5, A::add(l7, mk_int(1))}, {t9, A::add(x, mk_int(1))},
        {V("tmp10"), A::add(t9, mk_int(1))}, {V("tmp11"), A::add(t5, mk_int(1))}};
    A::set_variables(v3, {});
    CHECK(A::eq(t5, A::add(l7, mk_int(1))) == Tri::None);
    CHECK(A::eq(V("tmp11"), A::add(l7, mk_int(2))) == Tri::None);
    // a chain of stable ones: tmp10 = tmp9 + 1 = cd[4] + 2
    CHECK(A::lt(x, V("tmp10"), A::Top::Word, &kx) == Tri::True);
    CHECK(A::word_diff(t9, V("tmp10"), A::Top::Word, &kx) == A::Range::point(EvmInt(1)));
    A::clear_variables();
}

TEST_CASE("ranges: variables set in one state, read in another, by sampling") {
    Fixture f;
    Gen g(271828);
    std::mt19937_64 rng(11);
    const Value t1 = V("tmp1"), t2 = V("tmp2");
    const Value states[] = {V("(mem (range 64 32))"), V("(storage 256 0 5)"), V("(storage 8 160 3)"),
                            V("(mem (range 128 32))"), V("gas"), V("(balance caller)")};
    int bad = 0, decided = 0, total = 0;
    static const Op ops[] = {Op::LT, Op::LE, Op::EQ, Op::GT, Op::SLT};
    for (int round = 0; round < 300 && bad < 6; ++round) {
        // the values: random, reads of state among them, a loop's variable
        // (it moves too), no tmp1 / tmp2
        const Value l7 = V("loop7");
        auto mentions_tmp = [&](Value v) {
            SmallVec<Value, 16> work{v};
            while (!work.empty()) {
                Value x = work.back();
                work.pop_back();
                if (x == t1 || x == t2) return true;
                for (Value c : x.children()) work.push_back(c);
            }
            return false;
        };
        auto value = [&] {
            Value v;
            switch (rng() % 4) {
                case 0: v = states[rng() % std::size(states)]; break;
                case 1: v = A::add(states[rng() % std::size(states)], mk_int(i64(rng() % 100))); break;
                case 2: v = A::add(l7, mk_int(i64(rng() % 100))); break;
                default: do v = A::normalize(g.rexp(2)); while (mentions_tmp(v)); break;
            }
            return v;
        };
        const Value v1 = value(), v2 = value();
        std::vector<std::pair<Value, Value>> vals = {
            {t1, v1}, {t2, v2}, {l7, mk_int(0)}, {l7, A::add(l7, mk_int(1))}};
        A::set_variables(vals, {});
        // facts of the read's point, sometimes: a read of state bounded there
        A::Facts k;
        std::vector<std::pair<Value, std::pair<EvmInt, EvmInt>>> rs;
        if (rng() % 2) {
            static const int bounded[] = {0, 1, 3};  // (not the 8-bit field: past 255 it can't be)
            const Value s = states[bounded[rng() % 3]];
            const i64 c = 0x61 + i64(rng() % 4000);
            k = k.with_cond(A::cmp(Op::LT, s, mk_int(c)));
            rs.push_back({s, {s == states[0] ? EvmInt(0x60) : EvmInt(0), EvmInt(c - 1)}});
        }
        for (int q = 0; q < 16; ++q) {
            // the variables beside the reads they were set from
            Value a, b;
            switch (rng() % 5) {
                case 0: a = A::add(t1, mk_int(i64(rng() % 100))); b = A::add(v1, mk_int(i64(rng() % 100))); break;
                case 4: a = A::add(t2, mk_int(i64(rng() % 9))); b = A::add(l7, mk_int(i64(rng() % 9))); break;
                case 1: a = A::add(t1, t2); b = A::add(v1, v2); break;
                case 2: a = A::normalize(g.rexp(2)); b = g.related(a); break;
                default: a = t1; b = A::add(states[rng() % std::size(states)], mk_int(i64(rng() % 50))); break;
            }
            if (rng() % 2) std::swap(a, b);
            const A::Facts* fk = rng() % 2 ? &k : nullptr;
            const A::Range ra = A::range(a, A::Top::Word, fk);
            for (Op op : ops) {
                ++total;
                const Tri t = A::decide_cmp(op, a, b, A::Top::Word, fk);
                if (t != Tri::None) ++decided;
                for (u64 s = 0; s < 24; ++s) {
                    TestEnv set_env(s * 7919 + u64(round));
                    set_env.state_seed = s * 104729 + 1;
                    TestEnv read_env(s * 7919 + u64(round));
                    read_env.state_seed = s * 104729 + 2;
                    if (fk) read_env.ranges = rs;
                    read_env.fixed = {{t1, ev(v1, set_env)}, {t2, ev(v2, set_env)}};
                    const Word256 wa = ev(a, read_env), wb = ev(b, read_env);
                    if (op == Op::LT && !ra.contains(I(wa))) {
                        ++bad;
                        FAIL_CHECK("outside its range: ", dump(a), " = ", hexw(wa), " not in ", str(ra), " (t1 = ",
                                   dump(v1), ", t2 = ", dump(v2), ")");
                        break;
                    }
                    if (t != Tri::None && holds(op, wa, wb) != (t == Tri::True)) {
                        ++bad;
                        FAIL_CHECK("wrong decision ", std::string(tstr(t)), " of ", std::string(op_name(op)), " ", dump(a), " ", dump(b),
                                   " (t1 = ", dump(v1), ", t2 = ", dump(v2), ", seed ", s, ")");
                        break;
                    }
                }
            }
        }
    }
    A::clear_variables();
    CHECK(bad == 0);
    MESSAGE("variables across states: ", decided, " of ", total, " decided");
}

TEST_CASE("ranges: path facts are hash-consed - the same facts in the same order are the same cells") {
    Fixture f;
    const Value x = V("(calldataload 4)"), s = V("(storage 256 0 1)");
    const Value lt100 = A::cmp(Op::LT, x, mk_int(100));
    const A::Facts a = A::Facts().with_cond(lt100).with_floor(64, mk_int(128));
    const A::Facts b = A::Facts().with_cond(lt100).with_floor(64, mk_int(128));
    // two lists made the same way: one list (its identity, a memo's key)
    CHECK(a.identity() == b.identity());
    CHECK(a == b);
    // a list rebuilt to what it was (a floor moved and moved back): the same
    const A::Facts c = a.with_floor(64, mk_int(160)).with_floor(64, mk_int(128));
    CHECK(c.identity() == a.identity());
    // a rewrite that drops a newer fact: the older ones' list
    CHECK(a.with_cond(s).forget(A::Forget::Storage).identity() == a.identity());
    CHECK(a.with_floor(96, mk_int(160)).without_floor(96).identity() == a.identity());
    // other facts, or the same in another order: another list - of the floors
    // and of the others, each its own: which of the two came first says nothing
    CHECK(a.with_cond(s).identity() != a.identity());
    CHECK(a.with_cond(s).identity() != A::Facts().with_cond(s).with_cond(lt100).with_floor(64, mk_int(128)).identity());
    CHECK(A::Facts().with_floor(64, mk_int(128)).with_cond(lt100).identity() == a.identity());
    CHECK(a.with_floor(64, mk_int(129)).identity() != a.identity());
    // what a cell keeps of its fact (a condition's bounds) is the fact's
    CHECK(c.bounds(x) == A::Range::of(EvmInt(0), EvmInt(99)));
    CHECK(c.floor_of(64) == mk_int(128));
}

TEST_CASE("ranges: a value's linear readings kept for the decisions go with the variables") {
    Fixture f;
    // (the decisions without facts keep each value's linear readings, the
    // pairs being made of a few values: a variable read through its value
    // reads differently once set_variables installs other values)
    const Value t1 = V("tmp1"), t2 = V("tmp2");
    const Value a = A::add(t1, mk_int(32)), b = A::add(t2, mk_int(64));
    const Value cd4 = V("(and 65535 (calldataload 4))"), cd36 = V("(and 65535 (calldataload 36))");
    std::vector<std::pair<Value, Value>> v1 = {{t1, cd4}, {t2, cd4}};
    A::set_variables(v1, {});
    CHECK(A::le(a, b, A::Top::Memory) == Tri::True);
    CHECK(A::lt(b, a, A::Top::Memory) == Tri::False);
    std::vector<std::pair<Value, Value>> v2 = {{t1, cd4}, {t2, cd36}};
    A::set_variables(v2, {});
    CHECK(A::le(a, b, A::Top::Memory) == Tri::None);
    CHECK(A::lt(b, a, A::Top::Memory) == Tri::None);
    // and through a compaction (the readings' values moved)
    A::set_variables(v1, {});
    CHECK(A::le(a, b, A::Top::Memory) == Tri::True);
    Value roots[2] = {a, b};
    cx().compact(roots);
    CHECK(A::le(roots[0], roots[1], A::Top::Memory) == Tri::True);
    A::clear_variables();
    CHECK(A::le(a, b, A::Top::Memory) == Tri::None);
}

TEST_CASE("ranges: decisions through coefficients 1 and -1 and saturated bounds") {
    Fixture f;
    // (a linear reading's coefficients are mostly 1 and -1: the products by
    // them are the other factor or its negation; bounds past 2^320 saturate)
    const Value x = V("(and 65535 (calldataload 4))"), y = V("(calldataload 36)");
    CHECK(A::le(A::sub(x, mk_int(1)), x) == Tri::None);  // (x = 0 wraps)
    CHECK(A::lt(x, A::add(x, mk_int(1))) == Tri::True);
    // (300000 - x) - (x + 70000) = 230000 - 2x >= 98930: the coefficient -2
    CHECK(A::le(A::add(x, mk_int(70000)), A::sub(mk_int(300000), x)) == Tri::True);
    CHECK(A::le(A::sub(mk_int(300000), x), A::add(x, mk_int(70000))) == Tri::False);
    // 130000 - 2x: either sign
    CHECK(A::le(A::add(x, mk_int(70000)), A::sub(mk_int(200000), x)) == Tri::None);
    CHECK(A::int_diff_sign(A::neg(x), mk_int(1)).nonneg());
    CHECK(A::lt(A::add(y, mk_int(1)), y) == Tri::None);
    // a coefficient past the saturation: nothing decided, nothing wrong
    Value big = y;
    for (int i = 0; i < 6; ++i) big = A::add(A::mul(pow2(255), big), y);
    CHECK(A::le(big, A::add(big, mk_int(1))) == Tri::None);
    CHECK(A::eq(big, big) == Tri::True);
}

TEST_CASE("ranges: long paths of facts") {
    Fixture f;
    // 300 conditions on 300 words (a long path: the index of the bounds)
    A::Facts k;
    std::vector<Value> xs;
    for (int i = 0; i < 300; ++i) {
        Value x = mk(Op::CALLDATALOAD, mk_int(4 + 32 * i));
        xs.push_back(x);
        k = k.with_cond(A::cmp(Op::LT, x, mk_int(1000 + i)));
    }
    for (int i = 0; i < 300; i += 37) {
        CHECK(A::range(xs[usize(i)], A::Top::Word, &k) == A::Range::of(EvmInt(0), EvmInt(999 + i)));
        CHECK(A::eval_bool(A::cmp(Op::LT, A::add(xs[usize(i)], mk_int(1)), mk_int(1001 + i)), &k) == Tri::True);
        CHECK(A::eval_bool(A::cmp(Op::LT, xs[usize(i)], mk_int(999 + i)), &k) == Tri::None);
    }
    // the same expression bounded twice: both
    A::Facts k2 = k.with_cond(A::iszero(A::cmp(Op::LT, xs[5], mk_int(500))));
    CHECK(A::range(xs[5], A::Top::Word, &k2) == A::Range::of(EvmInt(500), EvmInt(1004)));
    // a question about an expression no fact bounds: the facts cost nothing
    A::RangeQuery q(&k2, std::span<const Value>(&xs[0], 1));
    CHECK(q.range(xs[0]) == A::Range::of(EvmInt(0), EvmInt(999)));
    CHECK(q.range(V("calldatasize")) == A::Range::bits(64));
    // a bound on a variable's value, through the variable
    std::vector<std::pair<Value, Value>> vals = {{V("tmp9"), A::add(xs[7], mk_int(2))}};
    A::set_variables(vals, {});
    CHECK(A::range(V("tmp9"), A::Top::Word, &k) == A::Range::of(EvmInt(2), EvmInt(1008)));
    A::clear_variables();
}

TEST_CASE("ranges: review r4 - a multiple of a field moved down is the field in place, the bits masks of one value clear are one atom") {
    Fixture f;
    // The sums' normal form writes an odd multiple of a rounded length two
    // ways: 96 * (n + 31 >> 5) and 3 * ceil32(n). Read apart - the field
    // moved down an atom of its own - their difference was unknown, and a
    // write at one position didn't resolve a read at the other.
    const auto down_of = [](Value y) { return mk(Op::MASK_SHL, Value::small(251), Value::small(5), Value::small(-5), y); };
    const A::Facts none;
    const Value x = V("(calldataload 4)");
    const A::Facts k64 = A::Facts().with_cond(A::cmp(Op::LT, x, pow2(64)));
    struct Case {
        Value n;
        const A::Facts* facts;
        bool decided;  // a length the masks read: bounded, by its form or by a fact
    };
    const Case cases[] = {{V("calldatasize"), &none, true},
                          {V("(mask_shl 64 0 0 (calldataload 36))"), &none, true},
                          {x, &k64, true},
                          {x, &none, false},  // (a word whose n + 31 may wrap: no mask is read)
                          {V("(mem (range 128 32))"), &none, false}};
    for (const Case& c : cases) {
        const Value y = A::add(c.n, mk_int(31));
        const Value down = down_of(y);              // y >> 5
        const Value ceil = A::mask(251, 5, 0, y);   // ceil32(n)
        const Value three = mk(Op::MUL, mk_int(3), ceil);
        INFO(dump(c.n));
        const A::Range d96 = A::word_diff(mk(Op::MUL, mk_int(96), down), three, A::Top::Word, c.facts);
        const A::Range d32 = A::word_diff(mk(Op::MUL, mk_int(32), down), ceil, A::Top::Word, c.facts);
        if (c.decided) {
            CHECK(d96 == A::Range::point(EvmInt(0)));
            CHECK(d32 == A::Range::point(EvmInt(0)));
        }
        if (c.facts != &none) continue;  // (the samples below are any words)
        // whatever the multiple: the range holds the difference on every sample
        for (i64 k : {32, 64, 96, 160, 48, 33, 1, 31, 4096}) {
            const Value e = mk(Op::MUL, mk_int(k), down);
            const A::Range d = A::word_diff(e, three);
            for (u64 s : kSeeds) {
                TestEnv env(s);
                const EvmInt v = I(ev(three, env)) - I(ev(e, env));
                CHECK_MESSAGE(d.contains(v), k, " * (y >> 5), seed ", s, ": ", str(v), " not in ", str(d));
            }
        }
    }
    // 2 * ceil32(n) as the sums write it - the field shifted up, cut to 250
    // bits - and ceil32(n) twice: the 5 bits each mask clears are the same
    // bits of the same value, one atom, and the difference is 0.
    {
        const Value y = A::add(V("calldatasize"), mk_int(31));
        const Value ceil = A::mask(251, 5, 0, y), two = A::mask(250, 5, 1, y);
        const Value twice = mk(Op::MUL, mk_int(2), ceil);
        CHECK(A::word_diff(two, twice) == A::Range::point(EvmInt(0)));
        CHECK(A::word_diff(A::add(two, ceil), mk(Op::MUL, mk_int(96), down_of(y))) == A::Range::point(EvmInt(0)));
        for (u64 s : kSeeds) {
            TestEnv env(s);
            CHECK(I(ev(two, env)) == I(ev(twice, env)));
        }
        // masks of two values, or of one at two offsets: atoms apart
        const Value other = A::mask(251, 5, 0, A::add(V("returndatasize"), mk_int(31)));
        CHECK(!A::word_diff(ceil, other).is_point());
        CHECK(!A::word_diff(ceil, A::mask(252, 4, 0, y)).is_point());
    }
    // a full word's 2 * ceil32 cut to 250 bits loses the top bit: whatever is
    // read, the range holds the difference
    {
        const Value y = A::add(x, mk_int(31));
        const Value two = A::mask(250, 5, 1, y), twice = mk(Op::MUL, mk_int(2), A::mask(251, 5, 0, y));
        const A::Range d = A::word_diff(two, twice);
        for (u64 s : kSeeds) {
            TestEnv env(s);
            CHECK(d.contains(I(ev(twice, env)) - I(ev(two, env))));
        }
    }
}

// (r12) The facts about nothing a question reads change nothing of its answer -
// the one the context remembers -, those about something in it do, the value of a
// variable included: the same with all of them as with these alone.
TEST_CASE("ranges: a question under many facts is answered by those about what is in it") {
    Fixture f;
    std::mt19937_64 rng(62);
    std::vector<Value> w;
    for (int i = 0; i < 10; ++i) w.push_back(V("(calldataload " + std::to_string(4 + 32 * i) + ")"));
    // (tmp1: the words 0 and 1, tmp2: the word 2, tmp3: tmp2 again)
    const std::pair<Value, Value> vars[] = {{V("tmp1"), A::add(w[0], A::mul(mk_int(32), w[1]))},
                                            {V("tmp2"), A::mask(251, 5, 0, A::add(w[2], mk_int(31)))},
                                            {V("tmp3"), A::add(V("tmp2"), mk_int(64))}};
    A::set_variables(vars, {});
    {
        A::Facts one = A::Facts().with_cond(A::cmp(Op::LT, w[0], mk_int(100))).with_cond(A::cmp(Op::LT, w[1], mk_int(10)));
        for (int i = 3; i < 10; ++i) one = one.with_cond(A::cmp(Op::LT, w[i], mk_int(1000 + i)));
        CHECK(str(A::range(V("tmp1"), A::Top::Word, &one)) == "[0, " + std::to_string(99 + 32 * 9) + "]");
        CHECK(str(A::range(V("tmp3"), A::Top::Word, &one)) == str(A::range(V("tmp3"), A::Top::Word)));
        const A::Facts two = one.with_cond(A::cmp(Op::LT, w[2], mk_int(33)));
        CHECK(str(A::range(V("tmp3"), A::Top::Word, &two)) == "[64, 96]");
        // (a field moved up: 32 times the field a test bounds)
        const A::Facts three = one.with_cond(A::cmp(Op::LT, A::mask(3, 0, 0, w[2]), mk_int(5)));
        CHECK(str(A::range(A::mask(3, 0, 5, w[2]), A::Top::Word, &three)) == "[0, 128]");
    }
    int bounded = 0;
    for (int round = 0; round < 400; ++round) {
        // a sum of a few terms, and the words in it
        std::vector<bool> in(w.size());
        Value v = mk_int(i64(rng() % 512));
        for (u32 n = 1 + rng() % 3; n > 0; --n) {
            const usize k = rng() % (w.size() + 3);
            if (k >= w.size()) {
                const usize var = k - w.size();
                v = A::add(v, vars[var].first);
                if (var == 0) in[0] = in[1] = true;
                else in[2] = true;
                continue;
            }
            in[k] = true;
            const u32 form = rng() % 3;
            v = A::add(v, form == 0 ? w[k] : form == 1 ? A::mul(mk_int(32), w[k]) : A::mask(251, 5, 0, A::add(w[k], mk_int(31))));
        }
        // each word bounded or not, some pairs' sums too
        A::Facts all, about;
        auto fact = [&](Value c, bool is_about) {
            all = all.with_cond(c);
            if (is_about) about = about.with_cond(c);
        };
        for (usize i = 0; i < w.size(); ++i)
            if (rng() % 2) fact(A::cmp(Op::LT, w[i], pow2(8 + rng() % 90)), in[i]);
        for (int n = 0; n < 3; ++n) {
            const usize i = rng() % w.size(), j = rng() % w.size();
            if (i != j) fact(A::cmp(Op::LT, A::add(w[i], w[j]), pow2(64)), in[i] && in[j]);
        }
        for (const A::Top top : {A::Top::Word, A::Top::Memory}) {
            const std::string r = str(A::range(v, top, &all));
            CHECK_MESSAGE(r == str(A::range(v, top, &about)), dump(v) << " under " << all.size() << " facts");
            bounded += r != str(A::range(v, top));
        }
    }
    CHECK(bounded > 200);
    A::clear_variables();
}

TEST_CASE("ranges: hostile shapes stay bounded") {
    Fixture f;
    // a long sum of products of masks: coefficients past 2^320 say nothing
    Value e = V("(calldataload 4)");
    for (int i = 0; i < 40; ++i) e = A::add(A::mul(pow2(200), e), V("(calldataload 36)"));
    A::Range r = A::range(e);
    CHECK(r.is_word());
    // deep nesting
    // (past what the stack holds: the answers that hold without looking)
    Value d = V("calldatasize");
    for (int i = 0; i < 3000; ++i) d = A::mask(251, 5, 0, A::add(d, mk_int(31)));
    CHECK(A::range(d).is_word());
    CHECK(A::lt(d, A::add(d, mk_int(1))) != Tri::False);
    CHECK(A::eval_bool(A::cmp(Op::LT, d, mk_int(5))) != Tri::True);
    Value e2 = V("calldatasize");
    for (int i = 0; i < 200; ++i) e2 = A::mask(251, 5, 0, A::add(e2, mk_int(31)));
    A::Range r2 = A::range(e2);  // (each level adds 31 at most, nothing wraps)
    CHECK(r2.hi <= EvmInt::pow2(64) + EvmInt(31 * 201));
    CHECK(A::le(V("calldatasize"), e2) == Tri::True);
    // a big constant times a word: the integer saturates, the word is fine
    Value p = A::mul(pow2(255), V("(calldataload 4)"));
    CHECK(A::range(p).is_word());
    CHECK(A::int_range(A::linear(p)).lo.sign() <= 0);
}
