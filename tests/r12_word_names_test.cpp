// Round 12, package 4: a word of memory named for the one read of the line
// after it, once what kept the name is gone.
//
// - `_1 = mem[64]`, `mem[64] = _1 + 96`: the pointer of an object whose words
//   are all read as what they are, its writes dead (simplify/vars.cpp
//   plain_bumps);
// - a name two arms of an if read, the arms one line since the fold
//   (output/ast.cpp);
// - the name made for a sum of positions, and a pointer two paths moved, which
//   have the sum's floor;
// - an array's element read back as the calldata's, named as the word of memory;
// - a test of such a name asked again after any number of others, decided
//   (conds.cpp).
#include "r8_support.hpp"

#include "output/output.hpp"
#include "output/print.hpp"
#include "simplify/internal.hpp"

using namespace pan;
using namespace r8;

TEST_CASE("r12 word names: the free word moved past an object nothing is left of") {
    Fixture fx;
    // `mem[64] = mem[64] + 96`, not `_1 = mem[64]`, `mem[64] = _1 + 96`
    const auto named = [](const std::string& text) {
        const Value t = V(text), u = simplify::name_values(t);
        CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
        return has_op(u, Op::SETVAR);
    };
    const std::string take = "(setvar tmp1 (mem (range 64 32)))", bump = " (setmem (range 64 32) (sized 32 (add 96 tmp1)))",
                      out = " (return (mem (range 64 32)))}";
    const std::string start = "{(setmem (range 64 32) (sized 32 (add 128 (and 255 (calldataload 4))))) ";
    CHECK(!named(start + take + bump + out));
    // (in a branch; read again after it; another line between)
    CHECK(!named(start + "(if (calldataload 36) {" + take + bump + "} {})" + out));
    {
        // - its sum given to another variable, a long one (the word changed
        // after it)
        const std::string up = "(mask_shl 251 5 0 (add 31 (and 255 (calldataload ";
        const Value t = V(start + take + " (setvar tmp2 (add 96 tmp1 " + up + "36)))) " + up + "68))))))"
                          " (setmem (range 64 32) (sized 32 7)) (store 256 0 1 tmp2) (return (sized 32 tmp2))}");
        const Value u = simplify::name_values(t), l = find_line(u, Op::SETVAR);
        CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
        REQUIRE(!l.nil());
        CHECK_MESSAGE(has_op(l[1], Op::MEM), dump_trace(u));
        CHECK_MESSAGE(has_op(l[1], Op::ADD), dump_trace(u));
    }
    CHECK(named(start + take + bump + " (setmem (range 0 32) (sized 32 tmp1)) (return (mem (range 0 32)))}"));
    CHECK(named(start + take + " (setmem (range 64 32) (sized 32 7))" + " (setmem (range 0 32) (sized 32 tmp1)) (return (mem (range 0 32)))}"));
}

namespace {

// the places of the writes of list t past its k-th line
std::vector<Value> places_after(Value t, u32 k) {
    std::vector<Value> r;
    for (u32 i = k; i < t.size(); ++i)
        if (t[i].is(Op::SETMEM, 2)) r.push_back(t[i][0][0]);
    return r;
}
// three words written at the free pointer
const std::string kThree = " (setmem (range (mem (range 64 32)) 32) (sized 32 3)) (setmem (range (add 32 (mem (range 64 32))) 32) (sized 32 4))"
                           " (setmem (range (add 64 (mem (range 64 32))) 32) (sized 32 5)) (log1 (mem (range (mem (range 64 32)) 96)) 7)";
const std::string kUp = "(mask_shl 251 5 0 (add 31 (and 255 (calldataload 36))))";

}  // namespace

TEST_CASE("r12 word names: a name made for a sum has the sum's floor") {
    Fixture fx;
    // an element written at each turn, `mem[_9 + 32 * idx + 64]`, _9 the name
    // of the sum but for the counter: past it the free pointer is one name in
    // the writes that follow
    const std::string n = "(mask_shl 2 0 0 (storage 256 0 10))", base = "tmp4 " + kUp + " (mul 32 " + n + ")";
    const Value t = V("{(setmem (range 64 32) (sized 32 (add 128 (mul 32 (and 3 (calldataload 100)))))) (setvar tmp4 (mem (range 64 32)))"
                      " (setmem (range 64 32) (sized 32 (add 64 tmp4 " + kUp + " (mul 64 " + n + "))))"
                      " (while (lt loop1 " + n + ") {(setmem (range (add 64 (mul 32 loop1) " + base + ") 32) (sized 32 loop1))" + kThree +
                      " (continue 1 [(setvar loop1 (add 1 loop1))])} 1 [(setvar loop1 0)]) (stop)}");
    const Value u = simplify::name_values(t);
    CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
    const Value w = find_line(u, Op::WHILE);
    REQUIRE(!w.nil());
    u32 k = 0;
    while (k < w[1].size() && !w[1][k].is(Op::SETMEM, 2)) ++k;
    const std::vector<Value> places = places_after(w[1], k + 1);
    REQUIRE_MESSAGE(places.size() == 3, dump_trace(u));
    for (Value x : places) CHECK_MESSAGE(!has_op(x, Op::MEM), dump_trace(u));
}

TEST_CASE("r12 word names: a pointer moved past the free one on two paths has a floor where they meet") {
    Fixture fx;
    const Value t = V("{(setmem (range 64 32) (sized 32 (add 128 " + kUp + "))) (if (calldataload 100) {(setvar tmp3 (add 160 " + kUp + "))}"
                      " {(setvar tmp3 (add 192 " + kUp + "))}) (setmem (range 64 32) (sized 32 (add 32 tmp3)))" + kThree + " (stop)}");
    const Value u = simplify::name_values(t);
    CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
    const std::vector<Value> places = places_after(u, 0);
    REQUIRE_MESSAGE(places.size() == 5, dump_trace(u));
    for (usize i = 2; i < 5; ++i) CHECK_MESSAGE(!has_op(places[i], Op::MEM), dump_trace(u));
}

TEST_CASE("r12 word names: an array's element, read back as the calldata's, keeps a name") {
    Fixture fx;
    // (the index checked below the length, as the code does at each read)
    const std::string n = "(mask_shl 2 0 0 (calldataload 4))", e = "(mem (range (add 160 (mul 32 loop1)) 32))";
    const auto store = [&](const std::string& k, const std::string& v) { return " (store 256 0 (add " + k + " loop1) " + v + ")"; };
    const Value u = whole(("{(setmem (range 160 (mul 32 " + n + ")) (calldata_bytes 36 (mul 32 " + n + "))) (while (lt loop1 (mask_shl 3 0 0 (calldataload 100))) {(if (ge loop1 " +
                           n + ") {(stop)} {})" + store("8", e) + store("16", "(add 1 " + e + ")") + store("24", "(mul 3 " + e + ")") +
                           " (continue 1 [(setvar loop1 (add 1 loop1))])} 1 [(setvar loop1 0)]) (stop)}").c_str());
    CHECK_MESSAGE(!has_op(u, Op::MEM), dump_trace(u));
    const Value w = find_line(u, Op::WHILE);
    REQUIRE(!w.nil());
    const Value l = find_line(w[1], Op::SETVAR);
    REQUIRE_MESSAGE((!l.nil() && l[1].is(Op::CALLDATALOAD, 1)), dump_trace(u));
    // (and the check's length)
    CHECK_MESSAGE(count_op(w[1], Op::CALLDATALOAD) == 2, dump_trace(u));
}

TEST_CASE("r12 word names: a name the two arms of an if read, the arms one line") {
    Fixture fx;
    const auto text = [](const std::string& other) {
        FunctionInfo fn;
        fn.kind = FunctionInfo::Kind::Fallback;
        fn.entry.entry_lines = V("{}");
        fn.trace = V("{(setmem (range 64 32) (sized 32 128)) (setvar tmp1 (mem (range 64 32))) (if (calldataload 4)"
                     " {(setmem (range 64 32) (sized 32 (add 96 tmp1)))} {(setmem (range 64 32) (sized 32 (add " + other + " tmp1)))})"
                     " (return (mem (range 64 32)))}");
        const Value ast = output::make_ast(fn);
        CHECK_MESSAGE(same_runs(fn.trace, ast), dump_trace(fn.trace) << "\n->\n" << dump_trace(ast));
        return output::print_trace(ast, output::TraceContext{&fn});
    };
    const std::string one = text("96"), two = text("128");
    CHECK_MESSAGE(one.find("mem[64] = mem[64] + 96") != std::string::npos, one);
    CHECK_MESSAGE(one.find("_1") == std::string::npos, one);
    // (two lines that read it: named)
    CHECK_MESSAGE(two.find("_1 = mem[64]") != std::string::npos, two);
}

TEST_CASE("r12 word names: the test of a name asked again is decided, however many others came between") {
    Fixture fx;
    // `_1 = mem[0]`, `if not _1: revert with 1`, 100 tests of the calldata, `if not _1: revert with 2`
    const std::string head = "{(setmem (range 0 32) (calldata_bytes 4 32)) (setvar tmp1 (mem (range 0 32))) (if (iszero tmp1) {(revert (sized 32 1))} {})";
    const std::string again = " (if (iszero tmp1) {(revert (sized 32 2))} {})", out = " (return (sized 32 tmp1))}";
    const auto others = [](const char* what) {
        std::string r;
        for (int k = 0; k < 100; ++k) {
            const std::string at = "(calldataload " + std::to_string(68 + 32 * k) + ")";
            r += what == std::string("ifs") ? " (if (gt " + at + " 5) {(store 256 0 1 " + at + ")} {(store 256 0 2 " + at + ")})"
                                             : " (if (gt " + at + " 5) {(revert None)} {})";
        }
        return r;
    };
    const auto asked = [](const std::string& text) {
        const Value t = V(text), u = simplify::cleanup_conds(t);
        CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
        int n = 0;
        const auto walk = [&](const auto& self, Value l) -> void {
            if (l.is(Op::REVERT, 1) && l[0] == V("(sized 32 2)")) ++n;
            if (l.is_expr() || l.is_list())
                for (Value a : l.args()) self(self, a);
        };
        walk(walk, u);
        return n;
    };
    CHECK(asked(head + again + out) == 0);
    CHECK(asked(head + others("reverts") + again + out) == 0);
    CHECK(asked(head + others("ifs") + again + out) == 0);
    // (as one of the words an `and` says aren't 0; in a loop that leaves the name as it is)
    CHECK(asked("{(setmem (range 0 32) (calldata_bytes 4 32)) (setvar tmp1 (mem (range 0 32))) (if (and (bool tmp1) (lt (calldataload 36) 7)) {} {(revert None)})" +
                others("reverts") + again + out) == 0);
    CHECK(asked(head + others("reverts") + " (while (lt loop1 3) {" + again + " (store 256 0 loop1 1) (continue 1 [(setvar loop1 (add 1 loop1))])} 1 [(setvar loop1 0)])" + out) == 0);
    // the name given another word since, on every path or on one; in the loop, by the loop
    const std::string other = "(setvar tmp1 (calldataload 36))";
    CHECK(asked(head + others("reverts") + " " + other + again + out) == 1);
    CHECK(asked(head + others("reverts") + " (if (calldataload 4) {" + other + "} {})" + again + out) == 1);
    CHECK(asked(head + others("reverts") + " (while (lt loop1 3) {" + again + " " + other +
                " (continue 1 [(setvar loop1 (add 1 loop1))])} 1 [(setvar loop1 0)])" + out) == 1);
    // - by the value the loop starts it with
    CHECK(asked("{(setvar loop2 (calldataload 36)) (if (iszero loop2) {(revert None)} {})" + others("reverts") +
                " (while (lt loop1 3) {" + "(if (iszero loop2) {(revert (sized 32 2))} {})" +
                " (store 256 0 loop1 1) (continue 1 [(setvar loop1 (add 1 loop1))])} 1 [(setvar loop1 0) (setvar loop2 0)]) (stop)}") == 1);
    // tested on one of two paths alone
    CHECK(asked("{(setmem (range 0 32) (calldata_bytes 4 32)) (setvar tmp1 (mem (range 0 32))) (if (calldataload 36) {(if (iszero tmp1) {(revert None)} {})} {(store 256 0 1 1)})" +
                others("reverts") + again + out) == 1);
}
