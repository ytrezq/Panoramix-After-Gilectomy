// Round 12, package 4 (T6): the pointers memory holds, exactly and by the
// element (simplify/bounds.cpp, array_fills.cpp):
//  - A word that holds one word wherever the trace reads it - a field given
//    the place of another object once, no write reaching it since -, is that
//    word: `mem[mem[_1 + 64] + 32]` where `mem[_1 + 64] = _1 + 128` is
//    `mem[_1 + 160]`.
//  - An array whose every element a loop gives the place of an object of its
//    own (`new Struct[](n)`): an element read at an index the path tests
//    below n is at least what each was given, past the array - a write
//    through it leaves the word at 64 and what was allocated before.
#include "r8_support.hpp"

#include <algorithm>
#include <string>
#include <vector>

#include "simplify/array_fills.hpp"
#include "simplify/bounds.hpp"
#include "simplify/internal.hpp"
#include "simplify/simplify.hpp"

using namespace pan;
using namespace r8;

namespace {

// what the function's words are, by key (NIL: nothing said)
simplify::LeastValue said(const std::string& text, const std::string& key) {
    const Value t = V(text), k = V(key);
    Vars vars(t);
    for (const auto& x : simplify::least_values(t, V("{}")))
        if (x.key == k) return x;
    return {};
}

const std::string kN = "(mask_shl 3 0 0 (calldataload 4))";  // (as the simplifier writes `and 7`)
// an array of kN elements at tmp1, its length written; the free word past it
const std::string kArray = "{(setmem (range 64 32) (sized 32 128)) (setvar tmp1 (mem (range 64 32)))"
                           " (setmem (range 64 32) (sized 32 (add 32 tmp1 (mul 32 " + kN + "))))"
                           " (setmem (range tmp1 32) (sized 32 " + kN + "))";
const std::string kElement = "(add 32 tmp1 (mul 32 loop1))";
// a struct of two words, its place given to the element
const std::string kStruct = "(setvar tmp2 (mem (range 64 32))) (setmem (range 64 32) (sized 32 (add 64 tmp2)))"
                            " (setmem (range tmp2 32) (sized 32 0)) (setmem (range (add 32 tmp2) 32) (sized 32 0))";
std::string filled(const std::string& before = "", const std::string& after = "") {
    return " (while (lt loop1 " + kN + ") {" + before + kStruct + " (setmem (range " + kElement + " 32) (sized 32 tmp2))" + after +
           " (continue 1 [(setvar loop1 (add 1 loop1))])} 1 [(setvar loop1 0)])";
}
// the fields written through the elements, the index tested as `test` says
std::string used(const std::string& test) {
    return " (while (lt loop2 8) {(if " + test + " {} {(revert None)})"
           " (setmem (range (add 32 (mem (range (add 32 tmp1 (mul 32 loop2)) 32))) 32) (sized 32 (add 7 loop2)))"
           " (continue 2 [(setvar loop2 (add 1 loop2))])} 2 [(setvar loop2 0)])"
           " (setvar tmp3 (mem (range 64 32))) (setmem (range tmp3 32) (sized 32 5)) (return (mem (range (mem (range 64 32)) 32)))}";
}
const std::string kUsed = "(mem (range (add 32 tmp1 (mul 32 loop2)) 32))";
// what the element read is at least (as the algebra writes it: "": nothing said)
std::string element(const std::string& text) {
    const Value near = said(text, kUsed).near;
    return near.nil() ? "" : dump(near);
}
std::string past() { return dump(simplify::simplify_exp(V("(add 32 tmp1 (mul 32 " + kN + "))"))); }

}  // namespace

TEST_CASE("r12 array elements: a word that is one word wherever it is read") {
    Fixture fx;
    const std::string start = "{(setmem (range 64 32) (sized 32 128)) (setvar tmp1 (mem (range 64 32))) (setmem (range 64 32) (sized 32 (add 192 tmp1)))"
                              " (setmem (range (add 64 tmp1) 32) (sized 32 (add 128 tmp1)))";
    const std::string field = "(mem (range (add 64 tmp1) 32))", through = " (setmem (range (add 32 " + field + ") 32) (sized 32 5))",
                      out = " (return (mem (range (add 32 " + field + ") 32)))}";
    CHECK(said(start + through + out, field).exact == V("(add 128 tmp1)"));
    // (a word through two fields: the second's place told by the first)
    const std::string inner = "(mem (range (add 32 " + field + ") 32))";
    CHECK(said(start + " (setmem (range (add 160 tmp1) 32) (sized 32 (add 192 tmp1))) (setmem (range " + inner + " 32) (sized 32 5))" + out, inner)
              .exact == V("(add 192 tmp1)"));
    // written again, another word on one path; a write that may reach it
    CHECK(said(start + " (if (calldataload 36) {(setmem (range (add 64 tmp1) 32) (sized 32 (add 160 tmp1)))} {})" + through + out, field).exact.nil());
    CHECK(said(start + " (setmem (range (calldataload 36) 32) (sized 32 5))" + through + out, field).exact.nil());
    // (read before it is given it as well: zero there, another word)
    CHECK(said("{(setmem (range 64 32) (sized 32 128)) (setvar tmp1 (mem (range 64 32))) (setmem (range 0 32) (sized 32 " + field + "))" +
                   start.substr(start.find(" (setmem (range (add 64 tmp1)")) + through + out,
               field)
              .exact.nil());
}

TEST_CASE("r12 array elements: the array a loop fills") {
    Fixture fx;
    const auto fills = [](const std::string& text) {
        const Value t = V("{" + text + "}");
        Vars vars(t);
        return simplify::array_fills(t[0]);
    };
    // by an index; by a pointer beside a count that goes down
    {
        const auto f = fills(filled());
        REQUIRE(f.size() == 1);
        CHECK(f[0].start == V("(add 32 tmp1)"));
        CHECK(f[0].count == V(kN));
    }
    {
        const auto f = fills("(while loop1 {(setmem (range loop3 32) (sized 32 7)) (continue 1 [(setvar loop1 (add -1 loop1)) (setvar loop3 (add 32 loop3))])}"
                             " 1 [(setvar loop1 " + kN + ") (setvar loop3 (add 32 tmp1))])");
        REQUIRE(f.size() == 1);
        CHECK(f[0].start == V("(add 32 tmp1)"));
        CHECK(f[0].count == V(kN));
    }
    // a turn that goes on before the write, a write on one path only, a place
    // that moves by another step or that the body sets
    CHECK(fills(filled("(if (eq loop1 2) {(continue 1 [(setvar loop1 (add 1 loop1))])} {}) ")).empty());
    CHECK(fills("(while (lt loop1 " + kN + ") {(if (eq loop1 2) {(setmem (range " + kElement + " 32) (sized 32 7))} {})"
                " (continue 1 [(setvar loop1 (add 1 loop1))])} 1 [(setvar loop1 0)])").empty());
    CHECK(fills("(while (lt loop1 " + kN + ") {(setmem (range (add 32 tmp1 (mul 64 loop1)) 32) (sized 32 7))"
                " (continue 1 [(setvar loop1 (add 1 loop1))])} 1 [(setvar loop1 0)])").empty());
    CHECK(fills("(while (lt loop1 " + kN + ") {(setvar tmp1 (mem (range 64 32))) (setmem (range " + kElement + " 32) (sized 32 7))"
                " (continue 1 [(setvar loop1 (add 1 loop1))])} 1 [(setvar loop1 0)])").empty());
}

TEST_CASE("r12 array elements: an element of an array of pointers is past the array") {
    Fixture fx;
    const std::string tested = "(lt loop2 " + kN + ")", by_length = "(lt loop2 (mem (range tmp1 32)))";
    // the index tested by the number of elements, by the length the array holds
    for (const std::string& test : {tested, by_length}) {
        const std::string text = kArray + filled() + used(test);
        CHECK_MESSAGE(element(text) == past(), test);
        // the free word past the writes: known, the word written at it read
        simplify::run_flags().least_values = true;  // (off otherwise, for now; the run's end resets it)
        const Value t = V(text), u = simplify::simplify_trace(t);
        CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
    }
    // not tested, tested by more; not filled where the loop breaks
    CHECK(element(kArray + filled() + used("(lt loop2 8)")) == "");
    CHECK(element(kArray + filled() + used("(lt loop2 (add 1 " + kN + "))")) == "");
    CHECK(element(kArray + filled("(if (eq loop1 (calldataload 36)) {(break 1)} {}) ") + used(tested)) == "");
    // a loop's write that may be of an element
    CHECK(element(kArray + filled("", " (setmem (range (add 32 tmp1 (and 255 (calldataload 36))) 32) (sized 32 0))") + used(tested)) == "");
    // an element given a word that is no pointer, another object's place
    CHECK(element(kArray + filled() + " (setmem (range (add 64 tmp1) 32) (sized 32 (and 255 (calldataload 36))))" + used(tested)) == "");
    CHECK(element(kArray + filled() + " (setvar tmp5 (mem (range 64 32))) (setmem (range 64 32) (sized 32 (add 64 tmp5)))"
                                      " (setmem (range (add 64 tmp1) 32) (sized 32 tmp5))" + used(tested)) == past());
    // filled behind a test of the number of elements: none where it is 0
    const std::string guarded = " (if " + kN + " {" + filled() + "} {})";
    CHECK(element(kArray + guarded + used(tested)) == past());
    CHECK(element(kArray + " (if (calldataload 36) {" + filled() + "} {})" + used(tested)) == "");
}

TEST_CASE("r12 array elements: an array as long as one in storage") {
    Fixture fx;
    // the length a word of the storage, read at each turn
    const std::string length = "(storage 256 0 3)";
    const auto stored = [&](std::string text) {
        for (usize i = text.find(kN); i != std::string::npos; i = text.find(kN, i + length.size())) text.replace(i, kN.size(), length);
        return text;
    };
    const auto shown = [&](const std::string& line) { return element(stored(kArray + filled() + line + used("(lt loop2 " + kN + ")"))); };
    const std::string end = dump(simplify::simplify_exp(V("(add 32 tmp1 (mul 32 " + length + "))")));
    CHECK(shown("") == end);
    // another slot written, a call that can't come back
    CHECK(shown(" (store 256 0 4 (calldataload 36))") == end);
    CHECK(shown(" (staticcall 1 gas (calldataload 36) None None)") == end);
    // the length itself, a slot no one knows, a call that may come back
    CHECK(shown(" (store 256 0 3 (calldataload 36))") == "");
    CHECK(shown(" (store 256 0 (calldataload 36) 1)") == "");
    CHECK(shown(" (call 1 gas (calldataload 36) 0 None None)") == "");
}

TEST_CASE("r12 array elements: an array of the calldata, copied and read under the loop's own test") {
    Fixture fx;
    // (no check of the index: the loop goes on while it is below the length)
    const std::string n = "(mask_shl 2 0 0 (calldataload 4))";
    const auto read = [&](i64 first) {
        const Value t = V("{(setmem (range 160 (mul 32 " + n + ")) (calldata_bytes 36 (mul 32 " + n + "))) (while (lt loop1 " + n +
                          ") {(store 256 0 (add 8 loop1) (mem (range (add " + std::to_string(first) +
                          " (mul 32 loop1)) 32))) (continue 1 [(setvar loop1 (add 1 loop1))])} 1 [(setvar loop1 0)]) (stop)}");
        Vars vars(t);
        const Value u = simplify::cleanup_mems(t);
        CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
        return find_line(u, Op::WHILE);
    };
    CHECK(!has_op(read(160), Op::MEM));
    // (the element after: past the copy at the last turn)
    CHECK(has_op(read(192), Op::MEM));
}

TEST_CASE("r12 array elements: an object a loop takes at each of its turns, its fields known until the turn ends") {
    Fixture fx;
    // three words, the third the place of a pair in the object; a write through
    // it, and what is read there then
    const std::string field = "(mem (range (add 64 tmp1) 32))", take = "(setvar tmp1 (mem (range 64 32))) (setmem (range 64 32) (sized 32 (add 192 tmp1)))",
                      give = " (setmem (range (add 64 tmp1) 32) (sized 32 (add 128 tmp1)))",
                      use = " (setmem (range (add 32 " + field + ") 32) (sized 32 (add 5 loop1))) (store 256 0 (add 8 loop1) (mem (range (add 160 tmp1) 32)))";
    const auto loop = [](const std::string& body, const std::string& after = "") {
        return "{(setmem (range 64 32) (sized 32 128)) (while (lt loop1 (mask_shl 2 0 0 (calldataload 4))) {" + body +
               " (continue 1 [(setvar loop1 (add 1 loop1))])} 1 [(setvar loop1 0)])" + after + " (stop)}";
    };
    const std::string text = loop(take + give + use);
    CHECK(said(text, field).exact == V("(add 128 tmp1)"));
    CHECK(said(text, field).turn);
    CHECK(said(text, "tmp1").least == V("128"));
    {
        // the whole simplifier: the pair's word is what was written through it
        simplify::run_flags().least_values = true;
        const Value t = V(text), u = simplify::simplify_trace(t);
        CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
        CHECK_MESSAGE(!has_op(find_line(u, Op::STORE), Op::MEM), dump_trace(u));
    }
    // read before the turn gives it: the object of the turn before
    CHECK(said(loop(" (store 256 0 9 " + field + ") " + take + give + use), field).exact.nil());
    CHECK(said(loop(take + " (store 256 0 9 " + field + ")" + give + use), field).exact.nil());
    // read past the loop, or where a path of the turn doesn't take one
    CHECK(said(loop(take + give + use, " (store 256 0 9 " + field + ")"), field).exact.nil());
    CHECK(said(loop("(if (calldataload 36) {" + take + "} {})" + give + use), field).exact.nil());
    // (two paths, each its own: one word)
    CHECK(said(loop("(if (calldataload 36) {" + take + "} {(setmem (range 0 32) (sized 32 1)) " + take + "})" + give + use), field).exact ==
          V("(add 128 tmp1)"));
    // given on one path; written again by a write that may be there
    CHECK(said(loop(take + " (if (calldataload 36) {" + give + "} {})" + use), field).exact.nil());
    CHECK(said(loop(take + give + " (setmem (range (calldataload 36) 32) (sized 32 0))" + use), field).exact.nil());
    // a variable of the loop itself is none of a turn: another at each CONTINUE
    CHECK(said("{(setmem (range 64 32) (sized 32 128)) (while (lt loop1 3) {(setmem (range (add 64 loop2) 32) (sized 32 (add 128 loop2)))"
               " (setmem (range (add 32 (mem (range (add 64 loop2) 32))) 32) (sized 32 5)) (continue 1 [(setvar loop1 (add 1 loop1)) (setvar loop2 (add 192 loop2))])}"
               " 1 [(setvar loop1 0) (setvar loop2 320)]) (stop)}",
               "(mem (range (add 64 loop2) 32))")
              .exact.nil());
}
