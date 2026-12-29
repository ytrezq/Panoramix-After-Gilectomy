// Round 12, package 7: a word written over in part, and put back
// (simplify/mems.cpp put_back). Solady's approve lays its frame over the scratch
// words and the first 20 bytes of the free pointer's, and clears them past the
// call, `mem[52 len 32] = 0`: the word is the pointer again, not `uint96(..)` of
// it, where something says that it is below 2^96 - a test of the path, bytes
// read or written from it on, the arms that made it. Each trace is run before and
// after in the trace machine on random worlds; beside each what nothing bounds.
#include "r8_support.hpp"

using namespace pan;
using namespace r8;

namespace {

// `p` in the word at 64, a frame over its first bytes read by a log, the bytes
// cleared: what the word holds then, returned
std::string framed(const std::string& before, const std::string& p, const std::string& at = "52", const std::string& clear = "") {
    return "{" + before + " (setmem (range 64 32) (sized 32 " + p + ")) (setmem (range " + at + " 32) (sized 32 (calldataload 36)))"
           " (log0 (mem (range 16 80))) " + (clear.empty() ? "(setmem (range " + at + " 32) (sized 32 0))" : clear) +
           " (return (mem (range 64 32)))}";
}

// the last line that reads the word at 64 - the return, or a loop's second log -
// reads the last bytes of p, or memory as it is: not p itself
bool cut(const std::string& text) {
    const std::string s = dump_trace(mems(text.c_str()));
    const usize ret = s.find("(return "), at = ret != std::string::npos ? ret : s.rfind("(log0 ");
    return s.find("(mask_shl ", at) != std::string::npos || s.find("(mem ", at) != std::string::npos;
}

}  // namespace

TEST_CASE("r12 words put back: a pointer a test of the path bounds") {
    Fixture fx;
    const std::string test = "(if (gt (add 64 (calldataload 4)) 0xffffffffffffffff) {(revert None)} {})";
    CHECK(cut(framed("", "(calldataload 4)")));
    CHECK(cut(framed("", "(add 64 (calldataload 4))")));
    const Value u = mems(framed(test, "(add 64 (calldataload 4))").c_str());
    CHECK_MESSAGE(dump_trace(u).find("(return (sized 32 (add 64 (calldataload 4))))") != std::string::npos, dump_trace(u));
    // cleared by both arms of the test past the call
    CHECK(!cut(framed(test, "(add 64 (calldataload 4))", "52",
                      "(if (calldataload 68) {(setmem (range 52 32) (sized 32 0))} {(if (calldataload 100) {(revert None)} {}) "
                      "(setmem (range 52 32) (sized 32 0))})")));
    // not cleared, or cleared in part
    CHECK(cut(framed(test, "(add 64 (calldataload 4))", "52", "(setmem (range 52 28) (sized 28 0))")));
    CHECK(cut(framed(test, "(add 64 (calldataload 4))", "52", "(setmem (range 52 32) (sized 32 1))")));
}

TEST_CASE("r12 words put back: a pointer that was a place") {
    Fixture fx;
    const std::string set = "(setvar tmp1 (calldataload 4)) ", read = "(store 256 0 1 (mem (range tmp1 32))) ";
    CHECK(cut(framed(set, "(add 64 tmp1)")));
    CHECK(!cut(framed(set + read, "(add 64 tmp1)")));
    CHECK(!cut(framed(set + "(setmem (range tmp1 32) (sized 32 7)) ", "(add 64 tmp1)")));
    // what may be no byte says nothing, nor what another path read
    CHECK(cut(framed(set + "(setmem (range tmp1 (calldataload 100)) (calldata_bytes 0 (calldataload 100))) ", "(add 64 tmp1)")));
    CHECK(cut(framed(set + "(if (calldataload 68) {" + read + "} {}) ", "(add 64 tmp1)")));
    CHECK(!cut(framed(set + "(if (mem (range tmp1 32)) {(store 256 0 2 5)} {}) ", "(add 64 tmp1)")));
    // eleven bytes past it are no word of it; six bytes left of the pointer:
    // below 2^48 as a place, not with a size that may be more
    CHECK(!cut(framed(set + read, "tmp1", "58")));
    CHECK(cut(framed(set + read, "(add tmp1 (calldataload 68))", "58")));
}

TEST_CASE("r12 words put back: a pointer two arms made") {
    Fixture fx;
    const std::string set = "(setvar tmp1 (calldataload 4)) (store 256 0 1 (mem (range tmp1 32))) ";
    const auto arms = [&](const std::string& t, const std::string& e) {
        return set + "(if (calldataload 68) {" + t + "} {" + e + "}) ";
    };
    CHECK(!cut(framed(arms("(setvar tmp5 (add 32 tmp1))", "(setvar tmp5 (add 64 tmp1))"), "tmp5")));
    CHECK(cut(framed(arms("(setvar tmp5 (add 32 tmp1))", "(setvar tmp5 (calldataload 100))"), "tmp5")));
    // read in the one arm that gives it to the pointer
    CHECK(!cut(framed(arms("(setvar tmp5 tmp1)", "(setvar tmp6 (calldataload 100)) (store 256 0 2 (mem (range tmp6 32))) (setvar tmp5 (add 96 tmp6))"),
                      "tmp5")));
}

TEST_CASE("r12 words put back: a loop that sets the pointer anew") {
    Fixture fx;
    // tmp1 read before the loop, set again in it: the word is not known by that
    const auto loop = [](const std::string& body) {
        return "{(setvar tmp1 (calldataload 4)) (store 256 0 1 (mem (range tmp1 32))) (while (lt loop1 3) {" + body +
               " (setmem (range 52 32) (sized 32 (calldataload 36))) (log0 (mem (range 16 80))) (setmem (range 52 32) (sized 32 0)) "
               "(log0 (mem (range 64 32))) (continue loopid9 {(setvar loop1 (add 1 loop1))})} loopid9 {(setvar loop1 0)}) (stop)}";
    };
    CHECK(!cut(loop("(setmem (range 64 32) (sized 32 (add 64 tmp1)))")));
    CHECK(cut(loop("(setmem (range 64 32) (sized 32 (add 64 tmp1))) (setvar tmp1 (calldataload (mul 32 loop1)))")));
    // set and read in the turn itself
    CHECK(!cut(loop("(setvar tmp2 (calldataload (mul 32 loop1))) (store 256 0 2 (mem (range tmp2 32))) (setmem (range 64 32) (sized 32 (add 64 tmp2)))")));
}
