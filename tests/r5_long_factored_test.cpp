// Round 5, package 14 (the review's P9): the names of long lines
// (simplify/vars.cpp name_long). A part is named where the line prints it
// twice or more; in a sum the printer factors (algebra/factor.hpp) a factor
// prints once per group and a term not at all - counted so, no term of such
// a sum is named: c00810's `_14 = -1 * _13 * trancheAPRSplitRatio`, `_15 =
// trancheAPRSplitRatio * lastNAVAA`... seven names for the ten products of
// totalGain * (100000 - ratio), printed as names no factoring could regroup.
#include <doctest/doctest.h>

#include <optional>
#include <string>

#include "algebra/construct.hpp"
#include "core/budget.hpp"
#include "core/context.hpp"
#include "core/dump.hpp"
#include "simplify/simplify.hpp"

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


// the SETVARs of v (any depth) setting a name to part
bool named(Value v, Value part)
{
    if (!(v.is_expr() || v.is_list()))
        return false;
    if (v.is(Op::SETVAR, 2) && v[1] == part)
        return true;
    for (const Value a : v.args())
        if (named(a, part))
            return true;
    return false;
}

[[maybe_unused]] usize setvars(Value v)
{
    if (!(v.is_expr() || v.is_list()))
        return 0;
    usize n = v.is(Op::SETVAR);
    for (const Value a : v.args())
        n += setvars(a);
    return n;
}

std::string field(int k)
{
    return "(storage 40 0 (add " + std::to_string(k) + " (sha3 (mask_shl 160 0 0 (calldataload 36)) 53)))";
}

}  // namespace

TEST_CASE("r5 factor: a long line's sum the printer factors - none of its terms is named")
{
    Fixture fx;
    // stor[9] = (f1 + f2 + f3 - f4) * rate: the four products of the rate
    // make the line long, and each product - a term of the sum the normal form
    // distributed - was named, the names no factoring could regroup (c00810's
    // `_14 = -1 * _13 * trancheAPRSplitRatio`...): the printer shows the sum
    // factored, no product of it is a part to name
    const std::string rate = "(div (calldataload 4) 31536000)";
    const std::string text = "{(store 256 0 9 (mul (add " + field(1) + " " + field(2) + " " + field(3) + " (mul -1 " +
                             field(4) + ")) " + rate + ")) (stop)}";
    const Value u = simplify::simplify_trace(V(text));
    for (int k = 1; k <= 4; ++k)
        CHECK(!named(u, alg::normalize(V("(mul " + field(k) + " " + rate + ")"))));
}

TEST_CASE("r5 factor: the factors of a long line's factored sum are named as its terms read them")
{
    Fixture fx;
    // c00746's accrual: (t - a) * (10000 - b) * p * c * d / k + d, with p =
    // 10000 * x * y / 0xa70c3c40a64e6c51999090b65f67d9240000000000000 -
    // four products of p in the normal form, one factor in the factored text:
    // the line is as long as a line is let be, and p is named, as it was
    // before the sums were factored (the line fit that way: c00746's
    // `_700 = 10000 * _64 * _65 / 0x0a70...`)
    const std::string r = "(calldataload 4)";
    const std::string p = "(div (mul 10000 (calldataload 36) (calldataload 68)) 0xa70c3c40a64e6c51999090b65f67d9240000000000000)";
    const std::string prod = "(mul (add timestamp (mul -1 (mask_shl 33 58 -58 " + r + "))) (add 10000 (mul -1 (mask_shl 14 16 -16 " + r +
                             "))) " + p + " (mask_shl 16 0 0 " + r + ") (mask_shl 64 91 -91 " + r + "))";
    const std::string text = "{(setvar tmp1 (add (mask_shl 64 91 -91 " + r + ") (div " + prod + " 0x1b5a660ea44b80000)))" +
                             " (store 256 0 7 tmp1) (stop)}";
    const Value u = simplify::simplify_trace(V(text));
    CHECK(named(u, alg::normalize(V(p))));
}
