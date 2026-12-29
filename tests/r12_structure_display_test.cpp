// Round 12, package 7: what the arms of a test joined again leave to print -
// a small number each arm sets, stored in a field of its bits' width and
// zeroes above it (mem/memory.cpp merge_zeros); a line both arms begin with,
// that reads a word of memory a name holds, printed once by the folder
// (output.hpp inline_word_reads); a field of a word shifted down counted as
// wide as it prints (simplify.hpp shown_width). The traces run before and
// after in the trace machine.
#include "r8_support.hpp"

#include "output/output.hpp"
#include "simplify/simplify.hpp"

using namespace pan;
using namespace r8;

namespace S = pan::simplify;

TEST_CASE("r12 display: a small number the arms set, stored in its byte") {
    Fixture fx;
    // x = cd[4] ? 1 : 2, then stor5 = stor5 & ~0xff | x: a byte of the slot,
    // not its two low bits and six bits of zeroes
    const auto stored = [](const std::string& a, const std::string& b, const std::string& keep) {
        const Value t = V(("{(if (calldataload 4) {(setvar tmp1 " + a + ")} {(setvar tmp1 " + b + ")}) " +
                           "(store 256 0 5 (or tmp1 (and " + keep + " (storage 256 0 5)))) (stop)}").c_str());
        const Value u = S::simplify_trace(t);
        CHECK_MESSAGE(same_runs(t, u), dump_trace(u));
        return dump_trace(u);
    };
    const std::string byte = "115792089237316195423570985008687907853269984665640564039457584007913129639680";
    std::string s = stored("1", "2", byte);
    CHECK_MESSAGE(s.find("(store 8 0 5 ") != std::string::npos, s);
    CHECK_MESSAGE(s.find("(store 6 2 5 0)") == std::string::npos, s);
    // a number the field can't hold whole: the bits it has there
    s = stored("1", "300", byte);
    CHECK_MESSAGE(s.find("(store 8 0 5 tmp1)") == std::string::npos, s);
}

TEST_CASE("r12 display: a word's name that both arms' first line reads, printed once") {
    Fixture fx;
    // p = mem[64]; in each arm mem[64] = p + 64 first: the folder prints it
    // once, before the if - the name read once then
    const std::string first = "(setmem (range 64 32) (add 64 tmp1)) ";
    const Value t = V(("{(setmem (range 64 32) 128) (store 256 0 9 1) (setvar tmp1 (mem (range 64 32))) (if (calldataload 4) {" +
                       first + "(store 256 0 5 1) (return (mem (range 64 32)))} {" + first +
                       "(store 256 0 6 1) (return (mem (range 64 32)))})}").c_str());
    const Value folded = output::fold(t);
    REQUIRE(count_op(folded, Op::SETVAR) == 1);
    const Value u = output::inline_word_reads(folded, t);
    INFO(dump_trace(folded) << "\n->\n" << dump_trace(u));
    CHECK(count_op(u, Op::SETVAR) == 0);
    CHECK(same_runs(t, u));
    // the trace's own name, one line reading it before the fold too: as it was
    CHECK(output::inline_word_reads(folded, folded) == folded);
}

TEST_CASE("r12 display: the width of a word's field, as it prints") {
    Fixture fx;
    const output::TraceContext none;
    for (const char* e : {"(mask_shl 64 155 -155 (calldataload 4))", "(mask_shl 33 58 -58 (calldataload 4))",
                          "(mask_shl 160 96 -96 (calldataload 36))"}) {
        const Value v = V(e);
        const Value one[1] = {v};
        const std::string text = output::print_exp(v, none);
        const u64 w = S::shown_width(one);
        CHECK_MESSAGE(w + 3 >= text.size(), text << ": " << w);
        CHECK_MESSAGE(w <= text.size() + 6, text << ": " << w);
    }
}

TEST_CASE("r12 display: a separator written after its length") {
    Fixture fx;
    // c00506's tokenURI, string.concat(base, "/", id): a string of a byte or
    // two, no letter in it - whatever is written before it: the length's
    // write is gone where nothing reads it (package 1)
    const auto text = [&](const std::string& length, const std::string& bytes) {
        return output::print_trace(V(("{(setmem (range 128 32) " + length + ") (setmem (range 160 32) 0x" + bytes +
                                      std::string(64 - bytes.size(), '0') + ") (return (mem (range 128 64)))}").c_str()));
    };
    std::string s = text("1", "2f");
    CHECK_MESSAGE(s.find("mem[160] = '/', Bytes(31, 0)") != std::string::npos, s);
    s = text("2", "3a20");
    CHECK_MESSAGE(s.find("mem[160] = ': ', Bytes(30, 0)") != std::string::npos, s);
    for (const char* n : {"1", "3", "32", "(calldataload 4)"}) {
        s = text(n, "3a20");
        CHECK_MESSAGE(s.find("mem[160] = ': ', Bytes(30, 0)") != std::string::npos, s);
    }
}

TEST_CASE("r12 display: the end of a message") {
    Fixture fx;
    // Compound's requireNoError, `message (code)`: the last bytes of the data
    // are the parenthesis and the zeroes that pad the string
    const auto text = [&](const std::string& data) { return output::print_trace(V(("{(revert (data " + data + "))}").c_str())); };
    const std::string error = "(sized 4 0x08c379a0) (sized 32 32) (sized 32 9) (sized 22 (calldataload 4)) ";
    std::string s = text(error + "(sized 2 0x2028) (sized 1 (calldataload 36)) (sized 1 (calldataload 68)) (sized 6 0x290000000000)");
    CHECK_MESSAGE(s.find("' ('") != std::string::npos, s);
    CHECK_MESSAGE(s.find("')'") != std::string::npos, s);
    CHECK_MESSAGE(s.find("Bytes(5, 0)") != std::string::npos, s);
    CHECK_MESSAGE(s.find("0x29") == std::string::npos, s);
    // no text before it, or not the last: a number
    s = text(error + "(sized 1 (calldataload 36)) (sized 6 0x290000000000)");
    CHECK_MESSAGE(s.find("0x290000000000") != std::string::npos, s);
    s = text(error + "(sized 2 0x2028) (sized 6 0x290000000000) (sized 2 (calldataload 36))");
    CHECK_MESSAGE(s.find("0x290000000000") != std::string::npos, s);
}

TEST_CASE("r12 display: a variable every assignment of which sets one number") {
    Fixture fx;
    const auto vars = [](const std::string& t) {
        const Value v = V(t.c_str()), u = S::cleanup_vars(v);
        CHECK_MESSAGE(same_runs(v, u), dump_trace(v) << "\n->\n" << dump_trace(u));
        return dump_trace(u);
    };
    // Compound's error text: the length's word named at the loop's head, 22
    // before the loop and at the end of its body
    const auto loop = [&](const std::string& in) {
        return vars("{(setvar tmp1 22) (while (lt loop1 tmp1) {(setmem (range (add 100 loop1) 32) (calldataload loop1)) "
                    "(setvar tmp1 " + in + ") (continue loopid9 {(setvar loop1 (add 1 loop1))})} loopid9 {(setvar loop1 0)}) "
                    "(return (mem (range 100 64)))}");
    };
    std::string s = loop("22");
    CHECK_MESSAGE(s.find("tmp1") == std::string::npos, s);
    CHECK_MESSAGE(s.find("(lt loop1 22)") != std::string::npos, s);
    // another number the second time round
    s = loop("20");
    CHECK_MESSAGE(s.find("(lt loop1 tmp1)") != std::string::npos, s);
    // two arms, a third that gives it a call's result
    const auto arms = [&](const std::string& last) {
        return vars("{(if (calldataload 4) {(setvar tmp1 7) (store 256 0 5 1)} {(if (calldataload 36) {(setvar tmp1 7)} {" + last +
                    "})}) (store 256 0 6 tmp1) (stop)}");
    };
    s = arms("(setvar tmp1 7)");
    CHECK_MESSAGE(s.find("(store 256 0 6 7)") != std::string::npos, s);
    s = arms("(call 1 gas (calldataload 68) 0 None None) (setvar tmp1 (call_success 1))");
    CHECK_MESSAGE(s.find("(store 256 0 6 tmp1)") != std::string::npos, s);
}
