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
        CHECK_MESSAGE(guard[1] == V("{(setvar tmp1 (add 128 tmp1)) (continue loopid1 {(setvar loop0 (add 1 loop0))})}"),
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
    // (an if whose branches join again is one item, whatever it holds; each
    // path ends with a return of its own: a check that logs and returns its
    // code, beside the function's work)
    const std::string main_path = "{(setvar tmp1 (calldataload 36)) (if (calldataload 68) {" + stores(0, 6) + "} {" +
                                  stores(6, 5) + "}) (log1 (sized 32 tmp1) 5) (return (sized 32 0))}";
    const std::string other = "{" + stores(20, 3) + "(return (sized 32 9))}";
    for (const bool first : {false, true}) {
        const Value u = folded("{(if (lt 5 (calldataload 4)) " + (first ? main_path + " " + other : other + " " + main_path) + ")}");
        REQUIRE(u[0].is(Op::IF, 3));
        CHECK_MESSAGE(count_op(u[0], Op::STORE) == 3, dump_trace(u));
        CHECK_MESSAGE(u.size() > 2, dump_trace(u));
    }
}

namespace {

Value named(const std::string& text) {
    const Value t = V(text.c_str());
    Vars vars(t);
    const Value u = simplify::name_values(t);
    CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
    return u;
}

}  // namespace

TEST_CASE("r12 names: the words an event's data is computed from are the names that hold them") {
    Fixture fx;
    // (a fee of two fields of a struct, each read before the lines that wrote
    // the bytes the event's data was: read as the variables there too)
    const std::string f1 = "(mem (range (add 192 tmp9) 32))", f2 = "(mem (range (add 256 tmp9) 32))";
    const std::string set = "{(setvar tmp9 (and 1023 (calldataload 4))) (setvar tmp1 " + f1 + ") (setvar tmp2 " + f2 + ")"
                            " (store 256 0 1 tmp1) (store 256 0 2 tmp2)";
    Value u = named(set + " (log1 (data (sized 32 (div (mul " + f1 + " " + f2 + ") 1000)) (sized 32 7)) 5) (return (sized 32 (add tmp1 tmp2)))}");
    CHECK_MESSAGE(!has_op(find_line(u, Op::LOG1), Op::MEM), dump_trace(u));
    // an event's topic, a call's address, a word's low bytes
    u = named(set + " (log2 (sized 32 7) 5 (mem (range (add 204 tmp9) 20))) (return (sized 32 (add tmp1 tmp2)))}");
    CHECK_MESSAGE(!has_op(find_line(u, Op::LOG2), Op::MEM), dump_trace(u));
    // (no variable holds the word: the read as it is)
    u = named(set + " (log1 (data (sized 32 (div " + "(mem (range (add 320 tmp9) 32))" + " 1000)) (sized 32 7)) 5) (return (sized 32 (add tmp1 tmp2)))}");
    CHECK_MESSAGE(has_op(find_line(u, Op::LOG1), Op::MEM), dump_trace(u));
    // (the same line on two paths, which the folder writes once: as it is)
    const std::string log = "(log1 (data (sized 32 (div (mul " + f1 + " " + f2 + ") 1000)) (sized 32 7)) 5)";
    u = named(set + " (if (calldataload 36) {" + log + " (stop)} {(store 256 0 3 4) " + log + " (stop)})}");
    CHECK_MESSAGE(has_op(find_line(u, Op::LOG1), Op::MEM), dump_trace(u));
}

TEST_CASE("r12 names: a sum of positions with the length an iteration reads has a name") {
    Fixture fx;
    // (the buffers of an element decoded in the iteration: the base past the
    // two strings, whose lengths are at places the loop's counter gives)
    const std::string p = "tmp1 (mask_shl 251 5 0 (add 31 (calldataload (add 100 (mul 32 loop0))))) (mask_shl 251 5 0 (add 31 (calldataload (add 228 (mul 32 loop0)))))";
    const std::string loop = "{(setvar tmp1 (and 1023 (calldataload 4)))"
                             " (while (lt loop0 3) {(setmem (range (add 160 " + p + ") 32) (sized 32 1))"
                             " (setmem (range (add 192 " + p + ") 32) (sized 32 2)) (setmem (range (add 224 " + p + ") 32) (sized 32 3))"
                             " (log1 (mem (range (add 160 " + p + ") 96)) 5) (continue 9 {(setvar loop0 (add 1 loop0))})}"
                             " 9 {(setvar loop0 0)}) (stop)}";
    const Value u = named(loop);
    u32 sums = 0;
    const Value w = find_line(u, Op::WHILE);
    REQUIRE(w.is(Op::WHILE, 4));
    const Value body = w[1];
    for (Value l : body.args())
        if (l.is(Op::SETVAR, 2)) ++sums;
        else if (l.is(Op::SETMEM, 2)) CHECK_MESSAGE(!has_op(l[0], Op::MASK_SHL), dump_trace(u));
    CHECK_MESSAGE(sums == 1, dump_trace(u));
    // (the counter itself stays where it is read)
    const std::string c = "tmp1 (mask_shl 251 5 0 (add 31 calldatasize)) (mask_shl 251 5 0 (add 31 loop0))";
    const Value v = named("{(setvar tmp1 (and 1023 (calldataload 4)))"
                          " (while (lt loop0 3) {(setmem (range (add 160 " + c + ") 32) (sized 32 1))"
                          " (setmem (range (add 192 " + c + ") 32) (sized 32 2)) (continue 9 {(setvar loop0 (add 1 loop0))})}"
                          " 9 {(setvar loop0 0)}) (stop)}");
    const Value counted = find_line(v, Op::WHILE)[1];
    for (Value l : counted.args())
        if (l.is(Op::SETMEM, 2)) CHECK_MESSAGE(has_op(l[0], Op::MASK_SHL), dump_trace(v));
}

TEST_CASE("r12 vars: a word written from a variable that others read stays the variable's") {
    Fixture fx;
    auto vars = [](const std::string& text) {
        const Value t = V(text.c_str());
        Vars v(t);
        const Value u = simplify::cleanup_vars(t);
        CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
        return u;
    };
    const std::string at = "(mem (range (add 640 (and 255 (calldataload 4))) 32))", to = "(range (add 2048 (and 255 (calldataload 36))) 32)";
    // (a string's length, the bound of the loop that copies it: the variable
    // stays for what a write that may be over the word comes before)
    const std::string over = " (setmem (range (add 640 (and 255 (calldataload 68))) 32) (sized 32 5))";
    Value u = vars("{(setvar tmp1 " + at + ") (setmem " + to + " (sized 32 tmp1))" + over + " (log1 (sized 32 (add 1 tmp1)) 5) (return (mem " + to + "))}");
    CHECK_MESSAGE(!has_op(find_line(u, Op::SETMEM)[1], Op::MEM), dump_trace(u));
    // read by the write alone: a word copied
    u = vars("{(setvar tmp1 " + at + ") (setmem " + to + " (sized 32 tmp1))" + over + " (return (mem " + to + "))}");
    CHECK_MESSAGE(has_op(find_line(u, Op::SETMEM)[1], Op::MEM), dump_trace(u));
}

TEST_CASE("r12 vars: the steps of a square root stay a variable each") {
    Fixture fx;
    // r = (r + x / r) / 2, three times a line: 44 parts, r read eight times -
    // put in the next line, and that in the one after, 350, 2,800
    auto step = [](const std::string& r) { return "(div (add " + r + " (div (calldataload 4) " + r + ")) 2)"; };
    auto three = [&](const std::string& r) { return step(step(step(r))); };
    const std::string steps = "{(setvar tmp0 (add 1 (calldataload 36))) (setvar tmp1 " + three("tmp0") + ") (setvar tmp2 " + three("tmp1") +
                              ") (setvar tmp3 " + three("tmp2") + ")";
    auto parts = [](auto& self, Value v) -> u64 {
        u64 n = 1;
        if (v.is_expr())
            for (Value a : v.args()) n += self(self, a);
        return n;
    };
    auto widest = [&](Value t) {
        u64 n = 0;
        for (Value l : t.args()) n = std::max(n, parts(parts, l));
        return n;
    };
    auto vars = [](const std::string& text) {
        const Value t = V(text.c_str());
        Vars v(t);
        const Value u = simplify::cleanup_vars(t);
        CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
        return u;
    };
    Value u = vars(steps + " (return (sized 32 tmp3))}");
    CHECK_MESSAGE(widest(u) < 100, dump_trace(u));
    CHECK_MESSAGE(count_op(u, Op::SETVAR) == 2, dump_trace(u));
    // named at the end: the variables' lines as they are
    u = named(steps + " (return (sized 32 tmp3))}");
    CHECK_MESSAGE(widest(u) < 100, dump_trace(u));
    // a place is written out, as its pieces are found by what it is made of
    const std::string p = "(add 128 (and 1023 (add (div (calldataload 4) 3) (div (calldataload 36) 5) (div (calldataload 68) 7) (div (calldataload 100) 9)"
                          " (div (calldataload 132) 11) (div (calldataload 164) 13) (div (calldataload 196) 15) (div (calldataload 228) 17))))";
    std::string t = "{(setvar tmp1 " + p + ")";
    for (int i = 0; i < 12; ++i) t += " (setmem (range (add " + std::to_string(32 * i) + " tmp1) 32) (sized 32 " + std::to_string(i + 1) + "))";
    u = vars(t + " (return (mem (range tmp1 384)))}");
    CHECK_MESSAGE(count_op(u, Op::SETVAR) == 0, dump_trace(u));
}

TEST_CASE("r12 vars: two variables a loop starts and steps alike are one") {
    Fixture fx;
    auto twins = [](const std::string& text) {
        const Value t = V(text.c_str());
        const Value u = simplify::merge_loop_twins(t);
        CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
        return u;
    };
    auto loop = [](const std::string& starts, const std::string& body, const std::string& next, const std::string& after) {
        return "{(while (lt loop0 (and 7 (calldataload 4))) {" + body + " (continue loopid1 {" + next + "})} loopid1 {" + starts + "}) " + after + "}";
    };
    auto variables = [](Value u) { return find_line(u, Op::WHILE)[3].size(); };
    // (each set from either: `_39 = _8 + 1`, `_8 = _8 + 1`)
    const std::string body = "(setmem (range (add 128 (mul 32 tmp8)) 32) (sized 32 tmp39))";
    Value u = twins(loop("(setvar loop0 0) (setvar tmp8 0) (setvar tmp39 0)", body,
                         "(setvar loop0 (add 1 tmp39)) (setvar tmp8 (add 1 loop0)) (setvar tmp39 (add 1 tmp8))", "(return (mem (range 128 224)))"));
    CHECK_MESSAGE(variables(u) == 1, dump_trace(u));
    // read past the loop
    u = twins(loop("(setvar loop0 0) (setvar tmp8 0)", "(setmem (range (add 128 (mul 32 tmp8)) 32) (sized 32 loop0))",
                   "(setvar loop0 (add 1 loop0)) (setvar tmp8 (add 1 tmp8))", "(return (sized 32 (add (mul 3 tmp8) loop0)))"));
    CHECK_MESSAGE(variables(u) == 1, dump_trace(u));
    CHECK_MESSAGE(last(u) == V("(return (sized 32 (mul 4 loop0)))"), dump_trace(u));
    // two of three: the third steps by what the word says
    u = twins(loop("(setvar loop0 0) (setvar tmp8 0) (setvar tmp39 0)", body,
                   "(setvar loop0 (add 1 loop0)) (setvar tmp8 (add 1 tmp8)) (setvar tmp39 (add tmp39 (and 3 (calldataload 36))))", "(return (mem (range 128 224)))"));
    CHECK_MESSAGE(variables(u) == 2, dump_trace(u));
    // alike at the start alone; at one CONTINUE of two; one set in the body; one of an outer loop too
    u = twins(loop("(setvar loop0 0) (setvar tmp8 0)", "(setmem (range 128 32) (sized 32 tmp8))",
                   "(setvar loop0 (add 1 loop0)) (setvar tmp8 (add 2 tmp8))", "(return (mem (range 128 32)))"));
    CHECK_MESSAGE(variables(u) == 2, dump_trace(u));
    u = twins(loop("(setvar loop0 0) (setvar tmp8 0)",
                   "(setmem (range 128 32) (sized 32 tmp8)) (if (calldataload 36) {(continue loopid1 {(setvar loop0 (add 1 loop0))})} {})",
                   "(setvar loop0 (add 1 loop0)) (setvar tmp8 (add 1 tmp8))", "(return (mem (range 128 32)))"));
    CHECK_MESSAGE(variables(u) == 2, dump_trace(u));
    u = twins(loop("(setvar loop0 0) (setvar tmp8 0)", "(setvar tmp8 (add tmp8 (calldataload 36))) (setmem (range 128 32) (sized 32 tmp8))",
                   "(setvar loop0 (add 1 loop0)) (setvar tmp8 (add 1 loop0))", "(return (sized 32 tmp8))"));
    CHECK_MESSAGE(variables(u) == 2, dump_trace(u));
    u = twins("{(setvar tmp8 5) (setmem (range 160 32) (sized 32 tmp8)) " +
              loop("(setvar loop0 0) (setvar tmp8 0)", "(setmem (range 128 32) (sized 32 tmp8))",
                   "(setvar loop0 (add 1 loop0)) (setvar tmp8 (add 1 tmp8))", "(return (mem (range 128 64)))")
                  .substr(1));
    CHECK_MESSAGE(variables(u) == 2, dump_trace(u));
}
