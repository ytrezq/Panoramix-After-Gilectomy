// Round 12, package 7: one call, one log that two paths share, told apart in
// each (simplify/shared.cpp split_shared): c00108's `redeem(1)` and
// `redeemUnderlying(amount)` run one CALL instruction, the function's four
// bytes and the argument written in each arm of a test - `call
// a.mem[p len 4]` past it, neither function named. The lines from the join to
// the call go at the end of each arm: each reads its own arm's bytes. Checked
// by running the trace before and after in the trace machine on random
// worlds; and the shapes it leaves as they are.
#include "r8_support.hpp"

#include "simplify/internal.hpp"

using namespace pan;
using namespace r8;

namespace {

namespace S = pan::simplify;

Value split(const std::string& t) {
    const Value v = V(t.c_str());
    const Value u = S::cleanup_conds(v);
    CHECK_MESSAGE(same_runs(v, u), dump_trace(v) << "\n->\n" << dump_trace(u));
    return u;
}

std::string fn(u32 selector) { return "(setmem (range 128 4) (sized 4 " + std::to_string(selector) + "))"; }

const std::string kArg = "(setmem (range 132 32) (sized 32 (calldataload 36)))";
const std::string kCall = "(call 1 gas (calldataload 68) 0 (mem (range 128 4)) (mem (range 132 32)))";
const std::string kAfter = "(if (iszero (call_success 1)) {(revert None)} {}) (return (sized 32 (calldataload 100)))";

// the calls, the logs of v whose function, whose first topic isn't a number
u32 unnamed(Value v) {
    if (!(v.is_expr() || v.is_list())) return 0;
    if (v.is(Op::CALL)) return !v[4].is(Op::SIZED, 2) || !v[4][1].is_int();
    if (v.is(Op::STATICCALL)) return !v[3].is(Op::SIZED, 2) || !v[3][1].is_int();
    if (v.is(Op::LOG1) || v.is(Op::LOG2)) return !v[1].is_int();
    u32 n = 0;
    for (Value a : v.args()) n += unnamed(a);
    return n;
}

}  // namespace

TEST_CASE("r12 shared: a call whose function each arm of a test wrote") {
    Fixture fx;
    const Value u = split("{(if (calldataload 4) {" + fn(0x11111111) + "} {" + fn(0x22222222) + "}) " + kArg + " " + kCall +
                          " " + kAfter + "}");
    // in each arm its own copy (the memory pass, later in the round, reads
    // the four bytes), the lines past the call once
    CHECK(count_op(u, Op::CALL) == 2);
    CHECK(count_op(u, Op::RETURN) == 1);
    CHECK(u.size() == 3);  // the if, the check of the success, the return
    // the whole simplifier: both named
    const Value w = whole(("{(if (calldataload 4) {" + fn(0x11111111) + "} {" + fn(0x22222222) + "}) " + kArg + " " +
                           kCall + " " + kAfter + "}").c_str());
    CHECK(count_op(w, Op::CALL) == 2);
    CHECK_MESSAGE(unnamed(w) == 0, dump_trace(w));
}

TEST_CASE("r12 shared: a log whose event each arm of a test chose") {
    Fixture fx;
    const std::string t = "{(if (calldataload 4) {(setvar tmp1 0x1111) (store 256 0 5 1)} {(setvar tmp1 0x2222)}) "
                          "(log1 (sized 32 (calldataload 36)) tmp1) (stop)}";
    const Value w = whole(t.c_str());
    CHECK(count_op(w, Op::LOG1) == 2);
    CHECK_MESSAGE(unnamed(w) == 0, dump_trace(w));
}

TEST_CASE("r12 shared: three functions, from arms of arms") {
    Fixture fx;
    const std::string t = "{(if (calldataload 4) {(if (calldataload 100) {" + fn(1) + "} {" + fn(2) + "})} {" + fn(3) +
                          "}) (if (calldataload 132) {(revert None)} {}) " + kCall + " " + kAfter + "}";
    const Value w = whole(t.c_str());
    CHECK(count_op(w, Op::CALL) == 3);
    CHECK_MESSAGE(unnamed(w) == 0, dump_trace(w));
}

TEST_CASE("r12 shared: the shapes left as they are") {
    Fixture fx;
    const auto calls = [&](const std::string& t) { return count_op(split(t), Op::CALL); };
    const std::string two = "{(if (calldataload 4) {" + fn(1) + "} {" + fn(2) + "}) ";
    // one function in both arms: named past them as it is
    CHECK(calls("{(if (calldataload 4) {" + fn(7) + "} {" + fn(7) + " (store 256 0 5 1)}) " + kCall + " " + kAfter + "}") == 1);
    // a function the caller chooses in one arm: a number in the other only
    CHECK(calls("{(if (calldataload 4) {" + fn(7) + "} {(setmem (range 128 4) (sized 4 (calldataload 36)))}) " + kCall +
                " " + kAfter + "}") == 1);
    // an arm that ends: one path gets to the call
    CHECK(calls("{(if (calldataload 4) {" + fn(7) + "} {(stop)}) " + kCall + " " + kAfter + "}") == 1);
    // a store between the join and the call, a call before it: not only
    // what the call is made of
    CHECK(calls(two + "(store 256 0 5 1) " + kCall + " " + kAfter + "}") == 1);
    CHECK(count_op(split(two + "(staticcall 2 gas (calldataload 4) (sized 4 9) None) " + kCall + " " + kAfter + "}"),
                   Op::CALL) == 1);
    // more lines before it than are copied
    std::string far = two;
    for (int i = 0; i < 6; ++i) far += "(setmem (range " + std::to_string(132 + 32 * i) + " 32) (sized 32 (calldataload " + std::to_string(4 + 32 * i) + "))) ";
    CHECK(calls(far + kCall + " " + kAfter + "}") == 1);
    // written again past the join: the same function whatever the arm
    CHECK(calls(two + fn(9) + " " + kCall + " " + kAfter + "}") == 1);
}
