// Round 12, package 9 (T5): a chain of allocations - each buffer's place the
// end of the one before plus a size - read one in the other within one walk
// of the memory pass is a sum as deep as the chain is long. c00564's execute
// (11 actions over 60 vaults) was lost whole to "algebra: a sum nested too
// deep"; a sum has no depth of its own now, and a pass that makes an
// expression past one of the algebra's caps leaves its trace as it was.
#include "r8_support.hpp"

#include <string>

#include "algebra/construct.hpp"
#include "simplify/simplify.hpp"

using namespace pan;
using namespace r8;

TEST_CASE("r12 deep sums: a chain of allocations longer than any depth is one flat sum") {
    Fixture fx;
    // n allocations, each at the free pointer the one before moved: within one
    // walk the pointer's word holds the sum of the word before, itself one
    const auto chain = [](u32 n) {
        std::string t = "{(setmem (range 64 32) (sized 32 128))";
        for (u32 i = 0; i < n; ++i)
            t += " (setmem (range 64 32) (sized 32 (add 32 (mem (range 64 32)) (mask_shl 27 5 0 (add 31 (mask_shl 8 0 0 (calldataload " +
                 std::to_string(4 + 32 * (i % 6)) + "))))))) (setmem (range (mem (range 64 32)) 32) (sized 32 " + std::to_string(i) + "))";
        return t + " (return (mem (range 64 32)))}";
    };
    for (const u32 n : {8u, 70u, 300u}) {
        const Value t = V(chain(n));
        const Value u = simplify::simplify_trace(t);
        CHECK(same_runs(t, u));
        const Value r = last(u);
        REQUIRE(r.is(Op::RETURN));
        CHECK_MESSAGE(!has_op(r, Op::MEM), dump_trace(u).substr(0, 2000));
        // (six calldata words: at most six terms and the constant, no sum in a sum
        // - the last passes write some of them apart, for display)
        const Value w = alg::normalize(r[0].is(Op::SIZED, 2) ? r[0][1] : r[0]);
        REQUIRE(w.is(Op::ADD));
        CHECK(w.size() <= 7);
        for (const Value a : w.args()) CHECK_FALSE(a.is(Op::ADD));
    }
}

TEST_CASE("r12 deep sums: an expression past the algebra's caps costs its pass, not the function") {
    Fixture fx;
    // each word the sum of both: the terms double with every line
    std::string t = "{(setmem (range 128 32) (sized 32 (calldataload 4))) (setmem (range 160 32) (sized 32 (calldataload 36)))";
    for (u32 i = 0; i < 60; ++i)
        t += " (setmem (range 128 32) (sized 32 (add (mem (range 128 32)) (mem (range 160 32)))))"
             " (setmem (range 160 32) (sized 32 (add (mem (range 128 32)) (mem (range 160 32)))))";
    t += " (return (mem (range 128 64)))}";
    const Value in = V(t);
    Value out;
    REQUIRE_NOTHROW(out = simplify::simplify_trace(in));
    CHECK(same_runs(in, out));
}
