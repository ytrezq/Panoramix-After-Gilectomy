// Round 12, T20: loops tested at their head in the source - the exit's values
// renamed in an order that sets them all at once (whiles.cpp at_once), a test
// held in a flag back at the head (flags.cpp), one made for the next iteration
// at the end of each (turned.cpp).
#include "r12_loops_support.hpp"

using namespace r12;

namespace {

Value made_whiles(Value t) {
    std::vector<LoopInfo> loops;
    return loops::make_whiles(t, loops);
}
bool while_true(Value v) {
    if (!(v.is_expr() || v.is_list())) return false;
    if (v.is(Op::WHILE) && v[0].is(Op::BOOL, 1) && v[0][0] == Value::small(1)) return true;
    for (Value a : v.children())
        if (while_true(a)) return true;
    return false;
}

}  // namespace

TEST_CASE("r12 heads: the exit's values, a break's reading each other's: the loop's own variables (c00001)") {
    Fixture f;
    // while now > w: ... (w, v, s of the next iteration; a break gives them too)
    auto text = [](const std::string& brk) {
        return "{(label loopid1 {(setvar loop0 2) (setvar loop1 (calldataload 68)) (setvar loop2 0)}) (if (le (calldataload 4) loop0) {(setvar tmp1 loop0) "
               "(setvar tmp2 loop1) (setvar tmp3 loop2)} {(store 256 0 loop0 loop2) (if (eq (add loop0 (calldataload 36)) 9) {" + brk +
               "} {(goto loopid1 {(setvar loop0 (add 1 loop0)) (setvar loop1 (add loop1 loop0)) (setvar loop2 (add loop1 loop2))})})}) (return (data (sized 32 "
               "tmp1) (sized 32 tmp2) (sized 32 tmp3)))}";
    };
    const Value u = passed(text("(setvar tmp1 100) (setvar tmp2 (add loop1 (mul loop2 loop0))) (setvar tmp3 loop0)"), made_whiles);
    CHECK(!while_true(u));
    // a swap: no order sets both at once
    CHECK(while_true(passed(text("(setvar tmp1 loop1) (setvar tmp2 loop0) (setvar tmp3 loop2)"), made_whiles)));
}

TEST_CASE("r12 heads: a test held in a flag, of the values the loop goes on with, at its head (c00001, c00024)") {
    Fixture f;
    auto flags = [](const std::string& t) { return passed(t, loops::flag_tests); };
    // a chain of halves walked while the key at each is below d: s and stor[s] < d
    auto walk = [](const std::string& first, const std::string& next, const std::string& more = "") {
        return "{(setvar tmp5 0) " + first + " (while tmp1 {(store 256 0 (add 100 loop1) loop0) " + next +
               " (continue loopid1 {(setvar loop0 (mask_shl 255 1 -1 loop0)) (setvar loop1 (add 1 loop1))})} loopid1 {(setvar loop0 (calldataload 36)) "
               "(setvar loop1 0)}) " + more + "(return (data (sized 32 loop0) (sized 32 loop1)))}";
    };
    const std::string n = "(mask_shl 255 1 -1 loop0)";
    const std::string first = "(if (calldataload 36) {(setvar tmp1 (gt (calldataload 4) (storage 256 0 (calldataload 36))))} {(setvar tmp1 0)})",
                      next = "(if " + n + " {(setvar tmp1 (gt (calldataload 4) (storage 256 0 " + n + ")))} {(setvar tmp1 0)})";
    const Value u = flags(walk(first, next));
    CHECK(!u[1].is(Op::IF));
    CHECK(dump_trace(u).find("tmp1") == std::string::npos);
    // another test at the end of an iteration; the flag read after the loop: as it is
    auto as_it_is = [&](const std::string& t) { CHECK(dump_trace(flags(t)).find("(while tmp1") != std::string::npos); };
    as_it_is(walk(first, "(if " + n + " {(setvar tmp1 (ge (calldataload 4) (storage 256 0 " + n + ")))} {(setvar tmp1 0)})"));
    as_it_is(walk(first, next, "(setmem (range 0 32) tmp1) "));
    // the first test another one
    as_it_is(walk("(setvar tmp1 (gt (calldataload 36) 3))", next));
    // what the test reads written after it: the store of an iteration comes before
    // its test, not between them
    {
        std::string t = walk(first, next);
        const std::string st = "(store 256 0 (add 100 loop1) loop0) ";
        t.erase(t.find(st), st.size());
        t.insert(t.find(" (continue loopid1"), " (store 256 0 (mask_shl 3 0 0 loop1) 2)");
        as_it_is(t);
    }
    // a counter and a number that halves; what the path knows left out of the first test
    const Value v = flags("{(if (calldataload 4) {(setvar tmp1 (bool (calldataload 36))) (while tmp1 {(setvar tmp2 (add loop1 -1)) (if (mask_shl 255 1 0 loop0) {(setvar "
                          "tmp1 (bool (add loop1 -1)))} {(setvar tmp1 0)}) (continue loopid1 {(setvar loop0 (mask_shl 255 1 -1 loop0)) (setvar loop1 (add loop1 -1))})} loopid1 "
                          "{(setvar loop0 (calldataload 36)) (setvar loop1 (calldataload 4))}) (return (data (sized 32 loop0) (sized 32 loop1)))} {(stop)})}");
    CHECK(dump_trace(v).find("(while tmp1") == std::string::npos);
}

// The length of an array read again at the end of each iteration, once memory says it
// is 1 both times: the loop tests the number (and is run through once: c00081).
TEST_CASE("r12 heads: a bound that is one number at every test (c00081)") {
    Fixture f;
    const auto text = [](const std::string& first, const std::string& next, const std::string& more = "") {
        return "{(setvar tmp1 " + first + ") (while (lt loop0 tmp1) {(store 256 0 loop0 (calldataload 4)) (setvar tmp1 " + next +
               ") (continue loopid1 {(setvar loop0 (add 1 loop0))})} loopid1 {(setvar loop0 0)}) " + more + "(stop)}";
    };
    const auto gone = [&](const std::string& t) { return dump_trace(passed(t, loops::flag_tests)).find("tmp1") == std::string::npos; };
    CHECK(gone(text("1", "1")));
    CHECK(!gone(text("1", "2")));
    CHECK(!gone(text("1", "(storage 256 0 3)")));
    // (read past the loop: as it is)
    CHECK(!gone(text("1", "1", "(store 256 0 9 tmp1) ")));
}

TEST_CASE("r12 heads: a flag of bits of the word, of a word of memory, of another flag (c00024, c00860, the owners' lists)") {
    Fixture f;
    auto flags = [](const std::string& t) { return passed(t, loops::flag_tests); };
    auto gone = [&](const std::string& t) { return dump_trace(flags(t)).find("(while tmp1") == std::string::npos; };
    const std::string end = " (return (data (sized 32 loop0) (sized 32 loop1) (mem (range 0 64))))}";
    // x halved while its low bit is 0 and it isn't 0: the bits of x / 2 are bits of x
    const std::string halves = "(while tmp1 {(setvar tmp1 (and (iszero (mask_shl 1 1 -1 loop0)) (bool (mask_shl 255 1 -1 loop0)))) (continue loopid1 {(setvar loop0 "
                               "(mask_shl 255 1 -1 loop0)) (setvar loop1 (add 1 loop1))})} loopid1 {(setvar loop0 X) (setvar loop1 1)})";
    auto of = [&](const std::string& x) { std::string t = halves; return t.replace(t.find("X"), 1, x); };
    CHECK(gone("{(setvar tmp1 (and (iszero (mask_shl 1 0 0 (calldataload 36))) (bool (calldataload 36)))) " + of("(calldataload 36)") + end));
    CHECK(gone("{(setvar tmp1 (and (iszero (storage 1 4 7)) (bool (storage 200 4 7)))) " + of("(storage 200 4 7)") + end));
    CHECK(!gone("{(setvar tmp1 (and (iszero (storage 1 5 7)) (bool (storage 200 4 7)))) " + of("(storage 200 4 7)") + end));
    // the bytes of a word one after the other while they aren't 0: its first one read alone
    CHECK(gone("{(setvar tmp1 (bool (calldata_bytes 36 1))) (while tmp1 {(setvar tmp1 (and (lt (add 1 loop0) 32) (bool (byte (add 1 loop0) (calldataload 36))))) (continue loopid1 "
               "{(setvar loop0 (add 1 loop0))})} loopid1 {(setvar loop0 0) (setvar loop1 1)})" + end));
    // a word of memory halved: first tested as what was stored there
    const std::string mem = "(while tmp1 {(setmem (range 32 32) (add 1 (mem (range 32 32)))) (setmem (range 0 32) (mask_shl 255 1 -1 (mem (range 0 32)))) (setvar tmp1 (bool "
                            "(mem (range 0 32)))) (continue loopid1 {(setvar loop1 (add 1 loop1))})} loopid1 {(setvar loop0 0) (setvar loop1 1)})";
    const std::string set = "(setmem (range 0 32) (calldataload 36)) (setmem (range 32 32) 0) (setvar tmp1 (bool (calldataload 36))) ";
    CHECK(gone("{" + set + mem + end));
    CHECK(gone("{(setmem (range 0 32) (calldataload 36)) (if (calldataload 4) {(setmem (range 32 32) 0) (setvar tmp1 (bool (calldataload 36))) " + mem + end + " {(stop)})}"));
    // written since; another word
    CHECK(!gone("{" + set + "(setmem (range 0 32) 3) " + mem + end));
    CHECK(!gone("{(setmem (range 32 32) (calldataload 36)) (setvar tmp1 (bool (calldataload 36))) " + mem + end));
    // a flag that reads another set before it
    const std::string two = "(while tmp1 {(setmem (range 0 32) loop0) (if (mask_shl 255 1 -1 loop0) {(setvar tmp3 (bool (add -9 (mask_shl 255 1 -1 loop0))))} {(setvar tmp3 0)}) "
                            "(setvar tmp1 (and tmp3 (lt (add 1 loop1) (calldataload 4)))) (continue loopid1 {(setvar loop0 (mask_shl 255 1 -1 loop0)) (setvar loop1 (add 1 "
                            "loop1))})} loopid1 {(setvar loop0 (calldataload 68)) (setvar loop1 0)})";
    CHECK(gone("{(setvar tmp3 (and (bool (calldataload 68)) (bool (add -9 (calldataload 68))))) (setvar tmp1 (and tmp3 (lt 0 (calldataload 4)))) " + two + end));
    CHECK(!gone("{(setvar tmp3 (bool (calldataload 68))) (setvar tmp1 (and tmp3 (lt 0 (calldataload 4)))) " + two + end));
}

TEST_CASE("r12 heads: a word the test reads, set for the next iteration at the end of each: read at the head (c00076)") {
    Fixture f;
    // the first slot that holds 0, from cd[36] + 1 on: `while stor[tmp1]: tmp1 = loop0 + 2; loop0 = loop0 + 1`
    auto slots = [](const std::string& first, const std::string& next, const std::string& after = "") {
        return passed("{(setvar tmp1 " + first + ") (while (storage 256 0 tmp1) {(setvar tmp1 " + next + ") (continue loopid1 {(setvar loop0 (add 1 loop0))})} loopid1 {(setvar "
                      "loop0 (mask_shl 5 0 0 (calldataload 36)))}) (return (data (sized 32 loop0) (sized 32 " + (after.empty() ? "7" : after) + ")))}",
                      loops::flag_tests);
    };
    const std::string first = "(add 1 (mask_shl 5 0 0 (calldataload 36)))";
    const Value u = slots(first, "(add 2 loop0)");
    CHECK(dump_trace(u).find("tmp1") == std::string::npos);
    CHECK(u[0][0] == V("(storage 256 0 (add 1 loop0))"));
    // another first slot; another step; the variable read after the loop
    for (const Value v : {slots("(calldataload 36)", "(add 2 loop0)"), slots(first, "(add 3 loop0)"), slots(first, "(add 2 loop0)", "tmp1")})
        CHECK(dump_trace(v).find("(storage 256 0 tmp1)") != std::string::npos);
}

namespace {

Value heads(Value t) { return loops::head_tests(t, true); }
const char* const kNext = "(continue loopid1 {(setvar loop0 (add 1 loop0))})";

// while True: <lines> from loop0 = 0, then what it left returned
std::string forever(const std::string& lines, const std::string& starts = "(setvar loop0 0)") {
    return "{(setvar tmp1 0) (while (bool 1) {" + lines + "} loopid1 {" + starts + "}) (return (data (sized 32 loop0) (sized 32 tmp1) (sized 32 (storage 256 0 "
           "5))))}";
}

}  // namespace

TEST_CASE("r12 heads: a counter's end at the head of a loop that breaks too: the exit's lines after it, behind the test (c00733, c00015)") {
    Fixture f;
    const std::string next = kNext;
    // the exit's lines go on after the loop, as a break does
    const std::string found = "(if (eq (add 3 loop0) (calldataload 36)) {(setvar tmp1 9)} {" + next + "})";
    const Value u = passed(forever("(if (ge loop0 (calldataload 4)) {(setvar tmp1 5)} {" + found + "})"), heads);
    CHECK(!while_true(u));
    CHECK(count_op(u, Op::IF) == 2);
    // the exit's lines end the run
    CHECK(!while_true(passed(forever("(if (ge loop0 (calldataload 4)) {(return (data (sized 32 loop0)))} {}) " + found), heads)));
    CHECK(!while_true(passed(forever("(if (lt loop0 (calldataload 4)) {} {(return (data (sized 32 loop0)))}) (setmem (range 0 32) 1) " + found), heads)));
    // nothing at the exit: the test needn't be read again
    const Value v = passed(forever("(if (ge loop0 (calldataload 4)) {} {" + found + "})"), heads);
    CHECK(!while_true(v));
    CHECK(count_op(v, Op::IF) == 1);
}

TEST_CASE("r12 heads: what all the ways out of a loop leave alike, set past it, its exit's test at its head") {
    Fixture f;
    // (the two ways out write what differs, and both leave tmp1 = 512: one
    // assignment for both, the last line of the body - ENS's testComparePartial,
    // the free pointer moved past the next two strings whichever way out it takes)
    const std::string found = "(if (eq (add 3 loop0) (calldataload 36)) {(store 256 0 5 9)} {" + std::string(kNext) + "})";
    const std::string exits = "(if (ge loop0 (calldataload 4)) {(store 256 0 5 4)} {" + found + "}) ";
    const Value u = passed(forever(exits + "(setvar tmp1 512)"), heads);
    CHECK(!while_true(u));
    CHECK(count_op(u, Op::IF) == 2);
    CHECK(count_op(u, Op::SETVAR) == count_op(V(forever(exits + "(setvar tmp1 512)").c_str()), Op::SETVAR));
    // (what the loop's variables hold there; no assignment: another line)
    CHECK(!while_true(passed(forever(exits + "(setvar tmp1 (add 7 loop0))"), heads)));
    CHECK(while_true(passed(forever(exits + "(store 256 0 6 loop0)"), heads)));
    // no test at the head: the loop as it is
    const Value v = V(forever("(store 256 0 7 loop0) " + exits + "(setvar tmp1 512)").c_str());
    CHECK(heads(v) == v);
}

TEST_CASE("r12 heads: a test whose words the way out changes stays where it is") {
    Fixture f;
    const std::string next = kNext;
    auto text = [&](const std::string& brk, const std::string& back) {
        return forever("(if (ge loop0 (storage 256 0 5)) {(setvar tmp1 5)} {(if (eq (add 1 loop0) (calldataload 36)) {" + brk + "(setvar tmp1 9)} {" + back + next +
                       "})})");
    };
    CHECK(!while_true(passed(text("", ""), heads)));
    CHECK(!while_true(passed(text("(store 256 0 6 loop0) ", "(store 256 0 6 loop0) "), heads)));
    // the slot tested written where the loop goes on: read again by the next test, not by the one after the loop
    CHECK(!while_true(passed(text("", "(store 256 0 5 (calldataload 4)) "), heads)));
    // written where a break leaves
    CHECK(while_true(passed(text("(store 256 0 5 loop0) ", ""), heads)));
    CHECK(while_true(passed(text("(if (calldataload 4) {(store 256 0 5 0)} {}) ", ""), heads)));
    CHECK(!while_true(passed(text("(if (calldataload 4) {(store 256 0 5 0) (stop)} {}) ", ""), heads)));
    // the gas left isn't the same twice
    const Value g = V(forever("(if (ge loop0 (mask_shl 3 0 0 gas)) {(setvar tmp1 5)} {(if (eq loop0 4) {(setvar tmp1 9)} {" + next + "})})").c_str());
    CHECK(heads(g) == g);
}

TEST_CASE("r12 heads: an exit that only fails: a counter's end is the loop's, another test a check in it") {
    Fixture f;
    const std::string found = "(if (eq (add 3 loop0) (calldataload 36)) {(setvar tmp1 9)} {" + std::string(kNext) + "})";
    const std::string check = "(if (ge loop0 (calldataload 4)) {(revert (data (sized 32 loop0)))} {}) ";
    CHECK(!while_true(passed(forever(check + found), heads)));
    // a variable that no constant steps
    const std::string hops = "(if (eq loop0 (calldataload 36)) {(setvar tmp1 9)} {(continue loopid1 {(setvar loop0 (add 1 loop0 (mask_shl 1 0 0 (calldataload 68))))})})";
    CHECK(while_true(passed(forever(check + hops), heads)));
}

TEST_CASE("r12 heads: checks at the head that no iteration changes, before the loop (c00015, c00443)") {
    Fixture f;
    const std::string found = "(if (eq (add 3 loop0) (calldataload 36)) {(setvar tmp1 9)} {" + std::string(kNext) + "})";
    const std::string exit = "(if (ge loop0 (calldataload 4)) {(return (data (sized 32 loop0)))} {}) ";
    auto first_is_check = [](Value u) { return u[1].is(Op::IF) && !while_true(u); };
    const std::string check = "(if (gt (calldataload 36) 7) {(revert (data (sized 32 (calldataload 36))))} {}) ";
    CHECK(first_is_check(passed(forever(check + exit + found), heads)));
    // two of them, one the other way round, its failure of the loop's variable: the first iteration's
    const std::string other = "(if (lt (calldataload 36) 6) {} {(revert (data (sized 32 (add loop0 40))))}) ";
    CHECK(first_is_check(passed(forever(other + check + exit + found, "(setvar loop0 (calldataload 36))"), heads)));
    CHECK(first_is_check(passed(forever(other + check + exit + found), heads)));
    // a check of what the loop writes, of its variable; an if that doesn't fail; no test after them
    auto stays = [&](const std::string& lines) { CHECK(while_true(passed(forever(lines), heads))); };
    stays("(if (gt (storage 256 0 5) 4) {(revert None)} {}) " + exit + "(store 256 0 5 loop0) " + found);
    // (a check of its variable, whatever the bound: the loop's own end, for the first of them)
    CHECK(!while_true(passed(forever("(if (gt loop0 8) {(revert None)} {}) " + exit + found), heads)));
    stays("(if (gt (calldataload 36) 7) {(store 256 0 9 1)} {}) " + exit + found);
    stays(check + "(setmem (range 0 32) loop0) " + found);
    // the test at the end of the iteration: the loop as it is
    stays(check + "(setmem (range 0 32) 1) " + exit + found);
}

TEST_CASE("r12 heads: variables an iteration sets before its exit test, set after it (c00513, c00102)") {
    Fixture f;
    const std::string next = kNext, word = "(setvar tmp2 (mem (range 64 32))) ", more = "(setmem (range 64 32) (add tmp2 loop0 1)) ";
    // a word of memory read on both sides of the test: there and after the loop
    const Value u = passed(forever(word + "(if (ge loop0 (calldataload 4)) {(return (data (sized 32 tmp2) (sized 32 loop0)))} {}) " + more + next), heads);
    CHECK(!while_true(u));
    CHECK(dump_trace(u).find("(setvar tmp2") != dump_trace(u).rfind("(setvar tmp2"));
    // the exit reads it no more: the loop's alone
    const Value v = passed(forever(word + "(if (ge loop0 (calldataload 4)) {(return (data (sized 32 loop0)))} {}) " + more + next), heads);
    CHECK(!while_true(v));
    CHECK(dump_trace(v).find("(setvar tmp2") == dump_trace(v).rfind("(setvar tmp2"));
    // read by the lines after the loop, which a break gets to as well
    const std::string found = "(if (eq (add 3 loop0) (calldataload 36)) {(setvar tmp1 9)} {" + next + "})";
    std::string after = forever(word + "(if (ge loop0 (calldataload 4)) {(setvar tmp1 5)} {" + more + found + "})");
    after.replace(after.find("(sized 32 tmp1)"), 15, "(sized 32 (add tmp1 tmp2))");
    CHECK(!while_true(passed(after, heads)));
    // the test held in one of them, a truth value two lines make
    const std::string flag = "(if (calldataload 36) {(setvar tmp3 (gt (calldataload 4) loop0))} {(setvar tmp3 0)}) ";
    const Value w = passed(forever(flag + word + "(if (iszero tmp3) {(return (data (sized 32 tmp2) (sized 32 loop0)))} {}) " + more + next), heads);
    CHECK(!while_true(w));
    CHECK(dump_trace(w).find("tmp3") == std::string::npos);
    // that one read elsewhere too; a test of the word they set; the gas left: as they are
    auto stays = [&](const std::string& lines) { CHECK(while_true(passed(forever(lines), heads))); };
    stays(flag + "(if (iszero tmp3) {(return (data (sized 32 loop0)))} {}) (setmem (range 64 32) tmp3) " + next);
    stays(word + "(if (ge loop0 (mask_shl 3 0 0 tmp2)) {(return (data (sized 32 tmp2)))} {}) " + more + next);
    const Value g = V(forever("(setvar tmp2 gas) (if (ge loop0 (calldataload 4)) {(return (data (sized 32 loop0)))} {}) (setmem (range 64 32) tmp2) " + next).c_str());
    CHECK(heads(g) == g);
}

TEST_CASE("r12 heads: exits that run the lines after the loop themselves: they leave it there (c00152, c00102)") {
    Fixture f;
    const std::string next = kNext, end = "(store 256 0 4 loop0) (store 256 0 5 1) (stop)";
    auto text = [&](const std::string& lines, const std::string& after) {
        return "{(while (lt loop0 (calldataload 4)) {(store 256 0 (add 40 loop0) 7) " + lines + "} loopid1 {(setvar loop0 0)}) " + after + "}";
    };
    auto stores = [](Value v) { return count_op(v, Op::STORE); };
    const std::string test = "(if (eq (add 3 loop0) (calldataload 36)) {";
    CHECK(stores(passed(text(test + end + "} {}) (store 256 0 (add 60 loop0) 8) " + next, end), heads)) == 4);
    // two of them, one in the other's else, lines of its own before the end
    CHECK(stores(passed(text(test + "(store 256 0 9 1) " + end + "} {}) (if (eq (add 5 loop0) (calldataload 36)) {} {" + next + "}) " + end, end), heads)) == 4);
    // a loop that breaks already; a branch that goes on to the lines after the if
    CHECK(stores(passed(text(test + end + "} {}) (if (eq (add 1 loop0) (calldataload 36)) {} {" + next + "})", end), heads)) == 3);
    CHECK(stores(passed(text("(if (eq (add 1 loop0) (calldataload 36)) {" + test + end + "} {(store 256 0 2 2)})} {(store 256 0 2 3)}) " + next, end), heads)) == 7);
    // the lines after a check, in its else: one line of the list, three of the text
    const std::string checked = "(if (eq (calldataload 68) 5) {(revert None)} {" + end + "})";
    CHECK(stores(passed(text(test + checked + "} {}) (store 256 0 (add 60 loop0) 8) " + next, checked), heads)) == 4);
    // another end, one line alone, lines that go on after the loop: as they are
    auto as_it_is = [&](const std::string& t) {
        const Value v = V(t.c_str());
        CHECK(heads(v) == v);
    };
    as_it_is(text(test + "(store 256 0 4 loop0) (store 256 0 5 2) (stop)} {}) " + next, end));
    as_it_is(text(test + "(stop)} {}) " + next, "(stop)"));
    as_it_is(text(test + "(store 256 0 4 loop0) (store 256 0 5 1)} {}) " + next, "(store 256 0 4 loop0) (store 256 0 5 1)"));
}

TEST_CASE("r12 heads: two loops the code comes back to at one place: the inner one in the outer one's body (c00595, c00425)") {
    Fixture f;
    // each of cd[4] elements: 32 k bytes (k its number) copied to 512 + 96 * k, then the next one
    auto merged = [](const std::string& back, const std::string& before = "", const std::string& start = "0") {
        return "{(setmem (range 32 416) (data (calldata_bytes 4 196) (calldata_bytes 70 126) (calldata_bytes 71 94))) (while (bool 1) {" + before +
               "(if (lt loop0 (mul 32 loop1)) {(setmem (range (add 512 loop0 (mul 96 loop1)) 32) (mem (range (add 32 loop0) 32))) (continue loopid1 {(setvar loop0 (add 32 "
               "loop0))})} {}) (if (ge (add 1 loop1) (calldataload 4)) {(return (data (mem (range 512 1600)) (sized 32 loop0) (sized 32 loop1)))} {}) (store 256 0 loop1 (add 7 "
               "loop0)) (continue loopid1 {(setvar loop0 " + back + ") (setvar loop1 (add 1 loop1))})} loopid1 {(setvar loop0 " + start + ") (setvar loop1 0)})}";
    };
    const Value u = passed(merged("0"), heads);
    CHECK(count_op(u, Op::WHILE) == 2);
    CHECK(count_op(u[1], Op::SETMEM) == 1);
    // the copy one line once the two are apart
    CHECK(count_op(passed(merged("0"), whole), Op::WHILE) == 1);
    // a variable set before the test, for both; a start that isn't a number, another one than the next's
    CHECK(count_op(passed(merged("0", "(setvar tmp1 (mem (range 64 32))) "), heads), Op::WHILE) == 2);
    CHECK(count_op(passed(merged("0", "", "(mask_shl 4 1 1 (calldataload 36))"), heads), Op::WHILE) == 2);
    CHECK(count_op(passed(merged("(mul 32 (mask_shl 1 0 0 loop1))"), heads), Op::WHILE) == 2);
    // the outer loop goes on from where the inner one ended: one loop, its `continue`
    CHECK(count_op(passed(merged("(add 32 loop0)"), heads), Op::WHILE) == 1);
    // the test reads what is set before it; the variable read after the loop
    CHECK(count_op(passed("{(while (bool 1) {(setvar tmp1 (mul 32 loop1)) (if (lt loop0 tmp1) {(setmem (range loop0 32) loop1) (continue loopid1 {(setvar loop0 (add 32 loop0))})} {}) (if "
                          "(ge (add 1 loop1) (calldataload 4)) {(return (mem (range 0 416)))} {}) (continue loopid1 {(setvar loop0 0) (setvar loop1 (add 1 loop1))})} loopid1 {(setvar "
                          "loop0 0) (setvar loop1 0)})}",
                          heads),
                   Op::WHILE) == 1);
    CHECK(count_op(passed("{(while (bool 1) {(if (lt loop0 (mul 32 loop1)) {(setmem (range loop0 32) loop1) (continue loopid1 {(setvar loop0 (add 32 loop0))})} {}) (if (ge (add 1 loop1) "
                          "(calldataload 4)) {(setvar tmp1 1)} {(continue loopid1 {(setvar loop0 0) (setvar loop1 (add 1 loop1))})})} loopid1 {(setvar loop0 0) (setvar loop1 0)}) (return "
                          "(data (mem (range 0 416)) (sized 32 loop0) (sized 32 tmp1)))}",
                          heads),
                   Op::WHILE) == 1);
}

namespace {

Value turned(const std::string& t) { return passed(t, loops::turned_back); }
bool same(const std::string& t) { return turned(t) == V(t.c_str()); }

// the while's own test
Value test_of(Value v) {
    if (!(v.is_expr() || v.is_list())) return Value();
    if (v.is(Op::WHILE)) return v[0];
    for (Value a : v.children())
        if (const Value r = test_of(a); !r.nil()) return r;
    return Value();
}
const char* const kBelow = "(lt loop0 (calldataload 4))";
Value ex(const char* s) { return V(s); }

const std::string kKey = "(mask_shl 2 0 0 (calldataload 36))";

}  // namespace

TEST_CASE("r12 turned: an array searched, its first test and first element before the loop (c00525, c00086)") {
    Fixture f;
    // n = cd[4]; found: i returned; the end: a failure
    auto search = [](const std::string& end, const std::string& first = "(mask_shl 2 0 0 (calldataload 68))", const std::string& guard = "") {
        return "{" + (guard.empty() ? "(if (ge 0 (calldataload 4)) {" + end + "} {}) " : guard) + "(setvar tmp1 " + first + ") (while (iszero (eq tmp1 " + kKey +
               ")) {(if (ge (add 1 loop0) (calldataload 4)) {" + end + "} {}) (setvar tmp1 (mask_shl 2 0 0 (calldataload (add 100 (mul 32 loop0))))) (continue "
               "loopid1 {(setvar loop0 (add 1 loop0))})} loopid1 {(setvar loop0 0)}) (return (data (sized 32 loop0)))}";
    };
    const Value u = turned(search("(revert (data (sized 32 7)))"));
    CHECK(test_of(u) == ex(kBelow));
    CHECK(count_op(u, Op::REVERT) == 1);
    CHECK(dump_trace(u).find("tmp1") == std::string::npos);
    // the end of the search ends the run with lines of its own, one that reads the counter
    const Value v = turned(search("(store 256 0 3 9) (stop)"));
    CHECK(test_of(v) == ex(kBelow));
    CHECK(count_op(v, Op::STORE) == 1);
    // the first element another one; the first test another one, or none
    CHECK(same(search("(revert None)", "(mask_shl 2 0 0 (calldataload 100))")));
    CHECK(same(search("(revert None)", "(mask_shl 2 0 0 (calldataload 68))", "(setmem (range 0 32) 1) ")));
    CHECK(same(search("(revert None)", "(mask_shl 2 0 0 (calldataload 68))", "(if (ge 0 (calldataload 36)) {(revert None)} {}) ")));
    // the first test ends the run otherwise: it stays, the loop is turned
    const Value w = turned(search("(revert None)", "(mask_shl 2 0 0 (calldataload 68))", "(if (ge 0 (calldataload 4)) {(stop)} {}) "));
    CHECK(test_of(w) == ex(kBelow));
    CHECK(has_op(w, Op::STOP));
}

TEST_CASE("r12 turned: every way back behind the same test, the others leave (c00113's `for x in xs`)") {
    Fixture f;
    const std::string next = "(if (iszero (eq (add 1 loop0) (calldataload 4))) {(continue loopid1 {(setvar loop0 (add 1 loop0))})} {})";
    auto each = [&](const std::string& last, const std::string& after = "(stop)", const std::string& start = "0") {
        return "{(if (calldataload 4) {(while (bool 1) {(if (mask_shl 1 0 0 (storage 256 0 loop0)) {" + next + "} {(store 256 0 (add 50 loop0) 1) (if (eq loop0 (calldataload 36)) {} {" +
               last + "})})} loopid1 {(setvar loop0 " + start + ")}) " + after + "} {(return (data (sized 32 8)))})}";
    };
    const Value u = turned(each(next));
    CHECK(test_of(u) == ex(kBelow));
    CHECK(count_op(u, Op::CONTINUE) == 2);
    CHECK(count_op(u, Op::EQ) == 1);
    // the counter read after the loop: it isn't what the loop left it
    CHECK(same(each(next, "(return (data (sized 32 loop0)))")));
    // from 2 on, not known below the end: the first test unknown
    const std::string below = "(if (lt (add 1 loop0) (calldataload 4)) {(continue loopid1 {(setvar loop0 (add 1 loop0))})} {})";
    auto both = [&](const std::string& start) {
        std::string t = each(below, "(stop)", start);
        t.replace(t.find(next), next.size(), below);
        return t;
    };
    CHECK(test_of(turned(both("0"))) == ex(kBelow));
    CHECK(same(both("2")));
    // one way back behind another test, or none
    auto other = [&](const std::string& last) {
        std::string t = each(last);
        t.replace(t.find(next), next.size(), below);
        return t;
    };
    CHECK(same(other("(if (lt (add 1 loop0) 5) {(continue loopid1 {(setvar loop0 (add 1 loop0))})} {})")));
    CHECK(same(other("(if (ge loop0 9) {(stop)} {(continue loopid1 {(setvar loop0 (add 1 loop0))})})")));
}

TEST_CASE("r12 turned: a loop's variable that is the element of the counter's, the end's lines once (c00119, c00167)") {
    Fixture f;
    auto each = [](const std::string& next, const std::string& end = "(store 256 0 3 (add 1 loop0)) (stop)", const std::string& more = "") {
        return "{(if (ge 0 (calldataload 4)) {(store 256 0 3 0) (stop)} {}) " + more + "(while (bool 1) {(store 256 0 (add 40 loop0) loop1) (if (eq loop1 (calldataload 36)) {(return "
               "(data (sized 32 loop0) (sized 32 loop1)))} {}) (if (ge (add 1 loop0) (calldataload 4)) {" + end + "} {}) (continue loopid1 {(setvar loop0 (add 1 loop0)) (setvar "
               "loop1 " + next + ")})} loopid1 {(setvar loop0 0) (setvar loop1 (calldataload 68))})}";
    };
    const Value u = turned(each("(calldataload (add 100 (mul 32 loop0)))"));
    CHECK(test_of(u) == ex(kBelow));
    CHECK(count_op(u, Op::STORE) == 2);
    CHECK(count_op(u, Op::STOP) == 1);
    // another element than the first one's: still a variable of the loop
    const Value v = turned(each("(calldataload (add 132 (mul 32 loop0)))"));
    CHECK(test_of(v) == ex(kBelow));
    CHECK(dump_trace(v).find("(setvar loop1 (calldataload 68))") != std::string::npos);
    // a line that isn't a variable's between the first test and the loop: that test stays
    const Value w = turned(each("(calldataload (add 100 (mul 32 loop0)))", "(store 256 0 3 (add 1 loop0)) (stop)", "(store 256 0 9 1) "));
    CHECK(test_of(w) == ex(kBelow));
    CHECK(count_op(w, Op::STOP) == 2);
}

TEST_CASE("r12 turned: a loop whose own test only fails after it: a check in its body (c00520)") {
    Fixture f;
    // each element of the call's data not 0, or a failure that says which; the sum of them returned
    const std::string t = "{(if (ge 0 (calldataload 4)) {(return (data (sized 32 0)))} {}) (while loop1 {(if (eq loop1 (calldataload 36)) {(if (lt (add 1 loop0) (calldataload 4)) "
                          "{(continue loopid1 {(setvar loop0 (add 1 loop0)) (setvar loop1 (calldataload (add 100 (mul 32 loop0)))) (setvar loop2 loop2)})} {(return (data (sized 32 "
                          "loop2)))})} {}) (if (lt (add 1 loop0) (calldataload 4)) {} {(return (data (sized 32 (add loop1 loop2))))}) (continue loopid1 {(setvar loop0 (add 1 loop0)) "
                          "(setvar loop1 (calldataload (add 100 (mul 32 loop0)))) (setvar loop2 (add loop1 loop2))})} loopid1 {(setvar loop0 0) (setvar loop1 (calldataload 68)) "
                          "(setvar loop2 0)}) (revert (data (sized 32 loop0)))}";
    const Value u = turned(t);
    CHECK(test_of(u) == ex(kBelow));
    // the end once, the failure in the loop, the element read at its head
    CHECK(count_op(u, Op::RETURN) == 1);
    CHECK(u[u.size() - 1].is(Op::RETURN));
    CHECK(count_op(u, Op::REVERT) == 1);
    CHECK(count_op(u, Op::CALLDATALOAD) == 3);
}

TEST_CASE("r12 turned: a counter's end at the head already, a test after another: the loop as the code has it") {
    Fixture f;
    // `while i < cd[36]: ...; if i + 1 >= cd[4]: revert; i = i + 1`: past both ends at once, it fails
    CHECK(same("{(if (ge 0 (calldataload 4)) {(revert None)} {}) (while (lt loop0 (calldataload 36)) {(store 256 0 (add 40 loop0) 1) (if (ge (add 1 loop0) (calldataload 4)) {(revert "
               "None)} {}) (continue loopid1 {(setvar loop0 (add 1 loop0))})} loopid1 {(setvar loop0 0)}) (stop)}"));
}

TEST_CASE("r12 twins: the variables of a loop equal at every head are one (c00167, the pools' tests)") {
    Fixture f;
    auto loop = [](const std::string& next, const std::string& starts, const std::string& after = "(return (data (sized 32 loop0) (sized 32 loop1) (sized 32 loop2)))") {
        return "{(while (lt loop0 (calldataload 4)) {(store 256 0 (add 40 loop0) loop1) (if (eq loop1 (calldataload 36)) {(continue loopid1 {" + next +
               "})} {}) (store 256 0 (add 60 loop2) loop0) (continue loopid1 {" + next + "})} loopid1 {" + starts + "}) " + after + "}";
    };
    auto one = [](const std::string& t) { return passed(t, loops::equal_variables); };
    auto kept = [&](const std::string& t) { return test_of(one(t)).nil() ? 0u : count_op(one(t), Op::SETVAR); };
    // (three setvars at the start and at each way back)
    const std::string zeros = "(setvar loop0 0) (setvar loop1 0) (setvar loop2 0)";
    CHECK(kept(loop("(setvar loop0 (add 1 loop0)) (setvar loop1 (add 1 loop1)) (setvar loop2 (add 1 loop2))", zeros)) == 3);
    // one given another's next value; two that sum equal ones; the third another
    CHECK(kept(loop("(setvar loop0 (add 1 loop0)) (setvar loop1 (add 1 loop0)) (setvar loop2 (add 1 loop1))", zeros)) == 3);
    CHECK(kept(loop("(setvar loop0 (add 1 loop0)) (setvar loop1 (add 1 loop1 loop2)) (setvar loop2 (add 1 loop0 loop2))", zeros)) == 9);
    CHECK(kept(loop("(setvar loop0 (add 1 loop0)) (setvar loop1 (add 1 loop1)) (setvar loop2 (add 2 loop2))", zeros)) == 6);
    // another start; one that a way back leaves as it was; one set outside the loop too
    CHECK(kept(loop("(setvar loop0 (add 1 loop0)) (setvar loop1 (add 1 loop1)) (setvar loop2 (add 1 loop2))", "(setvar loop0 0) (setvar loop1 1) (setvar loop2 2)")) == 9);
    CHECK(kept("{(while (lt loop0 (calldataload 4)) {(store 256 0 (add 40 loop0) loop1) (if (eq loop0 3) {(continue loopid1 {(setvar loop0 (add 1 loop0))})} {}) (continue loopid1 "
               "{(setvar loop0 (add 1 loop0)) (setvar loop1 (add 1 loop1))})} loopid1 {(setvar loop0 0) (setvar loop1 0)}) (return (data (sized 32 loop1)))}") == 5);
    CHECK(kept(loop("(setvar loop0 (add 1 loop0)) (setvar loop1 (add 1 loop1)) (setvar loop2 (mul 2 loop1))", zeros,
                    "(setvar loop1 7) (return (data (sized 32 loop0) (sized 32 loop1)))")) == 10);
}
