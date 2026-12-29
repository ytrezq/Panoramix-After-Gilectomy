// Round 12: what the variables that hold pointers are at least
// (simplify/floor.cpp), and what a condition between two words says of a
// position (algebra/compare.cpp).
//
// A pointer that is a variable - the free pointer past a join, at a loop's
// head - is placed by its floor alone: at least the pointer it was made from
// plus what was added. The rules here keep that relation through the joins,
// the loops and the long chains of allocations; each with a shape where it
// must not hold.
#include "r8_support.hpp"

#include "algebra/compare.hpp"
#include "algebra/construct.hpp"
#include "algebra/facts.hpp"
#include "algebra/linear.hpp"
#include "loops/loops.hpp"
#include "simplify/effects.hpp"
#include "simplify/floor.hpp"
#include "simplify/internal.hpp"
#include "simplify/simplify.hpp"

using namespace pan;
using namespace r8;
namespace S = pan::simplify;

namespace {

constexpr alg::Top kMem = alg::Top::Memory;

bool at_least(Value x, Value low, const alg::Facts& f) { return alg::le(low, x, kMem, &f) == Tri::True; }

// the write at `range` and the word at 64 apart
bool misses_pointer(const char* range, const alg::Facts& f) {
    return mem::overlaps(V(range), V("(range 64 32)"), &f) == Tri::False;
}

// a pass over text's memory, the variables' values not given to the algebra
// (as those of names made on the way), run before and after
Value mems_alone(const std::string& text) {
    const Value t = V(text.c_str());
    const Value u = S::cleanup_mems(t);
    CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
    return u;
}

}  // namespace

TEST_CASE("r12 pointers: a variable set to a sum of two pointers' terms is past both") {
    Fixture fx;
    const alg::Facts f = alg::Facts().with_floor(V("tmp1"), V("128")).with_floor(V("tmp2"), V("32"));
    const alg::Facts g = S::floor_transfer(f, V("(setvar tmp3 (add 8 tmp1 tmp2))"));
    CHECK(at_least(V("tmp3"), V("(add 8 tmp1 tmp2)"), g));
    CHECK(at_least(V("tmp3"), V("(add 40 tmp1)"), g));
    CHECK(at_least(V("tmp3"), V("168"), g));
    // set again, the relation to it is gone
    const alg::Facts h = S::floor_transfer(g, V("(setvar tmp1 (calldataload 4))"));
    CHECK(alg::le(V("tmp1"), V("tmp3"), kMem, &h) == Tri::None);
}

TEST_CASE("r12 pointers: two arms' own pointers, each past the one before the if") {
    Fixture fx;
    // (each arm named the buffer it made: tmp1 past tmp0 in the one, tmp2 in
    // the other; tmp3 past those)
    const alg::Facts before = alg::Facts().with_floor(V("tmp0"), V("128"));
    const alg::Facts t = before.with_floor(V("tmp1"), V("(add 32 tmp0 (mask_shl 251 5 0 (add 31 (returndatasize 1))))"))
                             .with_floor(V("tmp3"), V("(add 580 tmp1)"));
    const alg::Facts e = before.with_floor(V("tmp2"), V("(add 64 tmp0)")).with_floor(V("tmp3"), V("(add 612 tmp2)"));
    const alg::Facts j = S::floor_join(before, before, t, e);
    CHECK(at_least(V("tmp3"), V("(add 612 tmp0)"), j));
    CHECK(at_least(V("tmp3"), V("740"), j));
    CHECK(!at_least(V("tmp3"), V("(add 640 tmp0)"), j));
    // no pointer before the if that both are past: the constant alone
    const alg::Facts e2 = before.with_floor(V("tmp2"), V("224")).with_floor(V("tmp3"), V("(add 612 tmp2)"));
    const alg::Facts j2 = S::floor_join(before, before, t, e2);
    CHECK(at_least(V("tmp3"), V("740"), j2));
    CHECK(alg::le(V("tmp0"), V("tmp3"), kMem, &j2) == Tri::None);
}

TEST_CASE("r12 pointers: a floor that passes through a loop loses what the loop changes of it, no more") {
    Fixture fx;
    // (tmp1, past an array of slot 2's length: the loop stores slots at
    // places of the calldata, reads no tmp1)
    const alg::Facts f = alg::Facts().with_floor(V("tmp1"), V("(add 352 (mul 32 (storage 256 0 2)))"));
    const Value loop = V("(while (lt loop0 (calldataload 4)) {(store 256 0 (calldataload 68) loop0)"
                         " (continue loopid1 {(setvar loop0 (add 1 loop0))})} loopid1 {(setvar loop0 0)})");
    const alg::Facts h = S::floor_loop(f, loop);
    CHECK(at_least(V("tmp1"), V("352"), h));
    CHECK(alg::le(V("(add 352 (mul 32 (storage 256 0 2)))"), V("tmp1"), kMem, &h) == Tri::None);
    // a loop that sets it: none
    const Value sets = V("(while (lt loop0 (calldataload 4)) {(setvar tmp1 (calldataload loop0))"
                         " (continue loopid1 {(setvar loop0 (add 1 loop0))})} loopid1 {(setvar loop0 0)})");
    CHECK(S::floor_loop(f, sets).floor_of(V("tmp1")).nil());
}

TEST_CASE("r12 pointers: a cursor that only rises is at least what stays of its start") {
    Fixture fx;
    // (its start reads a slot the loop stores)
    const Value loop = V("(while (lt loop0 (calldataload 4)) {(store 256 0 (calldataload 68) loop0)"
                         " (continue loopid1 {(setvar loop0 (add 1 loop0)) (setvar loop1 (add 32 loop1))})} loopid1"
                         " {(setvar loop0 0) (setvar loop1 (add 192 (mul 64 (storage 256 0 2))))})");
    const alg::Facts h = S::floor_loop(alg::Facts().with_floor(u64(64), V("128")), loop);
    CHECK(at_least(V("loop1"), V("192"), h));
    // one that goes down on a path: none
    const Value down = V("(while (lt loop0 (calldataload 4)) {(store 256 0 (calldataload 68) loop0)"
                         " (if (calldataload 100) {(continue loopid1 {(setvar loop0 (add 1 loop0)) (setvar loop1 (add 32 loop1))})}"
                         " {(continue loopid1 {(setvar loop0 (add 1 loop0)) (setvar loop1 (add -32 loop1))})})} loopid1"
                         " {(setvar loop0 0) (setvar loop1 (add 192 (mul 64 (storage 256 0 2))))})");
    CHECK(S::floor_loop(alg::Facts().with_floor(u64(64), V("128")), down).floor_of(V("loop1")).nil());
}

TEST_CASE("r12 pointers: the pointer named before a loop that changes what it was made of") {
    Fixture fx;
    const Value u = mems_alone(
        "{(setmem (range 128 32) (sized 32 (calldataload 36))) (setvar tmp1 (add 160 (mul 32 (and 31 (storage 256 0 2)))))"
        " (setmem (range 64 32) (sized 32 tmp1))"
        " (while (lt loop0 (and 3 (calldataload 4))) {(store 256 0 (and 3 (calldataload 68)) loop0)"
        " (continue loopid1 {(setvar loop0 (add 1 loop0))})} loopid1 {(setvar loop0 0)})"
        " (setmem (range (add 4 tmp1) 32) (sized 32 (calldataload 100))) (setmem (range 64 32) (sized 32 (add 100 tmp1)))"
        " (return (data (mem (range 128 32)) (mem (range (add 4 tmp1) 32)) (mem (range 64 32))))}");
    CHECK_MESSAGE(!has_op(last(u), Op::MEM), dump_trace(u));
}

TEST_CASE("r12 pointers: more variables than a summary once told apart") {
    Fixture fx;
    // (a loop whose body sets 40 variables sets no other: what was known of
    // tmp1 stays)
    std::string body, many;
    for (int k = 0; k < 40; ++k) body += " (setvar tmp" + std::to_string(100 + k) + " (calldataload (add loop0 " + std::to_string(32 * k) + ")))";
    const std::string loop = "(while (lt loop0 (calldataload 4)) {" + body +
                             " (continue loopid1 {(setvar loop0 (add 1 loop0))})} loopid1 {(setvar loop0 0)})";
    const alg::Facts f = alg::Facts().with_floor(V("tmp1"), V("352"));
    CHECK(S::floor_loop(f, V(loop.c_str())).floor_of(V("tmp1")) == V("352"));
    CHECK(!(S::summary(V(loop.c_str())).writes_any & S::S_VARS));
    CHECK(S::floor_loop(f.with_floor(V("tmp120"), V("64")), V(loop.c_str())).floor_of(V("tmp120")).nil());
    // past the cap: any variable
    for (int k = 0; k < 300; ++k) many += " (setvar tmp" + std::to_string(1000 + k) + " 1)";
    CHECK((S::summary(V(("{" + many + "}").c_str())).writes_any & S::S_VARS) != 0);
}

TEST_CASE("r12 pointers: a checked subtraction bounds what it was taken from") {
    Fixture fx;
    auto low = [](const char* cond) -> Value {
        for (const alg::CondBound& b : alg::cond_bounds(V(cond)))
            if (b.x == V("loop1")) return b.lo;
        return Value();
    };
    CHECK(low("(le (add -1 loop1) loop1)") == V("1"));
    CHECK(low("(iszero (gt (add -3 loop1) loop1))") == V("3"));
    CHECK(low("(iszero (lt loop1 (add -3 loop1)))") == V("3"));
    // (the difference that does wrap, a sum, another word's: nothing)
    CHECK(low("(gt (add -3 loop1) loop1)").nil());
    CHECK(low("(le (add 1 loop1) loop1)").nil());
    CHECK(low("(le (add -1 loop1) loop2)").nil());
    // the digits of a number written from the last to the first past their
    // length: it stays
    const Value u = mems("{(setmem (range 384 32) (sized 32 (calldataload 4)))"
                         " (while (calldataload (mul 32 loop1))"
                         " {(if (gt (add -1 loop1) loop1) {(revert None)}"
                         " {(setmem (range (add 415 loop1) 1) (sized 1 48))"
                         " (continue loopid1 {(setvar loop1 (add -1 loop1))})})} loopid1 {(setvar loop1 (and 7 (storage 256 0 7)))})"
                         " (return (mem (range 384 32)))}");
    CHECK_MESSAGE(last(u) == V("(return (sized 32 (calldataload 4)))"), dump_trace(u));
    // ... not where the count isn't checked: at 0 the write is the length's last byte
    const Value w = mems("{(setmem (range 384 32) (sized 32 (calldataload 4)))"
                         " (while (calldataload (mul 32 loop1)) {(setmem (range (add 415 loop1) 1) (sized 1 48))"
                         " (continue loopid1 {(setvar loop1 (add 1 loop1))})} loopid1 {(setvar loop1 (and 7 (storage 256 0 7)))})"
                         " (return (mem (range 384 32)))}");
    CHECK_MESSAGE(has_op(last(w), Op::MEM), dump_trace(w));
}

TEST_CASE("r12 pointers: a pointer checked against the one it was made from is past what that one is") {
    Fixture fx;
    // (what is added any word, for all the ranges tell: a word of the
    // calldata, nothing says below 2^64)
    const std::string p = "(add 32 tmp1 (mask_shl 251 5 0 (calldataload 4)))";
    const std::string p4 = "(add 36 tmp1 (mask_shl 251 5 0 (calldataload 4)))";
    const alg::Facts f = alg::Facts().with_floor(V("tmp1"), V("128"));
    const Value check = V(("(or (gt " + p + " 18446744073709551615) (lt " + p + " tmp1))").c_str());
    const alg::Facts g = f.with(check, false);
    CHECK(misses_pointer(("(range " + p + " 32)").c_str(), g));
    CHECK(misses_pointer(("(range " + p4 + " 32)").c_str(), g));
    CHECK(!misses_pointer(("(range " + p + " 32)").c_str(), f));
    CHECK(!misses_pointer(("(range " + p4 + " 32)").c_str(), f));
    // (4 bytes further on only where the sum can't wrap: not told that the
    // pointer is below 2^64 - nor, checked against a word at 0, that it is
    // past anything)
    const alg::Facts h = f.with(V(("(lt " + p + " tmp1)").c_str()), false);
    CHECK(misses_pointer(("(range " + p + " 32)").c_str(), h));
    CHECK(!misses_pointer(("(range " + p4 + " 32)").c_str(), h));
    CHECK(!misses_pointer(("(range " + p + " 32)").c_str(), alg::Facts().with(check, false)));
    // the pointer moved so in memory: the word is known past the write at it
    const std::string q = "(add 192 (mask_shl 251 5 0 (calldataload 4)))";
    const std::string q4 = "(add 196 (mask_shl 251 5 0 (calldataload 4)))";
    const Value u = mems(("{(setmem (range 64 32) (sized 32 160)) (if (or (gt " + q + " 18446744073709551615) (lt " + q +
                          " 160)) {(revert None)} {(setmem (range 64 32) (sized 32 " + q + ")) (setmem (range " + q +
                          " 32) (sized 32 0x1234)) (setmem (range " + q4 +
                          " 32) (sized 32 (calldataload 4))) (return (mem (range 64 32)))})}")
                             .c_str());
    CHECK_MESSAGE(!has_op(find_line(u, Op::RETURN), Op::MEM), dump_trace(u));
}

TEST_CASE("r12 algebra: the last bytes of a difference moved up and down are its low bits") {
    Fixture fx;
    // (a word copied in two parts, 28 bytes and 4: `((a - b) << 224) >> 224`)
    const std::string up = "26959946667150639794667015087019630673637144422540572481103610249216", down = "-26959946667150639794667015087019630673637144422540572481103610249216";
    const std::string sum = "(add (mul " + up + " (calldataload 4)) (mul " + down + " (calldataload 36)))";
    const Value x = V(("(mask_shl 32 224 -224 " + sum + ")").c_str());
    CHECK(S::simplify_exp(x) == V("(mask_shl 32 0 0 (add (calldataload 4) (mul -1 (calldataload 36))))"));
    const Value t = V(("{(return (sized 32 (mask_shl 32 224 -224 " + sum + ")))}").c_str());
    const Value w = V("{(return (sized 32 (mask_shl 32 0 0 (add (calldataload 4) (mul -1 (calldataload 36))))))}");
    CHECK(same_runs(t, w));
    // a term that isn't a multiple: as it is
    const std::string odd = "(add (mul " + up + " (calldataload 4)) (calldataload 36))";
    CHECK(S::simplify_exp(V(("(mask_shl 32 224 -224 " + odd + ")").c_str())).is(Op::MASK_SHL, 4));
    CHECK(S::simplify_exp(V(("(mask_shl 32 224 -224 " + odd + ")").c_str()))[1] == V("224"));
}

TEST_CASE("r12 pointers: an array decoded from a call's return data, copied past it") {
    Fixture fx;
    // (its words read inside the buffer - the decoder's check that its end
    // is not past the buffer's -, written past the buffer's end rounded up)
    const std::string end = "(add 160 tmp2 (mul 32 tmp3))", up = "(mask_shl 251 5 0 (add 31 (returndatasize 1)))";
    const Value u = whole(("{(call 1 gas 0xdead 0 None None) (setmem (range 128 (returndatasize 1)) (returndata_bytes 1 0 (returndatasize 1)))"
                           " (setvar tmp2 (and 1023 (mem (range 128 32)))) (setvar tmp3 (and 15 (mem (range (add 128 tmp2) 32))))"
                           " (setmem (range (add 128 " + up + ") 32) (sized 32 tmp3))"
                           " (if (gt " + end + " (add 128 (returndatasize 1))) {(revert None)} {"
                           " (while (lt loop2 " + end + ") {(setmem (range loop1 32) (mem (range loop2 32)))"
                           " (continue loopid1 {(setvar loop1 (add 32 loop1)) (setvar loop2 (add 32 loop2))})} loopid1"
                           " {(setvar loop1 (add 160 " + up + ")) (setvar loop2 (add 160 tmp2))})"
                           " (return (mem (range (add 128 " + up + ") (add 32 (mul 32 tmp3)))))})}")
                              .c_str());
    CHECK_MESSAGE(!has_op(u, Op::WHILE), dump_trace(u));
}

TEST_CASE("r12 loops: a copy of as many words as a test allowed, the count a word of memory") {
    Fixture fx;
    // (Vyper's dynamic arrays: `assert count <= 10`, count words from 1024 on
    // to 1504: 320 bytes, short of them)
    auto copied = [](const std::string& text) {
        const Value t = V(text.c_str());
        Vars vars(t);
        const Value u = loops::loops_to_setmems(t);
        if (u == t) return false;  // (a loop of any count: not run to the machine's limit)
        CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
        return !has_op(u, Op::WHILE);
    };
    const std::string n = "(mem (range 992 32))";
    auto trace = [&](const std::string& test, const std::string& between, const std::string& bound) {
        return "{(setmem (range 992 32) (sized 32 (and 15 (calldataload 4)))) (setmem (range 1024 320) (calldata_bytes 36 320)) (setvar tmp4 " + n + ") (if " + test +
               " {(revert None)} {" + between + " (while (iszero (eq loop0 " + bound +
               ")) {(setmem (range (add 1504 (mul 32 loop0)) 32) (mem (range (add 1024 (mul 32 loop0)) 32)))"
               " (continue loopid1 {(setvar loop0 (add 1 loop0))})} loopid1 {(setvar loop0 0)}) (return (mem (range 1504 320)))})}";
    };
    // the bound read at every iteration: once the copy is known to end before
    // 1824, it is what it was where the loop starts, where the test holds
    CHECK(copied(trace("(gt " + n + " 10)", "", n)));
    // the variable that holds it, after a write that may change the word the
    // test read
    CHECK(copied(trace("(gt " + n + " 10)", "(setmem (range 64 32) (sized 32 5))", "tmp4")));
    // twenty words would run into those copied; no test
    CHECK(!copied(trace("(gt " + n + " 20)", "", n)));
    CHECK(!copied(trace("(gt " + n + " 20)", "(setmem (range 64 32) (sized 32 5))", "tmp4")));
    CHECK(!copied(trace("(gt (calldataload 356) 10)", "", n)));
    // the word written between the test and the loop: the test says nothing of it
    CHECK(!copied(trace("(gt " + n + " 10)", "(setmem (range 992 32) (sized 32 (calldataload 356)))", n)));
    // (of a variable set again)
    CHECK(!copied(trace("(gt " + n + " 10)", "(setvar tmp4 (calldataload 356))", "tmp4")));
}

TEST_CASE("r12 pointers: the words of a message copied to the buffer each arm made") {
    Fixture fx;
    // (the free pointer 288 on one path, 192 on the other - a variable past
    // the join, whose values the algebra wasn't given -, the message at 224 or
    // 160, below: a copy, no loop)
    const char* arms = "(if (calldataload 4)"
                       " {(setmem (range 64 32) (sized 32 288)) (setvar tmp10 35) (setvar tmp12 224)"
                       " (setmem (range 224 32) (sized 32 (calldataload 36))) (setmem (range 256 32) (sized 32 (calldataload 68)))}"
                       " {(setmem (range 64 32) (sized 32 192)) (setvar tmp10 22) (setvar tmp12 160)"
                       " (setmem (range 160 32) (sized 32 (calldataload 100)))})";
    const std::string copy = " (setmem (range (add 68 (mem (range 64 32))) 32) (mem (range tmp12 32)))"
                             " (while (lt loop1 tmp10) {(setmem (range (add 68 loop1 (mem (range 64 32))) 32) (mem (range (add tmp12 loop1) 32)))"
                             " (continue loopid1 {(setvar loop1 (add 32 loop1))})} loopid1 {(setvar loop1 32)})";
    Value u = whole((std::string("{") + arms + copy + " (log1 (mem (range (add 68 (mem (range 64 32))) tmp10)) 5) (stop)}").c_str());
    CHECK_MESSAGE(!has_op(u, Op::WHILE), dump_trace(u));
    // the same before a revert - of a multiple of 32 bytes, or padded -: a
    // message of its own on each path
    u = whole((std::string("{") + arms + copy +
               " (if (mask_shl 5 0 0 tmp10) {(revert (mem (range (mem (range 64 32)) (add 68 tmp10))))}"
               " {(revert (mem (range (mem (range 64 32)) (add 100 tmp10))))})}")
                  .c_str());
    CHECK_MESSAGE(!has_op(u, Op::WHILE), dump_trace(u));
    CHECK_MESSAGE(count_op(u, Op::REVERT) == 2, dump_trace(u));
}

TEST_CASE("r12 pointers: a word whose floor reads a pointer inside a mask gives the variable that floor") {
    Fixture fx;
    // (mem[64] at least floor32(tmp1 + 3944) + 399, tmp1 at least 448 - read
    // as `448 + d` inside the mask, no sum with d as a term)
    const alg::Facts f = alg::Facts()
                             .with_floor(V("tmp1"), V("448"))
                             .with_floor(u64(64), V("(add 399 (mask_shl 251 5 0 (add 3944 tmp1)))"));
    const alg::Facts g = S::floor_transfer(f, V("(setvar tmp2 (mem (range 64 32)))"));
    CHECK(at_least(V("tmp2"), V("(add 399 (mask_shl 251 5 0 (add 3944 tmp1)))"), g));
    CHECK(at_least(V("tmp2"), V("4751"), g));
    CHECK(misses_pointer("(range tmp2 32)", g));
    // with an amount that stands beside it; not where one is taken away
    const alg::Facts h = S::floor_transfer(f, V("(setvar tmp2 (add 32 calldatasize (mem (range 64 32))))"));
    CHECK(at_least(V("tmp2"), V("(add 431 calldatasize)"), h));
    CHECK(S::floor_transfer(f, V("(setvar tmp2 (add (mul -1 calldatasize) (mem (range 64 32))))")).floor_of(V("tmp2")).nil());
}

TEST_CASE("r12 pointers: a pointer set to one past itself keeps what it was at least") {
    Fixture fx;
    // `_7 = _12`, where `_12` is at least `_7`
    const alg::Facts f = alg::Facts().with_floor(V("tmp7"), V("192")).with_floor(V("tmp12"), V("(add 32 tmp7)"));
    const alg::Facts g = S::floor_transfer(f, V("(setvar tmp7 tmp12)"));
    CHECK(at_least(V("tmp7"), V("224"), g));
    CHECK(misses_pointer("(range tmp7 32)", g));
    // one that goes down by what it was: nothing
    const alg::Facts h = S::floor_transfer(f, V("(setvar tmp7 (add -64 tmp12))"));
    CHECK(!at_least(V("tmp7"), V("224"), h));
    // moved on by its own value, the order to the pointer it started from
    // stays (`_20 = _20 + ceil32(n) + 96`, `_20` at least `_18 + 288`)
    const alg::Facts f2 = alg::Facts().with_floor(V("tmp18"), V("544")).with_floor(V("tmp20"), V("(add 288 tmp18)"));
    const std::string up = "(mask_shl 251 5 0 (add 31 (and 255 (calldataload 4))))";
    const alg::Facts g2 = S::floor_transfer(f2, V(("(setvar tmp20 (add 96 tmp20 " + up + "))").c_str()));
    CHECK(at_least(V("tmp20"), V("(add 384 tmp18)"), g2));
    CHECK(at_least(V("tmp20"), V("928"), g2));
    CHECK(!at_least(V("tmp20"), V("(add 416 tmp18)"), g2));
    // taken from it instead: no order to that one
    const alg::Facts h2 = S::floor_transfer(f2, V("(setvar tmp20 (add 96 (mul -1 tmp20)))"));
    CHECK(!at_least(V("tmp20"), V("tmp18"), h2));
}

TEST_CASE("r12 pointers: the order of two pointers a length read from memory is between") {
    Fixture fx;
    // (`_58 = _9 + mem[_9 + 256] + 347`: past the words at `_9 + 128`)
    const alg::Facts f = alg::Facts().with_floor(V("tmp9"), V("128"));
    const alg::Facts g = S::floor_transfer(f, V("(setvar tmp58 (add 347 tmp9 (mem (range (add 256 tmp9) 32))))"));
    CHECK(at_least(V("tmp58"), V("(add 347 tmp9)"), g));
    CHECK(mem::overlaps(V("(range tmp58 32)"), V("(range (add 128 tmp9) 32)"), &g) == Tri::False);
    // the length written again: the order stays, the length leaves it
    const alg::Facts h = S::floor_transfer(g, V("(setmem (range (add 256 tmp9) 32) (sized 32 (calldataload 4)))"));
    CHECK(at_least(V("tmp58"), V("(add 347 tmp9)"), h));
    CHECK(alg::le(V("(add 347 tmp9 (mem (range (add 256 tmp9) 32)))"), V("tmp58"), kMem, &h) == Tri::None);
}

TEST_CASE("r12 pointers: a loop's pointer that the iteration leaving it sets too") {
    Fixture fx;
    // (a search: an iteration that goes on moves the pointer at its CONTINUE,
    // the one that ends the loop sets it on a line of its body)
    const std::string head = "(while 1 {(setvar tmp2 (add 32 tmp1 (mask_shl 251 5 0 (add 31 (returndatasize 1)))))"
                             " (if (lt loop0 3) {(continue loopid1 {(setvar loop0 (add 1 loop0)) (setvar tmp1 tmp2)})} {})";
    const std::string tail = "} loopid1 {(setvar loop0 0) (setvar tmp1 192)})";
    const std::string reads = " (setmem (range tmp1 32) (sized 32 1))";  // (a place: tmp1 is a pointer)
    const std::string up = "{" + head + " (setvar tmp1 tmp2)" + tail + reads + "}", down = "{" + head + " (setvar tmp1 32)" + tail + reads + "}";
    const Value t = V(up.c_str()), d = V(down.c_str());
    {
        const S::FloorScope scope(t);
        const alg::Facts h = S::floor_loop(alg::Facts().with_floor(u64(64), V("128")), t[0]);
        CHECK(at_least(V("tmp1"), V("192"), h));
        CHECK(!at_least(V("tmp1"), V("193"), h));
    }
    // set to a constant below where it started: not
    const S::FloorScope scope(d);
    const alg::Facts h = S::floor_loop(alg::Facts().with_floor(u64(64), V("128")), d[0]);
    CHECK(!at_least(V("tmp1"), V("33"), h));
}

TEST_CASE("r12 pointers: a loop of many pointers, a write that may reach one's floor after the other") {
    Fixture fx;
    // (tmp1 .. tmp12 each at least the one before and a word at a place the
    // body writes: each round weakens one more; those no line reaches stay)
    alg::Facts f = alg::Facts().with_floor(V("tmp0"), V("128")).with_floor(V("tmp50"), V("4096"));
    std::string body;
    for (int k = 1; k <= 12; ++k) {
        const std::string t = "tmp" + std::to_string(k), p = "tmp" + std::to_string(k - 1);
        f = f.with_floor(V(t.c_str()), V(("(add 32 " + p + " (mem (range " + p + " 32)))").c_str()));
        body += " (setmem (range (add " + p + " (calldataload (add loop0 " + std::to_string(32 * k) + "))) 32) (sized 32 " + t + "))";
    }
    const Value loop = V(("(while (lt loop0 (calldataload 4)) {" + body + " (log1 (mem (range tmp50 32)) 5)"
                          " (continue loopid1 {(setvar loop0 (add 1 loop0))})} loopid1 {(setvar loop0 0)})")
                             .c_str());
    const alg::Facts h = S::floor_loop(f, loop);
    CHECK(at_least(V("tmp50"), V("4096"), h));
    CHECK(at_least(V("tmp0"), V("128"), h));
}

TEST_CASE("r12 pointers: the better of a word's floor and its name's") {
    Fixture fx;
    // (one arm made a string of the length kept at tmp9 + 256, the other 28
    // bytes; what is written at the pointer they leave misses the count at
    // tmp9 + 128 and the length)
    const Value u = mems_alone(
        "{(if (calldataload 4) {(setvar tmp9 128)} {(setvar tmp9 (add 160 (mask_shl 251 5 0 (add 31 (returndatasize 1)))))})"
        " (setmem (range (add 128 tmp9) 32) (sized 32 (calldataload 36)))"
        " (setmem (range (add 256 tmp9) 32) (sized 32 (and 7 (calldataload 68))))"
        " (setmem (range 64 32) (sized 32 (add 288 tmp9)))"
        " (if (calldataload 100)"
        " {(setmem (range 64 32) (sized 32 (add 347 tmp9 (mem (range (add 256 tmp9) 32)))))}"
        " {(setmem (range 64 32) (sized 32 (add 380 tmp9)))})"
        " (setmem (range (mem (range 64 32)) 32) (sized 32 0))"
        " (return (data (mem (range (add 128 tmp9) 32)) (mem (range (add 256 tmp9) 32))))}");
    CHECK_MESSAGE(!has_op(last(u), Op::MEM), dump_trace(u));
}

TEST_CASE("r12 ranges: a sum a test bounds is a word in a position") {
    Fixture fx;
    // (an array of `end - start` words, the difference checked below 2^64)
    const alg::Facts f = alg::Facts()
                             .with_floor(V("tmp1"), V("472"))
                             .with(V("(gt (add tmp2 (mul -1 (calldataload 4))) 18446744073709551615)"), false);
    const char* end = "(range (add 504 tmp1 (mul 32 tmp2) (mul -32 (calldataload 4))) 32)";
    CHECK(misses_pointer(end, f));
    CHECK(!misses_pointer(end, alg::Facts().with_floor(V("tmp1"), V("472"))));
    // the difference the other way round, or by two lengths: nothing
    CHECK(!misses_pointer("(range (add 504 tmp1 (mul -32 tmp2) (mul 32 (calldataload 4))) 32)", f));
    CHECK(!misses_pointer("(range (add 504 tmp1 (mul 32 tmp2) (mul -64 (calldataload 4))) 32)", f));
    // the range of a multiple of it
    CHECK(alg::range(V("(add 7 (mul 32 tmp2) (mul -32 (calldataload 4)))"), kMem, &f).lo == EvmInt(7));
    // (the sum's own factors: an array of pairs, 2 * n + 2 * m words checked)
    const alg::Facts pairs = alg::Facts()
                                 .with_floor(V("tmp1"), V("472"))
                                 .with(V("(gt (add (mul 2 tmp2) (mul 2 (calldataload 4))) 18446744073709551615)"), false);
    CHECK(misses_pointer("(range (add 504 tmp1 (mul 64 tmp2) (mul 64 (calldataload 4))) 32)", pairs));
    CHECK(!misses_pointer("(range (add 504 tmp1 (mul 64 tmp2) (mul 32 (calldataload 4))) 32)", pairs));
    CHECK(!misses_pointer("(range (add 504 tmp1 (mul 5 tmp2) (mul 5 (calldataload 4))) 32)", pairs));
    // a place that was written, below 2^64: what is 64 bytes further on is
    const alg::Facts g = alg::Facts().with(V("(lt (add 32 (calldataload 4) (calldataload 36)) 18446744073709551616)"), true);
    const Value past = V("(add 64 (calldataload 4) (calldataload 36))"), further = V("(add 96 (calldataload 4) (calldataload 36))");
    CHECK(alg::le(past, further, kMem, &g) == Tri::True);
    CHECK(alg::le(past, further, kMem) == Tri::None);
    // (their ranges are 64 bytes apart whatever they start from)
    CHECK(mem::overlaps(V("(range (add 32 (calldataload 4) (calldataload 36)) 32)"),
                        V("(range (add 96 (calldataload 4) (calldataload 36)) 32)")) == Tri::False);
    // the sum in the difference of two places that have bounds of their own:
    // 32 * n - 32 bytes written, `p + 64 * n + 256` and `p + 96 * n + 224`
    const std::string p = "(add 256 tmp3 (mul 64 tmp2))", q = "(add 224 tmp3 (mul 96 tmp2))";
    const alg::Facts own = alg::Facts().with(V(("(lt " + p + " 18446744073709551616)").c_str()), true);
    const alg::Facts wrote = own.with(V("(le (add -32 (mul 32 tmp2)) 18446744073709551615)"), true);
    CHECK(alg::le(V(p.c_str()), V(q.c_str()), kMem, &wrote) == Tri::True);
    CHECK(alg::le(V(p.c_str()), V(q.c_str()), kMem, &own) == Tri::None);
    // two sums of the same terms, whichever test came first: 32 * n - 32 bytes
    // written, a read that ends at 1056 + 32 * n
    const Value less = V("(le (add -32 (mul 32 tmp2)) 18446744073709551615)"), more = V("(lt (add 32 (mul 32 tmp2)) 18446744073709551616)");
    for (const alg::Facts& two : {alg::Facts().with(less, true).with(more, true), alg::Facts().with(more, true).with(less, true)}) {
        CHECK(alg::le(V("1088"), V("(add 1056 (mul 32 tmp2))"), kMem, &two) == Tri::True);
        CHECK(alg::range(V("(mul 32 tmp2)"), kMem, &two).lo == EvmInt(32));
        CHECK(alg::range(V("(mul 32 tmp2)"), kMem, &two).hi < EvmInt::pow2(64));
    }
}

TEST_CASE("r12 pointers: words written past a string of a length a check bounds") {
    Fixture fx;
    // (the length a word of the calldata, any word for all the ranges tell,
    // tested before: a word of the buffer past the string, the length's own,
    // and the free pointer, read back)
    const std::string any = "(calldataload 4)", n = "(and 63 (calldataload 4))";
    auto trace = [](const std::string& len, const std::string& before, const std::string& after) {
        const std::string up = "(mask_shl 251 5 0 (add 31 " + len + "))";
        return "{(setvar tmp1 (add 128 (and 1023 (calldataload 36)))) (setmem (range 64 32) (sized 32 tmp1))" + before +
               " (setmem (range tmp1 32) (sized 32 " + len + "))"
               " (setmem (range (add 32 tmp1) " + len + ") (calldata_bytes 200 " + len + "))"
               " (setmem (range (add 32 tmp1 " + len + ") 32) (sized 32 0))"
               " (setmem (range (add 32 tmp1 " + up + ") 32) (sized 32 (calldataload 100)))"
               " (setmem (range (add 64 tmp1 " + up + ") 32) (sized 32 77))"
               " (log1 (data (mem (range tmp1 32)) (mem (range (add 32 tmp1 " + up + ") 32)) (mem (range (add 64 tmp1 " + up + ") 32))) 5)"
               " (return (mem (range 64 32)))" + after + "}";
    };
    Value u = mems(trace(any, " (if (gt " + any + " 200) {(revert None)} {", "})").c_str());
    CHECK_MESSAGE(!has_op(find_line(u, Op::LOG1), Op::MEM), dump_trace(u));
    CHECK_MESSAGE(!has_op(find_line(u, Op::RETURN), Op::MEM), dump_trace(u));
    // (never above 63: no test needed)
    u = mems(trace(n, "", "").c_str());
    CHECK_MESSAGE(!has_op(find_line(u, Op::LOG1), Op::MEM), dump_trace(u));
    CHECK_MESSAGE(!has_op(find_line(u, Op::RETURN), Op::MEM), dump_trace(u));
    // no test, but the string copied: the run that gets past the copy paid for
    // its bytes, fewer than 2^64 (access_bounds; run by no world: a string of
    // any word's length exhausts the machine)
    const std::string copied = trace(any, "", "");
    u = simplify::cleanup_mems(V(copied.c_str()));
    CHECK_MESSAGE(!has_op(find_line(u, Op::LOG1), Op::MEM), dump_trace(u));
    // neither: the zero written past it may be anywhere, the length's word too
    const std::string copy = " (setmem (range (add 32 tmp1) " + any + ") (calldata_bytes 200 " + any + "))";
    std::string none = copied;
    none.erase(none.find(copy), copy.size());
    u = simplify::cleanup_mems(V(none.c_str()));
    CHECK_MESSAGE(has_op(find_line(u, Op::LOG1), Op::MEM), dump_trace(u));
}

TEST_CASE("r12 memory: the bytes between a string's end and the next argument are zeroes") {
    Fixture fx;
    // (mem[p + n] = 0, then the next word at p + ceil32(n): the ceil32(n) - n
    // bytes between - none where n is a multiple of 32)
    const std::string n = "(and 1023 (calldataload 4))", up = "(mask_shl 251 5 0 (add 31 " + n + "))";
    const std::string pad = "(range (add 160 " + n + ") (add (mul -1 " + n + ") " + up + "))";
    const Value u = mems(("{(setmem (range (add 160 " + n + ") 32) (sized 32 0)) (setmem (range (add 160 " + up + ") 32) (sized 32 (calldataload 36)))"
                          " (return (data (mem " + pad + ") (mem (range (add 160 " + up + ") 32))))}")
                             .c_str());
    CHECK_MESSAGE(!has_op(last(u), Op::MEM), dump_trace(u));
    // not zeroes: the word written there is no such padding
    const Value w = mems(("{(setmem (range (add 160 " + n + ") 32) (sized 32 (calldataload 68))) (setmem (range (add 160 " + up + ") 32) (sized 32 (calldataload 36)))"
                          " (return (data (mem " + pad + ") (mem (range (add 160 " + up + ") 32))))}")
                             .c_str());
    CHECK_MESSAGE(has_op(last(w), Op::MEM), dump_trace(w));
}

TEST_CASE("r12 pointers: a loop's variable that starts at the pointer, written otherwise") {
    Fixture fx;
    // (the pointer 160 where a call returned 32 bytes or more - the variable
    // an earlier round made starts at 128 + ceil32(min(32, return_data.size)):
    // one word, one variable)
    const Value u = mems("{(call 1 gas 0xdead 0 None None) (if (lt (returndatasize 1) 32) {(revert None)} {(setmem (range 64 32) (sized 32 160))"
                         " (while (lt loop0 3) {(setmem (range (mem (range 64 32)) 32) (sized 32 loop0))"
                         " (setmem (range 64 32) (sized 32 (add 32 tmp4)))"
                         " (continue loopid1 {(setvar loop0 (add 1 loop0)) (setvar tmp4 (add 32 tmp4))})}"
                         " loopid1 {(setvar loop0 0) (setvar tmp4 (add 128 (mask_shl 251 5 0 (add 31 (min 32 (returndatasize 1))))))})"
                         " (return (mem (range 64 32)))})}");
    CHECK_MESSAGE(find_line(u, Op::RETURN) == V("(return (sized 32 tmp4))"), dump_trace(u));
}

TEST_CASE("r12 pointers: a variable's MIN the path's test decides") {
    Fixture fx;
    // (`_40 = _5 + ceil32(min(32, n))` past `if min(32, n) < 32: revert`)
    const std::string set = " (setvar tmp40 (add tmp5 (mask_shl 251 5 0 (add 31 (min 32 (calldataload 4))))))";
    const std::string test = " (if (lt (min 32 (calldataload 4)) 32) {(revert None)} {";
    auto set40 = [](Value t) {
        std::vector<Value> todo{t};
        while (!todo.empty()) {
            const Value x = todo.back();
            todo.pop_back();
            if (x.is(Op::SETVAR, 2) && x[0] == V("tmp40")) return x;
            if (x.is_expr() || x.is_list())
                for (Value a : x.args()) todo.push_back(a);
        }
        return Value();
    };
    Value u = mems(("{(setvar tmp5 (and 1023 (calldataload 36)))" + test + set + " (return (sized 32 tmp40))})}").c_str());
    CHECK_MESSAGE(set40(u) == V("(setvar tmp40 (add 32 tmp5))"), dump_trace(u));
    // before the test: as it is
    u = mems(("{(setvar tmp5 (and 1023 (calldataload 36)))" + set + test + " (return (sized 32 tmp40))})}").c_str());
    CHECK_MESSAGE(has_op(set40(u), Op::MIN), dump_trace(u));
}

TEST_CASE("r12 algebra: a byte at the top of a word compared in order with a number") {
    Fixture fx;
    const std::string b = "(mask_shl 8 248 0 (calldataload 4))", low = "(mask_shl 8 248 -248 (calldataload 4))";
    const std::string at80 = "0x8000000000000000000000000000000000000000000000000000000000000000";
    const std::string past80 = "0x8000000000000000000000000000000000000000000000000000000000000001";
    auto is = [&](const std::string& x, const std::string& y) {
        const Value a = V(x.c_str()), s = S::simplify_exp(a);
        CHECK_MESSAGE(s == S::simplify_exp(V(y.c_str())), dump(s));
        const Value t = V(("{(return (sized 32 " + x + "))}").c_str()), u = mk_trace({mk(Op::RETURN, mk(Op::SIZED, Value::small(32), s))});
        CHECK(same_runs(t, u));
    };
    is("(lt " + b + " " + at80 + ")", "(lt " + low + " 128)");
    is("(le " + b + " " + at80 + ")", "(le " + low + " 128)");
    is("(gt " + b + " " + at80 + ")", "(gt " + low + " 128)");
    is("(ge " + at80 + " " + b + ")", "(le " + low + " 128)");
    // (the number between two of the field's values: rounded the way the order keeps)
    is("(lt " + b + " " + past80 + ")", "(lt " + low + " 129)");
    is("(ge " + b + " " + past80 + ")", "(ge " + low + " 129)");
    is("(gt " + b + " " + past80 + ")", "(gt " + low + " 128)");
    // a length rounded to words stays one
    CHECK(S::simplify_exp(V("(lt (mask_shl 251 5 0 (calldataload 4)) 64)"))[0].is(Op::MASK_SHL, 4));
    CHECK(S::simplify_exp(V("(lt (mask_shl 251 5 0 (calldataload 4)) 64)"))[1] == V("64"));
}

TEST_CASE("r12 algebra: the low bits of a negated word are 0 when the word's are") {
    Fixture fx;
    // (the padding of a buffer that is copied in words: `-t % 32 + 32 * (not
    // -t % 32)`)
    auto is = [&](const std::string& x, const std::string& y) {
        const Value s = S::simplify_exp(V(x.c_str()));
        CHECK_MESSAGE(s == S::simplify_exp(V(y.c_str())), dump(s));
        const Value t = V(("{(return (sized 32 " + x + "))}").c_str()), u = mk_trace({mk(Op::RETURN, mk(Op::SIZED, Value::small(32), s))});
        CHECK(same_runs(t, u));
    };
    const std::string t = "(calldataload 4)";
    is("(iszero (mask_shl 5 0 0 (mul -1 " + t + ")))", "(iszero (mask_shl 5 0 0 " + t + "))");
    is("(iszero (mask_shl 5 0 3 (mul 7 " + t + ")))", "(iszero (mask_shl 5 0 0 " + t + "))");
    is("(bool (mask_shl 5 0 0 (mul -3 " + t + ")))", "(bool (mask_shl 5 0 0 " + t + "))");
    // an even factor, bits further up: as they are
    CHECK(S::simplify_exp(V(("(iszero (mask_shl 5 3 0 (mul -1 " + t + ")))").c_str())) != S::simplify_exp(V(("(iszero (mask_shl 5 3 0 " + t + "))").c_str())));
    CHECK(S::simplify_exp(V(("(iszero (mask_shl 5 0 0 (mul 6 " + t + ")))").c_str())) != S::simplify_exp(V(("(iszero (mask_shl 5 0 0 " + t + "))").c_str())));
}

TEST_CASE("r12 algebra: the bytes of n words, rounded to words, are 32 * n") {
    Fixture fx;
    auto is = [&](const std::string& x, const std::string& y) {
        const Value s = S::simplify_exp(V(x.c_str()));
        CHECK_MESSAGE(s == S::simplify_exp(V(y.c_str())), dump(s));
        const Value t = V(("{(return (sized 32 " + x + "))}").c_str()), u = mk_trace({mk(Op::RETURN, mk(Op::SIZED, Value::small(32), s))});
        CHECK(same_runs(t, u));
    };
    const std::string n = "(calldataload 4)", m = "(calldataload 36)";
    is("(mask_shl 251 5 0 (add 31 (mul 32 " + n + ")))", "(mul 32 " + n + ")");
    is("(mask_shl 251 5 -5 (add 31 (mul 32 (and 255 " + n + "))))", "(and 255 " + n + ")");
    is("(mask_shl 251 5 0 (add (and 31 " + m + ") (mul 32 " + n + ")))", "(mul 32 " + n + ")");
    is("(mask_shl 251 5 0 (add 31 (mul 32 " + n + ") (mul -64 " + m + ")))", "(add (mul 32 " + n + ") (mul -64 " + m + "))");
    // (counted by the words of it, the length read from a slot: the word
    // whole where the product pushes its top bits out, else its field)
    CHECK(alg::mul(V("32"), V("(storage 251 0 4)")) == V("(mul 32 (storage 256 0 4))"));
    CHECK(alg::mul(V("16"), V("(storage 251 0 4)")) == V("(mul 16 (storage 251 0 4))"));
    CHECK(alg::mul(V("96"), V("(storage 251 5 4)")) == V("(mul 96 (storage 251 5 4))"));
    // (a field of whole bytes is a variable of its own: an address moved up)
    CHECK(alg::mul(V("79228162514264337593543950336"), V("(storage 160 0 4)")) == V("(mul 79228162514264337593543950336 (storage 160 0 4))"));
    // two terms may carry; a term that has bits on both sides
    for (const std::string& x : {"(mask_shl 251 5 0 (add 31 (and 7 " + m + ") (mul 32 " + n + ")))", "(mask_shl 251 5 0 (add 31 (mul 16 " + n + ")))",
                                "(mask_shl 251 5 0 (add (and 63 " + m + ") (mul 32 " + n + ")))"}) {
        const Value s = S::simplify_exp(V(x.c_str()));
        CHECK_MESSAGE(has_op(s, Op::MASK_SHL), dump(s));
        const Value t = V(("{(return (sized 32 " + x + "))}").c_str()), u = mk_trace({mk(Op::RETURN, mk(Op::SIZED, Value::small(32), s))});
        CHECK(same_runs(t, u));
    }
}

TEST_CASE("r12 ranges: a multiple a test bounds is a word in a position") {
    Fixture fx;
    // (2 * n at most 2^64 - 1: the words of an array of n pairs, 64 bytes each)
    const Value end = V("(add 32 tmp1 (mul 64 (calldataload 4)))");
    const alg::Facts f = alg::Facts().with_floor(V("tmp1"), V("128")).with(V("(le (mul 2 (calldataload 4)) 0xffffffffffffffff)"), true);
    CHECK(at_least(end, V("(add 32 tmp1)"), f));
    CHECK(at_least(end, V("160"), f));
    CHECK(at_least(V("(add 32 tmp1 (mul 96 (calldataload 4)))"), V("(add 32 tmp1)"), f));
    // nothing of n itself - 2 * n is 0 where n is 2^255 -, nor of an odd
    // multiple of it; nothing without the test
    CHECK(alg::le(V("(calldataload 4)"), V("0xffffffffffffffff"), alg::Top::Word, &f) == Tri::None);
    CHECK(alg::le(V("(add 32 tmp1)"), V("(add 32 tmp1 (mul 33 (calldataload 4)))"), kMem, &f) == Tri::None);
    CHECK(alg::le(V("(add 32 tmp1)"), end, kMem, nullptr) == Tri::None);
}

TEST_CASE("r12 pointers: a loop writes at the pointer past an array of a length checked before it") {
    Fixture fx;
    // (the pointer moved past n pairs, 2 * n checked; the loop allocates 64
    // bytes at each iteration and leaves the word at 64 a variable of it)
    auto text = [](const char* limit) {
        return std::string("{(if (gt (mul 2 (calldataload 4)) ") + limit + ") {(revert 0)} "
               "{(setmem (range 64 32) (sized 32 (add 160 (mul 64 (calldataload 4)))))"
               " (while (lt loop0 (and 3 (calldataload 36)))"
               " {(setmem (range (add 36 (mem (range 64 32))) 32) (sized 32 loop0))"
               " (setmem (range 64 32) (sized 32 (add 64 (mem (range 64 32)))))"
               " (continue loopid1 {(setvar loop0 (add 1 loop0))})} loopid1 {(setvar loop0 0)})"
               " (return (mem (range 64 32)))})}";
    };
    const Value u = mems(text("0xffffffffffffffff").c_str());
    CHECK_MESSAGE(!has_op(find_line(u, Op::WHILE), Op::MEM), dump_trace(u));
    CHECK_MESSAGE(!has_op(find_line(u, Op::RETURN), Op::MEM), dump_trace(u));
    // (nothing checked that bounds it: the first write may be over the word)
    const Value v = mems(text("0xffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff").c_str());
    CHECK_MESSAGE(has_op(find_line(v, Op::WHILE), Op::MEM), dump_trace(v));
}

TEST_CASE("r12 pointers: a loop's test reads a place the path's tests decide") {
    Fixture fx;
    // (the word at 160 + min(32, calldatasize), where calldatasize >= 32 was
    // checked: the 7 written at 192, the bound of the loop)
    auto text = [](const char* most) {
        return std::string("{(if (lt calldatasize ") + most + ") {(revert 0)} "
               "{(setmem (range 192 32) (sized 32 7)) (setmem (range 4096 32) (sized 32 (calldataload 4)))"
               " (while (lt loop0 (mem (range (add 160 (min 32 calldatasize)) 32)))"
               " {(setmem (range (add 256 (mul 32 loop0)) 32) (sized 32 loop0))"
               " (continue loopid1 {(setvar loop0 (add 1 loop0))})} loopid1 {(setvar loop0 0)})"
               " (return (mem (range 256 224)))})}";
    };
    const Value u = mems(text("32").c_str());
    CHECK_MESSAGE(find_line(u, Op::WHILE)[0] == V("(lt loop0 7)"), dump_trace(u));
    // (31 bytes only: another word)
    const Value v = mems(text("31").c_str());
    CHECK_MESSAGE(has_op(find_line(v, Op::WHILE)[0], Op::MEM), dump_trace(v));
}

TEST_CASE("r12 loops: a copy placed by a pointer that was written at") {
    Fixture fx;
    // (tmp1 any word for the algebra - read from memory -, 1024 when it runs:
    // `while s < p + 32 * n + 32: mem[t] = mem[s]`, s from p + 32 on)
    auto text = [](const char* write) {
        return std::string("{(setmem (range 320 32) (sized 32 1024)) (setvar tmp1 (mem (range 320 32)))") +
               write +
               " (while (lt loop3 (add 32 tmp1 (mul 32 (and 7 (calldataload 4))))) {(setmem (range loop2 32) (mem (range loop3 32)))"
               " (continue loopid2 {(setvar loop2 (add 32 loop2)) (setvar loop3 (add 32 loop3))})} loopid2"
               " {(setvar loop2 (add 1056 tmp1)) (setvar loop3 (add 32 tmp1))}) (return (mem (range 1024 1536)))}";
    };
    auto loops = [](const std::string& s) {
        const Value t = V(s.c_str()), u = loops::loops_to_setmems(t, loops::RewriteOptions{});
        CHECK_MESSAGE(same_runs(t, u), dump_trace(u));
        return has_op(u, Op::WHILE);
    };
    CHECK(!loops(text(" (setmem (range tmp1 32) (sized 32 5))")));
    // (nothing written there; no byte of it for sure; past it by 32: a sum
    // that may wrap)
    CHECK(loops(text("")));
    CHECK(loops(text(" (setmem (range tmp1 (calldataload 36)) (sized (calldataload 36) 0))")));
    CHECK(loops(text(" (setmem (range (add 32 tmp1) 32) (sized 32 5))")));
}

TEST_CASE("r12 loops: a copy of an array whose length a slot holds") {
    Fixture fx;
    // (bytes counted up to 32 * length, the words `uint251(length)`: as many
    // bytes as the array has, right past it)
    const char* t = "{(setmem (range 160 96) (sized 96 7))"
                    " (while (lt loop1 (mul 32 (storage 256 0 4)))"
                    " {(setmem (range (add 224 loop1 (mul 32 (storage 256 0 4))) 32) (mem (range (add 160 loop1) 32)))"
                    " (continue loopid2 {(setvar loop1 (add 32 loop1))})} loopid2 {(setvar loop1 0)}) (stop)}";
    const Value u = loops::loops_to_setmems(V(t), loops::RewriteOptions{});
    CHECK_MESSAGE(!has_op(u, Op::WHILE), dump_trace(u));
}

TEST_CASE("r12 pointers: an arm's own test of a length holds for the pointer it leaves") {
    Fixture fx;
    // (240 on one path; past a string of n bytes on the other, n checked there
    // alone: at least 240 past the join, the write at it apart from the word)
    auto text = [](const char* most) {
        return std::string("{(if (calldataload 100) {(setmem (range 64 32) (sized 32 240))} {(if (gt (calldataload 4) ") + most +
               ") {(revert None)} {(setmem (range 64 32) (sized 32 (add 600 (mask_shl 251 5 0 (add 31 (calldataload 4))))))})})"
               " (setmem (range (mem (range 64 32)) 32) (sized 32 32)) (return (mem (range 64 32)))}";
    };
    const Value u = mems(text("0xffffffffffffffff").c_str());
    CHECK_MESSAGE(!has_op(last(u), Op::MEM), dump_trace(u));
    // (no bound: 600 more than a word that may be near 2^256)
    const Value v = mems(text("0xffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff").c_str());
    CHECK_MESSAGE(has_op(last(v), Op::MEM), dump_trace(v));
}

TEST_CASE("r12 pointers: past a loop that only its test leaves the test is false") {
    Fixture fx;
    // (words written from tmp0 + 64 on, while below tmp0 + 118; then the word
    // at tmp0 + 64, and the one where the loop stopped, rounded: at least
    // tmp0 + 118, past it)
    auto text = [](const char* out) {
        return std::string("{(setvar tmp0 (add 320 (mask_shl 251 5 0 (and 255 (calldataload 4)))))"
                           " (while (lt loop1 (add 118 tmp0)) {(setmem (range loop1 32) (sized 32 (calldataload loop1)))") +
               out +
               " (continue loopid1 {(setvar loop1 (add 32 loop1))})} loopid1 {(setvar loop1 (add 64 tmp0))})"
               " (setmem (range (add 64 tmp0) 32) (sized 32 43))"
               " (setmem (range (mask_shl 251 5 0 (add 31 loop1)) 32) (sized 32 0))"
               " (return (mem (range (add 64 tmp0) 32)))}";
    };
    const Value u = mems(text("").c_str());
    CHECK_MESSAGE(!has_op(last(u), Op::MEM), dump_trace(u));
    // (left on the way too, where it began: the write is over the word)
    const Value v = mems(text(" (if (calldataload 36) {(break loopid1)} {})").c_str());
    CHECK_MESSAGE(has_op(last(v), Op::MEM), dump_trace(v));
}

TEST_CASE("r12 loops: a copy that nothing reads goes whole, its counting with it") {
    Fixture fx;
    // (an array's words from slot 1000 on, copied to a pointer made of a word
    // of the storage that nothing bounds - but the write at it: once the
    // write is gone, nothing says the loop ends)
    auto text = [](const char* pointer, const char* gives) {
        return std::string("{(setvar tmp0 (add 128 (mask_shl 251 5 0 ") + pointer +
               ")))"
               " (while (lt loop0 (add tmp0 (storage 8 1 2))) {(setmem (range loop0 32) (sized 32 (storage 256 0 loop1)))"
               " (continue loopid2 {(setvar loop0 (add 32 loop0)) (setvar loop1 (add 1 loop1))})} loopid2"
               " {(setvar loop0 tmp0) (setvar loop1 1000)}) (return " +
               gives + ")}";
    };
    const auto whole = [&](const std::string& s) { return S::simplify_trace(V(s.c_str())); };
    const Value u = whole(text("(storage 256 0 7)", "(sized 32 7)"));
    CHECK_MESSAGE(!has_op(u, Op::WHILE), dump_trace(u));
    // (its variables read past it: what they end at)
    const std::string run = text("(and 65535 (storage 256 0 7))", "(sized 32 (add loop0 loop1))");
    const Value v = whole(run);
    CHECK_MESSAGE(!has_op(v, Op::WHILE), dump_trace(v));
    CHECK_MESSAGE(same_runs(V(run.c_str()), v), dump_trace(v));
}

TEST_CASE("r12 pointers: what a loop's test says of its variable once it is false") {
    Fixture fx;
    const alg::Facts head = alg::Facts().with_floor(V("tmp0"), V("320")).with_floor(V("loop1"), V("(add 64 tmp0)"));
    auto past = [&](const char* test, const char* body = "", const char* var = "loop1") {
        const std::string loop = std::string("(while ") + test + " {(setmem (range loop1 32) (sized 32 1))" + body + " (continue loopid1 {(setvar " + var +
                                 " (add 32 " + var + "))})} loopid1 {(setvar " + var + " (add 64 tmp0))})";
        return S::floor_exit(head, V(loop.c_str()));
    };
    CHECK(at_least(V("loop1"), V("(add 118 tmp0)"), past("(lt loop1 (add 118 tmp0))")));
    CHECK(at_least(V("loop1"), V("(add 118 tmp0)"), past("(gt (add 118 tmp0) loop1)")));
    CHECK(at_least(V("loop1"), V("(add 118 tmp0)"), past("(iszero (le (add 118 tmp0) loop1))")));
    CHECK(at_least(V("loop1"), V("(add 118 tmp0)"), past("(lt (add 32 loop1) (add 150 tmp0))")));
    CHECK(!at_least(V("loop1"), V("(add 119 tmp0)"), past("(lt loop1 (add 118 tmp0))")));
    // the head's floor where that is not below: its start
    CHECK(at_least(V("loop1"), V("(add 64 tmp0)"), past("(lt loop1 (add 40 tmp0))")));
    // Not where a path leaves it on the way, nor of a variable the loop doesn't
    // set, nor of a bound that may wrap (a word nothing bounds plus 118)
    CHECK(past("(lt loop1 (add 118 tmp0))", " (if (calldataload 4) {(break loopid1)} {})").floor_of(V("loop1")) == V("(add 64 tmp0)"));
    CHECK(past("(lt loop1 (add 118 tmp0))", "", "loop2").floor_of(V("loop1")) == V("(add 64 tmp0)"));
    CHECK(past("(lt loop1 (add 118 (calldataload 4)))").floor_of(V("loop1")) == V("(add 64 tmp0)"));
    // (nor of one read from the variable: tmp3 at least loop1 + 8)
    const alg::Facts round = head.with_floor(V("tmp3"), V("(add 8 loop1)"));
    const Value w = V("(while (lt loop1 tmp3) {(setmem (range loop1 32) (sized 32 1)) (continue loopid1 {(setvar loop1 (add 32 loop1))})} loopid1 {(setvar loop1 (add 64 tmp0))})");
    CHECK(S::floor_exit(round, w).floor_of(V("loop1")) == V("(add 64 tmp0)"));
}

TEST_CASE("r12 algebra: twice a length rounded up is a multiple of it where sums are compared") {
    Fixture fx;
    const Value n = V("(mask_shl 251 5 0 (add 31 tmp2))");
    for (int k = 1; k <= 5; ++k) {
        const Value v = alg::add(V("(add 96 tmp1)"), alg::mul(Value::small(i64(1) << k), n));
        const alg::Linear l = alg::with_multiples(alg::linear(v));
        CHECK(l.coeff_of(n) == Value::small(i64(1) << k));
        CHECK(l.coeff_of(V("tmp1")) == Value::small(1));
        CHECK(l.constant == Value::small(96));
        // (the same value: the sum it was, made again)
        CHECK(alg::from_linear(l) == v);
    }
    // three times it: the two terms of the normal form are one
    const alg::Linear three = alg::with_multiples(alg::linear(alg::add(alg::mul(Value::small(2), n), n)));
    CHECK(three.terms.size() == 1);
    CHECK(three.coeff_of(n) == Value::small(3));
    // a mask that isn't moved up to the top bit is a term of its own
    const Value m = V("(mask_shl 32 5 1 tmp2)");
    CHECK(alg::with_multiples(alg::linear(m)).coeff_of(m) == Value::small(1));
}

TEST_CASE("r12 ranges: a loop that counts from a small input is a word in a position") {
    Fixture fx;
    // (from 5 bits of the calldata, 320 more: the counter below 2^64 at every
    // head by the memory model, as one that counts from a number)
    const auto top = [](const char* start) {
        const Value t = V((std::string("{(while (lt loop1 (calldataload 36)) {(setmem (range loop1 32) (sized 32 1)) (continue loopid1 {(setvar loop1 (add 32 loop1))})}"
                                       " loopid1 {(setvar loop1 ") + start + ")})}").c_str());
        Vars vars(t);
        return alg::range(V("loop1"), kMem).hi;
    };
    const EvmInt word = EvmInt::pow2(256) - EvmInt(1);
    CHECK(top("(add 320 (mask_shl 5 0 0 (calldataload 4)))") < EvmInt::pow2(65));
    CHECK(top("(add 320 (mask_shl 251 5 0 (and 255 (calldataload 4))))") < EvmInt::pow2(65));
    CHECK(top("320") < EvmInt::pow2(65));
    // (a whole word of it may be any)
    CHECK(top("(add 320 (calldataload 4))") == word);
}

// t and u run the same on calls whose words are small numbers: the lengths
// of what they copy (no gas pays the copies of the others) - least of the 16
// return
static void runs_small(Value t, Value u, int least = 16) {
    int returned = 0;
    FunctionInfo fn;
    fn.kind = FunctionInfo::Kind::Selector;
    exec::Program p;
    exec::Machine m(p);
    for (u64 s = 0; s < 16; ++s) {
        World w1{s}, w2{s};
        for (World* w : {&w1, &w2})
            for (usize word = 0; word < 6; ++word) {
                std::fill_n(w->calldata.begin() + 4 + 32 * word, 32, u8(0));
                w->calldata[35 + 32 * word] = u8(s + 3 * word);
            }
        const exec::Outcome a = m.run(w1, fn, t), b = m.run(w2, fn, u);
        returned += a.status == exec::Status::Return;
        CHECK_MESSAGE((a.status == b.status && a.data == b.data && w1.effects == w2.effects),
                      s << ": " << dump_trace(t) << "\n->\n" << dump_trace(u));
    }
    CHECK(returned >= least);
}

TEST_CASE("r12 pointers: as many bytes as a line wrote are below 2^64") {
    Fixture fx;
    // (an array of n words of the calldata copied at 576, n never checked, then
    // what the function places past it: 576 + 32 * n, which may be any place -
    // 64, where n is 2^251 - 16 - but for a run that copied 32 * n bytes)
    const std::string n = "(calldataload 4)", bytes = "(mul 32 " + n + ")";
    const std::string set = "{(setmem (range 64 32) (sized 32 (add 576 " + bytes + "))) (setmem (range 544 32) (sized 32 " + n + "))";
    const std::string copy = " (setmem (range 576 " + bytes + ") (calldata_bytes 36 " + bytes + "))";
    const std::string past = " (setmem (range (add 576 " + bytes + ") 32) (sized 32 7)) (setmem (range (add 608 " + bytes + ") 32) (sized 32 8))";
    const std::string back = " (return (data (mem (range 64 32)) (mem (range (add 576 " + bytes + ") 32))))}";
    const Value t = V((set + copy + past + back).c_str());
    Value u;
    {
        Vars vars(t);
        u = simplify::cleanup_mems(t);
    }
    CHECK_MESSAGE(!has_op(last(u), Op::MEM), dump_trace(u));
    runs_small(t, u);
    const Value v = mems((set + past + back).c_str());
    CHECK_MESSAGE(has_op(last(v), Op::MEM), dump_trace(v));
    // the bounds: what is given unchecked alone, and not bounded yet
    SmallVec<Value, 2> out;
    S::access_bounds(V(("(setmem (range 576 " + bytes + ") (sized 32 0))").c_str()), alg::Facts{}, out);
    CHECK(out.size() == 1);
    out.clear();
    S::access_bounds(V(("(setmem (range (add 576 " + bytes + ") 32) (sized 32 0))").c_str()), alg::Facts{}, out);
    CHECK(out.size() == 1);
    out.clear();
    S::access_bounds(V(("(setmem (range (add 576 " + bytes + ") (calldataload 36)) (sized 32 0))").c_str()), alg::Facts{}, out);
    CHECK(out.size() == 1);  // (of no byte, maybe: its length alone)
    out.clear();
    const alg::Facts known = alg::Facts().with(V(("(le " + bytes + " 0xffffffffffffffff)").c_str()), true);
    S::access_bounds(V(("(setmem (range (add 576 " + bytes + ") 32) (sized 32 0))").c_str()), known, out);
    CHECK(out.empty());
    S::access_bounds(V("(setmem (range (add 576 (returndatasize 1)) (mem (range 0 32))) (sized 32 0))"), alg::Facts{}, out);
    CHECK(out.empty());
}

TEST_CASE("r12 pointers: a check of what a call returned says no write") {
    Fixture fx;
    // (an array of a length nothing checks, copied; the word a call returned
    // past it, min(32, return_data.size) bytes; `require return_data.size >=
    // 32`: those bytes are 32 - where they were, the free pointer what it was)
    const std::string n = "(calldataload 4)", up = "(mask_shl 251 5 0 (add 31 " + n + "))", some = "(min 32 (returndatasize 1))";
    const std::string text = "{(setmem (range 64 32) (sized 32 (add 192 " + up + "))) (setmem (range 160 32) (sized 32 " + n + "))"
                             " (setmem (range 192 " + n + ") (calldata_bytes 68 " + n + ")) (call 1 gas 0xdead 0 None None)"
                             " (setmem (range (add 192 " + up + ") " + some + ") (returndata_bytes 1 0 " + some + "))"
                             " (if (lt (returndatasize 1) 32) {(revert None)}"
                             " {(return (data (mem (range 64 32)) (mem (range (add 192 " + up + ") 32))))})}";
    const Value t = V(text.c_str());
    Vars vars(t);
    const Value u = simplify::cleanup_mems(t);
    CHECK_MESSAGE(!has_op(find_line(u, Op::RETURN), Op::MEM), dump_trace(u));
    runs_small(t, u, 0);
}

TEST_CASE("r12 places: two ranges a constant apart are compared whatever they start from") {
    Fixture fx;
    // (a length nothing checks: the sums may wrap, the two accesses don't)
    const std::string x = "(mask_shl 251 5 0 (add 31 (calldataload 4)))";
    const auto at = [&](int k, const std::string& n) { return V(("(range (add " + std::to_string(k) + " " + x + ") " + n + ")").c_str()); };
    CHECK(mem::overlaps(at(132, "32"), at(144, "20"), nullptr) == Tri::True);
    CHECK(mem::overlaps(at(132, "32"), at(164, "20"), nullptr) == Tri::False);
    CHECK(mem::overlaps(at(132, "32"), at(112, "20"), nullptr) == Tri::False);
    CHECK(mem::overlaps(at(132, "32"), at(113, "20"), nullptr) == Tri::True);
    CHECK(mem::overlaps(at(132, "32"), at(170, "(calldataload 36)"), nullptr) == Tri::False);
    CHECK(mem::overlaps(at(132, "(calldataload 36)"), at(100, "32"), nullptr) == Tri::False);
    CHECK(mem::overlaps(at(132, "32"), at(100, "(calldataload 36)"), nullptr) == Tri::None);
    CHECK(mem::contains(at(132, "32"), at(144, "20"), nullptr) == Tri::True);
    CHECK(mem::contains(at(132, "32"), at(145, "20"), nullptr) == Tri::False);
    CHECK(mem::survivors(at(132, "32"), at(140, "4"), nullptr).size() == 2);
    CHECK(mem::survivors(at(132, "32"), at(132, "4"), nullptr).size() == 1);
    // the low 20 bytes of a word written there, as a word; the bytes around a
    // write of four in it
    const std::string word = "{(setmem (range (add 132 " + x + ") 32) (sized 32 (calldataload 36)))";
    const Value t = V((word + " (store 256 0 1 (mem (range (add 144 " + x + ") 20))) (return (sized 32 1))}").c_str());
    const Value u = simplify::cleanup_mems(t);
    CHECK_MESSAGE(!has_op(u, Op::MEM), dump_trace(u));
    CHECK_MESSAGE(!has_op(u, Op::SETMEM), dump_trace(u));
    runs_small(t, u);
    const Value v = V((word + " (setmem (range (add 140 " + x + ") 4) (sized 4 7)) (return (mem (range (add 132 " + x + ") 32)))}").c_str());
    const Value w = simplify::cleanup_mems(v);
    CHECK_MESSAGE(!has_op(last(w), Op::MEM), dump_trace(w));
    runs_small(v, w);
}

TEST_CASE("r12 dead writes: a buffer past the bytes a return line reads where they were") {
    Fixture fx;
    // the words of an array at an offset the calldata gives, copied into a
    // buffer past the calldata's copy, and returned as read where they were:
    // the check that they end within the calldata places them below the buffer
    const std::string top = "0xffffffffffffffff", up = "(mask_shl 251 5 0 (add 31 calldatasize))";
    const std::string words = "(range (add 1056 tmp5) (mul 32 tmp6))", at = "(add 1056 " + up + ")";
    const std::string bound = "(gt (add 1056 tmp5 (mul 32 tmp6)) (add 1024 calldatasize))";
    const auto text = [&](const std::string& check, const std::string& end) {
        return "{(setmem (range 1024 calldatasize) (calldata_bytes 4 calldatasize)) (setvar tmp5 (mask_shl 2 5 0 (mem (range 1024 32))))"
               " (setvar tmp6 (mem (range (add 1024 tmp5) 32))) (if (gt tmp6 " + top + ") {(revert None)} {(if " + check +
               " {(revert None)} {(setmem (range " + at + " 32) (sized 32 tmp6)) (setmem (range (add 32 " + at + ") (mul 32 tmp6)) (mem " + words +
               ")) " + end + "})})}";
    };
    const auto writes = [](Value t) {
        auto rec = [](auto&& self, Value l) -> u32 {
            u32 n = l.is(Op::SETMEM);
            if (l.is_list() || l.is(Op::IF))
                for (Value x : l.args()) n += self(self, x);
            return n;
        };
        return rec(rec, t);
    };
    // (the exact walk: what a line reads later, under the tests it passed)
    const S::ExactWrites exact;
    const std::string back = "(return (mem " + words + "))";
    const Value t = V(text(bound, back).c_str());
    Vars vars(t);
    const Value u = S::drop_dead_writes(t, alg::Facts{}, 0);
    CHECK_MESSAGE(writes(u) == 1, dump_trace(u));
    runs_small(t, u, 6);
    // no such check: the words may be anywhere; the length read too: its write
    CHECK(writes(S::drop_dead_writes(V(text("(gt (calldataload 4) 7)", back).c_str()), alg::Facts{}, 0)) == 3);
    const Value v = S::drop_dead_writes(V(text(bound, "(return (data (mem " + words + ") (mem (range " + at + " 32))))").c_str()), alg::Facts{}, 0);
    CHECK_MESSAGE(writes(v) == 2, dump_trace(v));
}

TEST_CASE("r12 pointer floors: a copy of n - 1 words says that n is not 0") {
    Fixture fx;
    // an array of the bytes a call returned, its length lowered by one and
    // written in front of the words left: the range returned begins with it
    const std::string n = "tmp2", put = "(setmem (range 1024 32) (sized 32 32)) (setmem (range 1056 32) (sized 32 (add -1 " + n + ")))";
    const std::string words = "(add -32 (mul 32 " + n + "))";
    const auto text = [&](const std::string& bytes) {
        return "{(setvar " + n + " (mask_shl 6 0 0 (calldataload 4))) " + put + " (setmem (range 1088 " + bytes + ") (calldata_bytes 68 " +
               bytes + ")) (return (mem (range 1024 (add 32 (mul 32 " + n + ")))))}";
    };
    const Value t = V(text(words).c_str());
    Value u;
    {
        Vars vars(t);
        u = simplify::cleanup_mems(t);
    }
    // (the length read as the value written there)
    const Value data = last(u)[0];
    REQUIRE_MESSAGE(data.is(Op::DATA), dump_trace(u));
    CHECK_MESSAGE(data[1] == V(("(sized 32 (add -1 " + n + "))").c_str()), dump_trace(u));
    CHECK_MESSAGE(!has_op(data, Op::MEM), dump_trace(u));
    runs_small(t, u, 15);  // (none for n = 0)
    // (n words copied: n may be 0, the range returned of no word past the 32)
    const Value w = V(text("(mul 32 " + n + ")").c_str());
    Vars vars(w);
    CHECK_MESSAGE(has_op(last(simplify::cleanup_mems(w)), Op::MEM), dump_trace(simplify::cleanup_mems(w)));
    SmallVec<Value, 2> out;
    S::access_bounds(V(("(setmem (range 1088 " + words + ") (calldata_bytes 68 " + words + "))").c_str()), alg::Facts{}, out);
    CHECK(out.size() == 1);
    out.clear();
    S::access_bounds(V(("(setmem (range 1088 (mul 32 " + n + ")) (calldata_bytes 68 (mul 32 " + n + ")))").c_str()), alg::Facts{}, out);
    CHECK(out.empty());
}

TEST_CASE("r12 facts: those that concern a pair of places") {
    Fixture fx;
    const auto cond = [](const char* t) { return alg::Fact{alg::FactKind::Cond, V(t), {}, {}}; };
    const alg::Facts f = alg::Facts{}
                             .with_cond(V("(lt tmp1 100)"))
                             .with_cond(V("(lt tmp4 7)"))
                             .with_cond(V("(lt tmp1 tmp2)"))
                             .with_floor(64, V("(add 32 tmp3)"));
    const Value one[] = {V("(add 32 (mask_shl 251 5 0 (add 31 tmp1)))")};
    const alg::Facts r = f.relevant_to(one);
    CHECK(r.size() == 2);
    CHECK(r.contains(cond("(lt tmp1 100)")));
    CHECK(r.contains(cond("(lt tmp1 tmp2)")));
    // (what is said of a word one of them is compared with, too; the same
    // list, by its identity, where the path learnt of another word)
    CHECK(f.with_cond(V("(lt tmp2 50)")).relevant_to(one).size() == 3);
    CHECK(f.with_cond(V("(lt tmp4 3)")).relevant_to(one).identity() == r.identity());
    // (a word at a constant address: its floor, and what the floor reads)
    const Value word[] = {V("(mem (range 64 32))")};
    CHECK(f.relevant_to(word).size() == 1);
    CHECK(f.with_cond(V("(lt tmp3 9)")).relevant_to(word).size() == 2);
    // (every check of a length reads the calldata's size: it links none)
    const alg::Facts g = alg::Facts{}.with_cond(V("(le (add 36 tmp1) calldatasize)")).with_cond(V("(le tmp2 calldatasize)"));
    CHECK(g.relevant_to(one).size() == 1);
    const Value size[] = {V("calldatasize")};
    CHECK(g.relevant_to(size).size() == 2);
}

TEST_CASE("r12 facts: a value read with its floors is remembered with the floors it was made of") {
    Fixture fx;
    const Value x = V("tmp1"), y = V("tmp2");
    const alg::Facts f = alg::Facts{}.with_floor(y, V("(add 128 tmp3)")).with_floor(x, V("(add 32 tmp2)"));
    const Value v = alg::floored(V("(add 64 tmp1)"), f);
    CHECK(v == alg::add(alg::floored(x, f), Value::small(64)));
    // (another list of facts, the same floors; another variable's floor)
    CHECK(alg::floored(V("(add 64 tmp1)"), f.with_cond(V("(lt tmp4 7)"))) == v);
    CHECK(alg::floored(V("(add 64 tmp1)"), f.with_floor(V("tmp4"), V("(add 5 tmp3)"))) == v);
    // (a floor of the chain another one, or none)
    const Value w = alg::floored(V("(add 64 tmp1)"), f.with_floor(y, V("(add 256 tmp3)")));
    CHECK(alg::const_diff(w, v) == std::optional<Value>(Value::small(128)));
    CHECK(alg::floored(V("(add 64 tmp1)"), f.without_floor(x)) == V("(add 64 tmp1)"));
    CHECK(alg::floored(V("(add 64 tmp1)"), f) == v);
}

TEST_CASE("r12 ranges: the sums a path bounds, one in the other, and with a rounded length in them") {
    Fixture fx;
    const std::string top = "0xffffffffffffffff", up = "(mask_shl 251 5 0 (add 31 (calldataload 36)))";
    const auto le = [](const char* a, const std::string& b, const alg::Facts& f) {
        return alg::le(V(a), V(b.c_str()), alg::Top::Memory, &f);
    };
    // (what a mask in a sum reads is asked in turn, that question reads the
    // sums again: each once - else no end but the stack's, and no answer)
    alg::Facts f = alg::Facts{}.with_cond(V(("(le (add 576 " + up + ") " + top + ")").c_str()));
    CHECK(alg::range(V(("(add 608 " + up + ")").c_str()), alg::Top::Memory, &f).lo.to_u64() == std::optional<u64>(608 - 576));
    f = f.with_cond(V("(le (calldataload 36) 0xffffffffffffffff)"));
    CHECK(le("96", "(add 608 " + up + ")", f) == Tri::True);
    // (twice the length: 2 * ceil32(n), one mask of n + 31)
    const std::string two = "(mask_shl 250 5 1 (add 31 (calldataload 36)))", rds = "(mask_shl 251 5 0 (add 31 (returndatasize 1)))";
    const alg::Facts g = alg::Facts{}
                             .with_cond(V(("(le (add 1120 " + two + " " + rds + ") " + top + ")").c_str()))
                             .with_cond(V("(le (calldataload 36) 1000)"))
                             .with_cond(V("(le (calldataload 100) 1000)"));
    const alg::Range r = alg::range(V(("(add 1152 (calldataload 100) " + two + " " + rds + ")").c_str()), alg::Top::Memory, &g);
    CHECK((EvmInt(1151) < r.lo && r.hi < EvmInt::pow2(65)));
    // (of 32 * n below 2^64 and 576 + 32 * n below 2^64, the first says that the
    // second is 576 at least; and the other way round)
    const std::string n = "(mul 32 (calldataload 4))";
    const alg::Facts bytes = alg::Facts{}.with_cond(V(("(le " + n + " " + top + ")").c_str()));
    const alg::Facts place = alg::Facts{}.with_cond(V(("(le (add 576 " + n + ") " + top + ")").c_str()));
    CHECK(le("96", "(add 576 " + n + ")", bytes) == Tri::True);
    CHECK(le("96", "(add 576 " + n + ")", place) == Tri::None);
    CHECK(le("96", "(add 576 " + n + ")", bytes.with_cond(V(("(le (add 576 " + n + ") " + top + ")").c_str()))) == Tri::True);
    CHECK(le("96", "(add 576 " + n + ")", place.with_cond(V(("(le " + n + " " + top + ")").c_str()))) == Tri::True);
    // (a variable below 2^64 is its floor plus something, that sum below 2^64)
    const Value x = V("tmp1"), y = V("tmp2");
    std::vector<std::pair<Value, Value>> values{{x, V("(calldataload 68)")}, {x, V("(calldataload 100)")}, {y, V("(calldataload 132)")}, {y, V("(calldataload 164)")}};
    alg::set_variables(values, {});
    const alg::Facts floors = alg::Facts{}.with_floor(y, V("(add 288 tmp1)"));
    CHECK(mem::overlaps(V("(range tmp1 32)"), V("(range (add 156 tmp2) 32)"), &floors) == Tri::None);
    const alg::Facts ran = floors.with_cond(V("(le tmp1 0xffffffffffffffff)")).with_cond(V("(le tmp2 0xffffffffffffffff)"));
    CHECK(mem::overlaps(V("(range tmp1 32)"), V("(range (add 156 tmp2) 32)"), &ran) == Tri::False);
    alg::clear_variables();
}

TEST_CASE("r12 pointers: a word read from a struct stays what it was where a checked length keeps the write past it") {
    Fixture fx;
    // (c00982's withdraw: a struct behind n bytes, n checked; its word read
    // into a variable, then into another buffer, at a pointer 288 bytes past:
    // neither read is changed by the write - the tests of the path say so,
    // the floors alone don't, n may be any word for them)
    const std::string n = "(calldataload 36)", round = "(mask_shl 251 5 0 (add 31 " + n + "))";
    const std::string at = "(range (add 160 " + n + " " + round + ") 32)";
    const auto trace = [&](const std::string& lines) {
        return "{(if (gt " + n + " 0xffffffffffffffff) {(revert None)} {(setmem " + at + " (sized 32 (calldataload 68))) (setmem (range (calldataload 4) 1) (sized 1 5))"
               " (setvar tmp1 (add 288 " + n + " " + round + ")) " + lines + "})}";
    };
    const auto pass = [](const std::string& text, bool last_walk = false) {
        const Value t = V(text.c_str());
        Vars vars(t);
        const Value u = last_walk ? simplify::held_reads(t) : simplify::cleanup_mems(t);
        runs_small(t, u);
        return u;
    };
    // the variable that holds the word is read for it past the write (the last
    // walk's: held_reads)
    const std::string named = "(setvar tmp2 (mem " + at + ")) (setmem (range (add 188 tmp1) 32) (sized 32 tmp2)) (return (mem " + at + "))";
    const Value u = pass(trace(named), true);
    CHECK_MESSAGE(!has_op(find_line(u, Op::RETURN), Op::MEM), dump_trace(u));
    // the word copied is read back as the word it was copied from
    const Value v = pass(trace("(setmem (range (add 188 tmp1) 32) (mem " + at + ")) (return (mem (range (add 188 tmp1) 32)))"));
    CHECK_MESSAGE(find_line(v, Op::RETURN) == V(("(return (mem " + at + "))").c_str()), dump_trace(v));
    // (n not checked: the sums may be any place, the variable is not the word past the write)
    const std::string wild = "{(setmem " + at + " (sized 32 (calldataload 68))) (setmem (range (calldataload 4) 1) (sized 1 5)) (setvar tmp1 (add 288 " +
                             n + " (calldataload 100))) (setvar tmp2 (mem " + at + ")) (setmem (range tmp1 32) (sized 32 7)) (return (data (sized 32 tmp2) (mem " + at + ")))}";
    const Value w = pass(wild);
    CHECK_MESSAGE(has_op(last(w), Op::MEM), dump_trace(w));
}

TEST_CASE("r12 pointers: two arms' pointers made of what earlier calls returned share it") {
    Fixture fx;
    // (c00571: a struct past the buffers of two calls, `ceil32(return_data.size
    // of 1) + ceil32(.. of 2) + 544`, then a pointer each arm leaves past a
    // buffer of its own: at least the struct's end, whichever arm ran)
    const auto call = [](int n) { return "(call " + std::to_string(n) + " gas 0xdead 0 None None) "; };
    const auto size = [](int n) { return "(mask_shl 251 5 0 (add 31 (returndatasize " + std::to_string(n) + ")))"; };
    const std::string base = size(1) + " " + size(2);
    const auto trace = [&](const std::string& first, const std::string& second) {
        return "{" + call(1) + call(2) + "(setmem (range (add 544 " + base + ") 32) (sized 32 5)) (if (calldataload 4) {" + call(3) + "(setvar tmp27 (add " +
               first + " " + size(3) + "))} {" + call(4) + "(setvar tmp27 (add " + second + " " + size(4) +
               "))}) (setmem (range tmp27 32) (sized 32 7)) (return (data (mem (range (add 544 " + base + ") 32)) (mem (range tmp27 32))))}";
    };
    const Value u = mems(trace("984 " + base, "983 " + base).c_str());
    CHECK_MESSAGE(!has_op(last(u), Op::MEM), dump_trace(u));
    // (one arm's pointer that isn't past them: the struct may be written over)
    const Value v = mems(trace("984 " + base, "983 " + size(1)).c_str());
    CHECK_MESSAGE(has_op(last(v), Op::MEM), dump_trace(v));
    // (the first call's bytes checked to be a word or more: each pointer is at
    // least 32 more, the constant the two are past no better than what they share)
    const std::string t = trace("984 " + base, "983 " + base);
    const usize at = call(1).size() + call(2).size() + 1;
    const Value w = mems((t.substr(0, at) + "(if (sge (returndatasize 1) 32) {" + t.substr(at, t.size() - at - 1) + "} {(revert None)})}").c_str());
    CHECK_MESSAGE(!has_op(find_line(w, Op::RETURN), Op::MEM), dump_trace(w));
}
