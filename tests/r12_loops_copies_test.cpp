// Round 12, T15: a copy in words of L bytes whose buffers are apart for L
// bytes, not for the rounded length: the copy of L bytes where the next line
// writes over what the last word left past them (loops/rewrite.cpp
// tail_covered).
#include "r12_loops_support.hpp"

using namespace r12;

namespace {

// `while i < L: mem[D + i] = mem[S + i]; i += 32` over 416 bytes of the call's
// data, then `after`, then the memory returned
std::string copy(const std::string& S, const std::string& D, const std::string& L, const std::string& after) {
    return "{(setmem (range 0 416) (data (calldata_bytes 68 128) (calldata_bytes 72 128) (calldata_bytes 68 128) (calldata_bytes 70 32))) (while (lt loop0 " + L +
           ") {(setmem (range (add loop0 " + D + ") 32) (mem (range (add loop0 " + S + ") 32))) (continue loopid1 {(setvar loop0 (add 32 loop0))})} loopid1 "
           "{(setvar loop0 0)}) " + after + " (return (data (mem (range 0 416)) (sized 32 loop0)))}";
}
bool one_line(const std::string& text) { return !has_op(passed(text, setmems), Op::WHILE); }

}  // namespace

TEST_CASE("r12 copies: a buffer right behind its source, the last word's rest written over (c00001's 68 bytes)") {
    Fixture f;
    // 68 bytes from 32 to 100: the last word read ends at 128, past where the copy starts
    CHECK(one_line(copy("32", "100", "68", "(setmem (range 168 32) 0)")));
    CHECK(has_op(passed(copy("32", "100", "68", "(setmem (range 168 32) 0)"), setmems), Op::SETMEM));
    // nothing over the rest; not over all of it; over it with what memory holds; after another line
    CHECK(!one_line(copy("32", "100", "68", "")));
    CHECK(!one_line(copy("32", "100", "68", "(setmem (range 168 20) 0)")));
    CHECK(!one_line(copy("32", "100", "68", "(setmem (range 168 32) (mem (range 172 32)))")));
    CHECK(!one_line(copy("32", "100", "68", "(setvar tmp3 (mem (range 170 32))) (setmem (range 168 32) 0) (log0 (data (sized 32 tmp3)))")));
    // the 68 bytes themselves overlap
    CHECK(!one_line(copy("32", "96", "68", "(setmem (range 164 32) 0)")));
    CHECK(!one_line(copy("32", "40", "68", "(setmem (range 108 32) 0)")));
    // the destination first: no iteration reads what one before it wrote
    CHECK(one_line(copy("100", "32", "68", "")));
}

TEST_CASE("r12 copies: a length of the call's, the rest cleared where there is one") {
    Fixture f;
    // L = cd[4] * 5 bytes (0 to 55), the source at 64, the copy at 64 + L
    const std::string L = "(mul 5 (calldataload 4))", D = "(add 64 " + L + ")", end = "(add 64 (mul 10 (calldataload 4)))";
    // (under a bound of the length: 5 * n doesn't wrap)
    auto bounded = [](const std::string& t) { return "{(if (lt (calldataload 4) 100) " + t + " {(stop)})}"; };
    auto line = [&](const std::string& d, const std::string& after) { return one_line(bounded(copy("64", d, L, after))); };
    CHECK(line(D, "(if (gt loop0 " + L + ") {(setmem (range " + end + " 32) 0)} {})"));
    CHECK(line(D, "(if (le loop0 " + L + ") {} {(setmem (range " + end + " 32) 0)})"));
    CHECK(line(D, "(setmem (range " + end + " 32) 0)"));
    // no bound: the two may be anywhere
    CHECK(!one_line(copy("64", D, L, "(setmem (range " + end + " 32) 0)")));
    // a test that may fail where there is a rest
    CHECK(!line(D, "(if (gt loop0 (add 1 " + L + ")) {(setmem (range " + end + " 32) 0)} {})"));
    CHECK(!line(D, "(if (calldataload 36) {(setmem (range " + end + " 32) 0)} {})"));
    // one byte less apart
    CHECK(!line("(add 63 " + L + ")", "(setmem (range (add 63 (mul 10 (calldataload 4))) 32) 0)"));
}

namespace {

Value lines_of(const std::string& t) { return passed(t, whole); }

}  // namespace

TEST_CASE("r12 copies: down by a word while a word is left: the whole words (an older encoder's `while idx >= 32`)") {
    Fixture f;
    // n = 11 * cd[4] (0 to 121) bytes from 32 to 512, the last partial word merged with what is there
    auto encoder = [](const std::string& test) {
        const std::string n = "(mul 11 (calldataload 4))", whole = "(mask_shl 251 5 0 " + n + ")", k = "(add 32 " + whole + " (mul -1 " + n + "))",
                          m = "(add -1 (exp 256 " + k + "))", p = "(add 512 " + whole + ")", q = "(add 32 " + whole + ")";
        return "{(if (lt (calldataload 4) 40) {(setmem (range 32 416) (data (calldata_bytes 4 196) (calldata_bytes 70 126) (calldata_bytes 71 94))) (setmem (range "
               "512 416) (data (calldata_bytes 9 196) (calldata_bytes 40 126) (calldata_bytes 41 94))) (while " + test +
               " {(setmem (range loop1 32) (mem (range loop2 32))) (continue loopid1 {(setvar loop0 (add -32 loop0)) (setvar loop1 (add 32 loop1)) (setvar loop2 "
               "(add 32 loop2))})} loopid1 {(setvar loop0 " + n + ") (setvar loop1 512) (setvar loop2 32)}) (setmem (range " + p +
               " 32) (or (and (not " + m + ") (mem (range " + q + " 32))) (and " + m + " (mem (range " + p + " 32))))) (return (data (mem (range 512 416)) (sized 32 "
               "loop0) (sized 32 loop1)))} {(stop)})}";
    };
    for (const char* test : {"(ge loop0 32)", "(gt loop0 31)"}) {
        CHECK(!has_op(passed(encoder(test), setmems), Op::WHILE));
        // the words and the rest of the last one: one copy
        const Value u = lines_of(encoder(test));
        CHECK(!has_op(u, Op::WHILE));
        CHECK(!has_op(u, Op::EXP));
    }
    // another bound: not the whole words
    CHECK(has_op(passed(encoder("(ge loop0 64)"), setmems), Op::MAX));
}

TEST_CASE("r12 copies: the first bytes of a word written over what was there: those bytes alone") {
    Fixture f;
    auto merge = [](const std::string& k, const std::string& from = "(mem (range 64 32))", const std::string& at = "128") {
        const std::string m = "(add -1 (exp 256 " + k + "))";
        return "{(setmem (range 64 96) (calldata_bytes 60 96)) (setmem (range 128 32) (calldataload 100)) (setmem (range 128 32) (or (and (not " + m + ") " + from +
               ") (and " + m + " (mem (range " + at + " 32))))) (return (mem (range 64 96)))}";
    };
    auto simplified = [](const std::string& t) { return passed(t, simplify::simplify_exps); };
    // k = cd[4] (0 to 11), and past 32
    const std::string k = "(add 32 (mul -1 (mask_shl 5 0 0 (calldataload 68))))";
    CHECK(!has_op(simplified(merge(k)), Op::EXP));
    CHECK(!has_op(simplified(merge(k, "(calldataload 68)")), Op::EXP));
    CHECK(has_op(simplified(merge("(calldataload 4)")), Op::EXP));
    CHECK(has_op(simplified(merge(k, "(mem (range 64 32))", "96")), Op::EXP));
    // bounded by the path (`if n < 32`)
    const std::string n = "(calldataload 4)", under = merge("(add 32 (mul -1 " + n + "))");
    CHECK(has_op(simplified(under), Op::EXP));
    CHECK(!has_op(passed("{(if (lt " + n + " 32) " + under + " {(stop)})}", simplify::cleanup_conds), Op::EXP));
}

TEST_CASE("r12 copies: two writes side by side of bytes side by side: one") {
    Fixture f;
    // n = stor[3] (0 to 6), the copies at D = 512 + 32 n
    const std::string n = "(storage 256 0 3)", nw = "(mul 32 " + n + ")", D = "(add 512 " + nw + ")", D32 = "(add 544 " + nw + ")";
    auto joins = [](const std::string& t) { return count_op(passed(t, normal([](Value v) { return loops::joined_copies(v); })), Op::SETMEM); };
    const std::string start = "{(setmem (range 0 1024) (data (calldata_bytes 0 196) (calldata_bytes 60 136) (calldata_bytes 11 180) (calldata_bytes 0 196) "
                              "(calldata_bytes 60 136) (calldata_bytes 11 180))) ",
                      end = " (return (mem (range 0 1200)))}";
    auto set = [](const std::string& at, const std::string& len, const std::string& v) { return "(setmem (range " + at + " " + len + ") " + v + ") "; };
    // the first element, then the others; the slots; zeroes; the call's data
    CHECK(joins(start + set(D, "32", "(mem (range 32 32))") + set(D32, nw, "(mem (range 64 " + nw + "))") + end) == 2);
    CHECK(joins(start + set(D, "32", "(storage 256 0 7)") + "(setvar tmp1 5) " + set(D32, nw, "(storage_range 8 " + n + ")") + end) == 2);
    CHECK(joins(start + set(D, "32", "(storage 160 0 7)") + set(D32, nw, "(words 0 160 (storage_range 8 " + n + "))") + end) == 2);
    CHECK(joins(start + "(if " + n + " {" + set("512", "32", "0") + set("544", "(add -32 " + nw + ")", "0") + "} {}) " + end) == 2);
    // (zeroes past an array's: the next one's length)
    CHECK(joins(start + set("512", nw, "0") + set(D, "32", "0") + end) == 3);
    // the whole words of X bytes and the rest of them, X what stands before their place: mem[p - X len X] to p
    {
        const std::string X = "(add -32 tmp2 (mul -1 tmp1))", F = "(mask_shl 251 5 0 " + X + ")", R = "(mask_shl 5 0 0 (add tmp2 (mul -1 tmp1)))";
        const std::string t = "(setvar tmp1 512) (setvar tmp2 (add 560 (mul 9 " + n + "))) " + set("tmp2", F, "(mem (range (add 32 tmp1) " + F + "))") +
                              set("(add tmp2 " + F + ")", R, "(mem (range (add 32 tmp1 " + F + ") " + R + "))");
        CHECK(joins(start + t + end) == 2);
    }
    // (the call's data, a word of it last)
    CHECK(joins(start + set("512", nw, "(calldata_bytes 36 " + nw + ")") + set(D, "32", "(calldataload (add 36 " + nw + "))") + end) == 2);
    // a word that counts the bytes after it - an argument's length, then its bytes: two things
    {
        const std::string len = "(calldataload 4)", all = "(mul 32 " + len + ")";
        CHECK(joins(start + set("512", "32", len) + set("544", len, "(calldata_bytes 36 " + len + ")") + end) == 3);
        CHECK(joins(start + set("512", "32", len) + set("544", all, "(calldata_bytes 36 " + all + ")") + end) == 3);
        CHECK(joins(start + set("512", "32", len) + set("544", nw, "(calldata_bytes 36 " + nw + ")") + end) == 2);
    }
    // whole words written with a constant put out of them, then the rest
    {
        const std::string X = "(mask_shl 8 0 0 (calldataload 4))", F = "(mask_shl 251 5 0 " + X + ")", R = "(mask_shl 5 0 0 " + X + ")";
        CHECK(joins(start + set("512", "(add 64 " + F + ")", "(mem (range 0 (add 64 " + F + ")))") +
                    set("(add 576 " + F + ")", R, "(mem (range (add 64 " + F + ") " + R + "))") + end) == 2);
    }
    // the last partial word through a mask of bytes, as an older encoder writes it: X bytes, 0 to 255, F the
    // whole words of them, R the rest
    {
        const std::string word = "(calldataload 68)", X = "(mask_shl 8 0 0 " + word + ")", F = "(mask_shl 3 5 0 " + word + ")", R = "(mask_shl 5 0 0 " + word + ")",
                          m = "(add -1 (exp 256 (add 32 (mul -1 " + R + "))))", at = "(range (add 512 " + F + ") 32)";
        const std::string t = start + set("512", F, "(mem (range 0 " + F + "))") + "(setmem " + at + " (or (and (mem (range " + F + " 32)) (not " + m + ")) (and " + m + " (mem " + at + ")))) " + end;
        CHECK(count_op(passed(t, [](Value v) { return loops::joined_copies(v); }), Op::SETMEM) == 3);
        const Value u = passed(t, [](Value v) { return loops::joined_copies(v, true); });
        CHECK(count_op(u, Op::SETMEM) == 2);
        CHECK(dump_trace(u).find("(setmem (range 512 " + X + ") (mem (range 0 " + X + ")))") != std::string::npos);
        // (the normal form of its line, where nothing reads msize)
        CHECK(joins(t) == 2);
    }
    // the partial word alone, its length bounded by the if it is in; another word by then
    {
        const std::string n = "(mem (range 96 32))", m = "(add -1 (exp 256 (add 32 (mul -1 " + n + "))))";
        auto text = [&](const std::string& test, const std::string& before) {
            return "{(setmem (range 0 256) (data (calldata_bytes 4 192) (calldata_bytes 70 64))) (setmem (range 96 32) (mask_shl 5 0 0 (calldataload 68))) (if " + test + " {" + before +
                   "(setmem (range 200 32) (or (and (mem (range 32 32)) (not " + m + ")) (and " + m + " (mem (range 200 32)))))} {}) (return (mem (range 0 256)))}";
        };
        auto partial = [](Value v) { return loops::joined_copies(v, true); };
        CHECK(!has_op(passed(text("(lt " + n + " 32)", ""), partial), Op::EXP));
        CHECK(!has_op(passed(text("(lt " + n + " 32)", "(setmem (range 160 32) 7) "), partial), Op::EXP));
        CHECK(has_op(passed(text("(lt " + n + " 40)", ""), partial), Op::EXP));
        CHECK(has_op(passed(text("(lt " + n + " 32)", "(setmem (range 96 32) (mask_shl 6 0 0 (calldataload 100))) "), partial), Op::EXP));
    }
    // the second first
    CHECK(joins(start + set(D32, nw, "(mem (range 64 " + nw + "))") + set(D, "32", "(mem (range 32 32))") + end) == 2);
    // a word copied in two parts, 28 bytes then 4, alone or behind the four bytes of a selector: one
    CHECK(joins(start + set("512", "28", "(mem (range 36 28))") + set("540", "4", "(mem (range 64 4))") + end) == 2);
    {
        const Value u = passed(start + set("512", "32", "(data (sized 4 1845821197) (mem (range 36 28)))") + set("544", "4", "(mem (range 64 4))") + end,
                               normal([](Value v) { return loops::joined_copies(v); }));
        CHECK(count_op(u, Op::SETMEM) == 2);
        CHECK(dump_trace(u).find("(mem (range 36 32))") != std::string::npos);
    }
    // another place's bytes; no whole word together; bytes the first part's write changed; two words
    CHECK(joins(start + set("512", "28", "(mem (range 36 28))") + set("540", "4", "(mem (range 65 4))") + end) == 3);
    CHECK(joins(start + set("512", "28", "(mem (range 36 28))") + set("540", "3", "(mem (range 64 3))") + end) == 3);
    CHECK(joins(start + set("60", "28", "(mem (range 36 28))") + set("88", "4", "(mem (range 64 4))") + end) == 3);
    CHECK(joins(start + set("512", "32", "(data (sized 4 1845821197) (mem (range 36 28)))") + set("544", "32", "(mem (range 64 32))") + end) == 3);
    // two words are two values; bytes that aren't side by side; another reading of the word
    CHECK(joins(start + set("512", "32", "(mem (range 32 32))") + set("544", "32", "(mem (range 64 32))") + end) == 3);
    CHECK(joins(start + set(D, "32", "(mem (range 32 32))") + set(D32, nw, "(mem (range 65 " + nw + "))") + end) == 3);
    CHECK(joins(start + set(D, "32", "(mem (range 32 32))") + set("(add 545 " + nw + ")", nw, "(mem (range 64 " + nw + "))") + end) == 3);
    CHECK(joins(start + set(D, "32", "(storage 128 0 7)") + set(D32, nw, "(words 0 160 (storage_range 8 " + n + "))") + end) == 3);
    // the second reads what the first wrote; a variable between them reads what the second writes
    CHECK(joins(start + set("64", "32", "(mem (range 32 32))") + set("96", nw, "(mem (range 64 " + nw + "))") + end) == 3);
    CHECK(joins(start + set(D, "32", "(mem (range 32 32))") + "(setvar tmp1 (mem (range " + D32 + " 32))) " + set(D32, nw, "(mem (range 64 " + nw + "))") +
                set("0", "32", "tmp1") + end) == 4);
}

TEST_CASE("r12 copies: a copy that counts places, its end never below its start (c00144's strings, c00139's arrays)") {
    Fixture f;
    // from p = mem[64] on: a length at p, the first word at p + 32, the others
    // while p + n + 32 > idx + 32; n (a storage length) 32 or more
    auto rest = [](const std::string& head, const std::string& n, const std::string& cond, const std::string& first = "(add 32 tmp1)") {
        return "{(setmem (range 64 32) 512) (setvar tmp1 (mem (range 64 32))) " + head + " (if " + cond +
               " {(setmem (range " + first + " 32) (storage 256 0 1000)) (while (gt (add 32 tmp1 " + n +
               ") (add 32 loop0)) {(setmem (range (add 32 loop0) 32) (storage 256 0 (add 1001 loop1))) (continue loopid1 {(setvar loop0 (add 32 loop0)) (setvar "
               "loop1 (add 1 loop1))})} loopid1 {(setvar loop0 (add 32 tmp1)) (setvar loop1 0)})} {}) (return (mem (range 512 400)))}";
    };
    const std::string len = "(mask_shl 7 0 0 (calldataload 68))";  // (0 to 127)
    // the length written at p: p is a place of memory that was paid for
    CHECK(!has_op(passed(rest("(setmem (range tmp1 32) " + len + ")", len, "(gt " + len + " 31)"), setmems), Op::MAX));
    // or the first word at p + 32, 32 bytes before the loop's first one
    CHECK(!has_op(passed(rest("", len, "(gt " + len + " 31)"), setmems), Op::MAX));
    // nothing written at p nor there: it may be any word
    CHECK(has_op(passed(rest("", len, "(gt " + len + " 31)", "2000"), setmems), Op::MAX));
    // n below 32 in some runs: the end may be before the start
    CHECK(has_op(passed(rest("(setmem (range tmp1 32) " + len + ")", len, "(gt " + len + " 12)"), setmems), Op::MAX));
    // an array's elements, its length a word of the storage read whole: the memory model's premise
    const std::string words = "(mul 32 (storage 256 0 5))";
    const Value u = passed(rest("(setmem (range tmp1 32) 1)", words, "(storage 256 0 5)"), setmems);
    CHECK(!has_op(u, Op::MAX));
    CHECK(!has_op(u, Op::WHILE));
    // a place made of a rounded length, below the one a line before wrote at
    auto after = [](const std::string& head) {
        const std::string C = "(mask_shl 251 5 0 (add 31 tmp2))", n = "(mul 16 (mask_shl 200 1 -1 (calldataload 36)))";
        return "{(setvar tmp2 (mask_shl 255 1 -1 (calldataload 4))) " + (head.empty() ? "" : "(setmem (range (add " + head + " " + C + ") 32) " + n + ") ") + "(if (gt " + n +
               " 31) {(setmem (range (add 544 " + C + ") 32) (storage 256 0 1000)) (while (gt (add 544 " + C + " " + n +
               ") (add 32 loop0)) {(setmem (range (add 32 loop0) 32) (storage 256 0 (add 1001 loop1))) (continue loopid1 {(setvar loop0 (add 32 loop0)) (setvar "
               "loop1 (add 1 loop1))})} loopid1 {(setvar loop0 (add 544 " + C + ")) (setvar loop1 0)})} {}) (return (mem (range 512 400)))}";
    };
    CHECK(!has_op(passed(after("512"), normal(setmems)), Op::MAX));
    // (paid for below its start: the first word's own write says as much)
    CHECK(!has_op(passed(after(""), normal(setmems)), Op::MAX));
    // with its first element, whatever the length: one write
    CHECK(count_op(passed(rest("(setmem (range tmp1 32) 1)", words, "(storage 256 0 5)"), whole), Op::STORAGE_RANGE) == 1);
}

TEST_CASE("r12 copies: the first word copied before the loop, past a test that there is one (stETH's strings, c00557)") {
    Fixture f;
    // n bytes, 0 to 127, in words: `if 0 >= n: ...; mem[p] = mem[q]; i = 32; while i < n: ...`
    const std::string n = "(mask_shl 7 0 0 (calldataload 68))";
    auto text = [&](const std::string& test, const std::string& p = "1500", const std::string& start = "32") {
        return "{(setmem (range 512 416) (data (calldata_bytes 4 196) (calldata_bytes 70 126) (calldata_bytes 71 94))) (if " + test + " {(return (data (sized 32 9)))} {(setmem (range " + p +
               " 32) (mem (range 544 32))) (while (lt loop0 " + n + ") {(setmem (range (add " + p + " loop0) 32) (mem (range (add 544 loop0) 32))) (continue loopid1 {(setvar loop0 "
               "(add 32 loop0))})} loopid1 {(setvar loop0 " + start + ")}) (return (data (mem (range 512 1200)) (sized 32 loop0)))})}";
    };
    auto joined = [](Value v) { return loops::joined_copies(loops::loops_to_setmems(simplify::simplify_exps(v))); };
    const Value u = passed(text("(iszero " + n + ")"), joined);
    CHECK(!has_op(u, Op::WHILE));
    CHECK(!has_op(u, Op::MAX));
    CHECK(count_op(u, Op::SETMEM) == 2);
    CHECK(!has_op(passed(text("(ge 0 " + n + ")"), joined), Op::MAX));
    // two words apart
    CHECK(!has_op(passed(text("(ge 32 " + n + ")", "1500", "64"), setmems), Op::MAX));
    // no test, or one that says less: the larger of the two
    CHECK(has_op(passed(text("(gt " + n + " 90)"), setmems), Op::MAX));
    CHECK(has_op(passed(text("(iszero " + n + ")", "1500", "64"), setmems), Op::MAX));
}

TEST_CASE("r12 copies: a copy's source placed by the tests of the path, as the loop's that made it (c00060, c01071)") {
    Fixture f;
    // the n = 8 cd[4] bytes of an argument in memory from 512 on; m = cd[36] of them, from the 40th on, copied past them
    const std::string n = "(mul 8 (mask_shl 5 0 0 (calldataload 4)))", m = "(mask_shl 5 0 0 (calldataload 36))";
    auto text = [&](const std::string& test) {
        return "{(setmem (range 512 " + n + ") (calldata_bytes 68 " + n + ")) (if " + test + " {(stop)} {(setmem (range 2048 " + m + ") (mem (range 552 " + m +
               "))) (return (mem (range 2048 " + m + ")))})}";
    };
    auto from_memory = [](Value v) {
        const std::string t = dump_trace(v);
        return t.find("(mem (range 552") != std::string::npos;
    };
    // (a decoder's test: the end of the copy, the end of what is there)
    CHECK(!from_memory(passed(text("(gt (add 552 " + m + ") (add 512 " + n + "))"), normal(simplify::cleanup_mems))));
    // a test that doesn't place it
    CHECK(from_memory(passed(text("(gt " + m + " " + n + ")"), normal(simplify::cleanup_mems))));
}

TEST_CASE("r12 copies: the bytes after a string cleared, the run ended in each arm: once (stETH's errors)") {
    Fixture f;
    // n bytes, 0 to 127; the end of them rounded up, in the arm where they are no whole words
    const std::string n = "(mask_shl 7 0 0 (calldataload 68))", low = "(mask_shl 5 0 0 " + n + ")", fill = "(setmem (range 512 416) (data (calldata_bytes 4 196) (calldata_bytes 70 126) (calldata_bytes 71 94))) ";
    auto text = [&](const std::string& op, const std::string& other, i64 end = 120) {
        return "{" + fill + "(if " + low + " {(setmem (range (add 600 " + n + ") (add 32 (mul -1 " + low + "))) 0) (" + op + " (mem (range 512 (add " + std::to_string(end) + " (mask_shl 251 5 0 " + n +
               ")))))} {(" + other + " (mem (range 512 (add 88 " + n + "))))})}";
    };
    const Value u = passed(text("return", "return"), normal(simplify::cleanup_conds));
    CHECK(!has_op(u, Op::IF));
    CHECK(count_op(u, Op::RETURN) == 1);
    CHECK(!has_op(passed(text("revert", "revert"), normal(simplify::cleanup_conds)), Op::IF));
    // another end, another way to end
    CHECK(has_op(passed(text("return", "return", 121), normal(simplify::cleanup_conds)), Op::IF));
    CHECK(has_op(passed(text("return", "revert"), normal(simplify::cleanup_conds)), Op::IF));
}

TEST_CASE("r12 copies: the way round a copy of no bytes, to the same end: the copy's (stETH's errors, c00557)") {
    Fixture f;
    // the word at 512 in tmp1: n, 0 to 127 (0 in some worlds)
    const std::string start = "(setmem (range 544 384) (data (calldata_bytes 4 196) (calldata_bytes 70 126) (calldata_bytes 71 62))) (setmem (range 512 32) (mask_shl 7 0 0 (calldataload 4))) ";
    auto text = [&](const std::string& test, const std::string& none, const std::string& p = "1000") {
        return "{" + start + "(setvar tmp1 (mem (range 512 32))) (if " + test + " {" + none + "} {(setmem (range " + p + " (mask_shl 251 5 0 (add 31 tmp1))) (mem (range 544 (mask_shl 251 5 0 (add 31 tmp1))))) "
               "(revert (mem (range 512 (add 600 tmp1))))})}";
    };
    auto conds = normal(simplify::cleanup_conds);
    CHECK(!has_op(passed(text("(ge 0 tmp1)", "(revert (mem (range 512 600)))"), conds), Op::IF));
    CHECK(!has_op(passed(text("(iszero tmp1)", "(revert (mem (range 512 600)))"), conds), Op::IF));
    // (the length read again: nothing has written over it)
    CHECK(!has_op(passed(text("(ge 0 tmp1)", "(revert (mem (range 512 (add 600 (mem (range 512 32))))))"), conds), Op::IF));
    // another end; a test that says less
    CHECK(has_op(passed(text("(ge 0 tmp1)", "(revert (mem (range 512 601)))"), conds), Op::IF));
    // a word of memory the longer way writes over before it is read again
    const std::string over = "{" + start + "(if (mem (range 512 32)) {(setmem (range 512 32) 7) (return (data (sized 32 (mem (range 512 32)))))} {(return (data (sized 32 0)))})}";
    CHECK(has_op(passed(over, conds), Op::IF));
    CHECK(has_op(passed(text("(ge 1 tmp1)", "(revert (mem (range 512 600)))"), conds), Op::IF));
}

TEST_CASE("r12 copies: a buffer read in two parts, the second where it was copied from: what it holds (c00905)") {
    Fixture f;
    // four bytes, 32, a length n (0 to 255) and n bytes at 352, copied to 1000: L bytes, the whole words of them F
    const std::string n = "(mask_shl 8 0 0 (calldataload 68))", L = "(add 68 " + n + ")", F = "(mask_shl 251 5 0 " + L + ")", R = "(add " + L + " (mul -1 " + F + "))";
    auto text = [&](const std::string& between, const std::string& from = "352") {
        return "{(setmem (range 352 4) (sized 4 1845821197)) (setmem (range 356 32) 32) (setmem (range 388 32) " + n + ") (setmem (range 420 " + n +
               ") (calldata_bytes 100 " + n + ")) (setmem (range 1000 " + L + ") (mem (range 352 " + L + "))) " + between + "(return (data (mem (range 1000 " + F + ")) (mem (range (add " +
               from + " " + F + ") " + R + "))))}";
    };
    auto known = [&](const std::string& t) {
        const Value u = passed(t, normal(simplify::cleanup_mems));
        return !has_op(u[u.size() - 1], Op::MEM);
    };
    CHECK(known(text("")));
    // the bytes it was copied from written since; another place's
    CHECK(!known(text("(setmem (range 388 32) 7) ")));
    CHECK(!known(text("", "384")));
}

TEST_CASE("r12 copies: the first bytes of a copy of the call's data are the call's (0x013_LibAssetData's proxy ids)") {
    Fixture f;
    // `bytes b` copied, its length checked, then its first four bytes: compared, returned
    const std::string n = "(mask_shl 7 0 0 (calldataload 68))";
    auto text = [&](i64 least, i64 at) {
        const std::string word = "(mem (range " + std::to_string(at) + " 32))";
        return "{(setmem (range 160 " + n + ") (calldata_bytes 100 " + n + ")) (if (lt " + n + " " + std::to_string(least) + ") {(revert None)} {(if (eq (mask_shl 32 224 -224 " + word +
               ") 7) {(stop)} {(setmem (range 0 32) (mask_shl 32 224 0 " + word + ")) (return (mem (range 0 32)))})})}";
    };
    auto mems = [](Value t) { return simplify::simplify_exps(simplify::cleanup_mems(simplify::simplify_exps(t))); };
    CHECK(!has_op(passed(text(4, 160), mems), Op::MEM));
    CHECK(!has_op(passed(text(36, 192), mems), Op::MEM));
    // (fewer bytes than those by the test; bytes within a word, which the rounds join)
    CHECK(has_op(passed(text(3, 160), mems), Op::MEM));
    CHECK(has_op(passed(text(8, 164), mems), Op::MEM));
}

TEST_CASE("r12 copies: a loop's last word isn't the length before its first (c00035)") {
    Fixture f;
    // an array of n words behind three others: its length at 600 + 96 n, its elements from 632 + 96 n on
    const std::string n = "(calldataload 4)", at = "(add 600 (mul 96 " + n + "))";
    auto text = [&](const std::string& test) {
        return "{(if (lt " + n + " 200) {(if " + test + " {(setmem (range " + at + " 32) 7) (while (lt loop0 " + n + ") {(setmem (range (add 632 (mul 96 " + n +
               ") (mul 32 loop0)) 32) (add 5 loop0)) (continue loopid1 {(setvar loop0 (add 1 loop0))})} loopid1 {(setvar loop0 0)}) (return (data (sized 32 (mem (range " + at +
               " 32))) (sized 32 (mem (range (add 600 (mul 128 " + n + ")) 32)))))} {(stop)})} {(stop)})}";
    };
    // (the length, and the last element, known where there is one)
    const Value u = passed(text("(lt 0 " + n + ")"), normal(simplify::cleanup_mems));
    CHECK(dump_trace(u).find("(return (data (sized 32 7) ") != std::string::npos);
    CHECK(count_op(u, Op::MEM) == 0);
    // whatever n: the last element may be none
    CHECK(count_op(passed(text("(lt (calldataload 36) 20)"), normal(simplify::cleanup_mems)), Op::MEM) > 0);
}

TEST_CASE("r12 copies: a fill guarded by its own length goes out of the if, zeroes are zeroes") {
    Fixture f;
    const std::string n = "(calldataload 4)", fill = "(setmem (range 128 (mul 32 " + n + ")) (calldata_bytes calldatasize (mul 32 " + n + ")))";
    auto ifs = [](const std::string& t) { return count_op(passed("{(setmem (range 128 384) (data (calldata_bytes 4 192) (calldata_bytes 4 192))) " + t +
                                                                 " (return (mem (range 128 384)))}",
                                                                 whole),
                                                          Op::IF); };
    CHECK(ifs("(if " + n + " {" + fill + "} {})") == 0);
    CHECK(ifs("(if (iszero " + n + ") {} {" + fill + "})") == 0);
    // the lines before it stay; another length than the guard's; a branch else
    CHECK(ifs("(if " + n + " {(store 256 0 3 1) " + fill + "} {})") == 1);
    CHECK(ifs("(if (calldataload 36) {" + fill + "} {})") == 1);
    CHECK(ifs("(if (gt " + n + " 3) {" + fill + "} {})") == 1);
    CHECK(ifs("(if " + n + " {" + fill + "} {(store 256 0 3 1)})") == 1);
    // from past the end of the call's data: zeroes
    CHECK(!has_op(passed("{" + fill + " (return (mem (range 128 384)))}", whole), Op::CALLDATA_BYTES));
}
