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

TEST_CASE("r12 shared: a log whose data ends where each arm says") {
    Fixture fx;
    // (c01029: two events of two words, their buffer at the free pointer, its
    // end a variable both arms set: `log _189: mem[mem[64] len _190 - mem[64]]`)
    const auto arm = [](int event, const std::string& a, const std::string& b) {
        return "(setvar tmp1 " + std::to_string(event) + ") (setvar tmp10 (mem (range 64 32))) (setmem (range tmp10 32) " + a +
               ") (setmem (range (add 32 tmp10) 32) " + b + ") (setvar tmp2 (add 64 tmp10))";
    };
    const auto t = [&](const std::string& second) {
        return "{(setmem (range 64 32) (add 128 (mask_shl 5 0 5 (calldataload 100)))) (if (calldataload 4) {" +
               arm(0x1111, "(calldataload 36)", "7") + "} {" + second +
               "}) (log1 (mem (range (mem (range 64 32)) (add tmp2 (mul -1 (mem (range 64 32)))))) tmp1) (stop)}";
    };
    const Value w = whole(t(arm(0x2222, "(calldataload 68)", "8")).c_str());
    CHECK(count_op(w, Op::LOG1) == 2);
    CHECK_MESSAGE(unnamed(w) == 0, dump_trace(w));
    // the end of one not known: as it is
    CHECK(count_op(split(t("(setvar tmp1 0x2222) (setvar tmp2 (add (mem (range 64 32)) (calldataload 68)))")), Op::LOG1) == 1);
}

TEST_CASE("r12 shared: three functions, from arms of arms") {
    Fixture fx;
    const std::string t = "{(if (calldataload 4) {(if (calldataload 100) {" + fn(1) + "} {" + fn(2) + "})} {" + fn(3) +
                          "}) (if (calldataload 132) {(revert None)} {}) " + kArg + " " + kCall + " " + kAfter + "}";
    const Value w = whole(t.c_str());
    CHECK(count_op(w, Op::CALL) == 3);
    CHECK_MESSAGE(unnamed(w) == 0, dump_trace(w));
}

TEST_CASE("r12 shared: the shapes left as they are") {
    Fixture fx;
    const auto calls = [&](const std::string& t) { return count_op(split(t), Op::CALL); };
    const std::string arms = "{(if (calldataload 4) {" + fn(1) + "} {" + fn(2) + "}) ", two = arms + kArg + " ";
    const std::string rest = kArg + " " + kCall + " " + kAfter + "}";
    CHECK(calls(arms + rest) == 2);
    // one function in both arms: named past them as it is
    CHECK(calls("{(if (calldataload 4) {" + fn(7) + "} {" + fn(7) + " (store 256 0 5 1)}) " + rest) == 1);
    // a function the caller chooses in one arm: a number in the other only
    CHECK(calls("{(if (calldataload 4) {" + fn(7) + "} {(setmem (range 128 4) (sized 4 (calldataload 36)))}) " + rest) == 1);
    // an arm that ends: one path gets to the call
    CHECK(calls("{(if (calldataload 4) {" + fn(7) + "} {(stop)}) " + rest) == 1);
    // a store between the join and the call, a call before it: not only
    // what the call is made of
    CHECK(calls(two + "(store 256 0 5 1) " + kCall + " " + kAfter + "}") == 1);
    CHECK(count_op(split(two + "(staticcall 2 gas (calldataload 4) (sized 4 9) None) " + kCall + " " + kAfter + "}"),
                   Op::CALL) == 1);
    // more lines before it than are copied
    std::string far = arms;
    for (int i = 0; i < 6; ++i) far += "(setmem (range " + std::to_string(132 + 32 * i) + " 32) (sized 32 (calldataload " + std::to_string(4 + 32 * i) + "))) ";
    CHECK(calls(far + kCall + " " + kAfter + "}") == 1);
    // written again past the join: the same function whatever the arm
    CHECK(calls(two + fn(9) + " " + kCall + " " + kAfter + "}") == 1);
    // arguments nothing wrote, one read from memory: printed raw in each copy
    CHECK(calls(arms + kCall + " " + kAfter + "}") == 1);
    CHECK(calls(arms + "(setmem (range 132 32) (sized 32 (mem (range (calldataload 36) 32)))) " + kCall + " " + kAfter + "}") == 1);
    // two words of them, each arm's own: in each arm
    const auto words = [](int a) {
        return "(setmem (range 132 32) (sized 32 " + std::to_string(a) + ")) (setmem (range 164 32) (sized 32 (calldataload " + std::to_string(a) + ")))";
    };
    const std::string wide = "(call 1 gas (calldataload 68) 0 (mem (range 128 4)) (mem (range 132 64)))";
    CHECK(calls("{(if (calldataload 4) {" + fn(1) + " " + words(36) + "} {" + fn(2) + " " + words(100) + "}) " + wide + " " + kAfter + "}") == 2);
}

TEST_CASE("r12 shared: a function written where the pointer each arm moved says") {
    Fixture fx;
    // p = 160 + n in one arm, 320 + n in the other: mem[64] = p, mem[p] = the
    // function; past the join the call reads both at mem[64] (c00063's
    // delegatecall of two libraries' functions)
    const auto arm = [](u32 at, const std::string& sel, const std::string& last = "") {
        const std::string p = "(add " + std::to_string(at) + " tmp1)";
        return "{(setmem (range 64 32) " + p + ") (if (calldataload 100) {(revert None)} {}) (setmem (range " + p + " 32) 0x" +
               sel + std::string(56, '0') + ") (setmem (range (add 4 " + p + ") 32) (calldataload " + std::to_string(at) + "))" + last +
               "}";
    };
    const auto code = [&](const std::string& last) {
        return "{(setmem (range 64 32) 128) (setvar tmp1 (mask_shl 8 0 0 (calldataload 36))) (if (calldataload 4) " +
               arm(160, "555a9979") + " " + arm(320, "4ddb3d81", last) +
               ") (call 1 gas (calldataload 68) 0 (mem (range (mem (range 64 32)) 4)) (mem (range (add 4 (mem (range 64 32))) 32))) " +
               kAfter + "}";
    };
    const Value w = whole(code("").c_str());
    CHECK(count_op(w, Op::CALL) == 2);
    CHECK_MESSAGE(unnamed(w) == 0, dump_trace(w));
    // the pointer moved on after it, in one arm: another function there,
    // whatever the memory held
    const Value v = whole(code(" (setmem (range 64 32) (add 352 tmp1))").c_str());
    CHECK(count_op(v, Op::CALL) == 1);
    CHECK(unnamed(v) == 1);
}
