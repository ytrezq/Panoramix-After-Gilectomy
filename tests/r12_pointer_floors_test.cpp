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
#include "algebra/facts.hpp"
#include "loops/loops.hpp"
#include "simplify/effects.hpp"
#include "simplify/floor.hpp"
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
    CHECK(mem::overlaps(V("(range (add 32 (calldataload 4) (calldataload 36)) 32)"),
                        V("(range (add 96 (calldataload 4) (calldataload 36)) 32)"), &g) == Tri::False);
    CHECK(mem::overlaps(V("(range (add 32 (calldataload 4) (calldataload 36)) 32)"),
                        V("(range (add 96 (calldataload 4) (calldataload 36)) 32)")) == Tri::None);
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
    // no test: the zero written past it may be anywhere, the length's word too
    u = mems(trace(any, "", "").c_str());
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
    // two terms may carry; a term that has bits on both sides
    for (const std::string& x : {"(mask_shl 251 5 0 (add 31 (and 7 " + m + ") (mul 32 " + n + ")))", "(mask_shl 251 5 0 (add 31 (mul 16 " + n + ")))",
                                "(mask_shl 251 5 0 (add (and 63 " + m + ") (mul 32 " + n + ")))"}) {
        const Value s = S::simplify_exp(V(x.c_str()));
        CHECK_MESSAGE(has_op(s, Op::MASK_SHL), dump(s));
        const Value t = V(("{(return (sized 32 " + x + "))}").c_str()), u = mk_trace({mk(Op::RETURN, mk(Op::SIZED, Value::small(32), s))});
        CHECK(same_runs(t, u));
    }
}
