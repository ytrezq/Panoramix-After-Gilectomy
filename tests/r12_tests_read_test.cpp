// Round 12, package 9: a condition one line sets a variable to and the next
// one's test alone reads is written in the test (output/tests_read.cpp) - each
// case run by the trace machine before and after, on random worlds.
#include "r8_support.hpp"

#include <string>

#include "output/output.hpp"

using namespace pan;
using namespace r8;

namespace {

const std::string kA = "(calldataload 4)", kB = "(calldataload 36)", kC = "(calldataload 68)";

std::string read(const std::string& text) {
    const Value t = V(text), u = output::tests_read(t, output::TraceContext{});
    CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
    return output::print_trace(u);
}

}  // namespace

TEST_CASE("r12 tests read: a condition the next line's test alone reads is in it") {
    Fixture fx;
    // (c01060's `require not transactionHash or allowReentrantRequests`)
    CHECK(read("{(setvar tmp1 (lor (iszero (storage 256 0 1)) (storage 8 0 2))) (require tmp1) (stop)}") == "  require not stor[1] or uint8(stor[2])\n");
    CHECK(read("{(setvar tmp1 (land (ge " + kA + " 100) (le " + kA + " (storage 256 0 1)))) (require tmp1) (stop)}") == "  require cd[4] >= 100 and cd[4] <= stor[1]\n");
    // (turned: the test's other arm)
    CHECK(read("{(setvar tmp1 (lor (eq " + kA + " " + kB + ") (gt " + kC + " 5))) (if (iszero tmp1) {(revert None)} {}) (stop)}") ==
          "  require cd[4] == cd[36] or cd[68] > 5\n");
    // a chain of them is one condition (c01060's five selectors)
    CHECK(read("{(setvar tmp1 (land (gt " + kA + " 1) (gt " + kA + " 2))) (setvar tmp2 (land tmp1 (gt " + kB + " 3))) (setvar tmp3 (land tmp2 (gt " + kC + " 4))) (require tmp3) (stop)}") ==
          "  require cd[4] > 1 and cd[4] > 2 and cd[36] > 3 and cd[68] > 4\n");
    // in an arm, in a loop's body
    const std::string t = read("{(if " + kC + " {(setvar tmp1 (land (gt " + kA + " 1) (lt " + kB + " 7))) (if tmp1 {(store 256 0 1 5)} {(store 256 0 2 6)})} {}) (stop)}");
    CHECK_MESSAGE(t.find("if cd[4] > 1 and cd[36] < 7:") != std::string::npos, t);
}

TEST_CASE("r12 tests read: a word an arm works out for its return is returned") {
    Fixture fx;
    // (c01001's isValidModuleType: `_24 = .. == sha3('..')`, `return bool(_24)`)
    CHECK(read("{(if " + kC + " {(setvar tmp1 (eq " + kA + " " + kB + ")) (return (sized 32 (bool tmp1)))} {}) (setvar tmp2 (add " + kA + " " + kB + ")) (return (sized 32 tmp2))}") ==
          "  if cd[68]:\n      return cd[4] == cd[36]\n  return cd[4] + cd[36]\n");
    CHECK(read("{(setvar tmp1 (land (gt " + kA + " 1) (lt " + kB + " 7))) (return (sized 32 tmp1))}") == "  return cd[4] > 1 and cd[36] < 7\n");
    const auto same = [](const std::string& text) {
        const Value t = V(text);
        return output::tests_read(t, output::TraceContext{}) == t;
    };
    // several words, the variables read elsewhere too (c00152's previewRedeem:
    // `_15 = 0`, `_17 = 0`, `return _15, _17`), a word made of another's
    const std::string two = read("{(if " + kC + " {(setvar tmp1 0) (setvar tmp2 0) (return (data (sized 32 tmp1) (sized 32 tmp2)))} {}) (setvar tmp1 (add 1 " + kA +
                                 ")) (setvar tmp2 (div tmp1 " + kB + ")) (return (data (sized 32 tmp1) (sized 32 tmp2)))}");
    CHECK_MESSAGE(two == "  if cd[68]:\n      return 0, 0\n  _1 = cd[4] + 1\n  return _1, _1 / cd[36]\n", two);
    CHECK(read("{(setvar tmp1 " + kA + ") (revert (data (sized 4 0x12345678) (sized 32 tmp1) (sized 32 caller)))}") == "  revert with 0x12345678, cd[4], caller\n");
    // read twice, within an expression; four bytes of the memory, no word of 32
    CHECK(same("{(setvar tmp1 (add " + kA + " 1)) (return (data (sized 32 tmp1) (sized 32 tmp1)))}"));
    CHECK(same("{(setvar tmp1 (add " + kA + " 1)) (return (sized 32 (mul tmp1 tmp1)))}"));
    CHECK(same("{(setvar tmp1 (mem (range 64 4))) (return (sized 32 tmp1))}"));
}

TEST_CASE("r12 tests read: what keeps its variable") {
    Fixture fx;
    const std::string c = "(land (gt " + kA + " 1) (lt " + kB + " 7))";
    const auto same = [](const std::string& text) {
        const Value t = V(text);
        return output::tests_read(t, output::TraceContext{}) == t;
    };
    // read twice; by a later line, something run between; as a number; a word no condition
    CHECK(same("{(setvar tmp1 " + c + ") (if tmp1 {(store 256 0 1 tmp1)} {}) (stop)}"));
    CHECK(same("{(setvar tmp1 (land (storage 256 0 1) (lt " + kB + " 7))) (store 256 0 1 0) (require tmp1) (stop)}"));
    CHECK(same("{(setvar tmp1 " + c + ") (store 256 0 1 tmp1) (stop)}"));
    CHECK(same("{(setvar tmp1 (storage 256 0 1)) (require tmp1) (stop)}"));
    // one of two conditions chosen: `if a if c else b:`
    CHECK(same("{(setvar tmp1 (xor (gt " + kA + " 1) (mul (gt " + kC + " 3) (xor (gt " + kA + " 1) (lt " + kB + " 7))))) (if tmp1 {(store 256 0 1 5)} {}) (stop)}"));
    // not the first thing the next line evaluates
    CHECK(same("{(setvar tmp1 " + c + ") (require (land (gt " + kC + " 1) tmp1)) (stop)}"));
    // a loop's condition: evaluated again at every iteration
    CHECK(same("{(setvar tmp1 (land (storage 256 0 1) (lt " + kB + " 7))) (while tmp1 {(store 256 0 1 0) (break loopid1)} loopid1 {(setvar loop1 0)}) (stop)}"));
    // a line that would print long
    std::string deep = c;
    for (int k = 0; k < 8; ++k) deep = "(land " + deep + " (gt (calldataload " + std::to_string(100 + 32 * k) + ") 1000000007))";
    CHECK(same("{(setvar tmp1 " + deep + ") (require tmp1) (stop)}"));
}

TEST_CASE("r12 tests read: a line that sets a variable nothing reads is no line") {
    Fixture fx;
    const auto left = [](const std::string& text) {
        const Value t = V(text), u = output::without_unread(t, output::TraceContext{});
        CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
        return output::print_trace(u);
    };
    // (c00744's `_158 = totalSupply`; the one it alone read goes too)
    CHECK(left("{(setvar tmp1 (storage 256 0 3)) (setvar tmp2 (add tmp1 1)) (store 256 0 1 5) (stop)}") == "  stor[1] = 5\n");
    // an if that did nothing else, an arm of one that does
    CHECK(left("{(if " + kA + " {(setvar tmp1 (storage 256 0 3))} {}) (stop)}") == "  stop\n");
    CHECK(left("{(if " + kA + " {(setvar tmp1 (storage 256 0 3))} {(store 256 0 1 5)}) (stop)}") == "  if not cd[4]:\n      stor[1] = 5\n");
    // read by another arm, by a later turn of a loop; a check that may fail; a gas read; a function that was cut
    const auto same = [](const std::string& text) {
        const Value t = V(text);
        return output::without_unread(t, output::TraceContext{}) == t;
    };
    CHECK(same("{(setvar tmp1 (storage 256 0 3)) (if " + kA + " {(store 256 0 1 tmp1)} {}) (stop)}"));
    CHECK(same("{(setvar tmp1 (safemath 0 " + kA + " " + kB + ")) (stop)}"));
    CHECK(same("{(setvar tmp1 gas) (stop)}"));
    CHECK(same("{(setvar tmp1 (storage 256 0 3)) (undefined 1 99)}"));
}
