// Round 8: what a copy in words leaves, and a copy nothing reads
// (simplify/mems.cpp word_copied, unread_copy).
//
// A loop that copies L bytes of memory in words to a place right past them
// - the data of a call made of a buffer that ends where the free pointer is:
// `mem[p + L + idx] = mem[p + idx]` while idx < L (the user's bytecode,
// `unknowna1305b17`: the relayed call's data, the calldata's bytes and the
// sender's 20 after them) - reads, in its last word, bytes its first
// iteration wrote. No one SETMEM is what it does - the bytes past L, fewer
// than 32, depend on whether L is over 32 - so it stayed a loop, the call's
// data raw memory, every write before it kept by the loop's reads.
//
// What it leaves in the first L bytes is known: the source's as they were.
// The forward walk knows it past the loop (the call reads what the buffer
// held), and the backward walk drops the write of a copy nothing reads -
// whatever the loop itself reads of it - which leaves a loop that only moves
// its counter, dropped by loops_to_setmems.
//
// Each pass is checked by running the trace before and after in the trace
// machine on random worlds (the lengths: 0 to 63 bytes, both sides of a
// word).
#include "r8_support.hpp"

using namespace pan;
using namespace r8;

namespace {

// L: a length of 0 to 63 bytes
const std::string kL = "(and 63 (calldataload 4))";

// a buffer of L bytes of the calldata at `src`, copied in words to `dst`
std::string copy(const std::string& src, const std::string& dst) {
    return "{(setmem (range " + src + " " + kL + ") (calldata_bytes 36 " + kL + "))"
           " (while (lt loop1 " + kL + ") {(setmem (range (add " + dst + " loop1) 32) (sized 32 (mem (range (add " + src +
           " loop1) 32)))) (continue loopid1 {(setvar loop1 (add 32 loop1))})} loopid1 {(setvar loop1 0)})";
}
// the call whose data is L bytes at `at`
std::string call(const std::string& at) {
    return " (call 1 gas 0xdead 0 (mem (range " + at + " " + kL + ")) None)";
}

}  // namespace

TEST_CASE("r8 copy tails: a call reads what a copy in words to right past its source copied") {
    Fixture fx;
    const std::string dst = "(add 512 " + kL + ")";
    Value u = mems((copy("512", dst) + call(dst) + " (stop)}").c_str());
    const Value c = find_line(u, Op::CALL);
    REQUIRE(!c.nil());
    CHECK_MESSAGE(!has_op(c, Op::MEM), dump_trace(u));
    // (its write read by nothing: gone, with the buffer's)
    CHECK_MESSAGE(count_op(u, Op::SETMEM) == 0, dump_trace(u));
    // the whole simplifier: no loop left
    u = whole((copy("512", dst) + call(dst) + " (stop)}").c_str());
    CHECK_MESSAGE(!has_op(u, Op::WHILE), dump_trace(u));
    CHECK_MESSAGE(count_op(u, Op::MEM) == 0, dump_trace(u));
    // a destination below the source: the same (each word read before the
    // iterations after it write)
    u = mems((copy("520", "512") + call("512") + " (stop)}").c_str());
    const Value c2 = find_line(u, Op::CALL);
    REQUIRE(!c2.nil());
    CHECK_MESSAGE(!has_op(c2, Op::MEM), dump_trace(u));
}

TEST_CASE("r12 copy tails: words the memory pass doesn't know in the bytes copied") {
    Fixture fx;
    // transfer(recipient, amount), the recipient read from a struct below the
    // buffer: 68 bytes at 512 copied to 580, the call's data
    const auto text = [](const std::string& word) {
        return "{(setmem (range 512 4) (sized 4 0xa9059cbb)) (setmem (range 516 32) (sized 32 (mask_shl 160 0 0 (mem (range " + word +
               " 32))))) (setmem (range 548 32) (sized 32 (calldataload 36)))"
               " (while (lt loop1 68) {(setmem (range (add 580 loop1) 32) (sized 32 (mem (range (add 512 loop1) 32))))"
               " (continue loopid1 {(setvar loop1 (add 32 loop1))})} loopid1 {(setvar loop1 0)})"
               " (call 1 gas 0xdead 0 (mem (range 580 68)) None) (stop)}";
    };
    const std::string below = "(add 128 (mask_shl 3 5 0 (calldataload 4)))";
    Value u = mems(text(below).c_str());
    Value c = find_line(u, Op::CALL);
    REQUIRE(!c.nil());
    // (its data the selector, the word read where it was read, the amount)
    CHECK_MESSAGE(has_op(c, Op::CALLDATALOAD), dump_trace(u));
    u = whole(text(below).c_str());
    CHECK_MESSAGE(!has_op(u, Op::WHILE), dump_trace(u));
    // a word the copy writes over: the call's data as memory holds it
    u = mems(text("608").c_str());
    c = find_line(u, Op::CALL);
    REQUIRE(!c.nil());
    CHECK_MESSAGE(!has_op(c, Op::CALLDATALOAD), dump_trace(u));
}

TEST_CASE("r8 copy tails: not a copy that reads what it wrote within its L bytes") {
    Fixture fx;
    // the destination 8 bytes past the source: the second word read holds
    // bytes the first iteration wrote - the call's data isn't the buffer's
    Value u = mems((copy("512", "520") + call("520") + " (stop)}").c_str());
    const Value c = find_line(u, Op::CALL);
    REQUIRE(!c.nil());
    CHECK_MESSAGE(has_op(c, Op::MEM), dump_trace(u));
    CHECK(has_op(u, Op::WHILE));
}

TEST_CASE("r8 copy tails: the copy stays where something may read what it wrote") {
    Fixture fx;
    const std::string dst = "(add 512 " + kL + ")";
    // the bytes past L read after the loop: what the last word left there
    Value u = mems((copy("512", dst) + call(dst) + " (return (mem (range (add 512 (mul 2 " + kL + ")) 32)))}").c_str());
    const Value w = find_line(u, Op::WHILE);
    REQUIRE(!w.nil());
    CHECK_MESSAGE(has_op(w[1], Op::SETMEM), dump_trace(u));
    // a read past the loop at a place made of its counter (its last value)
    u = mems((copy("512", dst) + " (return (mem (range (add 480 " + kL + " loop1) 32)))}").c_str());
    const Value w2 = find_line(u, Op::WHILE);
    REQUIRE(!w2.nil());
    CHECK_MESSAGE(has_op(w2[1], Op::SETMEM), dump_trace(u));
    // a read no floor places apart from the copy
    u = mems((copy("512", dst) + " (return (mem (range (calldataload 100) 32)))}").c_str());
    const Value w3 = find_line(u, Op::WHILE);
    REQUIRE(!w3.nil());
    CHECK_MESSAGE(has_op(w3[1], Op::SETMEM), dump_trace(u));
    // ... and goes where the reads past it are apart from it
    u = mems((copy("512", dst) + " (return (mem (range 128 32)))}").c_str());
    const Value w4 = find_line(u, Op::WHILE);
    CHECK_MESSAGE((w4.nil() || !has_op(w4[1], Op::SETMEM)), dump_trace(u));
}
