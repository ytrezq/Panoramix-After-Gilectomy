// Round 5, package 14 (the review's P9): the normal form distributes the
// products of sums (algebra/construct.hpp), so mulDiv, fee and price
// arithmetic printed as long polynomials - `-1 * _4 * fee + _9 * fee -
// lastNAVAA * fee` for (_9 - _4 - lastNAVAA) * fee, (cb - sb) * (s + p + ps)
// as nine products (c00627), (a - b) << 128 as -2^128 * b + (a << 128) with a
// 39-digit number (c00809). The printer takes the common factors out again
// (algebra/factor.hpp): a display, the value the same mod 2^256 - each plan
// is checked here by making its value again with the constructors (the
// normal form of the same polynomial: the same node) and on random words.
#include <doctest/doctest.h>

#include <optional>
#include <random>
#include <string>

#include "algebra/construct.hpp"
#include "algebra/eval.hpp"
#include "algebra/factor.hpp"
#include "core/budget.hpp"
#include "core/context.hpp"
#include "core/dump.hpp"
#include "core/evmint.hpp"
#include "output/output.hpp"

using namespace pan;

namespace {

struct Fixture {
    Budget budget{Budget::Limits{}};
    std::unique_ptr<Context> ctx;
    std::optional<ContextScope> scope;
    Fixture()
    {
        init();
        budget.attach_thread();
        ctx = Context::create(budget);
        scope.emplace(*ctx);
    }
    ~Fixture()
    {
        scope.reset();
        ctx.reset();
        budget.detach_thread();
    }
};

Value T(int i) { return V("tmp" + std::to_string(i)); }
Value I(i64 x) { return Value::small(x); }
Value add(std::initializer_list<Value> v) { return alg::add(v); }
Value mul(std::initializer_list<Value> v) { return alg::mul(v); }
Value sub(Value a, Value b) { return alg::sub(a, b); }
std::string P(Value v) { return output::print_exp(v); }

// the plan's value, made again with the constructors
Value value_of(const alg::Factored& f, u32 s)
{
    std::vector<Value> terms;
    for (const auto& it : f.sums[s].items) {
        std::vector<Value> fs{it.k.value()};
        for (const Value x : it.fs)
            fs.push_back(x);
        for (const u32 t : it.subs)
            fs.push_back(value_of(f, t));
        terms.push_back(fs.size() == 1 ? fs[0] : alg::mul(std::span<const Value>(fs)));
    }
    return alg::add(std::span<const Value>(terms));
}

// the plan's value on words: each sum its items' sum, each item its
// coefficient times its factors and sub-sums, mod 2^256
Word256 eval_of(const alg::Factored& f, u32 s, alg::Evaluator& ev)
{
    Word256 sum{};
    for (const auto& it : f.sums[s].items) {
        Word256 p = Word256::from_int(it.k);
        for (const Value x : it.fs)
            p = pan::mul(p, ev(x));
        for (const u32 t : it.subs)
            p = pan::mul(p, eval_of(f, t, ev));
        sum = pan::add(sum, p);
    }
    return sum;
}

// the plan computes e on random words (edge values among them)
bool same_words(const alg::Factored& f, Value e)
{
    for (u64 seed = 1; seed <= 16; ++seed) {
        alg::RandomEnv env(seed);
        alg::Evaluator ev(env);
        if (!(eval_of(f, 0, ev) == ev(e)))
            return false;
    }
    return true;
}

// e's plan (it has one) is e's value: the same normal form, the same words
void same(Value e)
{
    const auto f = alg::factor_sum(e);
    REQUIRE(f);
    CHECK(value_of(*f, 0) == e);
    CHECK(same_words(*f, e));
}

}  // namespace

TEST_CASE("r5 factor: a factor common to the terms of a sum is taken out")
{
    Fixture fx;
    const Value a = T(1), b = T(2), c = T(3), d = T(4), x = T(5);
    // x * (a - b): x * a - x * b in the normal form
    const Value e1 = mul({x, sub(a, b)});
    CHECK(e1.is(Op::ADD));
    same(e1);
    CHECK(P(e1) == "(_1 - _2) * _5");
    // (a + b + c) * x + d
    const Value e2 = add({mul({x, add({a, b, c})}), d});
    same(e2);
    CHECK(P(e2) == "_4 + (_1 + _2 + _3) * _5");
    // x * a + x: x * (a + 1) - (i + 1) * batchSize (c00932)
    const Value e3 = mul({x, add({a, I(1)})});
    same(e3);
    CHECK(P(e3) == "_5 * (_1 + 1)");
    // nothing common: as it was
    CHECK(!alg::factor_sum(add({mul({a, b}), mul({c, d})})));
    CHECK(P(add({mul({a, b}), mul({c, d})})) == "_1 * _2 + _3 * _4");
    CHECK(!alg::factor_sum(add({a, b, I(7)})));
}

TEST_CASE("r5 factor: a product of sums is printed as one (c00627, c00754)")
{
    Fixture fx;
    const Value a = T(1), b = T(2), c = T(3), d = T(4), e = T(5), g = T(6);
    // (a + b) * (c + d): four products
    const Value e1 = mul({add({a, b}), add({c, d})});
    CHECK(e1.is(Op::ADD));
    CHECK(e1.size() == 4);
    same(e1);
    CHECK(P(e1) == "(_1 + _2) * (_3 + _4)");
    // (c00627) (cb - sb - p) * (s + q + r): nine products
    const Value e2 = mul({add({alg::neg(a), b, alg::neg(c)}), add({d, e, g})});
    CHECK(e2.size() == 9);
    same(e2);
    CHECK(P(e2) == "(-_1 + _2 - _3) * (_4 + _5 + _6)");
    // (c00810) totalGain * (100000 - ratio): its terms times 100000, and
    // times the ratio
    const Value gain = add({a, b, alg::neg(c)});
    const Value e3 = mul({gain, sub(I(100000), d)});
    same(e3);
    CHECK(P(e3) == "(_1 + _2 - _3) * (-_4 + 100000)");
    // (c00671) (endAcc - acc) * collateral * leverage
    const Value e4 = mul({sub(b, a), c, d});
    same(e4);
    CHECK(P(e4) == "(-_1 + _2) * _3 * _4");
    // (r12: c00411's steps) both with their first term taken away: each the
    // other way round, `(-_1 + _2) * (-_3 + 5)` the same product
    const Value e5 = mul({sub(a, b), add({c, I(-5)})});
    same(e5);
    CHECK(P(e5) == "(_1 - _2) * (_3 - 5)");
    // (one of them: with the sign of the product, a term of a longer sum -
    // first in its sum, as it is)
    const Value e6 = sub(a, mul({add({b, c}), add({d, I(-5)})}));
    same(e6);
    CHECK(P(e6) == "_1 - (_2 + _3) * (_4 - 5)");
    const Value e7 = sub(d, mul({add({a, b}), add({c, I(-5)})}));
    same(e7);
    CHECK(P(e7) == "(_1 + _2) * (-_3 + 5) + _4");
}

TEST_CASE("r5 factor: big constants and shifts (c00698, c00809, c00754)")
{
    Fixture fx;
    const Value a = T(1), b = T(2), c = T(3);
    const Value e18 = Value::small(1000000000000000000);
    // 10**18 * (a - b)
    const Value e1 = mul({e18, sub(a, b)});
    same(e1);
    CHECK(P(e1) == "10**18 * (_1 - _2)");
    // (a - b) << 128 (c00809: -2^128 * b + (a << 128), 2^128 in 39 digits)
    const Value e2 = alg::shl(I(128), sub(a, b));
    same(e2);
    CHECK(P(e2) == "(_1 - _2) << 128");
    // c (not shifted) beside two shifted terms
    const Value e3 = add({alg::mask(128, 0, 0, c), alg::shl(I(128), add({a, b}))});
    same(e3);
    CHECK(P(e3) == "((_1 + _2) << 128) + uint128(_3)");
    // the constants of memory's arithmetic stay: 32 * a + 32 * b + 224
    const Value e4 = add({mul({I(32), a}), mul({I(32), b}), I(224)});
    CHECK(!alg::factor_sum(e4));
    CHECK(P(e4) == "32 * _1 + 32 * _2 + 224");
}

TEST_CASE("r5 factor: random products of sums - the plan's value is the sum's")
{
    Fixture fx;
    std::mt19937_64 rng(14);
    const Value leaves[] = {T(1), T(2), T(3), T(4), T(5), V("caller"), V("(calldataload 4)"),
                            V("(storage 256 0 7)")};
    const i64 ks[] = {1, -1, 2, 3, -5, 32, 10000, 100000, 1000000000000000000, i64(1) << 40, -(i64(1) << 52)};
    auto pick_sum = [&](int n) {
        std::vector<Value> t;
        for (int i = 0; i < n; ++i) {
            Value f = leaves[rng() % std::size(leaves)];
            if (rng() % 3 == 0)
                f = alg::mul(f, leaves[rng() % std::size(leaves)]);
            t.push_back(alg::mul(Value::small(ks[rng() % std::size(ks)]), f));
        }
        if (rng() % 2)
            t.push_back(Value::small(ks[rng() % std::size(ks)]));
        return alg::add(std::span<const Value>(t));
    };
    int planned = 0;
    for (int round = 0; round < 400; ++round) {
        Value e = pick_sum(1 + int(rng() % 3));
        for (int k = int(rng() % 3); k >= 0; --k)
            e = rng() % 2 ? alg::mul(e, pick_sum(1 + int(rng() % 3))) : alg::add(e, alg::mul(pick_sum(2), pick_sum(2)));
        if (!e.is(Op::ADD))
            continue;
        const auto f = alg::factor_sum(e);
        if (!f)
            continue;
        ++planned;
        // the same words (the same normal form too, where the constructors
        // distribute it alike: products of at most 64 terms)
        CHECK(same_words(*f, e));
        CHECK(!P(e).empty());
    }
    CHECK(planned > 100);
}
