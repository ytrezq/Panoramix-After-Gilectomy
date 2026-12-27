// Round 12: the names that hand one value over are one (simplify/coalesce.cpp),
// and a variable a loop steps that nothing reads goes (simplify/vars.cpp
// Backward::setvars). Every trace is run before and after in the trace
// machine on random worlds (r8_support.hpp).
#include "r8_support.hpp"

#include "output/fold.hpp"
#include "output/output.hpp"

using namespace pan;
using namespace r8;

namespace {

Value coalesced(const char* text) {
    const Value t = V(text), u = simplify::coalesce_names(t);
    CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
    return u;
}

bool names(Value v, Value n) {
    if (v == n) return true;
    if (!(v.is_expr() || v.is_list())) return false;
    for (Value a : v.args())
        if (names(a, n)) return true;
    return false;
}

}  // namespace

TEST_CASE("r12 names: a value handed over from join to join has one name") {
    Fixture fx;
    // `_1 = ...` in the inner arms, `_2 = _1` after them, `_2 = 0` beside
    Value u = coalesced("{(if (calldataload 4)"
                        " {(if (calldataload 36) {(setvar tmp1 (calldataload 68))} {(setvar tmp1 (calldataload 100))})"
                        " (setvar tmp2 tmp1)}"
                        " {(setvar tmp2 0)})"
                        " (return (sized 32 tmp2))}");
    CHECK_MESSAGE(count_op(u, Op::SETVAR) == 3, dump_trace(u));
    CHECK_MESSAGE(!names(u, V("tmp2")), dump_trace(u));
    // both read after the copy, neither set again: one name still
    u = coalesced("{(setvar tmp1 (calldataload 4)) (setvar tmp2 tmp1) (log1 (sized 32 tmp1) 5) (return (sized 32 tmp2))}");
    CHECK_MESSAGE(count_op(u, Op::SETVAR) == 1, dump_trace(u));
}

TEST_CASE("r12 names: two variables that hold two values at once stay two") {
    Fixture fx;
    // the one set again while the other is still to be read
    const char* set_again = "{(setvar tmp1 (calldataload 4)) (setvar tmp2 tmp1) (setvar tmp1 (calldataload 36))"
                            " (return (data (sized 32 tmp1) (sized 32 tmp2)))}";
    CHECK(coalesced(set_again) == V(set_again));
    // - on one path only
    const char* one_path = "{(setvar tmp1 (calldataload 4)) (setvar tmp2 tmp1)"
                           " (if (calldataload 68) {(setvar tmp1 (calldataload 36))} {})"
                           " (return (data (sized 32 tmp1) (sized 32 tmp2)))}";
    CHECK(coalesced(one_path) == V(one_path));
    // - by the next iteration: `_2` the pointer of the one before
    const char* loop = "{(while (lt loop1 3) {(log1 (data (sized 32 tmp1) (sized 32 tmp2)) 5)"
                       " (setvar tmp2 tmp1) (setvar tmp1 (add 32 tmp1)) (continue 9 {(setvar loop1 (add 1 loop1))})}"
                       " 9 {(setvar loop1 0) (setvar tmp1 128) (setvar tmp2 0)}) (return (sized 32 tmp2))}";
    CHECK(coalesced(loop) == V(loop));
    // two exchanged at once
    const char* swap = "{(while (lt loop1 3) {(log1 (data (sized 32 tmp1) (sized 32 tmp2)) 5)"
                       " (continue 9 {(setvar loop1 (add 1 loop1)) (setvar tmp1 tmp2) (setvar tmp2 tmp1)})}"
                       " 9 {(setvar loop1 0) (setvar tmp1 128) (setvar tmp2 7)}) (return (sized 32 tmp2))}";
    CHECK(coalesced(swap) == V(swap));
}

TEST_CASE("r12 names: a loop's pointer and the one its body leaves are one") {
    Fixture fx;
    Value u = coalesced("{(while (lt loop1 3)"
                        " {(if (calldataload 4) {(setvar tmp2 (add 32 tmp1))} {(setvar tmp2 (add 64 tmp1))})"
                        " (continue 9 {(setvar loop1 (add 1 loop1)) (setvar tmp1 tmp2)})}"
                        " 9 {(setvar loop1 0) (setvar tmp1 128)}) (return (sized 32 tmp1))}");
    CHECK_MESSAGE(!names(u, V("tmp2")), dump_trace(u));
    // (no `_1 = _1` left at its end)
    CHECK_MESSAGE(find_line(u, Op::CONTINUE) == V("(continue 9 {(setvar loop1 (add 1 loop1))})"), dump_trace(u));
}

TEST_CASE("r12 names: what a test and its arm hand on stays an or") {
    Fixture fx;
    const char* text = "{(setvar tmp1 (lt (calldataload 4) 5))"
                       " (if tmp1 {(setvar tmp2 tmp1)} {(setvar tmp2 (lt (calldataload 36) 7))})"
                       " (return (sized 32 tmp2))}";
    CHECK(coalesced(text) == V(text));
}

TEST_CASE("r12 names: a name a storage slot reads is left as it is") {
    Fixture fx;
    const char* text = "{(setvar tmp1 (sha3 (sized 32 (calldataload 4)) (sized 32 3))) (setvar tmp2 tmp1)"
                       " (return (sized 32 (storage 256 0 tmp2)))}";
    CHECK(coalesced(text) == V(text));
}

TEST_CASE("r12 names: a variable a loop steps that nothing reads goes") {
    Fixture fx;
    auto vars = [](const char* text) {
        const Value t = V(text);
        Vars v(t);
        const Value u = simplify::cleanup_vars(t);
        CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
        return u;
    };
    // loop2: what the iteration before copied, read by its own step alone
    Value u = vars("{(while (lt loop1 3) {(log1 (sized 32 loop1) 5)"
                   " (continue 9 {(setvar loop1 (add 1 loop1)) (setvar loop2 (add loop2 loop1))})}"
                   " 9 {(setvar loop1 0) (setvar loop2 7)}) (return (sized 32 1))}");
    CHECK_MESSAGE(!names(u, V("loop2")), dump_trace(u));
    // read past the loop, or by its body: it stays
    u = vars("{(while (lt loop1 3) {(log1 (sized 32 loop1) 5)"
             " (continue 9 {(setvar loop1 (add 1 loop1)) (setvar loop2 (add loop2 loop1))})}"
             " 9 {(setvar loop1 0) (setvar loop2 7)}) (return (sized 32 loop2))}");
    CHECK_MESSAGE(names(u, V("loop2")), dump_trace(u));
    u = vars("{(while (lt loop1 3) {(log1 (sized 32 loop2) 5)"
             " (continue 9 {(setvar loop1 (add 1 loop1)) (setvar loop2 (add loop2 loop1))})}"
             " 9 {(setvar loop1 0) (setvar loop2 7)}) (return (sized 32 1))}");
    CHECK_MESSAGE(names(u, V("loop2")), dump_trace(u));
}

namespace {

std::string stores(int from, int n) {
    std::string b;
    for (int k = from; k < from + n; ++k)
        b += "(store 256 0 " + std::to_string(k) + " (calldataload " + std::to_string(4 + 32 * (k % 6)) + ")) ";
    return b;
}
Value folded(const std::string& text) {
    const Value t = V(text), u = output::fold(t);
    CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
    return u;
}

}  // namespace

TEST_CASE("r12 folder: a skip that sets a variable of its own before the iteration's end is a guard") {
    Fixture fx;
    // `if c: <16 lines> _1 = _1 + 480 else: _1 = _1 + 128`, then the counter's
    // step and the continue: the short side with the ending first, the long
    // one at the loop's level
    auto loop = [](const std::string& arms) {
        return "{(while (lt loop0 3) {(if (calldataload (add 4 (mul 32 loop0))) " + arms +
               ") (continue loopid1 {(setvar loop0 (add 1 loop0))})} loopid1 {(setvar loop0 0) (setvar tmp1 128)})"
               " (return (sized 32 tmp1))}";

    };
    const std::string skip = "{(setvar tmp1 (add 128 tmp1))}";
    for (const bool first : {false, true}) {
        const std::string body = "{" + stores(0, 24) + "(setvar tmp1 (add 480 tmp1))}";
        const Value u = folded(loop(first ? skip + " " + body : body + " " + skip));
        const Value w = find_line(u, Op::WHILE);
        REQUIRE(!w.nil());
        const Value guard = w[1][0];
        CHECK_MESSAGE((guard.is(Op::IF, 3) && guard[2].size() == 0 && count_op(guard, Op::STORE) == 0), dump_trace(u));
        CHECK_MESSAGE(guard[1] == V("(trace (setvar tmp1 (add 128 tmp1)) (continue loopid1 {(setvar loop0 (add 1 loop0))}))"),
                      dump_trace(u));
        CHECK_MESSAGE(w[1].size() == 1 + 24 + 2, dump_trace(u));
    }
    // a short body: the if and its two sides as they are
    const Value u = folded(loop("{" + stores(0, 6) + "(setvar tmp1 (add 480 tmp1))} " + skip));
    const Value w = find_line(u, Op::WHILE);
    REQUIRE(!w.nil());
    CHECK_MESSAGE((w[1][0].is(Op::IF, 3) && w[1][0][2].size() == 1), dump_trace(u));
}

TEST_CASE("r12 folder: of two paths of as many items, the one that prints the most goes on") {
    Fixture fx;
    // (an if whose branches join again is one item, whatever it holds)
    const std::string main_path = "{(setvar tmp1 (calldataload 36)) (if (calldataload 68) {" + stores(0, 6) + "} {" +
                                  stores(6, 5) + "}) (log1 (sized 32 tmp1) 5) (stop)}";
    const std::string other = "{" + stores(20, 3) + "(stop)}";
    for (const bool first : {false, true}) {
        const Value u = folded("{(if (lt 5 (calldataload 4)) " + (first ? main_path + " " + other : other + " " + main_path) + ")}");
        REQUIRE(u[0].is(Op::IF, 3));
        CHECK_MESSAGE(count_op(u[0], Op::STORE) == 3, dump_trace(u));
        CHECK_MESSAGE(u.size() > 2, dump_trace(u));
    }
}
