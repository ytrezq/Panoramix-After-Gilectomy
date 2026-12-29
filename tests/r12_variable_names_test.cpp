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

TEST_CASE("r12 folder: a skip that leaves what the iteration changes as it is says only its continue") {
    Fixture fx;
    // `if c: <40 lines> _2 = _1 + 480 else: _2 = _1`, then `_1 = _2; continue`:
    // `if not c: <the counter's step>; continue` - `_2` read by nothing else
    const auto loop = [](const std::string& after) {
        const Value u = folded("{(setvar tmp2 7) (while (lt loop0 3) {(if (calldataload (add 4 (mul 32 loop0))) {" + stores(0, 40) +
                               "(setvar tmp2 (add 480 tmp1))} {(setvar tmp2 tmp1)})"
                               " (continue loopid1 {(setvar loop0 (add 1 loop0)) (setvar tmp1 tmp2)})} loopid1"
                               " {(setvar loop0 0) (setvar tmp1 128)}) " + after + "}");
        const Value w = find_line(u, Op::WHILE);
        REQUIRE(!w.nil());
        const Value guard = w[1][0];
        CHECK_MESSAGE((guard.is(Op::IF, 3) && guard[2].size() == 0 && count_op(guard, Op::STORE) == 0), dump_trace(u));
        return guard[1];
    };
    CHECK(loop("(return (sized 32 tmp1))") == V("{(continue loopid1 {(setvar loop0 (add 1 loop0)) (setvar tmp1 tmp1)})}"));
    // (read past the loop too: set on each path)
    CHECK(loop("(return (data (sized 32 tmp1) (sized 32 tmp2)))") ==
          V("{(setvar tmp2 tmp1) (continue loopid1 {(setvar loop0 (add 1 loop0)) (setvar tmp1 tmp2)})}"));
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

TEST_CASE("r12 folder: an end of one short line is the guard's own from a third of a page on") {
    Fixture fx;
    // (c00778's price: `if not stor4: return a * b` beside the forty lines that
    // compute it otherwise - the two values one variable, returned once)
    const auto text = [](int page, const std::string& end) {
        return "{(if (storage 256 0 4) {" + stores(20, page) + "(setvar tmp1 (calldataload 36))} {(setvar tmp1 (calldataload 4))}) " + end + "}";
    };
    const std::string back = "(return (sized 32 tmp1))";
    const Value u = folded(text(30, back));
    CHECK_MESSAGE(count_op(u, Op::RETURN) == 2, dump_trace(u));
    CHECK_MESSAGE((u[0].is(Op::IF, 3) && u[0][1].size() == 2 && u.size() == 1 + 30 + 2), dump_trace(u));
    // fewer lines: once, as the code has it; an end of two lines - a lock
    // released before the return -, short or long: from a page on
    CHECK(count_op(folded(text(8, back)), Op::RETURN) == 1);
    CHECK(count_op(folded(text(30, "(store 256 0 0 1) " + back)), Op::RETURN) == 1);
    CHECK(count_op(folded(text(40, "(store 256 0 0 1) " + back)), Op::RETURN) == 2);
    const std::string wide = "(return (sized 32 (add tmp1 (mul (calldataload 4) (calldataload 36)) (div (calldataload 68) (calldataload 100))"
                             " (mul (calldataload 132) (calldataload 164)) (div (calldataload 196) (calldataload 228)))))";
    CHECK(count_op(folded(text(30, "(store 256 0 0 1) " + wide)), Op::RETURN) == 1);
    CHECK(count_op(folded(text(40, "(store 256 0 0 1) " + wide)), Op::RETURN) == 2);
}

TEST_CASE("r12 folder: a loop left at the end of its body: each of the two that leave it with the values it leaves") {
    Fixture fx;
    // `if s >= 1: <lines> else: <the rest of the iteration>`, then `_11 = 512`:
    // the exit is a guard, the iteration at the loop's level (the printer's
    // breaks: both of the if's branches leave the loop)
    const auto text = [](int page, const std::string& last) {
        return "{(while 1 {(if (ge loop0 (calldataload 4)) {" + stores(0, 2) + "} {(if (calldataload (add 36 (mul 32 loop0)))"
               " {(continue loopid1 {(setvar loop0 (add 1 loop0))})} {}) " + stores(10, page) + "}) " + last +
               "} loopid1 {(setvar loop0 0) (setvar tmp1 7)}) (return (sized 32 tmp1))}";
    };
    const std::string set = "(setvar tmp1 512)";
    const Value w = find_line(folded(text(20, set)), Op::WHILE);
    REQUIRE(!w.nil());
    const Value end = last(w[1]);
    REQUIRE_MESSAGE((end.is(Op::IF, 3) && w[1].size() == 1), dump_trace(w));
    for (const u32 k : {1u, 2u}) CHECK_MESSAGE(last(end[k]) == V(set.c_str()), dump_trace(w));
    // (a few lines, or an end of many: as they are)
    CHECK(last(find_line(folded(text(4, set)), Op::WHILE)[1]) == V(set.c_str()));
    CHECK(last(find_line(folded(text(20, stores(40, 6) + set)), Op::WHILE)[1]) == V(set.c_str()));
}

TEST_CASE("r12 folder: a variable a continue leaves as it is counts for no line of an iteration's end") {
    Fixture fx;
    // (c00467's loop of 22 lines: the end of an iteration, `s = s + 1` and
    // `continue`, its bound set to itself)
    const auto text = [](const std::string& sets) {
        return "{(while (lt loop0 loop1) {(if (calldataload (add 4 (mul 32 loop0))) {" + stores(0, 20) +
               "} {}) (continue loopid1 {(setvar loop0 (add 1 loop0)) " + sets + "})} loopid1 {(setvar loop0 0) (setvar loop1 3)}) (stop)}";
    };
    const Value w = find_line(folded(text("(setvar loop1 loop1)")), Op::WHILE);
    REQUIRE(!w.nil());
    CHECK_MESSAGE((w[1][0].is(Op::IF, 3) && last(w[1][0][1]).is(Op::CONTINUE)), dump_trace(w));
    const Value x = find_line(folded(text("(setvar loop1 (add loop1 (storage 256 0 1)))")), Op::WHILE);
    CHECK_MESSAGE(!last(x[1][0][1]).is(Op::CONTINUE), dump_trace(x));
}

TEST_CASE("r12 folder: the checks nested one in the other that end in one failure are guards") {
    Fixture fx;
    // (a decoder's checks, the failure the same for all, the last one's other
    // way out a failure of its own: `if a: if b: if c: ...` before the first)
    const std::string message = "(revert (data (sized 4 147028384) (sized 32 32) (sized 32 52) (sized 32 0x68656c6c6f20776f726c642068656c6c6f20776f726c642068656c6c6f20776f)"
                                " (sized 32 0x68656c6c6f20776f726c642068656c6c6f20776f000000000000000000000000)))";
    const std::string raw = "(revert (mem (range 128 (calldataload 4))))";
    auto nest = [](int checks, const std::string& fail, int from = 4) {
        std::string s = "{(if (calldataload " + std::to_string(from + 500) + ") {(revert (data (sized 4 1313373041) (sized 32 17)))} {" + fail + "})}";
        for (int i = checks; i-- > 0;)
            s = "{(store 256 0 " + std::to_string(i) + " 1) (if (calldataload " + std::to_string(from + 32 * i) + ") " + s + " {" + fail + "})}";
        return s;
    };
    auto deep = [](Value t) {
        auto rec = [](auto&& self, Value l) -> u32 {
            u32 n = 0;
            for (Value x : l.args())
                if (x.is(Op::IF, 3)) n = std::max(n, 1 + std::max(self(self, x[1]), self(self, x[2])));
            return n;
        };
        return rec(rec, t);
    };
    auto count = [](Value t, const std::string& fail) {
        const Value f = V(fail.c_str());
        auto rec = [&](auto&& self, Value l) -> u32 {
            u32 n = l == f;
            if (l.is_expr() || l.is_list())
                for (Value x : l.args()) n += self(self, x);
            return n;
        };
        return rec(rec, t);
    };
    const Value u = folded(nest(5, message));
    CHECK_MESSAGE(deep(u) == 1, dump_trace(u));
    CHECK_MESSAGE(count(u, message) == 6, dump_trace(u));
    // two checks: as they were; a failure whose data is read from memory: once
    const Value v = folded(nest(2, message));
    CHECK_MESSAGE(count(v, message) == 1, dump_trace(v));
    const Value w = folded(nest(5, raw));
    CHECK_MESSAGE(count(w, raw) == 1, dump_trace(w));
    // both arms of an if end in the failure, one in such checks: each its own
    // (two checks in both: as they were)
    auto arms = [&](int checks) { return "{(if (calldataload 2000) " + nest(checks, message) + " " + nest(checks, message, 1004) + ")}"; };
    const Value x = folded(arms(4));
    CHECK_MESSAGE(deep(x) == 2, dump_trace(x));
    const Value y = folded(arms(2));
    CHECK_MESSAGE(count(y, message) == 1, dump_trace(y));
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
    // (the same line on two paths, which the folder writes once: the same on both)
    const std::string log = "(log1 (data (sized 32 (div (mul " + f1 + " " + f2 + ") 1000)) (sized 32 7)) 5)";
    u = named(set + " (if (calldataload 36) {" + log + " (stop)} {(store 256 0 3 4) " + log + " (stop)})}");
    const Value both = find_line(u, Op::IF);
    REQUIRE(!both.nil());
    CHECK_MESSAGE((!has_op(find_line(u, Op::LOG1), Op::MEM) && find_line(both[1], Op::LOG1) == find_line(both[2], Op::LOG1)), dump_trace(u));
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

TEST_CASE("r12 names: a word of the calldata named for a copy is that name in the values and the data after it") {
    Fixture fx;
    // (the bytes of the k-th struct of an array: their length, a chain of
    // offsets, read by the copy in its place, then in the head's offset and the
    // event's data)
    const std::string at = "(add 36 (calldataload 4) (calldataload (add 36 (calldataload 4) (mul 32 (mask_shl 3 0 0 (calldataload 100))))))";
    const std::string n = "(calldataload " + at + ")";
    const auto text = [&](const std::string& check) {
        return "{(setvar tmp3 (mem (range 64 32)))" + check + " (setmem (range (add 260 tmp3) " + n + ") (calldata_bytes (add 32 " + at + ") " + n +
               ")) (setmem (range (add 164 tmp3) 32) (sized 32 (add 224 (mask_shl 251 5 0 (add 31 " + n + ")))))"
               " (setmem (range (add 196 tmp3) 32) (sized 32 (mul 3 " + n + ")))"
               " (log1 (data (sized 32 " + n + ") (mem (range (add 164 tmp3) 64))) 7) (stop)}";
    };
    const auto times = [&](Value t) {
        auto rec = [w = V(n.c_str())](auto&& self, Value x) -> u32 {
            if (x == w) return 1;
            u32 k = 0;
            if (x.is_expr() || x.is_list())
                for (Value a : x.args()) k += self(self, a);
            return k;
        };
        return rec(rec, t);
    };
    // (the word named at its first read, the offset in its place named too:
    // written out nowhere)
    const Value u = simplify::name_values(V(text("").c_str()));
    CHECK_MESSAGE(times(u) == 0, dump_trace(u));
    // (arithmetic a check before it reads: as the check has it)
    const Value w = simplify::name_values(V(text(" (if (gt (mul 3 " + n + ") 0xffffffffffffffff) {(revert None)} {})").c_str()));
    CHECK_MESSAGE(times(w) == 2, dump_trace(w));
}

TEST_CASE("r12 names: how far one place is from another, read again and again, has a name") {
    Fixture fx;
    // (c00163's depositFor: the word `mem[_30] = _42 - _30 - 32` written, then
    // the copy of as many bytes and the event of them read that length)
    const std::string far = "(add -32 tmp42 (mul -1 tmp30))";
    const std::string set = "{(if (calldataload 100) {(setvar tmp30 (add 128 (mask_shl 251 5 0 (and 1023 (calldataload 4)))))}"
                            " {(setvar tmp30 (add 192 (mask_shl 251 5 0 (and 1023 (calldataload 4)))))})"
                            " (if (calldataload 36) {(setmem (range (add 32 tmp30) 32) (sized 32 7)) (setvar tmp42 (add 64 tmp30))}"
                            " {(setmem (range (add 32 tmp30) 64) (calldata_bytes 68 64)) (setvar tmp42 (add 96 tmp30))}) ";
    const auto minus = [](Value v) {
        auto rec = [](auto&& self, Value x) -> u32 {
            u32 n = x.is(Op::MUL, 2) && x[0] == Value::small(-1) && x[1].is_name();
            if (x.is_expr() || x.is_list())
                for (Value a : x.args()) n += self(self, a);
            return n;
        };
        return rec(rec, v);
    };
    const Value t = V((set + "(setmem (range tmp30 32) (sized 32 " + far + ")) (setmem (range (add 32 tmp42) " + far + ") (mem (range (add 32 tmp30) " +
                       far + "))) (log1 (mem (range (add 32 tmp42) " + far + ")) 7) (return (mem (range tmp30 32)))}")
                          .c_str());
    const Value u = simplify::name_values(t);
    CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
    CHECK_MESSAGE(minus(u) == 1, dump_trace(u));
    // (read once: as it is; two amounts: no places)
    const Value v = V((set + "(log1 (mem (range (add 32 tmp30) " + far + ")) 7) (stop)}").c_str());
    CHECK_MESSAGE(count_op(simplify::name_values(v), Op::SETVAR) == count_op(v, Op::SETVAR), dump_trace(simplify::name_values(v)));
    const Value w = V("{(setvar tmp5 (storage 256 0 1)) (setvar tmp6 (storage 256 0 2)) (store 256 0 1 0) (store 256 0 2 0)"
                      " (store 256 0 3 (add 9 tmp5 (mul -1 tmp6))) (store 256 0 4 (add 9 tmp5 (mul -1 tmp6))) (stop)}");
    CHECK_MESSAGE(count_op(simplify::name_values(w), Op::SETVAR) == 2, dump_trace(simplify::name_values(w)));
}

TEST_CASE("r12 vars: the length of an array that a data holds in front of its words keeps its name") {
    Fixture fx;
    // an array a call returned, handed on where it is: with the length's read in
    // the variable's place the length and the words were one read of return
    // data, `ext_call.return_data[x len 32 * ext_call.return_data[x] + 32]`, and
    // no array any more (c00774)
    const std::string at = "(calldataload 4)";
    const std::string line = "(return (data (sized 32 32) (sized 32 tmp7) (mem (range (add 320 " + at + ") (mul 32 tmp7)))))";
    const Value t = V(("{(setvar tmp7 (mem (range (add 288 " + at + ") 32))) (if (gt tmp7 0xffffffffffffffff) {(revert None)} {}) " + line + "}").c_str());
    const Value u = simplify::cleanup_vars(t);
    CHECK_MESSAGE(last(u) == V(line.c_str()), dump_trace(u));
    const Value a = last(simplify::postprocess_exps(u))[0];
    CHECK_MESSAGE(a == V(("(data (arr tmp7 (mem (range (add 320 " + at + ") (mul 32 tmp7)))))").c_str()), dump(a));
    // (not the length of what follows: the read in its place, as before)
    const std::string two = "(return (data (sized 32 32) (sized 32 tmp7) (mem (range (add 320 " + at + ") 64))))";
    const Value w = simplify::cleanup_vars(V(("{(setvar tmp7 (mem (range (add 288 " + at + ") 32))) " + two + "}").c_str()));
    CHECK_MESSAGE(!has_op(w, Op::SETVAR), dump_trace(w));
    // the length a read of 32 bytes of memory: the word it is
    const std::string n = "(mem (range 128 32))", bytes = "(mask_shl 251 5 0 (add 31 " + n + "))";
    const Value b = simplify::postprocess_exps(V(("{(return (data (sized 32 32) " + n + " (mem (range 512 " + bytes + "))))}").c_str()));
    CHECK_MESSAGE(last(b)[0] == V(("(data (arr " + n + " (mem (range 512 " + bytes + "))))").c_str()), dump_trace(b));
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

    // a word put together from fields of others, a key many lines read: one
    // variable, its stores one line each - few lines read it, written out
    const auto key = [](int lines) {
        std::string k = "{(setvar tmp1 (sha3 (sized 32 (calldataload 36)))) (setvar tmp2 (or (mask_shl 32 224 0 tmp1) (mask_shl 8 0 128 (calldataload 4))"
                        " (mask_shl 128 0 0 tmp1)))";
        for (int i = 0; i < lines; ++i) k += " (store 256 0 " + std::to_string(i) + " tmp2)";
        return k + " (stop)}";
    };
    u = vars(key(9));
    CHECK_MESSAGE(u[u.size() - 2] == V("(store 256 0 8 tmp2)"), dump_trace(u));
    u = vars(key(2));
    CHECK_MESSAGE(!names(u, V("tmp2")), dump_trace(u));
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

TEST_CASE("r12 names: the copy inside an encoding reads its buffer by a name") {
    Fixture fx;
    // (an array of n bytes encoded twice, one encoding in the other: four
    // roundings of n in the line, the sum `tmp1 + ceil32(n)` in both places,
    // once with another ceil32(n))
    const std::string n = "(mask_shl 251 5 0 (add 31 (calldataload 36)))", twice = "(mask_shl 251 5 1 (add 31 (calldataload 36)))";
    auto copy = [&](const std::string& to) {
        return "{(if (calldataload 68) {(setvar tmp1 (and 1023 (calldataload 4)))} {(setvar tmp1 96)}) (store 256 0 1 tmp1) (setmem (range (add 1344 tmp1 " + to + ") (add 416 " + n +
               ")) (mem (range (add 480 tmp1 " + n + ") (add 416 " + n + "))))"
               " (log1 (mem (range (add 1344 tmp1 " + to + ") (add 416 " + n + "))) 5) (stop)}";
    };
    auto roundings = [](Value v) { return count_op(v, Op::MASK_SHL); };
    const Value u = named(copy(twice));
    const Value set = find_line(u, Op::SETMEM);
    REQUIRE(set.is(Op::SETMEM, 2));
    CHECK_MESSAGE(roundings(set) == 3, dump_trace(u));
    // (three roundings: the line as it is)
    const Value v = named(copy(""));
    CHECK_MESSAGE(roundings(find_line(v, Op::SETMEM)) == 3, dump_trace(v));
    CHECK_MESSAGE(count_op(v, Op::SETVAR) == 2, dump_trace(v));
}

TEST_CASE("r12 names: a word of calldata a long line reads twice in its places has a name") {
    Fixture fx;
    // (an array's length at a place the calldata gives, in both places of a
    // copy and in its length, in a line of more than 240 characters)
    const std::string n = "(calldataload (add 4 tmp1 (calldataload (add 100 tmp1))))";
    auto copy = [&](const std::string& more) {
        return "{(if (calldataload 900) {(setvar tmp1 (and 1023 (calldataload 4)))} {(setvar tmp1 96)}) (store 256 0 1 tmp1)"
               " (setmem (range (add 1344 tmp1 " + n + more + ") " + n + ") (mem (range (add 480 " + n + more + ") " + n + ")))"
               " (log1 (mem (range (add 1344 tmp1 " + n + more + ") " + n + ")) 5) (stop)}";
    };
    std::string wide;
    for (int i = 1; i < 9; ++i) wide += " (mul " + std::to_string(3 + 2 * i) + "1234567 (calldataload " + std::to_string(4 + 32 * i) + "))";
    const Value u = named(copy(wide));
    CHECK_MESSAGE(!has_op(find_line(u, Op::SETMEM)[0][1], Op::CALLDATALOAD), dump_trace(u));
    // (a short line: as it is)
    const Value v = named(copy(""));
    CHECK_MESSAGE(has_op(find_line(v, Op::SETMEM)[0][1], Op::CALLDATALOAD), dump_trace(v));
}

TEST_CASE("r12 names: a word a variable holds is found where the sum in its place has a name of its own") {
    Fixture fx;
    // (the length of an array past two others, `_1 = mem[_9 + 384]`, _9 the long
    // sum, and read again at the sum written out: one name for it, not two)
    const auto rounded = [](const char* v) { return std::string("(mask_shl 251 5 0 (add 31 ") + v + "))"; };
    const auto at = [&](int k) {
        return "(add " + std::to_string(k) + " tmp4 " + rounded("tmp2") + " " + rounded("tmp3") + ")";
    };
    const std::string word = "(mem (range " + at(384) + " 32))";
    const Value u = named("{(setvar tmp2 (and 255 (calldataload 36))) (setvar tmp3 (and 255 (calldataload 68))) (setvar tmp4 (and 255 (calldataload 100)))"
                          " (setmem (range " + at(384) + " 256) (calldata_bytes 132 256))"
                          " (if (lt 4096 " + at(415) + ") {(revert None)} {}) (setvar tmp1 " + word + ")"
                          " (if (lt 64 tmp1) {(revert None)} {})"
                          " (log1 (mem (range " + at(416) + " " + word + ")) 7) (log1 (mem (range " + at(448) + " " + word + ")) 8)"
                          " (return (sized 32 tmp1))}");
    u32 names = 0;
    std::vector<Value> todo{u};
    while (!todo.empty()) {
        const Value v = todo.back();
        todo.pop_back();
        names += v.is(Op::SETVAR, 2) && v[1].is(Op::MEM, 1);
        if (v.is_list() || v.is_expr())
            for (Value x : v.args()) todo.push_back(x);
    }
    CHECK_MESSAGE(names == 1, dump_trace(u));
}

TEST_CASE("r12 names: a word read once, for its absolute value, is no name") {
    Fixture fx;
    const std::string word = "(mem (range (add 96 (mask_shl 251 5 0 (and 1023 (calldataload 4)))) 32))";
    const std::string abs = "(xor (sar 255 " + word + ") (add " + word + " (sar 255 " + word + ")))";
    const Value u = named("{(store 256 0 1 (add (calldataload 36) " + abs + ")) (return (sized 32 1))}");
    CHECK_MESSAGE(count_op(u, Op::SETVAR) == 0, dump_trace(u));
    // (two of them: a name)
    const Value w = named("{(store 256 0 1 (add (calldataload 36) " + abs + ")) (store 256 0 2 " + abs + ") (return (sized 32 1))}");
    CHECK_MESSAGE(count_op(w, Op::SETVAR) == 1, dump_trace(w));
}

TEST_CASE("r12 names: a word of a packed array of storage that keys a mapping has a name") {
    Fixture fx;
    // validators[i] of a uint64[] at 7, a half of it written for the hash with
    // the mapping's slot, two words of the element read: the half once
    const std::string i = "(and 1023 (calldataload 4))";
    const std::string key = "(mask_shl 32 32 -32 (div (storage 256 0 (add (mask_shl 254 2 -2 " + i +
                            ") (sha3 (sized 32 7)))) (exp 256 (mask_shl 2 0 3 " + i + "))))";
    const std::string slot = "(sha3 (sized 32 0x59e9c54cf92ba46cc39c6b4acd51d5116e9d49fabee6193530ea918b54be94a) (sized 32 " + key +
                             ") (sized 32 5))";
    const auto count = [](Value v, Value part) {
        const auto rec = [&](const auto& self, Value x) -> u32 {
            if (x == part) return 1;
            u32 n = 0;
            if (x.is_expr() || x.is_list())
                for (Value a : x.args()) n += self(self, a);
            return n;
        };
        return rec(rec, v);
    };
    const auto named = [](const std::string& text) {
        const Value t = V(text.c_str()), u = simplify::name_values(t);
        CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
        return u;
    };
    const std::string back = " (return (mem (range 128 160)))}";
    const Value u = named("{(setmem (range 160 32) (sized 32 " + key + ")) (setmem (range 224 32) (sized 32 (storage 128 128 (add 1 " + slot +
                          ")))) (setmem (range 256 32) (sized 32 (storage 256 0 " + slot + ")))" + back);
    CHECK_MESSAGE(count(u, V(key.c_str())) == 1, dump_trace(u));
    // (read once: as it is)
    const Value w = named("{(setmem (range 224 32) (sized 32 (storage 256 0 " + slot + ")))" + back);
    CHECK_MESSAGE(count(w, V(slot.c_str())) == 1, dump_trace(w));
}

TEST_CASE("r12 names: the words of the storage a slot is made of, where a variable holds the slot") {
    // `Subtraction storage s = subtractions[action.service][action.id];`, the
    // action written over before s is read: its two words have a name each, the
    // slot is what the mapping's hash says again (simplify/slot_keys.cpp).
    Fixture fx;
    const auto named = [](const std::string& text) {
        const Value t = V(text.c_str()), u = simplify::name_slot_keys(t);
        CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
        return u;
    };
    const std::string over = " (store 256 0 6 (calldataload 36))", read = " (return (sized 32 (storage 256 0 (add 1 tmp1))))}";
    CHECK(named("{(setvar tmp1 (sha3 (sized 32 (storage 160 0 6)) (sized 32 4)))" + over + read) ==
          V(("{(setvar tmp2 (storage 160 0 6)) (setvar tmp1 (sha3 (sized 32 tmp2) (sized 32 4)))" + over + read).c_str()));
    // (a mapping of mappings, its place counted from the outer one's)
    CHECK(named("{(setvar tmp1 (sha3 (sized 32 (storage 256 0 7)) (sized 32 (add 2 (sha3 (sized 32 (storage 160 0 6)) (sized 32 4))))))" + over + read) ==
          V(("{(setvar tmp2 (storage 256 0 7)) (setvar tmp3 (storage 160 0 6))"
             " (setvar tmp1 (sha3 (sized 32 tmp2) (sized 32 (add 2 (sha3 (sized 32 tmp3) (sized 32 4))))))" + over + read).c_str()));
    // a hash that is a key, of more than a key and a slot: the transaction's,
    // its nonce written over - `approvedHashes[owner][_1]`
    const std::string key = "{(setvar tmp1 (sha3 (sized 32 0x1901) (sized 32 (calldataload 4)) (sized 32 (storage 256 0 6))))" + over +
                            " (return (sized 32 (storage 256 0 (sha3 (sized 32 tmp1) (sized 32 (sha3 (sized 32 (calldataload 68)) (sized 32 8)))))))}";
    CHECK(named(key) == V(key.c_str()));
    // - within another, that is no slot's
    const std::string in_key = "{(setvar tmp1 (sha3 (sized 32 (storage 256 0 6)) (sized 32 (calldataload 4))))" + over +
                               " (return (sized 32 (storage 256 0 (sha3 (sized 32 (sha3 (sized 2 0x1901) (sized 32 5) (sized 32 tmp1))) (sized 32 8)))))}";
    CHECK(named(in_key) == V(in_key.c_str()));
    // (set in two places: no one slot)
    const std::string twice = "{(if (calldataload 4) {(setvar tmp1 (sha3 (sized 32 (storage 160 0 6)) (sized 32 4)))} {(setvar tmp1 9)})" + over + read;
    CHECK(named(twice) == V(twice.c_str()));
}

TEST_CASE("r12 names: the assignments both arms of an if end with, once after it") {
    Fixture fx;
    auto shared = [](const char* text, bool raw = false) {
        const Value t = V(text), u = simplify::share_ends(t, raw);
        CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
        return u;
    };
    // (the pointer past the join, the same in both arms once their words are
    // known; a line of the one arm between the two that has nothing of them)
    CHECK(shared("{(setvar tmp9 (calldataload 100)) (if (calldataload 4) {(setvar tmp1 5) (setvar tmp2 (add 32 tmp9)) (setvar tmp3 (add 64 tmp9))}"
                 " {(setvar tmp2 (add 32 tmp9)) (setvar tmp1 6) (setvar tmp3 (add 64 tmp9))}) (return (sized 32 (add tmp1 tmp2 (mul 3 tmp3))))}") ==
          V("{(setvar tmp9 (calldataload 100)) (if (calldataload 4) {(setvar tmp1 5)} {(setvar tmp1 6)})"
            " (setvar tmp2 (add 32 tmp9)) (setvar tmp3 (add 64 tmp9)) (return (sized 32 (add tmp1 tmp2 (mul 3 tmp3))))}"));
    // (nothing else in the arms: no if; the outer one's arms then end alike)
    CHECK(shared("{(if (calldataload 4) {(if (calldataload 36) {(setvar tmp1 7)} {(setvar tmp1 7)})} {(setmem (range 0 32) (sized 32 1)) (setvar tmp1 7)})"
                 " (return (sized 32 (add tmp1 (mem (range 0 32)))))}") ==
          V("{(if (calldataload 4) {} {(setmem (range 0 32) (sized 32 1))}) (setvar tmp1 7) (return (sized 32 (add tmp1 (mem (range 0 32)))))}"));
    // (in either order where neither reads the other)
    CHECK(shared("{(if (calldataload 4) {(setvar tmp1 7) (setvar tmp2 8) (setvar tmp3 1)} {(setvar tmp2 8) (setvar tmp1 7) (setvar tmp3 2)})"
                 " (return (sized 32 (add tmp1 (mul 2 tmp2) (mul 16 tmp3))))}") ==
          V("{(if (calldataload 4) {(setvar tmp3 1)} {(setvar tmp3 2)}) (setvar tmp1 7) (setvar tmp2 8)"
            " (return (sized 32 (add tmp1 (mul 2 tmp2) (mul 16 tmp3))))}"));
    // (behind the arm's last check: every path past the arm runs them)
    CHECK(shared("{(if (calldataload 4) {(setvar tmp3 1) (if (calldataload 36) {(revert (sized 32 9))} {(setmem (range 0 32) (sized 32 1)) (setvar tmp1 7)})}"
                 " {(if (calldataload 68) {(if (calldataload 100) {(setvar tmp3 2) (setvar tmp1 7)} {(revert (sized 32 8))})} {(revert (sized 32 7))})})"
                 " (return (sized 32 (add tmp1 (mul 16 tmp3))))}") ==
          V("{(if (calldataload 4) {(setvar tmp3 1) (if (calldataload 36) {(revert (sized 32 9))} {(setmem (range 0 32) (sized 32 1))})}"
            " {(if (calldataload 68) {(if (calldataload 100) {(setvar tmp3 2)} {(revert (sized 32 8))})} {(revert (sized 32 7))})}) (setvar tmp1 7)"
            " (return (sized 32 (add tmp1 (mul 16 tmp3))))}"));
    // Not one that reads what an arm sets after it, or that another reads
    for (const char* t :
         {"{(setvar tmp1 3) (if (calldataload 4) {(setvar tmp2 (add 1 tmp1)) (setvar tmp1 7)} {(setvar tmp2 (add 1 tmp1)) (setvar tmp1 8)})"
          " (return (sized 32 (add tmp1 (mul 16 tmp2))))}",
          "{(setvar tmp2 3) (if (calldataload 4) {(setvar tmp2 9) (setvar tmp1 (add 1 tmp2))} {(setvar tmp2 9) (setvar tmp1 (add 2 tmp2))})"
          " (return (sized 32 (add tmp1 (mul 16 tmp2))))}",
          "{(if (calldataload 4) {(setvar tmp1 7) (setvar tmp1 8)} {(setvar tmp1 7) (setvar tmp1 9)}) (return (sized 32 tmp1))}",
          "{(if (calldataload 4) {(setvar tmp1 7)} {(setvar tmp1 7) (setmem (range 0 32) (sized 32 tmp1))}) (return (sized 32 (add tmp1 (mem (range 0 32)))))}",
          "{(setvar tmp1 1) (if (calldataload 4) {(setvar tmp1 7) (return (sized 32 5))} {(setvar tmp1 7)}) (return (sized 32 tmp1))}",
          // (an if both branches of which go on after it: not on every path)
          "{(setvar tmp1 1) (if (calldataload 4) {(if (calldataload 36) {(setvar tmp1 7)} {})} {(setvar tmp1 7)}) (return (sized 32 tmp1))}"})
        CHECK(shared(t) == V(t));
    // (two that swap: in one arm's order they would read each other)
    {
        const char* t = "{(setvar tmp1 3) (setvar tmp2 4) (if (calldataload 4) {(setvar tmp1 (add 1 tmp2)) (setvar tmp2 (add 1 tmp1))}"
                        " {(setvar tmp2 (add 1 tmp1)) (setvar tmp1 (add 1 tmp2))}) (return (sized 32 (add tmp1 (mul 16 tmp2))))}";
        CHECK(shared(t) == V(t));
    }
    // (memory: at the end only - an arm's state may know the word until then)
    {
        const char* t = "{(if (calldataload 4) {(setmem (range 0 32) (sized 32 1)) (setvar tmp1 (mem (range 64 32)))} {(setvar tmp1 (mem (range 64 32)))})"
                        " (return (sized 32 (add tmp1 (mem (range 0 32)))))}";
        CHECK(shared(t) == V(t));
        CHECK(shared(t, true) == V("{(if (calldataload 4) {(setmem (range 0 32) (sized 32 1))} {}) (setvar tmp1 (mem (range 64 32)))"
                                   " (return (sized 32 (add tmp1 (mem (range 0 32)))))}"));
    }
    // (a product each arm checks on its way there: check and product are one
    // operation of the arm, `_1 = SafeMath.mul(334000, x) / 100` - not the one of
    // another product, nor a sum's)
    {
        const std::string x = "(calldataload 68)", y = "(calldataload 100)", p = "(mul 334000 " + x + ")";
        const auto arm = [&](const std::string& n, const std::string& of) {
            return "(if (eq " + of + " (div (mul 334000 " + of + ") 334000)) {(setvar tmp2 " + n + ") (setvar tmp1 (div " + p + " 100))} {(revert (sized 32 17))})";
        };
        const auto text = [&](const std::string& of) {
            return "{(if (calldataload 4) {" + arm("18", of) + "} {" + arm("6", of) + "}) (return (data (sized 32 tmp1) (sized 32 tmp2)))}";
        };
        CHECK(shared(text(x).c_str()) == V(text(x).c_str()));
        CHECK(shared(text(y).c_str())[1] == V(("(setvar tmp1 (div " + p + " 100))").c_str()));
    }
    // One the check right before the if reads the operands of goes before it:
    // `if not n: revert`, then `_1 = 1000 / n` - beside its check
    const std::string check = "(if (iszero (calldataload 4)) {(revert None)} {}) ";
    const auto arms = [](const std::string& a, const std::string& b) { return "(if (calldataload 36) {" + a + "} {" + b + "})"; };
    const std::string div = "(setvar tmp1 (div 1000 (calldataload 4)))", back = " (return (data (sized 32 tmp1) (sized 32 tmp2)))}";
    CHECK(shared(("{" + check + arms("(setvar tmp2 1) " + div, "(setvar tmp2 2) " + div) + back).c_str()) ==
          V(("{" + check + div + " " + arms("(setvar tmp2 1)", "(setvar tmp2 2)") + back).c_str()));
    // - not where an arm reads the variable before it, changes what it reads,
    // or another of them, set after the if, is read by it
    const std::string old = "{(setvar tmp1 3) " + check;
    CHECK(shared((old + arms("(setvar tmp2 tmp1) " + div, "(setvar tmp2 2) " + div) + back).c_str()) ==
          V((old + arms("(setvar tmp2 tmp1)", "(setvar tmp2 2)") + " " + div + back).c_str()));
    const std::string slot = "(setvar tmp1 (div (storage 256 0 7) (calldataload 4)))";
    CHECK(shared(("{" + check + arms("(store 256 0 7 5) " + slot, slot) + " (return (sized 32 tmp1))}").c_str()) ==
          V(("{" + check + arms("(store 256 0 7 5)", "") + " " + slot + " (return (sized 32 tmp1))}").c_str()));
    const std::string both = "(setvar tmp2 (calldataload 68)) (setvar tmp1 (add tmp2 (div 1000 (calldataload 4))))";
    CHECK(shared(("{" + check + arms("(setvar tmp3 1) " + both, "(setvar tmp3 2) " + both) +
                  " (return (data (sized 32 tmp1) (sized 32 tmp2) (sized 32 tmp3)))}").c_str()) ==
          V(("{" + check + arms("(setvar tmp3 1)", "(setvar tmp3 2)") + " " + both +
             " (return (data (sized 32 tmp1) (sized 32 tmp2) (sized 32 tmp3)))}").c_str()));
}

TEST_CASE("r12 vars: a hash of the storage two variables hold is one variable's") {
    Fixture fx;
    // (the hash with the nonce, written in memory and kept: past `nonce++`
    // the word's variable and the code's compare equal)
    const std::string h = "(sha3 (sized 32 7) (sized 32 (storage 256 0 5)))";
    const Value t = V(("{(setvar tmp1 " + h + ") (setmem (range 128 32) (sized 32 " + h + ")) (setvar tmp2 " + h +
                       ") (store 256 0 5 (add 1 (storage 256 0 5))) (if (eq (sha3 (sized 32 tmp1)) (sha3 (sized 32 tmp2)))"
                       " {(return (sized 32 1))} {(revert None)})}").c_str());
    const Value u = simplify::simplify_exps(simplify::cleanup_vars(t));
    CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
    CHECK_MESSAGE(!has_op(u, Op::EQ), dump_trace(u));
    // (stored between the two: two hashes)
    const Value v = V(("{(setvar tmp1 " + h + ") (store 256 0 5 (add 1 (storage 256 0 5))) (setvar tmp2 " + h +
                       ") (store 256 0 5 (add 1 (storage 256 0 5))) (return (data (sized 32 tmp1) (sized 32 tmp2)))}").c_str());
    const Value w = simplify::simplify_exps(simplify::cleanup_vars(v));
    CHECK_MESSAGE(same_runs(v, w), dump_trace(w));
    CHECK_MESSAGE(count_op(w, Op::SETVAR) == 2, dump_trace(w));
}

TEST_CASE("r12 names: a variable every assignment sets to one number is the number") {
    Fixture fx;
    const auto constants = [](const char* text) {
        const Value t = V(text), u = simplify::constant_names(t);
        CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
        return u;
    };
    // (the count of a list of one, read again at each iteration: 1 each time)
    const Value u = constants("{(setvar tmp1 1) (setvar tmp2 7) (while (lt loop0 tmp1) {(log1 (sized 32 (add loop0 tmp2)) 5) (setvar tmp1 1) (setvar tmp2 (add 1 tmp2))"
                              " (continue loopid1 {(setvar loop0 (add 1 loop0))})} loopid1 {(setvar loop0 0)}) (return (sized 32 (add tmp1 tmp2)))}");
    CHECK_MESSAGE(!names(u, V("tmp1")), dump_trace(u));
    CHECK_MESSAGE(count_op(u, Op::SETVAR) == 4, dump_trace(u));
    // (a loop's own variable of one value; two numbers; set otherwise too)
    for (const char* t :
         {"{(while (lt loop0 (calldataload 4)) {(log1 (sized 32 loop0) 5) (return (sized 32 1))} loopid1 {(setvar loop0 0)}) (return (sized 32 loop0))}",
          "{(if (calldataload 4) {(setvar tmp1 1)} {(setvar tmp1 2)}) (return (sized 32 tmp1))}"})
        CHECK(constants(t) == V(t));
}

TEST_CASE("r12 pointers: a pointer both arms set to one sum is that sum past them") {
    Fixture fx;
    // (tmp1's word at the end of both arms the same: the word written through
    // the variable is the one read at the sum)
    const char* t = "{(setvar tmp0 (add 160 (mask_shl 251 5 0 (add 31 (and 255 (calldataload 36))))))"
                    " (if (calldataload 4) {(setmem (range tmp0 32) (sized 32 1)) (setvar tmp1 (add 32 tmp0 (mul 32 (and 15 (calldataload 68)))))}"
                    " {(setmem (range tmp0 32) (sized 32 2)) (setvar tmp1 (add 32 tmp0 (mul 32 (and 15 (calldataload 68)))))})"
                    " (setmem (range tmp1 32) (sized 32 (calldataload 100)))"
                    " (return (mem (range (add 32 tmp0 (mul 32 (and 15 (calldataload 68)))) 32)))}";
    const Value u = simplify::simplify_trace(V(t));
    CHECK_MESSAGE(same_runs(V(t), u), dump_trace(u));
    CHECK_MESSAGE(!has_op(last(u), Op::MEM), dump_trace(u));
}

TEST_CASE("r12 conds: the failure several checks share is each one's where each made its message in a buffer of its own") {
    Fixture fx;
    // (three checks one after the other, each with a message at a place of its
    // own, the lines that end them all once: a name for the place)
    auto text = [](const std::string& ending) {
        auto fail = [](const char* at, const char* word) {
            return std::string("{(setmem (range (add 68 ") + at + ") 32) (sized 32 " + word + ")) (setvar tmp1 " + at + ")}";
        };
        return "{(if (calldataload 4) " + fail("128", "7") + " {(if (calldataload 36) " + fail("256", "8") + " " + fail("384", "9") + ")})"
               " (setmem (range (add 4 tmp1) 32) (sized 32 32)) (setmem (range (add 36 tmp1) 32) (sized 32 2)) " + ending + "}";
    };
    const std::string fails = "(revert (mem (range (add 4 tmp1) 96)))";
    // (an if at each pass: the rounds')
    const Value t = V(text(fails).c_str()), u = simplify::cleanup_conds(simplify::cleanup_conds(t));
    CHECK_MESSAGE(same_runs(t, u), dump_trace(u));
    CHECK_MESSAGE(count_op(u, Op::REVERT) == 3, dump_trace(u));
    CHECK_MESSAGE(u.size() == 1, dump_trace(u));
    // (each reads its own message then)
    const Value v = mems(dump(simplify::cleanup_vars(u)).c_str());
    CHECK_MESSAGE(!has_op(v, Op::MEM), dump_trace(v));
    // Not an end that goes on for one of the paths, nor one whose data is at no
    // such place
    const Value w = V(text("(if (calldataload 68) {(stop)} {}) " + fails).c_str());
    CHECK(count_op(simplify::cleanup_conds(w), Op::REVERT) == 1);
    const Value x = V(text("(revert (mem (range 512 96)))").c_str());
    CHECK(count_op(simplify::cleanup_conds(x), Op::REVERT) == 1);
    // ... nor where no path wrote at its place: each copy would be as raw
    // (ERC-1155's `transfer to non ERC1155Receiver implementer`, the bytes past
    // the message what the memory held)
    const Value y = V("{(if (calldataload 4) {(setvar tmp1 (add 384 (calldataload 36)))} {(if (calldataload 68)"
                      " {(setvar tmp1 (add 416 (calldataload 36)))} {(setvar tmp1 (add 384 (calldataload 36)))})})"
                      " (revert (data (sized 32 7) (mem (range (add 120 tmp1) 12))))}");
    CHECK(count_op(simplify::cleanup_conds(y), Op::REVERT) == 1);
    // (one place, each path's message there and how long it is: aragon's
    // FINANCE_EXECUTE_PAYMENT_TIME and .._NUM)
    const auto lengths = [](const char* other) {
        return std::string("{(setvar tmp2 (add 256 (mask_shl 3 0 5 (calldataload 36)))) (if (calldataload 4)"
                           " {(setmem (range (add 260 tmp2) 32) (sized 32 0x6f6e650000000000000000000000000000000000000000000000000000000000)) (setvar tmp1 3)} {") +
               other + " (setvar tmp1 5)}) (revert (data (sized 32 tmp1) (mem (range (add 260 tmp2) tmp1))))}";
    };
    const Value z = whole(lengths("(setmem (range (add 260 tmp2) 32) (sized 32 0x7468726565000000000000000000000000000000000000000000000000000000))").c_str());
    CHECK_MESSAGE(count_op(z, Op::REVERT) == 2, dump_trace(z));
    CHECK_MESSAGE(!has_op(z, Op::MEM), dump_trace(z));
    // (one of them wrote none: the data stays one)
    CHECK(count_op(simplify::cleanup_conds(V(lengths("").c_str())), Op::REVERT) == 1);
}

TEST_CASE("r12 names: the bytes of a word of memory that several lines read have one name") {
    Fixture fx;
    // (two addresses kept in an array, put in order: `mem[332 len 20]` in the
    // test and in both arms)
    const char* t = "{(setmem (range 320 32) (sized 32 (calldataload 4))) (setmem (range 352 32) (sized 32 (calldataload 36)))"
                    " (if (ge (mem (range 332 20)) (mem (range 364 20)))"
                    " {(setvar tmp1 (mem (range 364 20))) (setvar tmp2 (mem (range 332 20)))}"
                    " {(setvar tmp1 (mem (range 332 20))) (setvar tmp2 (mem (range 364 20)))})"
                    " (store 256 0 1 tmp1) (store 256 0 2 tmp2) (store 256 0 3 (mem (range 324 4))) (stop)}";
    const Value u = simplify::name_values(V(t));
    CHECK_MESSAGE(same_runs(V(t), u), dump_trace(u));
    // (read once: where it is)
    CHECK_MESSAGE(count_op(u, Op::MEM) == 3, dump_trace(u));
}

TEST_CASE("r12 names: a variable set to a word another one holds is that one") {
    Fixture fx;
    // (a length read once more past writes that miss it: the first read's name,
    // the trace's variable set to it)
    const auto text = [](const char* write) {
        return std::string("{(setvar tmp1 (add 256 (mask_shl 3 0 5 (calldataload 4)))) (setmem (range tmp1 32) (sized 32 (calldataload 36)))"
                           " (if (gt (mem (range tmp1 32)) 64) {(revert None)} {}) (store 256 0 1 (mem (range tmp1 32))) ") +
               write + " (setvar tmp2 (mem (range tmp1 32))) (store 256 0 2 (mul 3 tmp2)) (store 256 0 3 (add 7 (mem (range tmp1 32))))"
                       " (store 256 0 4 tmp2) (stop)}";
    };
    const auto named = [&](const char* write) {
        const std::string t = text(write);
        const Value u = simplify::simplify_trace(V(t.c_str())), n = simplify::name_values(V(t.c_str()));
        CHECK_MESSAGE(same_runs(V(t.c_str()), u), dump_trace(u));
        CHECK_MESSAGE(same_runs(V(t.c_str()), n), dump_trace(n));
        return n;
    };
    CHECK_MESSAGE(count_op(named("(setmem (range (add 32 tmp1) 32) (sized 32 5))"), Op::MEM) == 1, "one read, one name");
    // (a write that may be of the word: another value)
    const Value n = named("(setmem (range (calldataload 68) 32) (sized 32 5))");
    CHECK_MESSAGE(count_op(n, Op::MEM) == 2, dump_trace(n));
}

TEST_CASE("r12 names: the words of the storage hashed into a slot a variable holds are variables of their own") {
    Fixture fx;
    // (a pointer to `m[a.service].field`, the struct a of k written after it is
    // taken: the slot of its key, not `stor[_1]`)
    const auto text = [](const char* then) {
        const std::string a = "(sha3 (sized 32 (calldataload 4)) (sized 32 6))";
        return "{(setvar tmp1 (add 1 (sha3 (sized 32 (storage 256 0 " + a + ")) (sized 32 4)))) " + then + " (stop)}";
    };
    const auto held = [](Value v) {
        std::vector<Value> out, todo{v};
        while (!todo.empty()) {
            const Value x = todo.back();
            todo.pop_back();
            if (!(x.is_expr() || x.is_list())) continue;
            if (x.is(Op::SETVAR, 2)) out.push_back(x[1]);
            for (Value y : x.args()) todo.push_back(y);
        }
        return out;
    };
    const Value u = whole(text("(store 256 0 (sha3 (sized 32 (calldataload 4)) (sized 32 6)) 7) (store 256 0 tmp1 9)"
                               " (store 256 0 (add 1 tmp1) (storage 256 0 tmp1))")
                              .c_str());
    CHECK_MESSAGE(held(u).size() == 1, dump_trace(u));
    CHECK_MESSAGE(held(u)[0].is(Op::STORAGE, 3), dump_trace(u));
    // (nothing written before it is read: the slot there, no variable)
    const Value w = whole(text("(log1 (sized 32 (storage 256 0 tmp1)) 6) (store 256 0 (add 1 tmp1) 9)").c_str());
    CHECK_MESSAGE(held(w).empty(), dump_trace(w));
}
