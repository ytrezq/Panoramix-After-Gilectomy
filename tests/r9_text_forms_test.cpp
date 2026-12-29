// Round 9: forms of the text the allow lists and the review's residues
// named, made by generic rules.
//
//  - A word equal to its top n bytes in place - `mem[p] == mem[p len 4] <<
//    224`, the check that a decoded word is a bytes4 (readability's
//    slice_check2) - is the 32 - n bytes after them all zero: `not mem[p + 4
//    len 28]`, `not ext_call.return_data[4 len 28]` (simplify/exp.cpp
//    top_bytes_check). (r12) - of a word a call returned, masked to them: compared
//    with a number, those bytes and the number they are (returned_top).
//  - A variable each of whose assignments copies one name w, set once by a
//    line no loop holds, is w (simplify/vars.cpp merge_copies): `_57 = _54`
//    at the end of both arms of an if gone, the reads of `_57` reading `_54`
//    (0x's fillOrder, a join's name the naming left a copy of the order's
//    hash in each arm).
//  - The variable of the trace that holds a word of a buffer where a line's
//    decoded bytes read it (a call's, a log's, a return's or a revert's
//    data) stands in those bytes (simplify/vars.cpp data_held_): c00683's
//    call, `args ..., 0, _102, ...` (an array's length), not `mem[ceil32(_1)
//    + 224]` where round 8's floors showed the word unchanged.
//
// Each checked by running the trace before and after in the trace machine
// on random worlds.
#include "r8_support.hpp"

using namespace pan;
using namespace r8;

namespace {

namespace S = pan::simplify;

const char* kTop224 = "0x100000000000000000000000000000000000000000000000000000000";   // 2^224

// a trace writing x at 0, then returning 1 where cond holds, 2 where not
std::string check_trace(const std::string& x, const std::string& cond) {
    return "{(setmem (range 0 32) (sized 32 " + x + ")) (if " + cond +
           " {(return (sized 32 1))} {(return (sized 32 2))})}";
}

// merge_copies (name_values' last step) on the trace, checked by execution
Value merged(const std::string& text) {
    Value t = V(text.c_str());
    Value u = S::merge_copies(t);
    CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
    return u;
}

// the SETVARs of v (any depth) that set name
u32 sets_of(Value v, Value name) {
    if (!(v.is_expr() || v.is_list())) return 0;
    u32 n = v.is(Op::SETVAR, 2) && v[0] == name ? 1 : 0;
    for (Value a : v.args()) n += sets_of(a, name);
    return n;
}

bool reads(Value v, Value name) {
    if (v == name) return true;
    if (!(v.is_expr() || v.is_list())) return false;
    if (v.is(Op::SETVAR, 2)) return reads(v[1], name);
    for (Value a : v.args())
        if (reads(a, name)) return true;
    return false;
}

}  // namespace

TEST_CASE("r9 text forms: a word equal to its top bytes in place is the bytes after them all zero") {
    Fixture fx;
    const std::string w = "(mem (range 0 32))";
    const std::string eq = std::string("(eq ") + w + " (mul " + kTop224 + " (mem (range 0 4))))";
    const Value s = S::simplify_exp(V(eq.c_str()));
    CHECK_MESSAGE(s == V("(iszero (mem (range 4 28)))"), dump(s));
    // either operand first
    const std::string swapped = std::string("(eq (mul ") + kTop224 + " (mem (range 0 4))) " + w + ")";
    CHECK(S::simplify_exp(V(swapped.c_str())) == s);
    // the same value, a word with low bytes and one without: run
    for (const char* x : {"(calldataload 4)", "(mask_shl 32 224 0 (calldataload 4))"}) {
        const Value a = V(check_trace(x, eq).c_str());
        const Value b = V(check_trace(x, "(iszero (mem (range 4 28)))").c_str());
        CHECK_MESSAGE(same_runs(a, b), x);
    }
    // a call's return data likewise; a bytes16 (2^128) too
    const std::string rd = std::string("(eq (returndata_bytes 1 0 32) (mul ") + kTop224 + " (returndata_bytes 1 0 4)))";
    CHECK(S::simplify_exp(V(rd.c_str())) == V("(iszero (returndata_bytes 1 4 28))"));
    const std::string b16 = "(eq (mem (range 64 32)) (mul 0x100000000000000000000000000000000 (mem (range 64 16))))";
    CHECK(S::simplify_exp(V(b16.c_str())) == V("(iszero (mem (range 80 16)))"));
    // not: another place, another power, another word
    for (const char* e : {"(eq (mem (range 0 32)) (mul 0x100000000000000000000000000000000000000000000000000000000 (mem (range 32 4))))",
                          "(eq (mem (range 0 32)) (mul 0x10000000000000000000000000000000000000000000000000000000 (mem (range 0 4))))",
                          "(eq (calldataload 4) (mul 0x100000000000000000000000000000000000000000000000000000000 (mem (range 0 4))))"}) {
        const Value r = S::simplify_exp(V(e));
        CHECK_MESSAGE(r.is(Op::EQ), e << " -> " << dump(r));
    }
}

TEST_CASE("r12 text forms: the first bytes of a returned word compared with a number, with the word") {
    Fixture fx;
    // the answer a receiver of tokens gives, a bytes4
    const std::string rd = "(returndata_bytes 1 0 32)", top = "(mask_shl 32 224 0 " + rd + ")", rest(56, '0');
    const auto simple = [](const std::string& e) { return S::simplify_exp(V(e.c_str())); };
    CHECK(simple("(eq " + top + " 0xf23a6e61" + rest + ")") == V("(eq (returndata_bytes 1 0 4) 0xf23a6e61)"));
    CHECK(simple("(eq 0xf23a6e61" + rest + " " + top + ")") == simple("(eq " + top + " 0xf23a6e61" + rest + ")"));
    CHECK(simple("(eq " + top + " " + rd + ")") == V("(iszero (returndata_bytes 1 4 28))"));
    CHECK(simple("(eq " + rd + " " + top + ")") == V("(iszero (returndata_bytes 1 4 28))"));
    // (a number with a byte after them: never)
    CHECK(simple("(eq " + top + " 0xf23a6e61" + std::string(55, '0') + "1)") == V("0"));
    // the low bytes, bytes moved down, no whole bytes: as they are
    for (const char* e : {"(eq (mask_shl 160 0 0 (returndata_bytes 1 0 32)) 5)", "(eq (mask_shl 32 224 -224 (returndata_bytes 1 0 32)) 5)",
                          "(eq (mask_shl 31 225 0 (returndata_bytes 1 0 32)) 0x8000000000000000000000000000000000000000000000000000000000000000)"})
        CHECK_MESSAGE(has_op(simple(e), Op::MASK_SHL), e << " -> " << dump(simple(e)));
    // the same value for the answers there are: run
    for (const std::string& other : {"0xf23a6e61" + rest, std::string("0"), rd}) {
        const std::string line = "(return (sized 32 (eq " + top + " " + other + ")))}", call = "{(call 1 gas 0xdead 0 None None) ";
        const Value a = V((call + line).c_str());
        CHECK_MESSAGE(same_runs(a, S::simplify_exps(a)), other);
    }
}

TEST_CASE("r9 text forms: a variable each of whose sets copies one name set once is that name") {
    Fixture fx;
    // tmp1 set once at the top; tmp2 set to it at the end of both arms
    Value u = merged("{(setvar tmp1 (add 7 (calldataload 4)))"
                    " (if (calldataload 36) {(store 256 0 1 tmp1) (setvar tmp2 tmp1)} {(setvar tmp2 tmp1)})"
                    " (store 256 0 2 tmp2) (return (sized 32 tmp2))}");
    const Value t1 = V("tmp1"), t2 = V("tmp2");
    CHECK_MESSAGE(sets_of(u, t2) == 0, dump_trace(u));
    CHECK_MESSAGE(!reads(u, t2), dump_trace(u));
    CHECK_MESSAGE(sets_of(u, t1) == 1, dump_trace(u));
    // not where the copies are of two names
    u = merged("{(setvar tmp1 (add 7 (calldataload 4))) (setvar tmp3 (add 9 (calldataload 4)))"
              " (if (calldataload 36) {(setvar tmp2 tmp1)} {(setvar tmp2 tmp3)})"
              " (store 256 0 2 tmp2) (return (sized 32 tmp2))}");
    CHECK_MESSAGE(sets_of(u, t2) == 2, dump_trace(u));
    // not where the name copied is set in a loop: a copy may read an
    // iteration's value the reads after a later one don't
    u = merged("{(while (lt loop0 3) {(setvar tmp1 (add loop0 (calldataload 4)))"
              " (if (calldataload 36) {(setvar tmp2 tmp1)} {(setvar tmp2 tmp1)})"
              " (store 256 0 loop0 tmp2)"
              " (continue loopid1 {(setvar loop0 (add 1 loop0))})} loopid1 {(setvar loop0 0)})"
              " (return (sized 32 1))}");
    CHECK_MESSAGE(sets_of(u, t2) == 2, dump_trace(u));
}

namespace {
// a place that isn't a constant: 512 past a byte of the calldata
const std::string P = "(add 512 (mask_shl 8 0 0 (calldataload 4)))";
const std::string W = "(mem (range " + P + " 32))";

// name_values on the trace, checked by execution
Value named(const std::string& text) {
    Value t = V(text.c_str());
    Vars vars(t);
    Value u = S::name_values(t);
    CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
    return u;
}
}  // namespace

TEST_CASE("r9 text forms: the variable that holds a word stands in the bytes a return reads") {
    Fixture fx;
    // tmp1 holds the word; the return's bytes read the word, once
    Value u = named("{(setmem (range " + P + " 32) (sized 32 (calldataload 36))) (setvar tmp1 " + W +
                    ") (store 256 0 1 (add 1 tmp1)) (return (sized 32 " + W + "))}");
    const Value ret = last(u);
    REQUIRE_MESSAGE(ret.is(Op::RETURN), dump_trace(u));
    CHECK_MESSAGE(reads(ret, V("tmp1")), dump_trace(u));
    CHECK_MESSAGE(!has_op(ret, Op::MEM), dump_trace(u));
    // not where the word was written since the variable was set
    u = named("{(setmem (range " + P + " 32) (sized 32 (calldataload 36))) (setvar tmp1 " + W +
              ") (store 256 0 1 (add 1 tmp1)) (setmem (range " + P + " 32) (sized 32 (calldataload 68)))"
              " (return (sized 32 " + W + "))}");
    CHECK_MESSAGE(!reads(last(u), V("tmp1")), dump_trace(u));
}
