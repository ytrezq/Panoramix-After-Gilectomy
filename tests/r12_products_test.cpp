// Round 12, package 9 (T21): a product of two sums that have a factor in
// common - an interest's (t - L) * (t - L - 1), a square (t - L) * (t - L) -
// is spread by the normal form over terms no factor joins again, `t * (t - 2
// * L - 1) + L * (L + 1)`. The printer's plan completes the square
// (algebra/factor.hpp): each plan is checked by making its value again with
// the constructors, and on random and edge words.
#include "r8_support.hpp"

#include <random>
#include <string>

#include "algebra/construct.hpp"
#include "algebra/eval.hpp"
#include "algebra/factor.hpp"
#include "output/output.hpp"

using namespace pan;
using namespace r8;

namespace {

Value tmp(int i) { return V("tmp" + std::to_string(i)); }
Value num(i64 x) { return Value::small(x); }
std::string shown(Value v) { return output::print_exp(v); }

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
void same(Value e)
{
    const auto f = alg::factor_sum(e);
    REQUIRE(f);
    CHECK(value_of(*f, 0) == e);
    for (u64 seed = 1; seed <= 32; ++seed) {
        alg::RandomEnv env(seed);
        alg::Evaluator ev(env);
        CHECK(eval_of(*f, 0, ev) == ev(e));
    }
}

}  // namespace

TEST_CASE("r12 products: the square of a difference, a difference times one less")
{
    Fixture fx;
    const Value t = V("timestamp"), l = tmp(1), rate = tmp(2);
    const Value past = alg::sub(t, l);
    const Value sq = alg::mul(past, past);
    CHECK(sq.is(Op::ADD));
    same(sq);
    CHECK(shown(sq) == "(block.timestamp - _1) * (block.timestamp - _1)");
    // (c00516) the second term of a compounded interest, twice the rate
    const Value taylor = alg::mul({past, past, rate, rate});
    same(taylor);
    CHECK(shown(taylor) == "(block.timestamp - _1) * (block.timestamp - _1) * _2 * _2");
    // (c00145, aave311) exp * (exp - 1)
    const Value two = alg::mul(past, alg::sub(past, num(1)));
    same(two);
    CHECK(shown(two) == "(block.timestamp - _1) * (block.timestamp - _1 - 1)");
    // a number in each, more factors than one
    const Value more = alg::mul(alg::add({tmp(1), tmp(2), num(3)}), alg::add({tmp(1), alg::mul(num(-2), tmp(3)), num(7)}));
    same(more);
    CHECK(shown(more) == "(_1 + _2 + 3) * (_1 - 2 * _3 + 7)");
}

TEST_CASE("r12 products: a sum that isn't such a product stays as it was")
{
    Fixture fx;
    const Value a = tmp(1), b = tmp(2);
    // a^2 - 2 a b + b^2 + 1, a^2 + a b + b^2: no square completes them
    const Value off = alg::add(alg::mul(alg::sub(a, b), alg::sub(a, b)), num(1));
    same(off);
    CHECK(shown(off) == "_1 * (_1 - 2 * _2) + _2 * _2 + 1");
    const Value third = alg::add({alg::mul(a, a), alg::mul(a, b), alg::mul(b, b)});
    same(third);
    CHECK(shown(third) == "_1 * (_1 + _2) + _2 * _2");
    // a^2 + a b + a: the factor they share
    const Value shared = alg::add({alg::mul(a, a), alg::mul(a, b), a});
    same(shared);
    CHECK(shown(shared) == "_1 * (_1 + _2 + 1)");
    // two terms: as they are
    CHECK(!alg::factor_sum(alg::sub(alg::mul(a, a), alg::mul(b, b))));
}

TEST_CASE("r12 products: random products of two sums with a factor in common, and their neighbours")
{
    Fixture fx;
    std::mt19937_64 rng(12);
    for (int round = 0; round < 400; ++round) {
        const auto sum = [&] {
            std::vector<Value> ts{tmp(1)};
            const u64 n = 1 + rng() % 3;
            for (u64 i = 0; i < n; ++i) {
                const i64 ks[] = {1, -1, 2, -3, 5};
                ts.push_back(alg::mul(num(ks[rng() % 5]), tmp(2 + int(rng() % 4))));
            }
            if (rng() % 2) ts.push_back(num(i64(rng() % 9) - 4));
            return alg::add(std::span<const Value>(ts));
        };
        Value e = alg::mul(sum(), sum());
        if (round % 4 == 3) e = alg::add(e, alg::mul(num(i64(rng() % 5) - 2), alg::mul(tmp(2), tmp(3))));
        if (e.is(Op::ADD) && alg::factor_sum(e)) same(e);
    }
}
