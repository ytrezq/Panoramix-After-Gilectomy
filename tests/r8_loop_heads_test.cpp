// Round 8: a loop's head verified by the memory pass's own walk
// (simplify/mems.cpp verified_head).
//
// What holds at a loop's head in every iteration was what the loop's summary
// leaves of the state before it and the floors a walk with the path's facts
// alone keeps. A write through a pointer read from memory is anywhere for
// both - they know no word of the memory: a body that fills the structs it
// allocates through their fields lost the free pointer's floor at its head,
// and every piece of memory with it (c00904's market loop: forty pointers of
// an iteration with no relation, `_3990 = mem[64]` ... `_3992 = mem[64]`, a
// delegatecall's data `mem[mem[64] len _4048 - mem[64] + 68]` - the one
// regression round 6 left).
//
// The forward walk knows the memory. The pieces the summary couldn't place
// a write against and the floors before the loop are a hypothesis for the
// head; a copy of the walk walks the body from it; what is unchanged at
// every CONTINUE, and where the body ends without one, holds at every head
// (by induction) and after the loop; the rest is dropped and the body walked
// again, until nothing is.
//
// Each memory pass is checked by running the trace before and after in the
// trace machine on random worlds.
#include "r8_support.hpp"

using namespace pan;
using namespace r8;

namespace {

// the free pointer at 512, a word kept at 128 (below it)
const std::string kHead = "{(setmem (range 64 32) (sized 32 512)) (setmem (range 128 32) (sized 32 (calldataload 36)))";
// an iteration: 64 bytes allocated, a field given `ptr`, a word written
// through the pointer read back from the field
std::string loop(const std::string& ptr, const std::string& rest = "") {
    return " (while (lt loop0 3) {(setvar tmp1 (mem (range 64 32))) (setmem (range 64 32) (sized 32 (add 64 tmp1)))"
           " (setmem (range tmp1 32) (sized 32 " + ptr + "))"
           " (setmem (range (mem (range tmp1 32)) 32) (sized 32 loop0))" + rest +
           " (continue loopid1 {(setvar loop0 (add 1 loop0))})} loopid1 {(setvar loop0 0)})";
}

}  // namespace

TEST_CASE("r8 loop heads: a write through a pointer the iteration stored misses what lies below the free pointer") {
    Fixture fx;
    // the field holds a place in the allocation: the write through it is
    // there, the word at 128 stays through every iteration
    Value u = mems((kHead + loop("(add 32 tmp1)") + " (return (mem (range 128 32)))}").c_str());
    CHECK_MESSAGE(!has_op(last(u), Op::MEM), dump_trace(u));
    // ... and the free pointer keeps its floor: a write at it past the loop
    // misses the word too
    u = mems((kHead + loop("(add 32 tmp1)") +
              " (setvar tmp2 (mem (range 64 32))) (setmem (range tmp2 32) (sized 32 7)) (return (mem (range 128 32)))}")
                 .c_str());
    CHECK_MESSAGE(!has_op(last(u), Op::MEM), dump_trace(u));
}

TEST_CASE("r8 loop heads: not a pointer the contract is given, not a word a path that leaves the loop writes") {
    Fixture fx;
    // the field holds a word of the calldata: the write through it is anywhere
    Value u = mems((kHead + loop("(calldataload 68)") + " (return (mem (range 128 32)))}").c_str());
    CHECK_MESSAGE(has_op(last(u), Op::MEM), dump_trace(u));
    // the field holds 128 and the path that leaves the loop (no CONTINUE)
    // writes through it: the word isn't what it was after the loop
    const std::string body =
        " (while (lt loop0 3) {(setvar tmp1 (mem (range 64 32))) (setmem (range 64 32) (sized 32 (add 64 tmp1)))"
        " (setmem (range tmp1 32) (sized 32 128))"
        " (if (lt (calldataload 4) 5) {(setmem (range (mem (range tmp1 32)) 32) (sized 32 5))}"
        " {(continue loopid1 {(setvar loop0 (add 1 loop0))})})} loopid1 {(setvar loop0 0)})";
    u = mems((kHead + body + " (return (mem (range 128 32)))}").c_str());
    const Value r = last(u);
    CHECK_MESSAGE((has_op(r, Op::MEM) || !has_op(r, Op::CALLDATALOAD)), dump_trace(u));
    // the free pointer lowered in an iteration: no floor past the loop, the
    // write at it may meet the word
    const std::string lowers =
        " (while (lt loop0 3) {(setvar tmp1 (mem (range 64 32))) (setmem (range 64 32) (sized 32 (calldataload 100)))"
        " (setmem (range (mem (range 64 32)) 32) (sized 32 loop0))"
        " (continue loopid1 {(setvar loop0 (add 1 loop0))})} loopid1 {(setvar loop0 0)})";
    u = mems((kHead + lowers + " (return (mem (range 128 32)))}").c_str());
    CHECK_MESSAGE(has_op(last(u), Op::MEM), dump_trace(u));
}
