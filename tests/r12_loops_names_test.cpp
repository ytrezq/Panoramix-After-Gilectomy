// Round 12, T23: what the lines around a power read once the loop that computed
// it is gone. The variable two paths met in keeps its name where a line would
// print wide with the value in it (simplify/vars.cpp wide_powers), and pages of
// code aren't nested for a short end they share with an early failure
// (output/fold.cpp end_guard).
#include "output/fold.hpp"
#include "r12_loops_support.hpp"
#include "simplify/internal.hpp"

using namespace r12;

TEST_CASE("r12 powers: the power's variable keeps its name in a line it would make long, or read three times (c00043, c00713)") {
    Fixture f;
    // q / tmp1, tmp1 the power computed apart where cd[4] is 0; q a sum of n products
    auto text = [](int n, const std::string& more = "") {
        std::string q = "(add";
        for (int i = 0; i < n; ++i) q += " (mul (mask_shl 40 0 0 (calldataload " + std::to_string(36 + i) + ")) (mask_shl 40 0 0 (calldataload " + std::to_string(68 + i) + ")))";
        return "{(if (gt (calldataload 4) 20) {(stop)} {}) (if (calldataload 4) {(setvar tmp1 (exp 10 (calldataload 4)))} {(setvar tmp1 1)}) (return (data (sized 32 (div " +
               q + ") tmp1))" + more + "))}";
    };
    auto names = [](const std::string& t) { return count_op(passed(t, whole), Op::SETVAR); };
    CHECK(names(text(2)) == 0);
    CHECK(names(text(6)) == 1);
    CHECK(names(text(2, " (sized 32 tmp1) (sized 32 (add 1 tmp1))")) == 1);
}

TEST_CASE("r12 names: a value two paths met with keeps the variable's name in a wide line (c00605, c00989)") {
    Fixture f;
    // tmp1 = cd[4] * stor[3] / 10000, 0 apart where stor[3] is 0; read n times
    auto text = [](int n) {
        std::string words;
        for (int i = 0; i < n; ++i) {
            const std::string at = std::to_string(36 + 32 * (i % 5));
            words += " (sized 32 (add " + std::to_string(i + 1) + " (mul tmp1 (mask_shl 40 0 0 (calldataload " + at + ")))))";
        }
        return "{(if (storage 256 0 3) {(setvar tmp1 (div (mul (mask_shl 40 0 0 (calldataload 4)) (storage 256 0 3)) 10000))} {(setvar tmp1 0)}) (return (data" + words +
               "))}";
    };
    const Value narrow = passed(text(2), whole), wide = passed(text(9), whole);
    CHECK(count_op(narrow, Op::IF) == 0);
    CHECK(count_op(narrow, Op::SETVAR) == 0);
    CHECK(count_op(wide, Op::IF) == 0);
    CHECK(count_op(wide, Op::SETVAR) == 1);
}

TEST_CASE("r12 names: a word of a buffer read by its first bytes in a return keeps its variable (0x013_DevUtils)") {
    Fixture f;
    // tmp1, the word at 32 to 63 in a copy of the call's data; what the return's bytes read
    auto text = [](const std::string& value) {
        return "{(setmem (range 0 128) (calldata_bytes 4 128)) (setvar tmp1 (mem (range (add 32 (mask_shl 5 0 0 (calldataload 100))) 32))) (if (gt tmp1 7) {(store 256 0 1 1)} {}) "
               "(return (data (sized 32 " +
               value + ") (sized 32 (calldataload 36))))}";
    };
    const Value tmp1 = V("tmp1");
    auto reads = [&](const std::string& value) {
        const Value u = passed(text(value), normal(simplify::cleanup_vars));
        const Value r = u[u.size() - 1];
        REQUIRE(r.is(Op::RETURN, 1));
        return dump(r).find(dump(tmp1)) != std::string::npos;
    };
    // a bytes4, the bytes that a decoder checks are 0 left out: `mem[p len 4] << 224` would be memory
    CHECK(reads("(mask_shl 32 224 0 tmp1)"));
    // the word, its low bytes: decoded from memory too
    CHECK(!reads("tmp1"));
    CHECK(!reads("(mask_shl 160 0 0 tmp1)"));
}

TEST_CASE("r12 names: the string a call returned, copied, keeps the names of its place and its length (uniswa410_StateLibraryTest)") {
    Fixture f;
    World::strings = true;
    // the answer from 512 on; its string at 512 + tmp2, tmp3 bytes; `test`: that they are within the answer
    auto text = [](const std::string& test) {
        const std::string most = "18446744073709551615";
        return "{(call 1 gas 0xdead 0 None None) (setmem (range 512 (returndatasize 1)) (returndata_bytes 1 0 (returndatasize 1))) (setvar tmp2 (mem (range 512 32))) (if (gt tmp2 " + most +
               ") {(revert None)} {(setvar tmp3 (mem (range (add 512 tmp2) 32))) (if (gt tmp3 " + most + ") {(revert None)} {(if " + test +
               " {(revert None)} {(setmem (range 4096 tmp3) (mem (range (add 544 tmp2) tmp3))) (return (data (sized 32 32) (sized 32 tmp3) (mem (range 4096 tmp3))))})})})}";
    };
    std::vector<u32>& kept = simplify::run_flags().kept_tmps;
    auto names = [&](const std::string& test) {
        kept.clear();
        const std::string t = dump_trace(passed(text(test), normal(simplify::cleanup_mems)));
        const bool two = kept == std::vector<u32>{2, 3};
        const bool known = t.find("(returndata_bytes 1 (add 32 tmp2) tmp3)") != std::string::npos;
        kept.clear();
        return std::pair<bool, bool>{known, two};
    };
    // (the copy is one of what the call returned, its place and its length the two variables: theirs to keep)
    CHECK(names("(gt (add 544 tmp2 tmp3) (add 512 (returndatasize 1)))") == std::pair<bool, bool>{true, true});
    CHECK(names("(gt tmp3 (returndatasize 1))") == std::pair<bool, bool>{false, false});
    World::strings = false;
}

TEST_CASE("r12 ends: a failure's end shared with the last of pages of lines: the failure a guard (c00728)") {
    Fixture f;
    const std::string end = "(store 256 0 0 1) (return (data (sized 32 9)))";
    auto text = [&](int n, const std::string& last) {
        std::string page;
        for (int i = 0; i < n; ++i) page += "(store 256 0 " + std::to_string(20 + i) + " (calldataload 36)) ";
        return "{(if (calldataload 4) {(store 256 0 1 1) " + end + "} {" + page + "(if (calldataload 36) {(stop)} {(store 256 0 2 2) " + last + "})})}";
    };
    auto folded = [](const std::string& t) { return passed(t, output::detail::fold_trace); };
    // the lines of the first level: the guard, the page, its last failure, the end
    const Value u = folded(text(70, end));
    CHECK(u.size() == 1 + 70 + 1 + 1 + 2);
    CHECK(u[0].is(Op::IF, 3));
    CHECK(u[0][1].size() == 3);
    CHECK(count_op(u, Op::RETURN) == 2);
    // a page of them alone (c00820's delegateByType: 56 - and the writes of
    // memory nothing reads were half of the lines counted here)
    CHECK(folded(text(50, end)).size() == 1 + 50 + 1 + 1 + 2);
    CHECK(folded(text(34, end)).size() == 1 + 34 + 1 + 1 + 2);
    // a few lines: the end once, as the code may well have it
    CHECK(folded(text(8, end)).size() == 3);
    CHECK(folded(text(20, end)).size() == 3);
    // an end that says something of the memory, a longer one: once
    const std::string word = "(setmem (range 64 32) 9) (return (mem (range 64 32)))";
    std::string t = text(70, word);
    t.replace(t.find(end), end.size(), word);
    CHECK(folded(t).size() == 3);
}
