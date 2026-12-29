// Round 12, T15's rest (DESIGN.md "Loops and whiles"): a copy made of whole words
// from one of its ends, then of the word at the other end, read before them - the
// way a copy over its own source is written - is one copy (loops/joins.cpp); its
// loop counts down by a signed test (loops/analysis.cpp unsigned_test), and where it
// starts and ends is bounded by what the lines before it touched in memory
// (loops/rewrite.cpp paid). Each trace and what it becomes run in the trace machine
// on the same worlds.
#include "mem/memory.hpp"
#include "r12_loops_support.hpp"

using namespace r12;

namespace {

Value ends(Value t) { return loops::joined_copies(loops::loops_to_setmems(simplify::simplify_exps(t)), true); }

std::string num(i64 x) { return std::to_string(x); }
// (the final text's: a copy between two buffers that nothing tells apart, word by word)
Value in_words(Value t) {
    loops::RewriteOptions o;
    o.in_words = true;
    return loops::loops_to_setmems(simplify::simplify_exps(t), o);
}
// 256 bytes of the call's data from q on, then the copy of n bytes from q to p: from
// the end down with the first word last, or from the start up with the last word last
// (last: that word, as the write has it)
std::string copy(i64 p, i64 q, const std::string& n, bool down, const std::string& between = "", const std::string& last = "tmp1") {
    const std::string head = "(setmem (range " + num(q) + " 256) (calldata_bytes 4 256)) ";
    const std::string step = down ? "-32" : "32", go = " (continue loopid1 {(setvar loop0 (add " + step + " loop0)) (setvar loop1 (add " + step + " loop1))})} loopid1 ";
    if (down)
        return head + "(setvar tmp1 (mem (range " + num(q) + " 32))) " + between + "(while (slt " + num(p) + " loop0) {(setmem (range loop0 32) (mem (range loop1 32)))" + go +
               "{(setvar loop0 (add " + num(p - 32) + " " + n + ")) (setvar loop1 (add " + num(q - 32) + " " + n + "))}) (setmem (range " + num(p) + " 32) " + last + ") ";
    return head + "(setvar tmp1 (mem (range (add " + num(q - 32) + " " + n + ") 32))) " + between + "(while (lt loop0 (add " + num(q - 32) + " " + n +
           ")) {(setmem (range loop1 32) (mem (range loop0 32)))" + go + "{(setvar loop0 " + num(q) + ") (setvar loop1 " + num(p) + ")}) (setmem (range (add " + num(p - 32) + " " + n + ") 32) " + last + ") ";
}
const std::string kLen = "(mask_shl 7 0 0 (calldataload 68))";  // (0 to 127)
std::string whole_copy(i64 p, i64 q, const std::string& n) { return "(setmem (range " + num(p) + " " + n + ") (mem (range " + num(q) + " " + n + ")))"; }
bool says(Value t, const std::string& line) {
    const Value l = simplify::simplify_exps(V(("{" + line + "}").c_str()));
    return dump_trace(t).find(dump(l[0])) != std::string::npos;
}

}  // namespace

TEST_CASE("r12 ends: the words from the end down, then the first one") {
    Fixture f;
    // (apart, and where the copy runs over its own source: p past q)
    for (const i64 p : {1024, 520, 512 + 32, 512}) {
        const std::string t = "{(if (ge " + kLen + " 32) {" + copy(p, 512, kLen, true) + "(return (mem (range " + num(p) + " 256)))} {(stop)})}";
        const Value u = passed(t, ends);
        CHECK(!has_op(u, Op::WHILE));
        CHECK(count_op(u, Op::SETMEM) == 2);
        CHECK_MESSAGE((p == 512 || says(u, whole_copy(p, 512, kLen))), dump_trace(u));
    }
}

TEST_CASE("r12 ends: the words from the start up, then the last one") {
    Fixture f;
    // (p before q: a copy over its own source from the start)
    for (const i64 p : {1024, 504, 512 - 32, 512}) {
        const std::string t = "{(if (ge " + kLen + " 32) {" + copy(p, 512, kLen, false) + "(return (mem (range " + num(p) + " 256)))} {(stop)})}";
        const Value u = passed(t, ends);
        CHECK(!has_op(u, Op::WHILE));
        CHECK(count_op(u, Op::SETMEM) == 2);
        CHECK_MESSAGE((p == 512 || says(u, whole_copy(p, 512, kLen))), dump_trace(u));
    }
}

TEST_CASE("r12 ends: the bytes of an argument past its selector (0x013_LibAssetData)") {
    Fixture f;
    // (their number, the argument's less 4: 4 at least by one test, 36 by the other)
    const std::string n = "(add -4 " + kLen + ")";
    auto text = [&](const std::string& least, i64 p, bool down, const std::string& last) {
        return "{(if (gt " + least + " " + kLen + ") {(revert None)} {(if (ge " + n + " 32) {" + copy(p, 516, n, down, "", last) + "(return (mem (range " + num(p) + " 256)))} {(stop)})})}";
    };
    for (const std::string last : {"tmp1", "(sized 32 tmp1)"})
        for (const bool down : {true, false}) {
            const Value u = passed(text("4", down ? 1024 : 480, down, last), ends);
            CHECK(!has_op(u, Op::WHILE));
            CHECK_MESSAGE(says(u, whole_copy(down ? 1024 : 480, 516, n)), dump_trace(u));
        }
    // (3 at least: 2^256 - 1 of them, maybe)
    const Value u = passed(text("3", 1024, true, "tmp1"), ends);
    CHECK_MESSAGE(!says(u, whole_copy(1024, 516, n)), dump_trace(u));
}

TEST_CASE("r12 ends: not a copy of the bytes between the two ends") {
    Fixture f;
    const std::string back = "(return (mem (range 1024 256)))";
    for (const bool down : {true, false}) {
        // (fewer bytes than the word, maybe)
        const Value u = passed("{" + copy(1024, 512, kLen, down) + back + "}", ends);
        CHECK_MESSAGE(!says(u, whole_copy(1024, 512, kLen)), dump_trace(u));
        // (the word read, then the source changed: not the bytes there)
        const Value v = passed("{(if (ge " + kLen + " 32) {" + copy(1024, 512, kLen, down, "(setmem (range 500 200) (calldata_bytes 36 200)) ") + back + "} {(stop)})}", ends);
        CHECK_MESSAGE(!says(v, whole_copy(1024, 512, kLen)), dump_trace(v));
    }
    // (another word of the source)
    std::string t = "{(if (ge " + kLen + " 32) {" + copy(1024, 512, kLen, true) + back + "} {(stop)})}";
    const std::string word = "(setvar tmp1 (mem (range 512 32)))";
    REQUIRE(t.find(word) != std::string::npos);
    t.replace(t.find(word), word.size(), "(setvar tmp1 (mem (range 513 32)))");
    const Value w = passed(t, ends);
    CHECK_MESSAGE(!says(w, whole_copy(1024, 512, kLen)), dump_trace(w));
}

TEST_CASE("r12 ends: a signed test is the unsigned one where nothing is negative") {
    Fixture f;
    auto text = [](const std::string& test, const std::string& start, int step) {
        return "{(while " + test + " {(setmem (range (add 512 (mul 32 loop0)) 32) 7) (continue loopid1 {(setvar loop0 (add " + num(step) + " loop0))})} loopid1 {(setvar loop0 " + start +
               ")}) (return (mem (range 512 512)))}";
    };
    const std::string few = "(mask_shl 3 0 0 (calldataload 68))";
    CHECK(!has_op(passed(text("(slt loop0 " + few + ")", "0", 1), setmems), Op::WHILE));
    CHECK(!has_op(passed(text("(sgt loop0 1)", few, -1), setmems), Op::WHILE));
    // (any word: a negative start is past no positive bound, and before one)
    CHECK(has_op(passed(text("(sgt loop0 1)", "(calldataload 4)", -1), setmems), Op::WHILE));
    CHECK(has_op(passed(text("(slt loop0 (calldataload 4))", "0", 1), setmems), Op::WHILE));
}

TEST_CASE("r12 ends: a copy made where its two places differ is made anyway") {
    Fixture f;
    // (the places: a word of the call's data, or 512)
    const std::string p = "(add 512 (mask_shl 1 0 0 (calldataload 68)))", n = "(mask_shl 5 0 0 (calldataload 100))";
    const std::string set = "(setmem (range " + p + " " + n + ") (mem (range 512 " + n + ")))";
    auto text = [&](const std::string& before, const std::string& test) {
        return "{(setmem (range 512 64) (calldata_bytes 4 64)) " + before + test + " (return (mem (range 512 64)))}";
    };
    const std::string zeroes = "(setmem (range " + p + " " + n + ") 0) ";
    const Value u = passed(text(zeroes, "(if (iszero (eq 512 " + p + ")) {" + set + "} {})"), ends);
    CHECK_MESSAGE(!has_op(u, Op::IF), dump_trace(u));
    CHECK(says(u, set));
    CHECK(!has_op(passed(text(zeroes, "(if (eq 512 " + p + ") {} {" + set + "})"), ends), Op::IF));
    // (nothing touched those bytes yet; another test; a copy from elsewhere)
    CHECK(has_op(passed(text("", "(if (iszero (eq 512 " + p + ")) {" + set + "} {})"), ends), Op::IF));
    CHECK(has_op(passed(text(zeroes, "(if (iszero (eq 513 " + p + ")) {" + set + "} {})"), ends), Op::IF));
    CHECK(has_op(passed(text(zeroes, "(if (eq 512 " + p + ") {" + set + "} {})"), ends), Op::IF));
}

TEST_CASE("r12 ends: a buffer cleared, then filled whole") {
    Fixture f;
    auto text = [](const std::string& between, const std::string& value) {
        return "{(setmem (range 480 32) 7) (setvar tmp2 (calldataload 36)) (setmem (range 512 (mul 32 (calldataload 4))) 0) " + between + " (setmem (range 512 (mul 32 (calldataload 4))) " + value +
               ") (return (data (mem (range 480 416)) (sized 32 tmp1)))}";
    };
    const std::string data = "(calldata_bytes 4 (mul 32 (calldataload 4)))";
    CHECK(count_op(passed(text("(setvar tmp1 (calldataload 36))", data), ends), Op::SETMEM) == 2);
    // (read between the two, by the second one)
    CHECK(count_op(passed(text("(setvar tmp1 (mem (range 520 32)))", data), ends), Op::SETMEM) == 3);
    CHECK(count_op(passed(text("(setvar tmp1 0)", "(mem (range 480 (mul 32 (calldataload 4))))"), ends), Op::SETMEM) == 3);
}

TEST_CASE("r12 ends: a counter that comes to its bound by whole steps passes none (a loader of storage slots)") {
    Fixture f;
    // (nothing bounds the count; the first word copied before the loop, the others where
    // the path says that there are some)
    auto text = [](const std::string& end, const std::string& guard, const std::string& test = "lt") {
        return "{(setmem (range 512 32) (storage 256 0 (calldataload 36))) (if " + guard + " {(while (" + test + " (add 32 loop0) " + end +
               ") {(setmem (range (add 32 loop0) 32) (storage 256 0 (add 1 loop1))) (continue loopid1 {(setvar loop0 (add 32 loop0)) (setvar loop1 (add 1 loop1))})} loopid1 "
               "{(setvar loop0 512) (setvar loop1 (calldataload 36))})} {}) (return (mem (range 512 (mul 32 (calldataload 4)))))}";
    };
    const std::string end = "(add 512 (mul 32 (calldataload 4)))";
    CHECK(!has_op(passed(text(end, "(gt " + end + " 544)"), setmems), Op::WHILE));
    // (one word or n of them: `max(1, n)` says less than the loop)
    CHECK(has_op(passed(text(end, "1"), setmems), Op::WHILE));
    // (down to 0 by whole words)
    CHECK(!has_op(passed("{(while (gt loop0 0) {(setmem (range (add 480 loop0) 32) 7) (continue loopid1 {(setvar loop0 (add -32 loop0))})} loopid1 {(setvar loop0 (mul 32 (calldataload 4)))}) (return "
                         "(mem (range 512 512)))}",
                         setmems),
                  Op::WHILE));
    // (by a signed test, down to a place that may be below 32: it ends at that place, no lower)
    const std::string low = "(mask_shl 7 0 0 (calldataload 68))";
    auto down = [&](const std::string& n) {
        return "{(while (slt " + low + " loop0) {(setmem (range (add 512 loop0) 32) 7) (continue loopid1 {(setvar loop0 (add -32 loop0))})} loopid1 {(setvar loop0 (add " + low + " " + n +
               "))}) (return (mem (range 512 512)))}";
    };
    CHECK(!has_op(passed(down("(mul 32 (mask_shl 3 0 0 (calldataload 4)))"), setmems), Op::WHILE));
    CHECK(has_op(passed(down("(mask_shl 8 0 0 (calldataload 100))"), setmems), Op::WHILE));
    // (a bound between two steps, or passed by one that is at it: it may wrap)
    const std::string between = "(add 513 (mul 32 (calldataload 4)))";
    CHECK(has_op(passed(text(between, "(gt " + between + " 544)"), setmems), Op::WHILE));
    CHECK(has_op(passed(text(end, "(gt " + end + " 544)", "le"), setmems), Op::WHILE));
    // a range of slots cut by as many words as something says
    const std::optional<Value> part = mem::slice(V("(storage_range 9 (calldataload 4))"), V("(mul 32 (calldataload 36))"), V("(add 64 (mul 32 (calldataload 36)))"));
    REQUIRE(part);
    CHECK(part->is(Op::STORAGE_RANGE, 2));
    CHECK((*part)[1] == V("2"));
    CHECK(!mem::slice(V("(storage_range 9 (calldataload 4))"), V("(calldataload 36)"), V("(add 64 (calldataload 36))")));
}

TEST_CASE("r12 ends: what a test says of a word of memory it says of the variable that holds it") {
    Fixture f;
    // (a returned array decoded: its length read once in a variable, checked in
    // memory, then something written at a place that may be the length's)
    const std::string read = "(setvar tmp1 (mem (range 0 32))) ", write = "(setmem (range (mul 32 (mask_shl 2 0 0 (calldataload 36))) 32) 7) ";
    auto text = [&](const std::string& before, const std::string& test) {
        return "{(setmem (range 0 512) (calldata_bytes 4 512)) " + before + "(if " + test + " {(revert None)} {" + write +
               "(while (lt loop0 (add 32 (mul 32 tmp1))) {(setmem (range (add 992 loop0) 32) (mem (range loop0 32))) (continue loopid1 {(setvar loop0 (add 32 loop0))})} loopid1 "
               "{(setvar loop0 32)}) (return (mem (range 1024 480)))})}";
    };
    const std::string copy = "(setmem (range 1024 (mul 32 tmp1)) (mem (range 32 (mul 32 tmp1))))";
    const Value u = passed(text(read, "(gt (mem (range 0 32)) 15)"), setmems);
    CHECK_MESSAGE(says(u, copy), dump_trace(u));
    // (no test of it; the word changed, maybe, between the two)
    const Value v = passed(text(read, "(gt (mem (range 512 32)) 15)"), setmems);
    CHECK_MESSAGE(!says(v, copy), dump_trace(v));
    const Value w = passed(text(read + write, "(gt (mem (range 0 32)) 15)"), setmems);
    CHECK_MESSAGE(!says(w, copy), dump_trace(w));
}

TEST_CASE("r12 ends: what a test says of the variable it says of the word of memory it holds (c00664)") {
    Fixture f;
    // (a place read in memory, checked as the variable has it; the copy starts at the
    // word itself and ends past the variable)
    auto text = [](const std::string& test, const std::string& between = "") {
        return "{(setmem (range 0 512) (calldata_bytes 4 512)) (setvar tmp1 (mem (range 0 32))) (if " + test + " {(revert None)} {" + between +
               "(while (lt loop0 (add 64 tmp1 (mul 32 (mask_shl 3 0 0 (calldataload 36))))) {(setmem (range loop1 32) (mem (range loop0 32))) (continue loopid1 {(setvar loop0 (add 32 loop0)) "
               "(setvar loop1 (add 32 loop1))})} loopid1 {(setvar loop0 (add 64 (mem (range 0 32)))) (setvar loop1 4096)}) (return (mem (range 4096 256)))})}";
    };
    const Value u = passed(text("(gt tmp1 15)"), setmems);
    CHECK_MESSAGE(!has_op(u, Op::WHILE), dump_trace(u));
    // (no test of it: the place may be past what a sum of it holds)
    CHECK(has_op(passed(text("(gt (calldataload 36) 15)"), setmems), Op::WHILE));
    // (the word another one since, maybe: the test was of the one before)
    CHECK(has_op(passed(text("(gt tmp1 15)", "(setmem (range (mul 32 (mask_shl 2 0 0 (calldataload 36))) 32) 7) "), setmems), Op::WHILE));
}

TEST_CASE("r12 ends: a copy from past a length read in memory ends past its start") {
    Fixture f;
    // (the length at p + q, two words of the call's data; the elements after it)
    auto text = [](const std::string& length) {
        return "{(setmem (range 0 192) (calldata_bytes 4 192)) (setvar tmp1 (calldataload 4)) (setvar tmp2 (calldataload 36)) (setvar tmp3 " + length +
               ") (while (lt loop0 (add 32 tmp1 tmp2 (mul 32 tmp3))) {(setmem (range loop1 32) (mem (range loop0 32))) (continue loopid1 {(setvar loop0 (add 32 loop0)) (setvar loop1 (add 32 "
               "loop1))})} loopid1 {(setvar loop0 (add 32 tmp1 tmp2)) (setvar loop1 4096)}) (return (mem (range 4096 512)))}";
    };
    const std::string read = "(mask_shl 3 0 0 (mem (range (add tmp1 tmp2) 32)))";
    CHECK(!has_op(passed(text(read), in_words), Op::WHILE));
    // (nothing says that p + q is a place of memory: the end may wrap below the start)
    CHECK(has_op(passed(text("(mask_shl 3 0 0 (calldataload 68))"), in_words), Op::WHILE));
}

TEST_CASE("r12 ends: the place of that length and the copy's start, one by a variable, one by the word it holds (c00457, c00664)") {
    Fixture f;
    // (the word at tmp1 = 0 or 32: tmp2, a few; the length at tmp1 + tmp2 + 64)
    auto text = [](const std::string& place, const std::string& start, const std::string& between = "") {
        return "{(setmem (range 0 192) (calldata_bytes 4 192)) (setvar tmp1 (mul 32 (mask_shl 1 0 0 (calldataload 68)))) (setvar tmp2 (mem (range tmp1 32))) " + between +
               "(setvar tmp3 (mask_shl 3 0 0 (mem (range (add 64 tmp1 " + place + ") 32)))) (while (lt loop0 (add 96 tmp1 tmp2 (mul 32 tmp3))) {(setmem (range loop1 32) (mem (range loop0 32))) "
               "(continue loopid1 {(setvar loop0 (add 32 loop0)) (setvar loop1 (add 32 loop1))})} loopid1 {(setvar loop0 (add 96 tmp1 " + start +
               ")) (setvar loop1 4096)}) (return (mem (range 4096 512)))}";
    };
    const std::string word = "(mem (range tmp1 32))";
    CHECK(!has_op(passed(text("tmp2", "tmp2"), in_words), Op::WHILE));
    CHECK(!has_op(passed(text(word, "tmp2"), in_words), Op::WHILE));
    CHECK(!has_op(passed(text("tmp2", word), in_words), Op::WHILE));
    // (a word written in between: the length was read somewhere else)
    CHECK(has_op(passed(text(word, "tmp2", "(setmem (range tmp1 32) 5) "), in_words), Op::WHILE));
    CHECK(!has_op(passed(text(word, "tmp2", "(setmem (range 2048 32) 5) "), in_words), Op::WHILE));
}

TEST_CASE("r12 ends: from past an array's first element, by what the two ends have apart (0x042_Forwarder, c01069, c00423)") {
    Fixture f;
    // the call's array at p: n elements from p + 36 on, the first one copied before the
    // loop; p's bits, n's and the test before the loop
    auto text = [](const std::string& p, const std::string& n, const std::string& guard) {
        const std::string end = "(add 36 " + p + " (mul 32 " + n + "))";
        return "{(if " + (guard.empty() ? std::string("1") : "(lt " + guard + " " + end + ")") + " {(while (lt loop0 " + end +
               ") {(setmem (range loop1 32) (calldataload loop0)) (continue loopid1 {(setvar loop0 (add 32 loop0)) (setvar loop1 (add 32 loop1))})} loopid1 {(setvar loop0 (add 68 " + p +
               ")) (setvar loop1 1024)})} {}) (return (mem (range 1024 384)))}";
    };
    const std::string p = "(mask_shl 5 0 0 (calldataload 68))", few = "(mask_shl 3 0 0 (calldataload 100))", any = "(calldataload 36)";
    // (one element or n of them: p is no part of how many)
    const Value u = passed(text(p, few, ""), setmems);
    CHECK_MESSAGE(says(u, "(setmem (range 1024 (add -32 (mul 32 (max 1 " + few + ")))) (calldata_bytes (add 68 " + p + ") (add -32 (mul 32 (max 1 " + few + ")))))"), dump_trace(u));
    // (n any word: past the test that there is a first element, n - 1 of them)
    const Value v = passed(text(p, any, "(add 36 " + p + ")"), setmems);
    CHECK_MESSAGE(says(v, "(setmem (range 1024 (add -32 (mul 32 " + any + "))) (calldata_bytes (add 68 " + p + ") (add -32 (mul 32 " + any + "))))"), dump_trace(v));
    // (a test of something else)
    CHECK(has_op(passed(text(p, any, "(add 35 " + p + ")"), setmems), Op::WHILE));
    CHECK(has_op(passed(text(p, any, ""), setmems), Op::WHILE));
}

TEST_CASE("r12 ends: the slots of an array past its first, as many as the path says (aave311_PoolAddressesProviderRegistry)") {
    Fixture f;
    // (its length in the storage: below 2^64 by the memory model's premise)
    const std::string n = "(storage 256 0 5)", end = "(add 160 (mul 32 " + n + "))";
    const std::string text = "{(if (gt " + end + " 224) {(while (lt (add 32 loop0) " + end +
                             ") {(setmem (range (add 32 loop0) 32) (storage 256 0 (add 1 loop1))) (continue loopid1 {(setvar loop0 (add 32 loop0)) (setvar loop1 (add 1 loop1))})} loopid1 "
                             "{(setvar loop0 192) (setvar loop1 10)})} {}) (return (mem (range 224 256)))}";
    const Value u = passed(text, setmems);
    CHECK_MESSAGE(says(u, "(setmem (range 224 (add -64 (mul 32 " + n + "))) (storage_range 11 (add -2 " + n + ")))"), dump_trace(u));
}

TEST_CASE("r12 ends: a copy in the test that some of it is left, its first element before it (c00110's getters)") {
    Fixture f;
    const std::string n = "(storage 256 0 5)", h = "(sha3 (sized 32 5))";
    auto text = [&](const std::string& some, i64 least) {
        return "{(if " + some + " {(setmem (range 160 32) (storage 256 0 " + h + ")) (if (gt (add 160 (mul 32 " + n + ")) " + num(least) + ") {(setmem (range 192 (add -32 (mul 32 " + n +
               "))) (storage_range (add 1 " + h + ") (add -1 " + n + ")))} {})} {}) (return (mem (range 160 (mul 32 " + n + "))))}";
    };
    const std::string all = "(setmem (range 160 (mul 32 " + n + ")) (storage_range " + h + " " + n + "))";
    const Value u = passed(text(n, 192), ends);
    CHECK_MESSAGE(says(u, "(if " + n + " {" + all + "} {})"), dump_trace(u));
    // (and none where the length is 0: no test at all)
    const Value v = passed(text(n, 192), whole);
    CHECK_MESSAGE(!has_op(v, Op::IF), dump_trace(v));
    CHECK(!has_op(v, Op::MEM));
    // (two elements, and the test doesn't hold; a length that may be 0 where it doesn't)
    CHECK(count_op(passed(text(n, 224), ends), Op::IF) == 2);
    CHECK(count_op(passed(text("(calldataload 4)", 192), ends), Op::IF) == 2);
}

TEST_CASE("r12 ends: a copy as long as the zeroes written there before it (c00831's strings)") {
    Fixture f;
    // the length a byte less 2: a word near 2^256 where the byte is below
    const std::string n = "(add -2 (mask_shl 8 0 0 (calldataload 4)))";
    auto text = [&](const std::string& length) {
        return "{(setmem (range 0 192) (calldata_bytes 4 192)) (if (ge (calldataload 4) 2) {} {(revert None)}) (setmem (range 1024 " + length +
               ") 0) (while (lt loop0 " + n + ") {(setmem (range (add 1024 loop0) 32) (mem (range (add 1 loop0) 32))) (continue loopid1 {(setvar loop0 (add 32 loop0))})} loopid1 " +
               "{(setvar loop0 0)}) (return (mem (range 1024 320)))}";
    };
    // (the test before the loop is of the whole word: it says nothing of the byte)
    CHECK(!has_op(passed(text(n), in_words), Op::WHILE));
    CHECK(has_op(passed(text("64"), in_words), Op::WHILE));
}
