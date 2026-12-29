// Round 12, T23's rest: what a loop starts from is read as the line before the
// loop reads it - the bytes known at the place of a pointer that two paths met in
// (simplify/mems.cpp, bases_) were dropped before the loop's start was read, and
// a power's exponent taken from the bytes a call returned was one word in the
// tests before the loop and another in the loop: a loop still (c00017, c00060).
// Each pass's input and output run in the trace machine on the same worlds.
#include "r12_loops_support.hpp"

#include "simplify/internal.hpp"

using namespace r12;

namespace {

// tmp194: 96, where the slot 5 is 0 (the word there is 0), else a buffer that holds
// the slot's word: the slot's word on both paths
const std::string kJoin = "(setmem (range 64 32) (sized 32 128)) (if (iszero (storage 256 0 5)) {(setvar tmp194 96)} {(setvar tmp133 (mem (range 64 32))) (setmem (range 64 32) "
                          "(sized 32 (add 64 tmp133))) (setmem (range tmp133 32) (sized 32 (storage 256 0 5))) (setvar tmp194 tmp133)}) ";
const std::string kWord = "(mem (range tmp194 32))";

// memory zeroes where nothing wrote (the word at 96), as at a call's start
struct Fresh {
    Fresh() { simplify::run_flags().fresh = true; }
    ~Fresh() { simplify::run_flags().fresh = false; }
    Fresh(const Fresh&) = delete;
    Fresh& operator=(const Fresh&) = delete;
};
Value whole_fresh(Value t) {
    simplify::SimplifyOptions o;
    o.fresh_memory = true;
    return simplify::simplify_trace(t, o);
}

}  // namespace

TEST_CASE("r12 starts: a loop's start reads what the line before it does (c00017)") {
    Fixture f;
    Fresh fresh;
    auto text = [](const std::string& before) {
        return "{" + kJoin + before + "(while loop0 {(store 256 0 (add 40 loop0) 1) (continue loopid1 {(setvar loop0 (add -1 loop0))})} loopid1 {(setvar loop0 " + kWord +
               ")}) (stop)}";
    };
    const std::string known = "(setvar loop0 (storage 256 0 5))";
    CHECK(dump_trace(passed(text(""), normal(simplify::cleanup_mems))).find(known) != std::string::npos);
    // bytes written where the word may be: the word as memory has it
    CHECK(dump_trace(passed(text("(setmem (range (mask_shl 8 0 0 (calldataload 68)) 32) 0) "), normal(simplify::cleanup_mems))).find(known) == std::string::npos);
}

TEST_CASE("r12 starts: a checked power whose exponent is the byte both paths left (c00060)") {
    Fixture f;
    const std::string e = "(mask_shl 8 0 0 " + kWord + ")", half = "(setvar loop2 (mask_shl 255 1 -1 loop2))", square = "(setvar loop0 (mul loop0 loop0))";
    auto text = [&](const std::string& test) {
        // (past a test: what the bytes at a merged place are is asked with the path's)
        return "{(if (gt (calldataload 36) 9) {(stop)} {" + kJoin + "(if " + test + " {(while (gt loop2 1) {(if (gt loop0 (div -1 loop0)) {(revert None)} {}) (if (mask_shl 1 0 0 loop2) {(continue loopid1 {" + square +
               " (setvar loop1 (mul loop0 loop1)) " + half + "})} {(continue loopid1 {" + square + " (setvar loop1 loop1) " + half + "})})} loopid1 {(setvar loop0 10) (setvar loop1 1) (setvar loop2 " +
               e + ")}) (return (data (sized 32 (mul loop0 loop1))))} {(return (data (sized 32 1)))})})}";
    };
    const Value u = passed(text(e), whole_fresh);
    CHECK(!has_op(u, Op::WHILE));
    CHECK(has_op(u, Op::EXP));
    // no test that there is one: 10 * 1 is no power of 0
    CHECK(has_op(passed(text("(lt (calldataload 4) 9)"), whole_fresh), Op::WHILE));
}
