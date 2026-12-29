// Round 12, T15: a copy loop whose words are each read as a value of a type
// narrower than a word - an address, a uintN, an intN, a bytesN, a bool - is a
// write of the words so read: WORDS(kind, bits, bytes), `address[](...)`
// (mem/memory.hpp, loops/rewrite.cpp to_setmem).
#include "loops/internal.hpp"
#include "r12_loops_support.hpp"

#include "output/output.hpp"

#include "mem/memory.hpp"

using namespace r12;

namespace {

const char* const kWord = "(mem (range (add 544 (mul 32 loop0)) 32))";
const char* const kFill = "(setmem (range 512 416) (data (calldata_bytes 4 196) (calldata_bytes 70 126) (calldata_bytes 71 94)))";

// `while i < cd[4]: mem[D + 32 i] = read(mem[544 + 32 i]); i++` over the call's
// words (0 to 11 of them), then the memory returned
std::string copy(const std::string& read, const std::string& D = "64") {
    return "{" + std::string(kFill) + " (while (lt loop0 (calldataload 4)) {(setmem (range (add " + D + " (mul 32 loop0)) 32) " + read +
           ") (continue loopid1 {(setvar loop0 (add 1 loop0))})} loopid1 {(setvar loop0 0)}) (return (data (mem (range 32 1200)) (sized 32 loop0)))}";
}
bool one_line(const std::string& text) { return !has_op(passed(text, setmems), Op::WHILE); }

Value ex(const std::string& s) { return V(s.c_str()); }

}  // namespace

TEST_CASE("r12 words: the copies of cleaned words") {
    Fixture f;
    const std::string w = kWord;
    // an address, a uint8, an int24, a bytes4, a bool
    for (const std::string& read :
         {"(mask_shl 160 0 0 " + w + ")", "(mask_shl 8 0 0 " + w + ")", "(signextend 2 " + w + ")", "(mask_shl 32 224 0 " + w + ")", "(bool " + w + ")"}) {
        const Value u = passed(copy(read), setmems);
        CHECK(!has_op(u, Op::WHILE));
        CHECK(count_op(u, Op::WORDS) == 1);
    }
    // two readings, one in the other: of a truth value, a type's bits
    CHECK(count_op(passed(copy("(bool (mask_shl 8 0 0 " + w + "))"), setmems), Op::WORDS) == 2);
    CHECK(count_op(passed(copy("(mask_shl 8 0 0 (mask_shl 160 0 0 " + w + "))"), setmems), Op::WORDS) == 1);
    // words of the calldata, of the storage
    CHECK(count_op(passed(copy("(mask_shl 160 0 0 (calldataload (add 36 (mul 32 loop0))))"), setmems), Op::WORDS) == 1);
    CHECK(count_op(passed(copy("(mask_shl 160 0 0 (storage 256 0 (add 7 loop0)))"), setmems), Op::WORDS) == 1);
    CHECK(count_op(passed(copy("(storage 160 0 (add 7 loop0))"), setmems), Op::WORDS) == 1);
    // the low bytes of a word read alone
    CHECK(count_op(passed(copy("(sized 32 (mem (range (add 556 (mul 32 loop0)) 20)))"), setmems), Op::WORDS) == 1);
    // zero bytes, then those of the word; its first ones, then zeroes
    CHECK(count_op(passed(copy("(data (sized 12 0) (mem (range (add 556 (mul 32 loop0)) 20)))"), setmems), Op::WORDS) == 1);
    CHECK(count_op(passed(copy("(data (mem (range (add 544 (mul 32 loop0)) 4)) (sized 28 0))"), setmems), Op::WORDS) == 1);
    CHECK(count_op(passed(copy("(data (sized 12 0) (calldata_bytes (add 48 (mul 32 loop0)) 20))"), setmems), Op::WORDS) == 1);
    CHECK(count_op(passed(copy("(data (sized 11 0) (mem (range (add 555 (mul 32 loop0)) 21)))"), setmems), Op::WORDS) == 1);
    CHECK(count_op(passed(copy("(data (sized 12 1) (mem (range (add 556 (mul 32 loop0)) 20)))"), setmems), Op::WHILE) == 1);
}

TEST_CASE("r12 words: what isn't a word read as a value stays a loop") {
    Fixture f;
    const std::string w = kWord;
    // bits in the middle, bits moved, no whole number of bytes, the word changed
    CHECK(!one_line(copy("(mask_shl 96 160 -160 " + w + ")")));
    CHECK(!one_line(copy("(mask_shl 96 0 160 " + w + ")")));
    CHECK(!one_line(copy("(mask_shl 5 0 0 " + w + ")")));
    CHECK(!one_line(copy("(add 1 (mask_shl 160 0 0 " + w + "))")));
    CHECK(!one_line(copy("(storage 96 160 (add 7 loop0))")));
    // the source 32 bytes behind what it writes: words the loop wrote read again
    CHECK(!one_line(copy("(mask_shl 160 0 0 " + w + ")", "576")));
    // the source ahead of what it writes, apart or not
    CHECK(one_line(copy("(mask_shl 160 0 0 " + w + ")", "544")));
    CHECK(one_line(copy("(mask_shl 160 0 0 " + w + ")", "512")));
}

TEST_CASE("r12 words: the low bytes of a word that would start below 0") {
    Fixture f;
    auto text = [](const std::string& a) {
        return "{(setmem (range 0 416) (data (calldata_bytes 4 196) (calldata_bytes 70 126) (calldata_bytes 71 94))) (while loop0 {(setmem (range (add 512 (mul 32 loop0)) "
               "32) (sized 32 (mem (range (add " + a + " (mul 32 loop0)) 20)))) (continue loopid1 {(setvar loop0 (add -1 loop0))})} loopid1 {(setvar loop0 (calldataload "
               "4))}) (return (data (mem (range 512 420)) (sized 32 loop0)))}";
    };
    // (down to loop0 = 1: from 32 + a on)
    CHECK(!one_line(text("-21")));
    CHECK(!one_line(text("-32")));
    CHECK(one_line(text("-20")));
    CHECK(one_line(text("0")));
}

TEST_CASE("r12 words: downward, and by another counter") {
    Fixture f;
    // the last word first, 32 (n - 1) down to 0
    const std::string down =
        "{(setmem (range 32 416) (data (calldata_bytes 4 196) (calldata_bytes 70 126) (calldata_bytes 71 94))) (while loop0 {(setmem (range (add 480 (mul 32 "
        "loop0)) 32) (mask_shl 160 0 0 (mem (range (add 32 (mul 32 loop0)) 32)))) (continue loopid1 {(setvar loop0 (add -1 loop0))})} loopid1 {(setvar loop0 "
        "(calldataload 4))}) (return (data (mem (range 32 1000)) (sized 32 loop0)))}";
    CHECK(count_op(passed(down, setmems), Op::WORDS) == 1);
    // three variables, each stepped (7 words at most: the two ranges apart)
    const std::string three =
        "{(setmem (range 32 416) (data (calldata_bytes 4 196) (calldata_bytes 70 126) (calldata_bytes 71 94))) (while (lt loop0 (mask_shl 3 0 0 (calldataload 4))) {(setmem "
        "(range loop1 32) (bool (mem (range loop2 32)))) (continue loopid1 {(setvar loop0 (add 1 loop0)) (setvar loop1 (add 32 loop1)) (setvar loop2 (add 32 "
        "loop2))})} loopid1 {(setvar loop0 0) (setvar loop1 512) (setvar loop2 64)}) (return (data (mem (range 32 1000)) (sized 32 loop1) (sized 32 loop2)))}";
    CHECK(count_op(passed(three, setmems), Op::WORDS) == 1);
}

TEST_CASE("r12 words: a word as another one read as a value") {
    Fixture f;
    using mem::WordKind;
    auto is = [](const std::string& s, WordKind k, i64 bits, const std::string& word) {
        const auto c = mem::as_clean_word(ex(s), nullptr, true);
        INFO(s);
        REQUIRE(c);
        CHECK(c->kind == k);
        CHECK(c->bits == bits);
        CHECK(dump(c->word) == dump(ex(word)));
        CHECK(dump(mem::clean_word(c->kind, c->bits, c->word)) == dump(ex(s)));
    };
    is("(mask_shl 160 0 0 (calldataload 4))", WordKind::Low, 160, "(calldataload 4)");
    is("(storage 160 0 7)", WordKind::Low, 160, "(storage 256 0 7)");
    is("(signextend 2 (calldataload 4))", WordKind::Signed, 24, "(calldataload 4)");
    is("(mask_shl 32 224 0 (calldataload 4))", WordKind::High, 32, "(calldataload 4)");
    is("(bool (calldataload 4))", WordKind::Truth, 1, "(calldataload 4)");
    CHECK(dump(mem::as_clean_word(ex("(mem (range 76 20))"))->word) == dump(ex("(mem (range 64 32))")));
    CHECK(!mem::as_clean_word(ex("(mem (range 11 20))")));
    CHECK(!mem::as_clean_word(ex("(mem (range (calldataload 4) 20))")));
    CHECK(!mem::as_clean_word(ex("(mask_shl 160 0 96 (calldataload 4))")));
    CHECK(!mem::as_clean_word(ex("(mask_shl 7 0 0 (calldataload 4))")));
    CHECK(!mem::as_clean_word(ex("(storage 160 8 7)")));
    CHECK(!mem::as_clean_word(ex("(calldataload 4)")));
    // the first bytes of a word: the word, where more memory may be read
    CHECK(!mem::as_clean_word(ex("(mul (exp 2 224) (mem (range 64 4)))")));
}

TEST_CASE("r12 words: the normal form, the cuts, the merges") {
    Fixture f;
    using mem::WordKind;
    auto low = [](const std::string& b) { return dump(mem::words(WordKind::Low, 160, ex(b))); };
    auto sh = [](const std::string& s) { return dump(ex(s)); };
    // no word, zeroes, one word, constants, words side by side, twice the same reading
    CHECK(low("(mem (range 64 32))") == sh("(sized 32 (mask_shl 160 0 0 (mem (range 64 32))))"));
    CHECK(low("(sized 96 0)") == sh("(sized 96 0)"));
    CHECK(low("(data (sized 32 (calldataload 4)) (sized 32 5))") ==
          sh("(data (sized 32 (mask_shl 160 0 0 (calldataload 4))) (sized 32 5))"));
    CHECK(low("(words 0 160 (mem (range 64 96)))") == sh("(words 0 160 (mem (range 64 96)))"));
    CHECK(low("(words 0 8 (mem (range 64 96)))") == sh("(words 0 8 (mem (range 64 96)))"));
    CHECK(dump(mem::words(WordKind::Low, 8, ex("(words 0 160 (mem (range 64 96)))"))) == sh("(words 0 8 (mem (range 64 96)))"));
    CHECK(dump(mem::words(WordKind::Signed, 8, ex("(words 1 24 (mem (range 64 96)))"))) == sh("(words 1 8 (words 1 24 (mem (range 64 96))))"));

    // whole words of it, the bytes of one
    const Value b = ex("(words 0 160 (mem (range 64 (mul 32 (calldataload 4)))))");
    CHECK(dump(*mem::slice(ex("(words 0 160 (mem (range 64 96)))"), Value::small(32), Value::small(64))) ==
          sh("(sized 32 (mask_shl 160 0 0 (mem (range 96 32))))"));
    CHECK(dump(*mem::slice(ex("(words 0 160 (mem (range 64 96)))"), Value::small(32), Value::small(96))) == sh("(words 0 160 (mem (range 96 64)))"));
    CHECK(dump(*mem::slice(ex("(words 0 160 (mem (range 64 96)))"), Value::small(44), Value::small(64))) == sh("(sized 20 (mask_shl 160 0 0 (mem (range 96 32))))"));
    CHECK(!mem::slice(ex("(words 0 160 (mem (range 64 96)))"), Value::small(20), Value::small(60)));
    CHECK(dump(*mem::width_of(b)) == sh("(mul 32 (calldataload 4))"));
}

TEST_CASE("r12 words: what the memory holds after such a copy, read by later lines") {
    Fixture f;
    // the words written before the copy, read through it: a log of them, no memory
    const std::string t = "{(setmem (range 64 96) (calldata_bytes 100 96)) (while (lt loop0 3) {(setmem (range (add 512 (mul 32 loop0)) 32) (mask_shl 160 0 0 "
                          "(mem (range (add 64 (mul 32 loop0)) 32)))) (continue loopid1 {(setvar loop0 (add 1 loop0))})} loopid1 {(setvar loop0 0)}) (log1 (mem "
                          "(range 512 96)) (calldataload 4)) (return (mem (range 544 32)))}";
    const Value u = passed(t, whole);
    CHECK(!has_op(u, Op::WHILE));
    CHECK(!has_op(u, Op::MEM));
    CHECK(!has_op(u, Op::SETMEM));
}

TEST_CASE("r12 words: a copy whose first word was written alone") {
    Fixture f;
    // `mem[512] = address(mem[64])`, then the words from the second on: one write
    const std::string t = "{(setmem (range 32 416) (data (calldata_bytes 4 196) (calldata_bytes 70 126) (calldata_bytes 71 94))) (setmem (range 512 32) (mask_shl 160 "
                          "0 0 (mem (range 64 32)))) (while (lt loop0 (calldataload 4)) {(setmem (range (add 544 (mul 32 loop0)) 32) (mask_shl 160 0 0 (mem (range "
                          "(add 96 (mul 32 loop0)) 32)))) (continue loopid1 {(setvar loop0 (add 1 loop0))})} loopid1 {(setvar loop0 0)}) (log1 (mem (range 512 (add 32 "
                          "(mul 32 (calldataload 4))))) (calldataload 4)) (return (mem (range 32 1000)))}";
    const Value u = passed(t, whole);
    CHECK(!has_op(u, Op::WHILE));
    CHECK(count_op(u, Op::WORDS) >= 1);
}

TEST_CASE("r12 words: the same number in each word (a new array's pointers to an empty one)") {
    Fixture f;
    const Value u = passed(copy("(sized 32 96)"), setmems);
    CHECK(!has_op(u, Op::WHILE));
    CHECK(count_op(u, Op::WORDS) == 1);
    using mem::WordKind;
    const Value w = ex("(words 4 96 (sized (mul 32 (calldataload 4)) 0))");
    CHECK(mem::words(WordKind::Same, 96, ex("(sized (mul 32 (calldataload 4)) 0)")) == w);
    CHECK(mem::words(WordKind::Same, 96, ex("(mem (range 64 32))")) == ex("(sized 32 96)"));
    CHECK(mem::words(WordKind::Same, 96, ex("(words 4 7 (sized 96 0))")) == ex("(words 4 96 (sized 96 0))"));
    CHECK(*mem::slice(ex("(words 4 96 (sized 320 0))"), Value::small(64), Value::small(96)) == ex("(sized 32 96)"));
    CHECK(*mem::slice(ex("(words 4 96 (sized 320 0))"), Value::small(64), Value::small(128)) == ex("(words 4 96 (sized 64 0))"));
    // an element of the array read back
    const Value v = passed("{(while (lt loop0 (mask_shl 3 0 0 (calldataload 4))) {(setmem (range (add 512 (mul 32 loop0)) 32) (sized 32 96)) (continue loopid1 {(setvar loop0 (add 1 "
                           "loop0))})} loopid1 {(setvar loop0 0)}) (if (gt (mask_shl 3 0 0 (calldataload 4)) 2) {(return (mem (range 576 32)))} {(stop)})}",
                           setmems);
    CHECK(!has_op(v, Op::WHILE));
}

TEST_CASE("r12 words: a copy whose two places nothing tells apart: word by word, in the final text alone") {
    Fixture f;
    auto in_words = [](Value t) {
        loops::RewriteOptions o;
        o.in_words = true;
        return loops::loops_to_setmems(t, o);
    };
    // from S to D = S + 8 * (cd[36] - 5): 40 bytes before it to 48 after it - ranges that meet each way, by less
    // than a word or more
    auto moved = [](const std::string& read, bool down = false) {
        const std::string S = "544", D = "(add 504 (mul 8 (calldataload 36)))", at = down ? "(add -32 (mul 32 loop0))" : "(mul 32 loop0)";
        std::string word = "(mem (range (add " + S + " " + at + ") 32))", v = read;
        v.replace(v.find("W"), 1, word);
        return "{" + std::string(kFill) + " (while " + (down ? "loop0" : "(lt loop0 (calldataload 4))") + " {(setmem (range (add " + D + " " + at + ") 32) " + v +
               ") (continue loopid1 {(setvar loop0 (add " + (down ? "-1" : "1") + " loop0))})} loopid1 {(setvar loop0 " + (down ? "(calldataload 4)" : "0") +
               ")}) (return (data (mem (range 400 700)) (sized 32 loop0)))}";
    };
    for (const bool down : {false, true})
        for (const char* read : {"W", "(mask_shl 160 0 0 W)", "(mask_shl 32 224 0 W)", "(signextend 2 W)", "(bool (mask_shl 8 0 0 W))"}) {
            CHECK(has_op(passed(moved(read, down), setmems), Op::WHILE));
            const Value u = passed(moved(read, down), in_words);
            CHECK(!has_op(u, Op::WHILE));
            CHECK(count_op(u, Op::WORDWISE) == 1);
        }
    // apart: the copy
    CHECK(count_op(passed(copy("(mem (range (add 544 (mul 32 loop0)) 32))"), in_words), Op::WORDWISE) == 0);
    // fewer bytes than a word's at a time: no copy word by word says that - the loop
    auto narrow = [](i64 w) {
        const std::string W = std::to_string(w), at = w == 1 ? "loop0" : "(mul " + W + " loop0)";
        return "{" + std::string(kFill) + " (while (lt loop0 (calldataload 4)) {(setmem (range (add 504 (mul 8 (calldataload 36)) " + at + ") " + W + ") (mem (range (add 544 " + at + ") " + W +
               "))) (continue loopid1 {(setvar loop0 (add 1 loop0))})} loopid1 {(setvar loop0 0)}) (return (data (mem (range 400 700)) (sized 32 loop0)))}";
    };
    for (const i64 w : {1, 4, 20}) CHECK(has_op(passed(narrow(w), in_words), Op::WHILE));
    // n bytes in words, what is past them written over by the next line: the n bytes
    const std::string n = "(mask_shl 7 0 0 (calldataload 68))";
    const std::string bytes = "{" + std::string(kFill) + " (while (lt loop0 " + n + ") {(setmem (range (add 504 (mul 8 (calldataload 36)) loop0) 32) (mem (range (add 544 loop0) 32))) "
                              "(continue loopid1 {(setvar loop0 (add 32 loop0))})} loopid1 {(setvar loop0 0)}) (setmem (range (add 504 (mul 8 (calldataload 36)) " + n +
                              ") 32) 0) (return (mem (range 400 700)))}";
    const Value v = passed(bytes, in_words);
    CHECK(count_op(v, Op::WORDWISE) == 1);
    CHECK(dump_trace(v).find(n + ") (wordwise") != std::string::npos);
    // the simplifier's text
    CHECK(count_op(passed(moved("W"), whole), Op::WORDWISE) == 1);
    // the last word first, then the others down to the first: until the counter is 32 (c01100's split)
    auto back = [](const std::string& D, const std::string& L = "(add 32 (mask_shl 3 0 5 (calldataload 4)))") {
        return "{" + std::string(kFill) + " (setmem (range (add " + D + " " + L + ") 32) (mem (range (add 512 " + L + ") 32))) (while (add -32 loop0) {(setmem (range (add -32 " + D +
               " loop0) 32) (mem (range (add 480 loop0) 32))) (continue loopid1 {(setvar loop0 (add -32 loop0))})} loopid1 {(setvar loop0 " + L +
               ")}) (return (mem (range 400 900)))}";
    };
    const Value w = passed(back("(add 472 (mul 8 (calldataload 36)))"), normal(in_words));
    CHECK(!has_op(w, Op::WHILE));
    CHECK(count_op(w, Op::WORDWISE) == 1);
    CHECK(count_op(w, Op::SETMEM) == count_op(V(("{" + std::string(kFill) + "}").c_str()), Op::SETMEM) + 1);
    CHECK(!has_op(passed(back("1200"), setmems), Op::WHILE));
    // a start that isn't whole words from the end: no number of steps
    CHECK(loops::induction(V("(while (add -32 loop0) {(setmem (range loop0 32) 1) (continue loopid1 {(setvar loop0 (add -32 loop0))})} loopid1 {(setvar loop0 (calldataload 4))})"))->trips.nil());
}

TEST_CASE("r12 words: a copy counted from a pointer two paths set, bounded by the line that read there") {
    Fixture f;
    auto in_words = [](Value t) {
        loops::RewriteOptions o;
        o.in_words = true;
        return loops::loops_to_setmems(t, o);
    };
    // (the elements of an array a call returned: from p + k + 64, k and n words
    // of that memory the code checked, to 32 * n past it - nothing but the read of
    // mem[p] says that p is no place near 2^256)
    auto text = [](const std::string& read) {
        return "{(setvar tmp8 (add 512 (mask_shl 5 0 5 (calldataload 36)))) (if (calldataload 4) {(setvar tmp4 96)} {(setvar tmp4 (add tmp8 " + read + "))}) "
               "(setvar tmp3 (mem (range tmp4 32))) (setvar tmp5 (mask_shl 6 0 0 (mem (range (add 32 tmp4) 32)))) (setvar tmp6 (mask_shl 3 0 0 (calldataload 68))) "
               "(setmem (range 4096 32) (sized 32 tmp3)) "
               "(while (lt loop1 (add 64 tmp4 tmp5 (mul 32 tmp6))) {(setmem (range loop0 32) (mem (range loop1 32))) (continue loopid1 {(setvar loop0 (add 32 "
               "loop0)) (setvar loop1 (add 32 loop1))})} loopid1 {(setvar loop0 (add 256 tmp8)) (setvar loop1 (add 64 tmp4 tmp5))}) (return (mem (range 512 1024)))}";
    };
    CHECK(!has_op(passed(text("(mask_shl 5 0 5 (calldataload 100))"), in_words), Op::WHILE));
    CHECK(!has_op(passed(text("(calldataload 100)"), in_words), Op::WHILE));
}

TEST_CASE("r12 words: a copy of as many bytes as each path wrote, or a number of them") {
    Fixture f;
    auto in_words = [](Value t) {
        loops::RewriteOptions o;
        o.in_words = true;
        return loops::loops_to_setmems(t, o);
    };
    // (what two paths return: an array of n words, n nothing checked but the
    // gas of its zeroes, or nothing)
    auto text = [](const std::string& write, const std::string& other) {
        return "{(setvar tmp2 (calldataload 36)) (if (calldataload 4) {(setvar tmp5 1024)" + write + " (setvar tmp22 (mul 32 tmp2))} {(setvar tmp5 2048)" + other +
               "}) (while (lt loop1 tmp22) {(setmem (range (add 4096 loop1) 32) (mem (range (add 32 tmp5 loop1) 32))) (continue loopid1 {(setvar loop1 (add 32 "
               "loop1))})} loopid1 {(setvar loop1 0)}) (return (mem (range 4096 512)))}";
    };
    const std::string zeroes = " (setmem (range 1056 (mul 32 tmp2)) (sized (mul 32 tmp2) 0))";
    CHECK(!has_op(passed(text(zeroes, " (setvar tmp22 0)"), in_words), Op::WHILE));
    // (as many as another word; one that was changed since; a path that says nothing of it)
    CHECK(has_op(passed(text(" (setmem (range 1056 (mul 32 (calldataload 68))) (sized (mul 32 (calldataload 68)) 0))", " (setvar tmp22 0)"), in_words), Op::WHILE));
    CHECK(has_op(passed(text(zeroes + " (setvar tmp2 (calldataload 68))", " (setvar tmp22 0)"), in_words), Op::WHILE));
    CHECK(has_op(passed(text(zeroes, " (setvar tmp22 (calldataload 100))"), in_words), Op::WHILE));
}

TEST_CASE("r12 words: the copies alone, once every pass has run: a value the loop leaves only where something reads it (c00099)") {
    Fixture f;
    auto last = [](const std::string& t) {
        return passed(t, [](Value v) {
            loops::RewriteOptions o;
            o.in_words = true;
            return loops::loops_to_setmems(v, o);
        });
    };
    auto text = [](const std::string& more, const std::string& trips = "(mask_shl 7 0 0 (calldataload 68))") {
        return "{(setmem (range 64 32) 512) (setvar tmp1 (mem (range 64 32))) (while (lt loop0 " + trips +
               ") {(setmem (range (add 68 tmp1 loop0) 32) (storage 256 0 (add 9 loop1))) (continue loopid1 {(setvar loop0 (add 32 loop0)) (setvar loop1 (add 1 "
               "loop1))})} loopid1 {(setvar loop0 0) (setvar loop1 0)}) (return (data (mem (range 512 300)) (sized 32 " + more + ")))}";
    };
    const Value u = last(text("1")), v = last(text("loop1"));
    CHECK(!has_op(u, Op::WHILE));
    CHECK(count_op(u, Op::SETVAR) == 1);
    // (read by the next line alone: as that value there)
    CHECK(!has_op(v, Op::WHILE));
    CHECK(count_op(v, Op::SETVAR) == 1);
    CHECK(dump_trace(v).find("loop1") == std::string::npos);
    // the line after the loop alone reads it: as that value there (`if idx > n: mem[p + n] = 0`)
    const std::string n = "(mask_shl 7 0 0 (calldataload 68))";
    auto rest = [&](const std::string& more) {
        return "{(setmem (range 64 32) 512) (setvar tmp1 (mem (range 64 32))) (while (lt loop0 " + n +
               ") {(setmem (range (add 68 tmp1 loop0) 32) (storage 256 0 (add 9 loop1))) (continue loopid1 {(setvar loop0 (add 32 loop0)) (setvar loop1 (add 1 "
               "loop1))})} loopid1 {(setvar loop0 0) (setvar loop1 0)}) (if (gt loop0 " + n + ") {(setmem (range (add 68 tmp1 " + n + ") 32) 0)} {}) " + more +
               "(return (mem (range 512 300)))}";
    };
    CHECK(count_op(last(rest("")), Op::SETVAR) == 1);
    CHECK(count_op(last(rest("(store 256 0 5 loop0) ")), Op::SETVAR) == 2);
    // not its other rewrites: a loop that runs once stays
    const std::string once = "{(while (lt loop0 1) {(store 256 0 5 loop0) (continue loopid1 {(setvar loop0 (add 1 loop0))})} loopid1 {(setvar loop0 0)}) (stop)}";
    CHECK(has_op(last(once), Op::WHILE));
    CHECK(!has_op(passed(once, setmems), Op::WHILE));
}

TEST_CASE("r12 words: a value a loop leaves in a variable that others set anew is dropped (Wyvern's copies)") {
    Fixture f;
    auto last = [](const std::string& t) {
        return passed(t, [](Value v) {
            loops::RewriteOptions o;
            o.in_words = true;
            return loops::loops_to_setmems(v, o);
        });
    };
    // two loops that share their counter, each setting it anew
    const std::string n = "(mask_shl 7 0 0 (calldataload 68))", loop = "(while (lt loop0 " + n + ") {(setmem (range (add 512 loop0) 32) (calldataload (add 4 loop0))) "
                                                                       "(continue loopid1 {(setvar loop0 (add 32 loop0))})} loopid1 {(setvar loop0 0)}) ";
    auto second = [](const std::string& start) {
        return "(while (lt loop0 9) {(store 256 0 loop0 7) (continue loopid2 {(setvar loop0 (add 1 loop0))})} loopid2 {(setvar loop0 " + start + ")}) ";
    };
    const std::string end = "(return (mem (range 512 128)))";
    CHECK(count_op(last("{" + loop + second("5") + end + "}"), Op::SETVAR) == 2);
    CHECK(count_op(last("{" + loop + second("loop0") + end + "}"), Op::SETVAR) == 3);
    // what each loop leaves, by the walk alone
    auto leaves = [](const std::string& text, usize line = 0) {
        const Value t = V(text.c_str());
        const loops::detail::Live live(t);
        return live.after(t[u32(line)], V("loop0"));
    };
    CHECK(!leaves("{" + loop + end + "}"));
    CHECK(!leaves("{" + loop + second("5") + end + "}"));
    CHECK(leaves("{" + loop + second("(add 1 loop0)") + end + "}"));
    CHECK(leaves("{" + loop + "(if (calldataload 4) {(setvar loop0 1)} {(stop)}) (store 256 0 1 loop0) " + "(stop)}") == false);
    CHECK(leaves("{" + loop + "(if (calldataload 4) {(setvar loop0 1)} {}) (store 256 0 1 loop0) " + "(stop)}"));
    CHECK(leaves("{" + loop + "(if (calldataload 4) {(store 256 0 1 loop0)} {}) (stop)}"));
    // in the body of another: read by its next iteration, unless each way back sets it
    auto within = [&](const std::string& sets) {
        const Value t = V(("{(while (lt loop1 3) {(store 256 0 40 loop0) " + loop + "(continue loopid3 {(setvar loop1 (add 1 loop1))" + sets +
                           "})} loopid3 {(setvar loop1 0) (setvar loop0 0)}) (stop)}").c_str());
        return loops::detail::Live(t).after(t[0][1][1], V("loop0"));
    };
    CHECK(within(""));
    CHECK(!within(" (setvar loop0 0)"));
    CHECK(within(" (setvar loop0 (add 2 loop0))"));
}

TEST_CASE("r12 words: a word the loop starts from read by the name that holds it; a length that is the larger of two: the loop") {
    Fixture f;
    auto last = [](const std::string& t) {
        return passed(t, [](Value v) {
            loops::RewriteOptions o;
            o.in_words = true;
            return loops::loops_to_setmems(v, o);
        });
    };
    // the word of memory at 512 in tmp2, then copied down by 32 from it
    auto down = [](const std::string& between) {
        return "{" + std::string(kFill) + " (setmem (range 512 32) (mask_shl 7 0 0 (calldataload 68))) (setvar tmp2 (mem (range 512 32))) " + between +
               "(while (ge loop0 32) {(setmem (range loop1 32) (mem (range loop2 32))) (continue loopid1 {(setvar loop0 (add -32 loop0)) (setvar loop1 (add 32 loop1)) "
               "(setvar loop2 (add 32 loop2))})} loopid1 {(setvar loop0 (mem (range 512 32))) (setvar loop1 (add 1000 (mul 8 (calldataload 36)))) (setvar loop2 544)}) "
               "(return (data (mem (range 512 900)) (sized 32 tmp2)))}";
    };
    auto reads_512 = [](Value v) {
        const std::string t = dump_trace(v);
        usize n = 0;
        for (usize at = 0; (at = t.find("(mem (range 512 32))", at)) != std::string::npos; ++at) ++n;
        return n;
    };
    const Value u = last(down(""));
    CHECK(!has_op(u, Op::WHILE));
    CHECK(reads_512(u) == 1);
    // (its last bytes written since: another word)
    CHECK(reads_512(last(down("(setmem (range 540 4) 64) "))) > 1);
    // an end a line before named: `tmp3 = s + 32 * n`, `while idx < tmp3 + 32` from s + 32 on - n words
    {
        const std::string S = "(add 480 (mask_shl 5 0 0 (calldataload 36)))", N = "(mask_shl 4 0 0 (calldataload 4))";
        auto up_to = [&](const std::string& between) {
            return "{" + std::string(kFill) + " (setvar tmp1 " + S + ") (setvar tmp2 " + N + ") (setvar tmp3 (add tmp1 (mul 32 tmp2))) " + between +
                   "(while (lt loop0 (add 32 tmp3)) {(setmem (range loop1 32) (mem (range loop0 32))) (continue loopid1 {(setvar loop0 (add 32 loop0)) (setvar loop1 (add 32 "
                   "loop1))})} loopid1 {(setvar loop0 (add 32 tmp1)) (setvar loop1 (add 700 (mul 8 (calldataload 36))))}) (return (mem (range 512 900)))}";
        };
        const Value named = last(up_to(""));
        CHECK(!has_op(named, Op::WHILE));
        CHECK(dump_trace(named).find("(range (add 32 tmp1) (mul 32 tmp2))") != std::string::npos);
        CHECK(has_op(last(up_to("(setvar tmp2 1) ")), Op::WHILE));
        // (made of the loop's own counter, as it was before the loop)
        std::string own = up_to("(setvar loop0 9) ");
        own.replace(own.find("(setvar tmp3 (add tmp1 "), 23, "(setvar loop0 40) (setvar tmp3 (add loop0 tmp1 ");
        CHECK(has_op(last(own), Op::WHILE));
    }
    // a run of the call's data up to an end that may stand before its start
    const std::string cut = "{(while (lt loop0 (calldataload 36)) {(setmem (range loop1 32) (calldataload loop0)) (continue loopid1 {(setvar loop0 (add 32 loop0)) (setvar loop1 "
                            "(add 32 loop1))})} loopid1 {(setvar loop0 (mask_shl 5 0 0 (calldataload 4))) (setvar loop1 512)}) (return (mem (range 512 64)))}";
    CHECK(has_op(last(cut), Op::WHILE));
}

TEST_CASE("r12 words: a held word cast whole in an array's bytes is its name cast so, not zeroes and its low bytes (c00808)") {
    Fixture f;
    // the address at a place that isn't a constant, hashed into a key, then in the data returned
    const std::string at = "(add 512 (mask_shl 8 0 0 (calldataload 4)))", cast = "(sized 12 0) (mem (range (add 524 (mask_shl 8 0 0 (calldataload 4))) 20))";
    const Value u = passed("{(setmem (range " + at + " 32) (sized 32 (mask_shl 160 0 0 (calldataload 68)))) (store 256 0 (sha3 " + cast + " (sized 32 8)) 1) (return (data (arr 64 (sized 32 7) " +
                               cast + ")))}",
                           [](Value t) { return simplify::name_values(t); });
    const std::string last = dump(u[u.size() - 1]);
    CHECK(last.find("(mem ") == std::string::npos);
    CHECK(last.find("(sized 12 0)") == std::string::npos);
    CHECK(last.find("(mask_shl 160 0 0 tmp") != std::string::npos);
}

TEST_CASE("r12 forms: the truth of a difference is a comparison (c00525's search, c00086's)") {
    Fixture f;
    auto line = [](const std::string& cond) {
        const std::string t = output::print_trace(V(("{(if " + cond + " {(stop)} {})}").c_str()));
        const auto from = t.find_first_not_of(' ');
        return t.substr(from, t.find('\n') - from);
    };
    CHECK(line("(add (calldataload 4) (mul -1 (calldataload 36)))") == "if cd[4] != cd[36]:");
    CHECK(line("(bool (add (calldataload 4) (mul -1 (calldataload 36))))") == "if cd[4] != cd[36]:");
    CHECK(line("(iszero (add (calldataload 4) (mul -1 (calldataload 36)) (mul -3 (calldataload 68))))") == "if cd[4] == cd[36] + 3 * cd[68]:");
    CHECK(line("(add -1 (calldataload 4))") == "if cd[4] != 1:");
    CHECK(line("(iszero (add 276 (calldataload 4) (mul -1 (calldataload 36))))") == "if cd[4] + 276 == cd[36]:");
    // a sum's truth, a word's
    CHECK(line("(add (calldataload 4) (calldataload 36))") == "if cd[4] + cd[36]:");
    CHECK(line("(calldataload 4)") == "if cd[4]:");
}
