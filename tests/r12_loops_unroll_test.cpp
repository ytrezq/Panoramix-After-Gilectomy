// Round 12, T19: loops of a small constant number of trips run through
// (loops/unroll.cpp): one trip whatever the body's paths, a few where the
// iterations print no more lines than the loop - kept by the simplifier only
// where the text is no longer and reads no more raw memory.
#include "output/output.hpp"
#include "r12_loops_support.hpp"

using namespace r12;

namespace {

const std::string kReturn = "(return (data (mem (range 0 256)) (sized 32 loop0)))";

}  // namespace

TEST_CASE("r12 unroll: a loop of one trip, its continue in the branch of a check (c00687, c01015)") {
    Fixture f;
    const Value u = passed("{(setmem (range 0 32) (calldataload 68)) (while (lt loop0 1) {(if (gt (mem (range (mul 32 loop0) 32)) (calldataload "
                           "100)) {(revert None)} {(setmem (range (add 32 (mul 32 loop0)) 32) 7) (continue loopid1 {(setvar loop0 (add 1 "
                           "loop0))})})} loopid1 {(setvar loop0 0)}) " + kReturn + "}",
                           setmems);
    CHECK(!has_op(u, Op::WHILE));
    CHECK(count_op(u, Op::REVERT) == 1);
}

TEST_CASE("r12 unroll: a loop of one trip, several continues and a break (c00137, c00537)") {
    Fixture f;
    // (each continue its own values; a path that falls off the body leaves the loop with those it has)
    const Value u = passed("{(setvar tmp5 0) (while (lt loop0 1) {(if (eq (calldataload 4) 3) {(continue loopid1 {(setvar loop0 (add 1 loop0)) "
                           "(setvar loop1 11)})} {}) (setmem (range 0 32) (calldataload 68)) (if (lt (calldataload 4) 6) {(setvar tmp5 1)} "
                           "{(continue loopid1 {(setvar loop0 (add 1 loop0)) (setvar loop1 (add loop1 2))})})} loopid1 {(setvar loop0 0) (setvar loop1 "
                           "(calldataload 36))}) (return (data (mem (range 0 32)) (sized 32 loop0) (sized 32 loop1) (sized 32 tmp5)))}",
                           setmems);
    CHECK(!has_op(u, Op::WHILE));
    // both branches of an if go on to the lines after it, one of them through a
    // continue further in: those lines would print twice - the loop stays
    const Value v = passed("{(while (lt loop0 1) {(if (eq (calldataload 4) 3) {(setmem (range 0 32) 1) (if (calldataload 36) {(continue loopid1 "
                           "{(setvar loop0 (add 1 loop0))})} {})} {(setmem (range 0 32) 2)}) (setmem (range 32 32) 3) (continue loopid1 {(setvar "
                           "loop0 (add 1 loop0))})} loopid1 {(setvar loop0 0)}) " + kReturn + "}",
                           setmems);
    CHECK(has_op(v, Op::WHILE));
}

TEST_CASE("r12 unroll: the trips counted by the test's own values") {
    Fixture f;
    // a counter that halves: 2, 1 - one trip; one that steps by what another variable is
    CHECK(!has_op(passed("{(while (gt loop0 1) {(setmem (range (mul 32 loop0) 32) (calldataload 68)) (continue loopid1 {(setvar loop0 (mask_shl 255 "
                         "1 -1 loop0))})} loopid1 {(setvar loop0 2)}) " + kReturn + "}",
                         setmems),
                  Op::WHILE));
    CHECK(!has_op(passed("{(while (lt loop0 5) {(setmem (range (mul 32 loop0) 32) (calldataload 68)) (continue loopid1 {(setvar loop0 (add loop0 "
                         "loop1)) (setvar loop1 (add 1 loop1))})} loopid1 {(setvar loop0 0) (setvar loop1 5)}) " + kReturn + "}",
                         setmems),
                  Op::WHILE));
    // a value of the call's: not counted
    CHECK(has_op(passed("{(while (lt loop0 5) {(setmem (range (mul 32 loop0) 32) (calldataload 68)) (continue loopid1 {(setvar loop0 (add 1 loop0 "
                        "(calldataload 4)))})} loopid1 {(setvar loop0 0)}) " + kReturn + "}",
                        setmems),
                 Op::WHILE));
}

TEST_CASE("r12 unroll: a few trips, one after the other, the body's variables each its own") {
    Fixture f;
    const std::string two = "{(setmem (range 0 32) (calldataload 68)) (setmem (range 32 32) (calldataload 100)) (while (lt loop0 2) {(setvar tmp4 (mem "
                            "(range (mul 32 loop0) 32))) (setmem (range (add 64 (mul 32 loop0)) 32) (add 1 tmp4)) (continue loopid1 {(setvar loop0 "
                            "(add 1 loop0))})} loopid1 {(setvar loop0 0)}) (return (data (mem (range 0 128)) (sized 32 loop0) (sized 32 tmp4)))}";
    // (one trip alone where a few aren't asked for)
    CHECK(has_op(passed(two, setmems), Op::WHILE));
    const Value u = passed(two, unrolls);
    CHECK(!has_op(u, Op::WHILE));
    CHECK(count_op(u, Op::SETMEM) == 4);
    // the first trip's variable a new one, the last's the body's own (read after the loop)
    const std::string s = dump_trace(u);
    CHECK(s.find("tmp1") != std::string::npos);
    // a value one trip reads of the trip before: its name stays
    const Value v = passed("{(setvar tmp4 (calldataload 68)) (while (lt loop0 3) {(setvar tmp4 (add 1 (mul 3 tmp4))) (continue loopid1 {(setvar loop0 (add "
                           "1 loop0))})} loopid1 {(setvar loop0 0)}) (return (sized 32 tmp4))}",
                           unrolls);
    CHECK(!has_op(v, Op::WHILE));
    // a loop within: its variables their own too
    passed("{(while (lt loop0 2) {(while (lt loop5 (calldataload 4)) {(setmem (range (add loop1 (mul 32 loop5)) 32) (add loop0 loop5)) (continue loopid2 "
           "{(setvar loop5 (add 1 loop5))})} loopid2 {(setvar loop5 0)}) (continue loopid1 {(setvar loop0 (add 1 loop0)) (setvar loop1 (add loop1 64)) "
           "(setvar loop2 (add 5 loop2))})} loopid1 {(setvar loop0 0) (setvar loop1 0) (setvar loop2 (calldataload 36))}) (return (data (mem (range 0 512)) "
           "(sized 32 loop0) (sized 32 loop2)))}",
           unrolls);
}

TEST_CASE("r12 unroll: a few trips kept a loop: longer so, a break, a log, a call") {
    Fixture f;
    auto kept = [&](const std::string& body, const char* trips) {
        return has_op(passed("{(while (lt loop0 " + std::string(trips) + ") {" + body +
                             " (continue loopid1 {(setvar loop0 (add 1 loop0))})} loopid1 {(setvar loop0 0)}) " + kReturn + "}",
                             unrolls),
                      Op::WHILE);
    };
    const std::string w = "(setmem (range (mul 32 loop0) 32) (add 1 (calldataload (add 4 (mul 32 loop0)))))",
                      x = "(setmem (range (add 128 (mul 32 loop0)) 32) (storage 256 0 loop0))",
                      y = "(store 256 0 (add 5 loop0) (calldataload 68))", z = "(store 256 0 (add 9 loop0) (calldataload 100))";
    CHECK(!kept(w, "4"));
    CHECK(!kept(w + x, "3"));
    CHECK(kept(w + x + y + z, "3"));   // 12 lines for the loop's 8
    CHECK(kept(w, "6"));               // 6 for 5
    CHECK(kept("(log0 (data (sized 32 loop0)))", "2"));
    CHECK(kept("(call 1 (gas 1) 5 0 None None)", "2"));
    CHECK(kept("(if (eq loop0 (calldataload 4)) {(setmem (range 0 32) 9)} {(continue loopid1 {(setvar loop0 (add 1 loop0))})}) (setmem (range 32 32) 1)", "2") == false);
    // (a path off the body's end: out of the loop)
    CHECK(has_op(passed("{(while (lt loop0 2) {(if (eq loop0 (calldataload 4)) {(setmem (range 0 32) 9)} {(continue loopid1 {(setvar loop0 (add 1 loop0))})})} "
                        "loopid1 {(setvar loop0 0)}) " + kReturn + "}",
                        unrolls),
                 Op::WHILE));
}

TEST_CASE("r12 unroll: the simplifier keeps the shorter text - a hash of two words known once unrolled, a loop over memory nothing knows") {
    Fixture f;
    // two words made of two others, hashed: known one by one
    const Value u = passed("{(setmem (range 128 32) (calldataload 4)) (setmem (range 160 32) (calldataload 36)) (while (lt loop0 2) {(setmem (range loop2 32) "
                           "(add 1 (mem (range loop1 32)))) (continue loopid1 {(setvar loop0 (add 1 loop0)) (setvar loop1 (add 32 loop1)) (setvar loop2 (add "
                           "32 loop2))})} loopid1 {(setvar loop0 0) (setvar loop1 128) (setvar loop2 512)}) (return (data (sized 32 (sha3 (mem (range 512 "
                           "64))))))}",
                           whole);
    CHECK(!has_op(u, Op::WHILE));
    CHECK(!has_op(u, Op::MEM));
    // memory a call wrote where nobody knows: three words of it in three
    // lines read more raw memory than the loop - the one line of what it does
    const Value v = passed("{(setmem (range (calldataload 4) 96) (calldata_bytes 68 96)) (while (lt loop0 3) {(setmem (range loop2 32) (mask_shl 160 0 0 (mem "
                           "(range loop1 32)))) (continue loopid1 {(setvar loop0 (add 1 loop0)) (setvar loop1 (add 32 loop1)) (setvar loop2 (add 32 loop2))})} "
                           "loopid1 {(setvar loop0 0) (setvar loop1 (mul 32 (calldataload 36))) (setvar loop2 (mul 32 (calldataload 4)))}) (return (mem (range 0 "
                           "512)))}",
                           whole);
    CHECK(count_op(v, Op::WORDWISE) == 1);
    CHECK(count_op(v, Op::SETMEM) == 2);
}

TEST_CASE("r12 names: the end of what was written before a long line, rounded to words, read once in it (c01116)") {
    Fixture f;
    // the free pointer past buffers rounded one after the other
    auto up = [](int from, int n, bool words, const std::string& more) {
        std::string s = "(mask_shl 251 5 0 (add 31";
        for (int i = from; i < from + n; ++i) {
            const std::string length = "(mask_shl 40 0 0 (calldataload " + std::to_string(4 + 4 * i) + "))";
            s += words ? " (mask_shl 40 5 0 (add 31 " + length + "))" : " " + length;
        }
        return s + more + "))";
    };
    auto text = [&](int n, bool words) {
        const std::string end = up(8, n, words, " " + up(4, n, words, " " + up(0, n, words, "")));
        return "{(if (gt (add " + end + " 4020) (calldataload 100)) {(revert None)} {}) (return (data (sized 32 (add 7 " + end + "))))}";
    };
    auto named = [](const std::string& t) {
        const Value u = passed(t, [](Value v) { return simplify::name_values(v); });
        return u[0].is(Op::SETVAR, 2) ? u[0][1] : Value();
    };
    CHECK(named(text(4, false)).is(Op::MASK_SHL));
    CHECK(named(text(1, false)).nil());
    // (each of whole words already: 31 more bytes rounded down are none - the
    // sum it is, read twice)
    const Value sum = named(text(4, true));
    CHECK(sum.is(Op::ADD));
    CHECK(sum.size() == 12);
}

TEST_CASE("r12 forms: a field filled with the bytes of a text, the word that keeps a short string (c00569, c00450)") {
    Fixture f;
    auto line = [](const std::string& store) {
        const std::string t = output::print_trace(V(("{" + store + " (stop)}").c_str()));
        const auto from = t.find_first_not_of(' ');
        return t.substr(from, t.find('\n') - from);
    };
    auto says = [&](const std::string& store, const std::string& end) {
        const std::string t = line(store);
        INFO(t);
        return t.size() >= end.size() && t.compare(t.size() - end.size(), end.size(), end) == 0;
    };
    // the word a string of six bytes is kept in: them, then twice their number
    CHECK(says("(store 256 0 5 0x4e4f5f55524c000000000000000000000000000000000000000000000000000c)",
               " = 0x4e4f5f55524c000000000000000000000000000000000000000000000000000c  # 'NO_URL'"));
    CHECK(says("(store 256 0 5 0x5341464552204c6f6e67657374204e616d65204f662054776f20426f6f6b203e)", "  # 'SAFER Longest Name Of Two Book '"));
    // another number last, bytes past those it says, bytes that are no text
    for (const char* w : {"0x4e4f5f55524c000000000000000000000000000000000000000000000000000d", "0x4e4f5f55524c000000000000000000000000000000000000000000000000000a",
                          "0x0102030000000000000000000000000000000000000000000000000000000006"})
        CHECK(!says("(store 256 0 5 " + std::string(w) + ")", "'"));
    // a field of eight bytes, each a character: the text; a number that doesn't fill it
    CHECK(says("(store 64 192 5 0x6f737469756d4c50)", " = 'ostiumLP'"));
    CHECK(!says("(store 64 192 5 0x6f737469756d4c)", "'"));
}
