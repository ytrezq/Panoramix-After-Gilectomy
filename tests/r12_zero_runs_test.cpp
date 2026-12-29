// Round 12, package 4: zeroes written one line after the other to words next to
// each other, one line of the text (output/fold.cpp joined_zeroes). The traces run
// before and after in the trace machine.
#include "r8_support.hpp"

#include "output/output.hpp"

using namespace pan;
using namespace r8;

namespace {

// a function that writes at a place of the calldata, then returns 256 bytes of
// it: folded, checked by running both
Value folded(const std::string& lines) {
    const Value t = V("{(setvar tmp1 (mask_shl 10 0 0 (calldataload 4))) (setmem (range tmp1 128) (calldata_bytes 36 128)) " + lines +
                      " (return (mem (range tmp1 256)))}");
    const Value u = output::fold(t);
    CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
    return u;
}
std::string zero(const std::string& at, int n = 32) {
    return " (setmem (range " + at + " " + std::to_string(n) + ") (sized " + std::to_string(n) + " 0))";
}
// the writes of u after its two first lines
std::vector<Value> writes(Value u) {
    std::vector<Value> out;
    for (u32 i = 2; i < u.size(); ++i)
        if (u[i].is(Op::SETMEM, 2)) out.push_back(u[i]);
    return out;
}
Value line(const std::string& at, int n) {
    const Value t = V("{" + zero(at, n) + "}");
    return t[0];
}

}  // namespace

TEST_CASE("r12 zero runs: the words of an object given zero are one line") {
    Fixture fx;
    // four words in a row, whatever their order
    for (const std::string& s : {zero("tmp1") + zero("(add 32 tmp1)") + zero("(add 64 tmp1)") + zero("(add 96 tmp1)"),
                                 zero("(add 96 tmp1)") + zero("(add 32 tmp1)") + zero("tmp1") + zero("(add 64 tmp1)")}) {
        const auto w = writes(folded(s));
        REQUIRE(w.size() == 1);
        CHECK(w[0] == line("tmp1", 128));
    }
    // two stretches: a line each, where the first of each was
    {
        const auto w = writes(folded(zero("(add 160 tmp1)") + zero("tmp1") + zero("(add 32 tmp1)") + zero("(add 192 tmp1)")));
        REQUIRE(w.size() == 2);
        CHECK(w[0] == line("(add 160 tmp1)", 64));
        CHECK(w[1] == line("tmp1", 64));
    }
    // bytes that overlap, that are no word
    {
        const auto w = writes(folded(zero("(add 5 tmp1)", 40) + zero("(add 8 tmp1)") + zero("(add 45 tmp1)", 3)));
        REQUIRE(w.size() == 1);
        CHECK(w[0] == line("(add 5 tmp1)", 43));
    }
    // in the branches of an if, in a loop's body
    {
        const Value u = folded("(if (calldataload 36) {" + zero("tmp1") + zero("(add 32 tmp1)") + "} {(store 256 0 1 2)})"
                               " (while (lt loop1 2) {" + zero("(add 64 tmp1 (mul 64 loop1))") + zero("(add 96 tmp1 (mul 64 loop1))") +
                               " (continue 1 [(setvar loop1 (add 1 loop1))])} 1 [(setvar loop1 0)])");
        CHECK_MESSAGE(count_op(u, Op::SETMEM) == 3, dump_trace(u));
    }
}

TEST_CASE("r12 zero runs: what isn't zeroes side by side stays a line each") {
    Fixture fx;
    // a gap; another value between them; a word that is no zero
    CHECK(writes(folded(zero("tmp1") + zero("(add 64 tmp1)"))).size() == 2);
    CHECK(writes(folded(zero("tmp1") + " (setmem (range (add 32 tmp1) 32) (sized 32 7))" + zero("(add 32 tmp1)") + zero("(add 64 tmp1)"))).size() == 3);
    CHECK(writes(folded(zero("tmp1") + " (store 256 0 1 2)" + zero("(add 32 tmp1)"))).size() == 2);
    // places no number apart; a place read from memory, which the write before may move
    CHECK(writes(folded(zero("tmp1") + zero("(add tmp1 (mask_shl 7 0 0 (calldataload 68)))"))).size() == 2);
    CHECK(writes(folded(" (setmem (range 1024 32) (sized 32 1024))" + zero("(mem (range 1024 32))") + zero("(add 32 (mem (range 1024 32)))"))).size() == 3);
}
