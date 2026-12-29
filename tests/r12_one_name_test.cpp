// Round 12: one name for one word (name_values, vars.cpp).
//
// The words the last passes give names to - of a buffer in memory, of the
// calldata at an offset the calldata says, of what a call returned at such an
// offset - have one: what is written at `p + 32 * n` in one line and at `p + 32
// * m` in the next, n and m two names of the same length, says nothing of how
// far the two are, to the reader nor to the passes after.
//
// Every trace is run before and after in the trace machine on random worlds.
#include "r8_support.hpp"
#include "simplify/floor.hpp"
#include "simplify/internal.hpp"

using namespace pan;
using namespace r8;

namespace {

Value named(const std::string& text) {
    const Value t = V(text.c_str()), u = simplify::name_values(t);
    CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
    return u;
}

void sets_of(Value v, std::vector<Value>& out) {
    if (!(v.is_expr() || v.is_list())) return;
    if (v.is(Op::SETVAR, 2)) out.push_back(v);
    for (Value a : v.args()) sets_of(a, out);
}
// how many variables of the trace are set to w
usize names_of(Value t, Value w) {
    std::vector<Value> s;
    sets_of(t, s);
    return usize(std::count_if(s.begin(), s.end(), [&](Value x) { return x[1] == w; }));
}
usize count_of(Value v, Value part) {
    if (v == part) return 1;
    if (!(v.is_expr() || v.is_list())) return 0;
    usize n = 0;
    for (Value a : v.args()) n += count_of(a, part);
    return n;
}

}  // namespace

// A variable set to the word another one holds - the trace reads the length
// again, the free pointer known not to have moved it - reads as that one.
TEST_CASE("r12 one name: a variable set to a word another variable holds") {
    Fixture fx;
    const std::string word = "(mem (range (add 32 tmp1) 32))";
    const auto text = [&](const std::string& between) {
        return "{(setvar tmp1 (mem (range 64 32))) (setvar tmp2 " + word + ")"
               " (setmem (range (add 96 tmp1 (mul 32 tmp2)) 32) 5)" + between + " (setvar tmp3 " + word + ")"
               " (if (gt tmp3 7) {(setmem (range (add 128 tmp1 (mul 32 tmp3)) 32) 6)} {(revert (sized 32 (add 1 tmp3)))})"
               " (setmem (range (add 32 tmp1) 32) 9) (setvar tmp4 " + word + ")"
               " (return (data (sized 32 tmp3) (sized 32 tmp4) (sized 32 (add 1 tmp4))))}";
    };
    Value u = named(text(""));
    // (the word before the write over it, the word after)
    CHECK_MESSAGE(names_of(u, V(word.c_str())) == 2, dump_trace(u));
    CHECK_MESSAGE(count_of(u, V("tmp3")) == 0, dump_trace(u));
    CHECK_MESSAGE(count_of(u, V("tmp2")) >= 5, dump_trace(u));
    // written over in between: another value
    u = named(text(" (setmem (range (add 32 tmp1) 32) (calldataload 4))"));
    CHECK_MESSAGE(names_of(u, V(word.c_str())) == 3, dump_trace(u));
    // or perhaps: at a place the calldata says
    u = named(text(" (setmem (range (mask_shl 8 0 0 (calldataload 4)) 32) 3)"));
    CHECK_MESSAGE(names_of(u, V(word.c_str())) == 3, dump_trace(u));
    // the variable that held it set again: what the other one holds stays its own
    u = named("{(setvar tmp1 (mem (range 64 32))) (setvar tmp2 " + word + ") (setmem (range (add 96 tmp1 (mul 32 tmp2)) 32) tmp2)"
              " (setvar tmp3 " + word + ") (setmem (range (add 128 tmp1) 32) tmp3) (setvar tmp2 (calldataload 4))"
              " (return (data (sized 32 tmp3) (sized 32 tmp2) (sized 32 (add 1 tmp3)) (sized 32 (add 1 tmp2))))}");
    CHECK_MESSAGE(count_of(u, V("tmp3")) >= 3, dump_trace(u));
}

// The same in a loop, and in its condition: while the variable holds the word at
// every test.
TEST_CASE("r12 one name: a copy read in a loop") {
    Fixture fx;
    const std::string word = "(mem (range (add 32 tmp1) 32))";
    const auto text = [&](const std::string& body) {
        return "{(setvar tmp1 (mem (range 64 32))) (setmem (range (add 32 tmp1) 32) (mask_shl 3 0 0 (calldataload 4)))"
               " (setvar tmp2 " + word + ") (setmem (range (add 96 tmp1) 32) (add 1 tmp2)) (setvar tmp3 " + word + ")"
               " (while (lt loop4097 tmp3) {" + body +
               " (setmem (range (add 128 tmp1 (mul 32 loop4097)) 32) (add tmp3 loop4097)) (continue loopid1 {(setvar loop4097 (add 1 loop4097))})}"
               " loopid1 {(setvar loop4097 (mask_shl 1 0 0 tmp3))}) (return (mem (range (add 96 tmp1) 256)))}";
    };
    Value u = named(text(""));
    CHECK_MESSAGE(count_of(u, V("tmp3")) == 0, dump_trace(u));
    // (its body sets the first one: not at every test)
    u = named(text("(setmem (range (add 512 tmp1) 32) (add 7 tmp2)) (setvar tmp2 (calldataload 36))"));
    CHECK_MESSAGE(count_of(u, V("tmp3")) >= 2, dump_trace(u));
}

// A word of what a call returned, at the offset the data's first word says: its
// name set before the lines that would print long are cut - a part they repeat
// got a name of its own there, and the lines around them another.
TEST_CASE("r12 one name: a returned word a long line reads") {
    Fixture fx;
    const std::string word = "(returndata_bytes 1 (returndata_bytes 1 0 32) 32)", at = "(add 4 " + word + " (calldataload 4))";
    std::string sum = "(add " + word;
    for (int k = 0; k < 9; ++k) sum += " (calldataload (add " + std::to_string(4 + 32 * k) + " " + word + "))";
    sum += ")";
    const Value u = named("{(call 1 gas 0xdead 0 None None) (require (le (mask_shl 8 0 0 " + word + ") 200))"
                          " (store 256 0 7 " + sum + ") (store 256 0 8 (add 1 " + word + ")) (store 256 0 9 (add " + word + " " + sum + "))"
                          " (return (sized 32 (calldataload " + at + ")))}");
    CHECK_MESSAGE(names_of(u, V(word.c_str())) == 1, dump_trace(u));
    CHECK_MESSAGE(count_of(u, V(word.c_str())) == 1, dump_trace(u));
}

// - and however short the word prints: read again before each check of a
// product, the checks stay one after the other (the printer's SafeMath reads the
// run of them before the line that uses what they check).
TEST_CASE("r12 one name: a short read, again and again") {
    Fixture fx;
    // (the place: one of two)
    const std::string at = "(if (calldataload 100) {(setvar tmp1 32)} {(setvar tmp1 64)})";
    for (const std::string word : {"(returndata_bytes 1 tmp1 32)", "(calldataload (add 36 tmp1))"}) {
        const std::string text = "{" + at + " (call 1 gas 0xdead 0 None None) (setvar tmp2 " + word + ")"
                                 " (store 256 0 1 (add 1 tmp2)) (setvar tmp3 " + word + ") (store 256 0 2 (add 2 tmp3)) (setvar tmp4 " + word + ")"
                                 " (return (data (sized 32 tmp2) (sized 32 tmp3) (sized 32 (add 1 tmp4))))}";
        const Value u = named(text);
        CHECK_MESSAGE(names_of(u, V(word.c_str())) == 1, dump_trace(u));
        CHECK_MESSAGE(count_of(u, V("tmp3")) + count_of(u, V("tmp4")) == 0, dump_trace(u));
    }
    // the call made again: another word
    const std::string word = "(returndata_bytes 1 tmp1 32)";
    const Value u = named("{" + at + " (while (lt loop4097 2) {(call 1 gas 0xdead 0 None None)"
                          " (setvar tmp2 " + word + ") (store 256 0 loop4097 (add 1 tmp2)) (setvar tmp3 " + word + ") (store 256 0 (add 7 loop4097) tmp3)"
                          " (continue loopid1 {(setvar loop4097 (add 1 loop4097))})} loopid1 {(setvar loop4097 0)})"
                          " (setvar tmp4 " + word + ") (return (data (sized 32 tmp2) (sized 32 tmp4) (sized 32 (add 1 tmp4))))}");
    CHECK_MESSAGE(count_of(u, V("tmp3")) == 0, dump_trace(u));
    CHECK_MESSAGE(count_of(u, V("tmp4")) >= 2, dump_trace(u));
}

// A checked product whose second factor is a long sum three lines read, named
// before the first: the product, which the algebra writes out term by term, reads
// the name as the lines that test and divide by it do (c00987's deposit: its
// SafeMath.mul).
TEST_CASE("r12 one name: a product with a named sum") {
    Fixture fx;
    const auto term = [](int k) { return "(mask_shl 128 0 0 (calldataload " + std::to_string(4 + 32 * k) + "))"; };
    std::string sum = "(add", product = "(add";
    for (int k = 0; k < 7; ++k) {
        sum += " " + term(k);
        product += " (mul tmp47 " + term(k) + ")";
    }
    sum += ")";
    product += ")";
    const auto text = [&](const std::string& p) {
        return "{(if (calldataload 260) {(setvar tmp47 7)} {(setvar tmp47 (calldataload 292))}) (if (gt " + sum + " (calldataload 228)) {} {(revert None)})"
               " (if " + sum + " {(if (eq (div " + p + " " + sum + ") tmp47) {(setvar tmp3 " + p + ")} {(revert (sized 32 5))})} {(setvar tmp3 0)})"
               " (store 256 0 1 tmp3) (return (data (sized 32 tmp3) (sized 32 (add 1 tmp3))))}";
    };
    Value u = named(text(product));
    const Value k = V("tmp47");
    usize products = 0;
    const auto count = [&](auto&& self, Value v) -> void {
        if (!(v.is_expr() || v.is_list())) return;
        if (v.is(Op::MUL, 2) && (v[0] == k || v[1] == k)) products += (v[0] == k ? v[1] : v[0]).is_name(NameKind::TMP) ? 1 : 100;
        for (Value a : v.args()) self(self, a);
    };
    count(count, u);
    CHECK_MESSAGE(names_of(u, V(sum.c_str())) == 1, dump_trace(u));
    CHECK_MESSAGE(products == 2, dump_trace(u));
    // (one term more in it: no multiple of the sum)
    products = 0;
    u = named(text("(add (mul tmp47 (calldataload 324)) " + product.substr(5)));
    count(count, u);
    CHECK_MESSAGE(products >= 100, dump_trace(u));
}

// The length of an encoding, how far its end - each path's own - is past its
// start: a name, where the bytes of a call and the lines before it read it (an
// ERC-721's onERC721Received: `_82 - _83 - 32` in seven lines).
TEST_CASE("r12 one name: a length that two pointers are apart") {
    Fixture fx;
    const std::string len = "(add -32 tmp2 (mul -1 tmp1))";
    const auto text = [&](const std::string& between, const std::string& n) {
        return "{(setvar tmp1 (mem (range 64 32))) (if (calldataload 4) {(setvar tmp2 (add 196 tmp1))} {(setvar tmp2 (add 228 tmp1 (mask_shl 8 0 0 (calldataload 36))))})"
               " (setmem (range tmp1 32) (sized 32 " + len + "))" + between +
               " (setmem (range tmp2 32) (sized 32 5)) (if (gt " + len + " 99) {(store 256 0 1 " + len + ")} {})"
               " (call 1 gas 0xdead 0 None (mem (range (add 32 tmp1) " + n + "))) (stop)}";
    };
    Value u = named(text("", len));
    CHECK_MESSAGE(names_of(u, V(len.c_str())) == 1, dump_trace(u));
    CHECK_MESSAGE(count_of(u, V(len.c_str())) == 1, dump_trace(u));
    // (one of the two set again: another length)
    u = named(text(" (setvar tmp1 (add 32 tmp1))", len));
    CHECK_MESSAGE(count_of(u, V(len.c_str())) >= 2, dump_trace(u));
    // (no length of memory: a difference the code computes stays where it is)
    u = named(text("", "64"));
    CHECK_MESSAGE(names_of(u, V(len.c_str())) == 0, dump_trace(u));
}

// A word of a buffer one byte of which is known, the key of several slots: a name
// (c01055's upkeep ids).
TEST_CASE("r12 one name: a word of a buffer, one of its bytes known") {
    Fixture fx;
    const std::string id = "(or (mul 0x10000000000000000000000000000000000 (mem (range (add 32 tmp1) 15))) (mask_shl 8 0 128 (calldataload 100))"
                           " (mask_shl 128 0 0 (mem (range (add 48 tmp1) 16))))";
    const auto slot = [&](int k) { return "(add " + std::to_string(k) + " (sha3 (sized 32 " + id + ") (sized 32 4)))"; };
    const auto text = [&](const std::string& between) {
        return "{(setvar tmp1 (mem (range 64 32))) (setmem (range (add 32 tmp1) 32) (sized 32 (sha3 (sized 32 (calldataload 4)))))"
               " (store 256 0 " + slot(1) + " 1)" + between + " (store 256 0 " + slot(2) + " 2) (store 256 0 " + slot(3) + " " + id + ") (stop)}";
    };
    Value u = named(text(""));
    CHECK_MESSAGE(names_of(u, V(id.c_str())) == 1, dump_trace(u));
    CHECK_MESSAGE(count_of(u, V(id.c_str())) == 1, dump_trace(u));
    // (another word past a write of it)
    u = named(text(" (setmem (range (add 40 tmp1) 1) (sized 1 7))"));
    CHECK_MESSAGE(count_of(u, V(id.c_str())) >= 2, dump_trace(u));
    // (in an event's topics and in what the function returns, where names are only
    // read: the id is one word, nothing is decoded from it)
    u = named("{(setvar tmp1 (mem (range 64 32))) (setmem (range (add 32 tmp1) 32) (sized 32 (sha3 (sized 32 (calldataload 4)))))"
              " (store 256 0 " + slot(1) + " 1) (store 256 0 " + slot(2) + " 2)"
              " (log2 (sized 32 (calldataload 36)) 0xf99295381dac86f7e79e1e12b8c8a5ed4a9bd97e8d7b3d8b2a1f3e3d8f3b6b11 " + id + ") (return (sized 32 " + id + "))}");
    CHECK_MESSAGE(names_of(u, V(id.c_str())) == 1, dump_trace(u));
    CHECK_MESSAGE(count_of(u, V(id.c_str())) == 1, dump_trace(u));
}

// The places past an array the code measured by where it ends - two terms, one
// of them a rounded difference -, or past as many words as a word of the storage
// under a long key says: their base has a name. Not an amount added to another
// that long.
TEST_CASE("r12 one name: the base of a place that prints wide") {
    Fixture fx;
    const std::string end = "(mask_shl 251 5 0 (add 31 (mul -1 tmp1) tmp2))",
                      key = "(sha3 (sized 32 (calldataload (add 100 (calldataload 36)))) (sized 32 (calldataload (add 132 (calldataload 36)))) (sized 32 9))",
                      many = "(mul 32 (storage 256 0 " + key + "))";
    for (const std::string& past : {end, many}) {
        const auto at = [&](int k) { return "(add " + std::to_string(k) + " tmp1 " + past + ")"; };
        const Value u = named("{(setvar tmp1 (mem (range 64 32))) (if (calldataload 4) {(setvar tmp2 (add 100 tmp1))} {(setvar tmp2 (add 200 tmp1))})"
                              " (setmem (range " + at(32) + " 32) (sized 32 1)) (setmem (range " + at(64) + " 32) (sized 32 (calldataload 68)))"
                              " (return (mem (range " + at(32) + " 64)))}");
        const Value base = V(("(add tmp1 " + past + ")").c_str());
        CHECK_MESSAGE(names_of(u, base) == 1, dump_trace(u));
        CHECK_MESSAGE(count_of(u, V(past.c_str())) == 1, dump_trace(u));
    }
    const std::string stored = "(storage 256 0 " + key + ")";
    const Value u = named("{(if (lt (add (calldataload 4) " + stored + ") " + stored + ") {(revert None)} {}) (store 256 0 " + key + " (add (calldataload 4) " + stored + ")) (stop)}");
    CHECK_MESSAGE(names_of(u, V(("(add (calldataload 4) " + stored + ")").c_str())) == 0, dump_trace(u));
}

// A struct decoded where the call's first word says: that word, the offset the
// places of its fields are made of, has a name, and the check of a field's type
// reads the variable that holds the field (c00534).
TEST_CASE("r12 one name: an offset a call returned, and the low bytes of a field") {
    Fixture fx;
    const std::string first = "(returndata_bytes 1 0 32)";
    const auto field = [&](int at, int n) { return "(returndata_bytes 1 (add " + std::to_string(at) + " tmp1 " + first + ") " + std::to_string(n) + ")"; };
    const Value u = named("{(call 1 gas 0xdead 0 None None) (if (calldataload 4) {(setvar tmp1 32)} {(setvar tmp1 64)})"
                          " (setvar tmp2 " + field(0, 32) + ") (if (eq tmp2 " + field(12, 20) + ") {} {(revert None)})"
                          " (setvar tmp3 " + field(32, 32) + ") (if (eq tmp3 " + field(44, 20) + ") {} {(revert None)}) (store 256 0 1 (add tmp2 tmp3)) (stop)}");
    CHECK_MESSAGE(names_of(u, V(first.c_str())) == 1, dump_trace(u));
    CHECK_MESSAGE(count_of(u, V(first.c_str())) == 1, dump_trace(u));
    usize parts = 0;
    const auto count = [&](auto&& self, Value v) -> void {
        if (!(v.is_expr() || v.is_list())) return;
        if (v.is(Op::RETURNDATA_BYTES, 3) && v[2] != Value::small(32)) ++parts;
        for (Value a : v.args()) self(self, a);
    };
    count(count, u);
    CHECK_MESSAGE(parts == 0, dump_trace(u));
}

// A length the places of memory are made of, of a string in a struct of the calldata
// or kept in the storage under a long key: a name, in each place past its copy
// (c01017, c01060). Not where a value alone reads it.
TEST_CASE("r12 one name: a length that places are made of") {
    Fixture fx;
    for (const std::string len : {"(calldataload (add 4 (calldataload 4) (calldataload (add 644 (calldataload 4)))))",
                                  "(storage 256 0 0xe504ae1fd6471eea80f18b8532a61a9bb91fba4f5b837f80a1cfb6752350af44)"}) {
        const auto at = [&](int k) { return "(range (add " + std::to_string(k) + " tmp1 (mask_shl 251 5 0 (add 31 " + len + "))) 32)"; };
        Value u = named("{(setvar tmp1 (mem (range 64 32))) (setmem " + at(32) + " (sized 32 1)) (setmem " + at(64) + " (sized 32 2))"
                        " (setmem (range (add 96 tmp1 " + len + ") 32) (sized 32 3)) (return (mem (range tmp1 32)))}");
        CHECK_MESSAGE(names_of(u, V(len.c_str())) == 1, dump_trace(u));
        CHECK_MESSAGE(count_of(u, V(len.c_str())) == 1, dump_trace(u));
        // (written anew between: another length)
        if (len.starts_with("(storage")) {
            u = named("{(setvar tmp1 (mem (range 64 32))) (setmem " + at(32) + " (sized 32 1)) (setmem " + at(64) + " (sized 32 2))"
                      " (store 256 0 0xe504ae1fd6471eea80f18b8532a61a9bb91fba4f5b837f80a1cfb6752350af44 7)"
                      " (setmem (range (add 96 tmp1 " + len + ") 32) (sized 32 3)) (return (mem (range tmp1 32)))}");
            CHECK_MESSAGE(count_of(u, V(len.c_str())) == 2, dump_trace(u));
        }
    }
}

// What a function returns, a word of a struct a variable holds: the variable, in
// each of the lines its paths end with.
TEST_CASE("r12 one name: a returned word that a variable holds") {
    Fixture fx;
    const std::string word = "(mem (range (add 32 tmp1) 32))", ret = " (return (data " + word + " (sized 32 (calldataload 36))))";
    const auto text = [&](const std::string& between) {
        return "{(setvar tmp1 (mem (range 64 32))) (setmem (range (add 32 tmp1) 32) (sized 32 (calldataload 68))) (setvar tmp2 " + word + ")"
               " (store 256 0 1 tmp2) (store 256 0 2 (add 1 tmp2))" + between +
               " (if (calldataload 4) {(store 256 0 3 1)" + ret + "} {(store 256 0 3 2)" + ret + "})}";
    };
    Value u = named(text(""));
    CHECK_MESSAGE(count_op(find_line(u, Op::RETURN), Op::MEM) == 0, dump_trace(u));
    CHECK_MESSAGE(names_of(u, V(word.c_str())) == 1, dump_trace(u));
    // (written since: the memory)
    u = named(text(" (setmem (range (mask_shl 6 0 0 (calldataload 100)) 32) (sized 32 5))"));
    CHECK_MESSAGE(count_op(find_line(u, Op::RETURN), Op::MEM) == 1, dump_trace(u));
}

// - and where the paths meet, pages after they part, with what each of them set:
// on each path, before the variables it sets last. Not for paths of a few lines.
TEST_CASE("r12 one name: a returned word where long paths meet") {
    Fixture fx;
    const std::string word = "(mem (range (add 32 tmp1) 32))";
    const auto text = [&](int lines) {
        const auto path = [&](int k) {
            std::string s;
            for (int i = 0; i < lines; ++i) s += " (store 256 0 " + std::to_string(100 * k + i) + " (calldataload " + std::to_string(4 + 32 * (i % 3)) + "))";
            return s + " (setvar tmp7 (calldataload " + std::to_string(4 + 32 * k) + ")) (setvar tmp8 " + std::to_string(k) + ")";
        };
        return "{(setvar tmp1 (mem (range 64 32))) (setmem (range (add 32 tmp1) 32) (sized 32 (calldataload 68)))"
               " (if (calldataload 4) {" + path(1) + "} {(if (calldataload 36) {" + path(2) + "} {(if (calldataload 68) {(stop)} {" + path(3) + "})})})"
               " (return (data " + word + " (sized 32 tmp7) (sized 32 tmp8)))}";
    };
    Value u = named(text(40));
    CHECK_MESSAGE(count_op(find_line(u, Op::RETURN), Op::MEM) == 0, dump_trace(u));
    CHECK_MESSAGE(names_of(u, V(word.c_str())) == 3, dump_trace(u));
    // (the last line of each path is what it was)
    CHECK_MESSAGE(count_of(u, V("(setvar tmp8 1)")) == 1, dump_trace(u));
    u = named(text(3));
    CHECK_MESSAGE(count_op(find_line(u, Op::RETURN), Op::MEM) == 1, dump_trace(u));
}

// A write at the free pointer whose value reads it too: one name, set once before it
// (c00455: `mem[mem[64]] = _446 - mem[64] - 32`).
TEST_CASE("r12 one name: the pointer in a write's place and in its value") {
    Fixture fx;
    const std::string word = "(mem (range 64 32))";
    const Value u = named(("{(if (calldataload 36) {(setmem (range 64 32) (sized 32 (calldataload 68)))} {}) (setmem (range " + word +
                           " 32) (sized 32 (add -32 (mul -1 " + word + ") (calldataload 4)))) (stop)}").c_str());
    CHECK_MESSAGE(names_of(u, V(word.c_str())) == 1, dump_trace(u));
    CHECK_MESSAGE(count_of(u, V(word.c_str())) == 1, dump_trace(u));
}

// The length of an encoding whose end two paths set, copied in words: its name in
// the length word, in the bytes rounded up, in the place where the copy ends
// (c00163's `_30 - _31 - 32`).
TEST_CASE("r12 one name: the distance of two pointers, rounded up") {
    Fixture fx;
    const std::string len = "(add -32 tmp30 (mul -1 tmp31))", up = "(mask_shl 251 5 0 (add -1 tmp30 (mul -1 tmp31)))";
    const Value u = named(("{(setvar tmp31 (mem (range 64 32))) (if (calldataload 4) {(setvar tmp30 (add 160 tmp31 (calldataload 36)))} {(setvar tmp30 (add 300 tmp31))})"
                           " (setmem (range tmp31 32) (sized 32 " + len + ")) (setmem (range (add 128 tmp30) " + up + ") (mem (range (add 32 tmp31) " + up + ")))"
                           " (setmem (range (add 96 (mul 2 tmp30) (mul -1 tmp31)) 32) (sized 32 0)) (stop)}").c_str());
    CHECK_MESSAGE(names_of(u, V(len.c_str())) == 1, dump_trace(u));
    CHECK_MESSAGE(count_of(u, V("(mul -1 tmp31)")) == 1, dump_trace(u));
}

// Among a call's arguments, the padded bytes of a string that two paths left
// (c00057): their length in a variable, read once.
TEST_CASE("r12 one name: the distance of two pointers in a call's data") {
    Fixture fx;
    const std::string len = "(add -644 tmp17 (mul -1 tmp18))";
    const Value u = named(("{(setvar tmp18 (mem (range 64 32))) (if (calldataload 4) {(setvar tmp17 (add 700 tmp18 (calldataload 36)))} {(setvar tmp17 (add 900 tmp18))})"
                           // (the end read as a place too: else each path sets the length itself - RebaseEnds, conds.cpp)
                           " (setmem (range (add 36 tmp17) 32) (sized 32 5))"
                           " (call 1 gas 0xdead 0 (sized 4 0x12345678) (data (sized 32 9) (mem (range (add 644 tmp18) " + len + ")) (sized 32 8))) (stop)}").c_str());
    CHECK_MESSAGE(names_of(u, V(len.c_str())) == 1, dump_trace(u));
    CHECK_MESSAGE(count_of(u, V(len.c_str())) == 1, dump_trace(u));
}

// The same where the start of the data is a sum that lines before repeat, named as
// their base: the length less that name (c00780).
TEST_CASE("r12 one name: the distance of a pointer and a base that has a name") {
    Fixture fx;
    const auto up = [](int at) { return "(mask_shl 251 5 0 (add 31 (mask_shl 16 0 0 (calldataload " + std::to_string(at) + "))))"; };
    const std::string lens = up(4) + " " + up(36) + " " + up(68);
    std::string writes;
    for (int k = 0; k < 4; ++k) writes += " (setmem (range (add " + std::to_string(192 + 32 * k) + " " + lens + ") 32) (sized 32 (calldataload " + std::to_string(100 + 32 * k) + ")))";
    const Value u = named(("{" + writes + " (if (calldataload 4) {(setvar tmp17 (add 700 " + lens + " (mask_shl 16 0 0 (calldataload 36))))} {(setvar tmp17 (add 900 " + lens + "))})"
                           " (call 1 gas 0xdead 0 (sized 4 0x12345678) (data (sized 32 9) (mem (range (add 192 " + lens + ") (add -192 tmp17 (mul -1 " + up(4) + ") (mul -1 " + up(36) +
                           ") (mul -1 " + up(68) + ")))) (sized 32 8))) (stop)}").c_str());
    const Value c = find_line(u, Op::CALL);
    REQUIRE(!c.nil());
    // (no difference of two names among the arguments)
    CHECK_MESSAGE(count_op(c, Op::MUL) == 0, dump_trace(u));
}

// A variable that is a copy of another, where the last walk read the word it was set
// to as that other one: its readers read the other (Safe's transaction hash). Not
// one two paths set, nor one that the next iteration reads before it is set.
TEST_CASE("r12 one name: a copy of a variable") {
    Fixture fx;
    const auto left = [](const std::string& text) {
        const Value t = V(text.c_str()), u = simplify::copies_out(t);
        CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
        return count_of(u, V("tmp2"));
    };
    CHECK(left("{(setvar tmp1 (calldataload 4)) (setvar tmp2 tmp1) (if (calldataload 36) {(store 256 0 1 tmp2)} {})"
               " (store 256 0 2 (add 5 tmp1 tmp2)) (stop)}") == 0);
    CHECK(left("{(setvar tmp1 (calldataload 4)) (setvar tmp3 (calldataload 68)) (if (calldataload 36) {(setvar tmp2 tmp1)} {(setvar tmp2 tmp3)})"
               " (store 256 0 2 tmp2) (stop)}") == 3);
    // (the other one set on two paths before; set again past the copy)
    const std::string two = "(if (calldataload 36) {(setvar tmp1 (calldataload 4))} {(setvar tmp1 0)}) (setvar tmp2 tmp1) (store 256 0 1 tmp2) ";
    CHECK(left("{" + two + "(store 256 0 2 (add 5 tmp1 tmp2)) (stop)}") == 0);
    CHECK(left("{" + two + "(setvar tmp1 7) (store 256 0 2 (add 5 tmp1 tmp2)) (stop)}") == 3);
    CHECK(left("{(setvar tmp1 (calldataload 4)) (setvar tmp2 tmp1) (store 256 0 1 tmp2)"
               " (while (lt loop1 3) {(store 256 0 (add 9 loop1) tmp2) (continue loopid1 {(setvar loop1 (add 1 loop1))})} loopid1 {(setvar loop1 0)}) (stop)}") == 0);
    CHECK(left("{(while (lt loop1 3) {(if loop1 {(store 256 0 loop1 tmp2)} {}) (setvar tmp1 (add 7 loop1)) (setvar tmp2 tmp1)"
               " (continue loopid1 {(setvar loop1 (add 1 loop1))})} loopid1 {(setvar loop1 0)}) (stop)}") > 0);
}

// A word a line writes as an address, `mem[_1 + 96] = address(mem[_1 + 32])`, that
// other lines read whole: their name for it, cast (c00679).
TEST_CASE("r12 one name: a word written as its low bits") {
    Fixture fx;
    const std::string word = "(mem (range (add 32 tmp1) 32))";
    const auto text = [&](const std::string& between) {
        return "{(setvar tmp1 (mem (range 64 32))) (setmem (range (add 32 tmp1) 32) (sized 32 (calldataload 4)))"
               " (setmem (range (add 160 tmp1) 32) (sized 32 (mask_shl 160 0 0 " + word + ")))" + between +
               " (setmem (range (add 192 tmp1 (mul 32 " + word + ")) 32) (sized 32 7))"
               " (setmem (range (add 224 tmp1 (mul 32 " + word + ")) 32) (sized 32 8)) (return (mem (range tmp1 (mask_shl 20 0 0 (calldataload 36)))))}";
    };
    Value u = named(text(""));
    CHECK_MESSAGE(names_of(u, V(word.c_str())) == 1, dump_trace(u));
    CHECK_MESSAGE(count_of(u, V(word.c_str())) == 1, dump_trace(u));
    // (written between: two words)
    u = named(text(" (setmem (range (add 40 tmp1) 1) (sized 1 7))"));
    CHECK_MESSAGE(count_of(u, V(word.c_str())) >= 2, dump_trace(u));
}

// A word of memory that got a name, whose other reader the last passes took away
// (c00730: `if not _13: revert`, and past it the truth of _13 is 1): the next line
// reads the word. A variable of the code's own stays.
TEST_CASE("r12 one name: a word that the next line alone reads") {
    Fixture fx;
    const auto left = [](const std::string& text, bool made = true) {
        simplify::run_flags().word_tmps.clear();
        if (made) simplify::run_flags().word_tmps.push_back(2);
        const Value t = V(text.c_str()), u = simplify::put_back_words(t);
        simplify::run_flags().word_tmps.clear();
        CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
        return count_of(u, V("tmp2"));
    };
    const std::string set = "(setvar tmp1 (mem (range 64 32))) (setvar tmp2 (mem (range (add 32 tmp1) 32)))";
    CHECK(left("{" + set + " (store 256 0 1 tmp2) (return (sized 32 tmp1))}") == 0);
    CHECK(left("{" + set + " (store 256 0 1 tmp2) (return (sized 32 tmp1))}", false) == 2);
    // the last line of both branches of an if, once in the text - but not where
    // memory is written before one of them
    CHECK(left("{(setvar tmp1 (mem (range 64 32))) (if (calldataload 4) {(store 256 0 7 1) (setvar tmp2 (mem (range (add 32 tmp1) 32))) (store 256 0 1 tmp2)}"
               " {(setvar tmp2 (mem (range (add 32 tmp1) 32))) (store 256 0 1 tmp2)}) (stop)}") == 0);
    CHECK(left("{(setvar tmp1 (mem (range 64 32))) (if (calldataload 4) {(setvar tmp2 (mem (range (add 32 tmp1) 32))) (store 256 0 1 tmp2)}"
               " {(setvar tmp2 (mem (range (add 32 tmp1) 32))) (setmem (range (add 32 tmp1) 32) (sized 32 9)) (store 256 0 1 tmp2)}) (stop)}") > 0);
    CHECK(left("{" + set + " (if tmp2 {(store 256 0 1 5) (stop)} {(revert (sized 32 tmp1))})}") == 0);
    // a choice without a branch holds the word twice, and its test once more: the
    // text says it once (`_2 if cd[36] < 5 else cd[4]`, `min(_2, cd[4])`)
    for (const std::string c : {"(lt (calldataload 36) 5)", "(lt tmp2 (calldataload 4))", "(iszero tmp2)"})
        CHECK(left("{" + set + " (store 256 0 1 (xor (mul (xor tmp2 (calldataload 4)) " + c + ") tmp2)) (return (sized 32 tmp1))}") == 0);
    CHECK(left("{" + set + " (store 256 0 1 (xor (mul (xor tmp2 (calldataload 4)) (lt tmp2 5)) tmp2)) (return (sized 32 tmp1))}") > 0);
    // - the same chosen by an if: `tmp3 = _2 or cd[4]`, `min(_2, cd[4])` (c01111)
    for (const std::string c : {"tmp2", "(iszero tmp2)", "(lt tmp2 (calldataload 4))"})
        CHECK(left("{" + set + " (if " + c + " {(setvar tmp3 tmp2)} {(setvar tmp3 (calldataload 4))}) (store 256 0 1 tmp3) (return (sized 32 tmp1))}") == 0);
    CHECK(left("{" + set + " (if (lt tmp2 5) {(setvar tmp3 tmp2)} {(setvar tmp3 (calldataload 4))}) (store 256 0 1 tmp3) (return (sized 32 tmp1))}") > 0);
    // a write between, a second reader, a loop's test: read again at every iteration
    CHECK(left("{" + set + " (setmem (range (add 32 tmp1) 32) (sized 32 5)) (store 256 0 1 tmp2) (return (sized 32 tmp1))}") == 2);
    CHECK(left("{" + set + " (store 256 0 1 tmp2) (return (sized 32 tmp2))}") == 3);
    CHECK(left("{" + set + " (while (lt loop1 (mask_shl 2 0 0 tmp2)) {(setmem (range (add 32 tmp1) 32) (sized 32 0)) (continue loopid1 {(setvar loop1 (add 1 loop1))})}"
               " loopid1 {(setvar loop1 0)}) (stop)}") == 2);
}

namespace {

Value cleaned(const std::string& text) {
    const Value t = V(text.c_str()), u = simplify::cleanup_vars(t);
    CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
    return u;
}

}  // namespace

// Past a loop that sets dozens of variables the lines read the others as the code
// did, by their names: what each was set to, written out in all of them, is how the
// lines of such code get long (c00753). Past one that sets a few, their values.
TEST_CASE("r12 one name: past a loop that sets dozens of variables") {
    Fixture fx;
    const auto left = [](int names) {
        std::string arm;
        for (int k = 0; k < names; ++k) arm += " (setvar tmp" + std::to_string(100 + k) + " (calldataload " + std::to_string(100 + 32 * k) + "))";
        std::string after;
        for (int k = 0; k < names; ++k) after += " (store 256 0 " + std::to_string(100 + k) + " tmp" + std::to_string(100 + k) + ")";
        const std::string other = [&] {
            std::string r;
            for (int k = 0; k < names; ++k) r += " (setvar tmp" + std::to_string(100 + k) + " " + std::to_string(k) + ")";
            return r;
        }();
        const Value u = cleaned("{(setvar tmp1 (add (calldataload 4) (calldataload 36)))" + other + " (while (lt loop1 3) {" + arm +
                                " (continue loopid1 {(setvar loop1 (add 1 loop1))})} loopid1 {(setvar loop1 0)})"
                                " (store 256 0 1 tmp1) (store 256 0 2 (mul 3 tmp1))" + after + " (stop)}");
        return count_of(u, V("tmp1"));
    };
    CHECK(left(5) == 0);
    CHECK(left(40) == 3);
}

// A word of memory that the code read into a variable and reads again: its variable
// from the first write on that only the floors tell from it - at the free pointer, past
// the array whose length it is. The places made of that length read no memory then,
// what the pointer is moved to stays known whatever is written, and the passes past
// it know the variable to be the word (its alias) all the same.
TEST_CASE("r12 one name: a word read again past a write at the free pointer") {
    Fixture fx;
    const std::string place = "(add 128 (mask_shl 8 0 0 (calldataload 4)))", word = "(mem (range " + place + " 32))";
    const auto text = [&](const std::string& readers) {
        return "{(setmem (range 64 32) (sized 32 (add 224 (mask_shl 8 0 0 (calldataload 4))))) (setmem (range " + place + " 32) (sized 32 (mask_shl 8 0 0 (calldataload 100))))"
               " (setvar tmp2 " + word + ") (setmem (range (mem (range 64 32)) 32) (sized 32 (calldataload 36)))" + readers + " (stop)}";
    };
    // (the word goes on being read as the variable)
    Value u = cleaned(text(" (store 256 0 1 tmp2) (store 256 0 2 (add 1 tmp2))"));
    CHECK_MESSAGE(count_of(u, V("tmp2")) == 3, dump_trace(u));
    // (read once: put where it is read)
    u = cleaned(text(" (store 256 0 1 tmp2)"));
    CHECK_MESSAGE(count_of(u, V("tmp2")) == 0, dump_trace(u));
    // the bound of the loop that copies the array: no word of memory that the loop
    // may write, for a pass that has no floors (c00679's bytes, no copy before)
    u = cleaned(text(" (while (lt loop1 tmp2) {(setmem (range (add 32 loop1 (mem (range 64 32))) 32) (mem (range (add 32 loop1 " + place + ") 32)))"
                     " (continue loopid1 {(setvar loop1 (add 32 loop1))})} loopid1 {(setvar loop1 0)}) (store 256 0 1 tmp2)"));
    CHECK_MESSAGE(find_line(u, Op::WHILE)[0] == V("(lt loop1 tmp2)"), dump_trace(u));
    // (a word at a constant place, the pointer's: its value where it is read)
    u = cleaned("{(setvar tmp1 (mem (range 64 32))) (setmem (range (add 96 (mem (range 64 32))) 32) (sized 32 (calldataload 36)))"
                " (store 256 0 1 tmp1) (store 256 0 2 (add 1 tmp1)) (stop)}");
    CHECK_MESSAGE(count_of(u, V("tmp1")) == 0, dump_trace(u));
}

// The key of a mapping made of the bits of two words, a hash that a variable holds
// and the calldata (an upkeep's id, its type in it: c01055): a name for the slots of
// its record, and for what is made of it.
TEST_CASE("r12 one name: a mapping's key put together of parts") {
    Fixture fx;
    const auto text = [](const std::string& key) {
        std::string t = "{(setvar tmp3 (sha3 (sized 32 (calldataload 4)) (sized 32 address)))";
        for (int k = 0; k < 4; ++k) t += " (store 256 0 (add " + std::to_string(k) + " (sha3 (sized 32 " + key + ") (sized 32 4))) (calldataload " + std::to_string(36 + 32 * k) + "))";
        return t + " (store 256 0 9 " + key + ") (stop)}";
    };
    const std::string id = "(or (mask_shl 32 224 0 tmp3) (mask_shl 8 0 128 (calldataload 100)) (mask_shl 128 0 0 tmp3))";
    const Value u = named(text(id));
    CHECK_MESSAGE(names_of(u, V(id.c_str())) == 1, dump_trace(u));
    CHECK_MESSAGE(count_of(u, V(id.c_str())) == 1, dump_trace(u));
}

// The fields of a slot stored side by side, together a value the trace has: its
// store, one line, the word named with the others.
TEST_CASE("r12 one name: a value made of parts, stored by its parts") {
    Fixture fx;
    const auto text = [](const std::string& stores, const std::string& key) {
        return "{(setvar tmp3 (sha3 (sized 32 (calldataload 4)) (sized 32 address))) " + stores + " (store 256 0 (sha3 (sized 32 " + key +
               ") (sized 32 4)) (calldataload 36)) (stop)}";
    };
    const std::string id = "(or (mask_shl 32 224 0 tmp3) (mask_shl 8 0 128 (calldataload 100)) (mask_shl 128 0 0 tmp3))";
    const std::string low = "(store 128 0 9 (mask_shl 128 0 0 tmp3))", kind = "(store 8 128 9 (mask_shl 8 0 0 (calldataload 100)))",
                      high = "(store 120 136 9 (mask_shl 32 224 -136 tmp3))";
    const auto stores = [&](const std::string& t) {
        const Value v = V(t.c_str()), u = simplify::whole_stores(v);
        // (the slots as they are left, not each store)
        FunctionInfo fn;
        fn.kind = FunctionInfo::Kind::Selector;
        exec::Program p;
        exec::Machine m(p);
        for (int s = 0; s < 24; ++s) {
            World w1{u64(s)}, w2{u64(s)};
            const exec::Outcome a = m.run(w1, fn, v), b = m.run(w2, fn, u);
            CHECK_MESSAGE((a.status == b.status && a.status != exec::Status::Bug && a.data == b.data && w1.storage == w2.storage), dump_trace(u));
        }
        return count_op(u, Op::STORE);
    };
    const std::string all = low + " " + kind + " " + high;
    CHECK(stores(text(all, id)) == 2);
    CHECK(stores(text("(if (calldataload 68) {" + all + "} {})", id)) == 2);
    CHECK(find_line(simplify::whole_stores(V(text(all, id).c_str())), Op::STORE)[3] == V(id.c_str()));
    // the value nowhere else; some of its bits not stored; a line between
    CHECK(stores(text(all, "(calldataload 68)")) == 4);
    CHECK(stores(text(low + " " + kind, id)) == 3);
    CHECK(stores(text(low + " (store 256 0 7 (storage 256 0 9)) " + kind + " " + high, id)) == 5);
    // a part of another slot; a part read from the slot, the parts before it stored
    CHECK(stores(text(low + " " + kind + " (store 120 136 8 (mask_shl 32 224 -136 tmp3))", id)) == 4);
    CHECK(stores(text(low + " " + kind + " (store 120 136 9 (storage 120 136 9))", id)) == 4);
}

// A byte of a buffer that both arms of a test read - an RLP item's second byte, the
// first of its length in one arm, the only one of a string in the other (c00440's
// decoder) -, a line each: its name before the test.
TEST_CASE("r12 one name: a byte that both arms of a test read") {
    Fixture fx;
    const std::string byte = "(mem (range (add 1 tmp1) 1))";
    const auto text = [&](const std::string& yes, const std::string& no, const std::string& before = "") {
        return "{(setvar tmp1 (mem (range (add 160 (mask_shl 8 0 0 (calldataload 4))) 32)))" + before + " (if (gt (calldataload 36) 183) {" + yes + "} {" + no + "}) (stop)}";
    };
    const auto left = [&](const std::string& t) {
        const Value v = V(t.c_str());
        const simplify::FloorScope scope(v);
        const Value u = simplify::held_reads(v);
        CHECK_MESSAGE(same_runs(v, u), t << "\n->\n" << dump_trace(u));
        return count_of(u, V(byte.c_str()));
    };
    const std::string first = "(store 256 0 1 (mul 7 " + byte + "))", second = "(store 256 0 2 (add 9 " + byte + "))";
    CHECK(left(text(first, second)) == 1);
    CHECK(left(text(first + " (store 256 0 3 " + byte + ")", second)) == 1);
    // (one arm alone; the byte written first in one; its place set there)
    CHECK(left(text(first, "")) == 1);
    CHECK(left(text(first, "(setmem (range (add 1 tmp1) 1) (sized 1 5)) " + second)) == 2);
    CHECK(left(text("(setvar tmp1 (calldataload 68)) " + first, "(setvar tmp1 (calldataload 100)) " + second)) == 2);
}

// A word of memory read again into a second variable, where the first one still
// holds it - on each of the two paths before it was written as what the variable is
// set to -: one name (cToken's seize: `_10 = mem[256]`, the seized share _12 the line
// before is written with).
TEST_CASE("r12 one name: a word read into a second variable") {
    Fixture fx;
    const auto left = [](const std::string& between) {
        const Value t = V(("{(setmem (range 256 32) (sized 32 0)) (if (calldataload 4) {(setvar tmp1 (div (calldataload 36) 7)) (setmem (range 256 32) (sized 32 (div (calldataload 36) 7)))}"
                           " {(setvar tmp1 0)})" + between + " (setvar tmp2 (mem (range 256 32))) (store 256 0 1 tmp2) (store 256 0 2 (add 5 tmp2)) (stop)}").c_str());
        const simplify::FloorScope scope(t);  // (the last passes run in the rounds' scope)
        const Value u = simplify::copies_out(simplify::held_reads(t));
        CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
        return count_of(u, V("tmp2"));
    };
    CHECK(left("") == 0);
    CHECK(left(" (setmem (range 260 1) (sized 1 (calldataload 68)))") == 3);
    CHECK(left(" (setvar tmp1 9)") == 3);
}

// The hash of a string in memory that the code holds in a variable, one line left that
// reads it - the digest it is part of has a name -: in that line. Not past a write of the
// string, nor where two lines read it.
TEST_CASE("r12 one name: a hash of memory that one line reads") {
    Fixture fx;
    const auto text = [](const std::string& between, const std::string& after) {
        return "{(setvar tmp1 (mem (range 64 32))) (setvar tmp2 (sha3 (mem (range (add 32 tmp1) (mask_shl 5 0 0 (calldataload 36))))))" + between +
               " (store 256 0 2 (sha3 (sized 32 7) (sized 32 tmp2)))" + after + " (stop)}";
    };
    const auto left = [](const std::string& s) {
        const Value t = V(s.c_str()), u = simplify::put_back_words(t);
        CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
        return count_of(u, V("tmp2"));
    };
    CHECK(left(text(" (store 256 0 1 5) (setmem (range 0 32) (sized 32 3))", "")) == 0);
    CHECK(left(text(" (setmem (range (add 40 tmp1) 32) (sized 32 3))", "")) == 2);
    CHECK(left(text("", " (store 256 0 3 tmp2)")) == 3);
}
