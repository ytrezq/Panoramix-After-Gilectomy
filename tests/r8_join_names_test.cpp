// Round 8: the words two paths leave different where they join are names
// (simplify/mems.cpp join_names).
//
// Where both arms of an IF go on, the memory pass knew past it what the arms
// agree on: a word each arm wrote with a value of its own - the free pointer
// one arm moved, the result an arm's call left in a struct - was lost, and
// every read of it past the join raw memory (the user's bytecode,
// `unknowna1305b17`: `if mem[_182 + 436 len 20] != _param1`, `_137 =
// mem[64]`): one such read keeps every write it may see, and what is written
// through the pointer read back can't be placed against what was written
// before.
//
// The word is a name past the join, set to the arm's word at the end of each
// arm; the SETVARs no line reads in the end are dropped. What each arm wrote
// where its word points is at the name plus the same constant; a variable
// set to a read of the word is read as the name.
//
// Each pass is checked by running the trace before and after in the trace
// machine on random worlds.
#include "r8_support.hpp"

using namespace pan;
using namespace r8;

namespace {

// the SETVARs of `name` in v (any depth)
u32 sets_of(Value v, Value name) {
    if (!(v.is_expr() || v.is_list())) return 0;
    u32 n = v.is(Op::SETVAR, 2) && v[0] == name ? 1 : 0;
    for (Value a : v.args()) n += sets_of(a, name);
    return n;
}

}  // namespace

TEST_CASE("r8 join names: a word each arm wrote with its own value is a name past the join") {
    Fixture fx;
    // a struct's word at a place of its own: 5 on one path, a word of the
    // calldata on the other - returned past the join
    Value u = mems("{(setvar tmp1 (add 512 (and 4064 (calldataload 100))))"
                   " (if (calldataload 4) {(setmem (range tmp1 32) (sized 32 5))}"
                   " {(setmem (range tmp1 32) (sized 32 (calldataload 36)))})"
                   " (return (mem (range tmp1 32)))}");
    const Value r = last(u);
    REQUIRE(r.is(Op::RETURN));
    CHECK_MESSAGE(!has_op(r, Op::MEM), dump_trace(u));
    // (the name set at the end of each arm, the writes read by nothing gone)
    const Value ifl = find_line(u, Op::IF);
    REQUIRE(!ifl.nil());
    CHECK_MESSAGE((last(ifl[1]).is(Op::SETVAR, 2) && last(ifl[2]).is(Op::SETVAR, 2)), dump_trace(u));
    CHECK(last(ifl[1])[0] == last(ifl[2])[0]);
    CHECK(last(ifl[1])[1] == V("5"));
    CHECK(count_op(u, Op::SETMEM) == 0);
}

TEST_CASE("r8 join names: no name where nothing reads the word, nor where an arm ends") {
    Fixture fx;
    // the scratch words written on both paths, read by nothing: no SETVAR
    Value u = mems("{(if (calldataload 4) {(setmem (range 0 32) (sized 32 5))} {(setmem (range 0 32) (sized 32 7))})"
                   " (return (sized 32 1))}");
    CHECK_MESSAGE(count_op(u, Op::SETVAR) == 0, dump_trace(u));
    // one arm reverts: the word is the other arm's
    u = mems("{(if (calldataload 4) {(setmem (range 0 32) (sized 32 5))} {(revert None)})"
             " (return (mem (range 0 32)))}");
    CHECK_MESSAGE(last(u) == V("(return (sized 32 5))"), dump_trace(u));
    CHECK(count_op(u, Op::SETVAR) == 0);
    // a word one arm alone knows (the other wrote somewhere it can't place):
    // raw past the join
    u = mems("{(setmem (range 128 32) (sized 32 1))"
             " (if (calldataload 4) {(setmem (range 128 32) (sized 32 5))}"
             " {(setmem (range (calldataload 36) 32) (sized 32 7))})"
             " (return (mem (range 128 32)))}");
    CHECK_MESSAGE(has_op(last(u), Op::MEM), dump_trace(u));
}

TEST_CASE("r8 join names: the variable the trace sets to those words at the end of both arms is the name") {
    Fixture fx;
    // (the word at a place of its own, tmp1: a struct's)
    const std::string at = "{(setvar tmp1 (add 512 (and 4064 (calldataload 100))))";
    // tmp7 set to what each arm wrote: no other name
    Value u = mems((at + " (if (calldataload 4) {(setmem (range tmp1 32) (sized 32 5)) (setvar tmp7 5)}"
                         " {(setmem (range tmp1 32) (sized 32 (calldataload 36))) (setvar tmp7 (calldataload 36))})"
                         " (return (data (mem (range tmp1 32)) (sized 32 tmp7)))}")
                       .c_str());
    CHECK_MESSAGE(last(u) == V("(return (data (sized 32 tmp7) (sized 32 tmp7)))"), dump_trace(u));
    CHECK(sets_of(u, V("tmp7")) == 2);
    CHECK(count_op(u, Op::SETVAR) == 3);
    // ... not one set to something else on a path, nor set again after
    u = mems((at + " (if (calldataload 4) {(setmem (range tmp1 32) (sized 32 5)) (setvar tmp7 6)}"
                   " {(setmem (range tmp1 32) (sized 32 (calldataload 36))) (setvar tmp7 (calldataload 36))})"
                   " (return (data (mem (range tmp1 32)) (sized 32 tmp7)))}")
                 .c_str());
    CHECK_MESSAGE(!has_op(last(u), Op::MEM), dump_trace(u));
    CHECK(count_op(u, Op::SETVAR) == 5);
    u = mems((at + " (if (calldataload 4) {(setmem (range tmp1 32) (sized 32 5)) (setvar tmp7 5)}"
                   " {(setmem (range tmp1 32) (sized 32 (calldataload 36))) (setvar tmp7 (calldataload 36))})"
                   " (setvar tmp7 (calldataload 68))"
                   " (return (data (mem (range tmp1 32)) (sized 32 tmp7)))}")
                 .c_str());
    CHECK_MESSAGE(!has_op(last(u), Op::MEM), dump_trace(u));
    // a word at a constant place (the scratch words, a local kept at a fixed
    // address): its name too, set in each arm (r12_constant_words_test.cpp)
    u = mems("{(if (calldataload 4) {(setmem (range 128 32) (sized 32 5))}"
             " {(setmem (range 128 32) (sized 32 (calldataload 36)))})"
             " (return (mem (range 128 32)))}");
    CHECK_MESSAGE(!has_op(last(u), Op::MEM), dump_trace(u));
    CHECK(count_op(u, Op::SETVAR) == 2);
}

TEST_CASE("r8 join names: a pointer the code keeps in a word is one variable past the join") {
    Fixture fx;
    // the free pointer 512 or 608: a name for it (r12), set once in each arm
    // - what is written at it past the join is found there, and the word kept
    // at 128, below its floor, stays
    Value u = mems("{(setmem (range 128 32) (sized 32 (calldataload 36))) (setmem (range 64 32) (sized 32 512))"
                   " (if (calldataload 4) {(setmem (range 64 32) (sized 32 608))} {})"
                   " (setmem (range (mem (range 64 32)) 32) (sized 32 7))"
                   " (setmem (range (add 32 (mem (range 64 32))) 32) (sized 32 (calldataload 68)))"
                   " (return (data (mem (range 128 32)) (mem (range (mem (range 64 32)) 64))))}");
    CHECK_MESSAGE(!has_op(last(u), Op::MEM), dump_trace(u));
    CHECK_MESSAGE(count_op(u, Op::SETVAR) == 2, dump_trace(u));
    // a variable read from it is that one: what is written through one read
    // of the word is read through another
    u = mems("{(setmem (range 64 32) (sized 32 512))"
             " (if (calldataload 4) {(setmem (range 64 32) (sized 32 608))} {})"
             " (setvar tmp1 (mem (range 64 32))) (setmem (range (add 32 tmp1) 32) (sized 32 7))"
             " (setvar tmp2 (mem (range 64 32)))"
             " (return (mem (range (add 32 tmp2) 32)))}");
    {
        const Value ifl = find_line(u, Op::IF);
        REQUIRE(!ifl.nil());
        CHECK_MESSAGE(count_op(ifl, Op::SETVAR) == 2, dump_trace(u));
    }
    CHECK_MESSAGE(!has_op(last(u), Op::MEM), dump_trace(u));
    // a variable set to the read of a word a name holds is that name: what
    // is written through one read of it is read through another
    u = mems("{(setvar tmp9 (add 512 (and 4064 (calldataload 100)))) (setmem (range 128 32) (sized 32 tmp9))"
             " (setvar tmp1 (mem (range 128 32))) (setmem (range (add 32 tmp1) 32) (sized 32 7))"
             " (setmem (range 64 32) (sized 32 5))"
             " (setvar tmp2 (mem (range 128 32)))"
             " (return (mem (range (add 32 tmp2) 32)))}");
    CHECK_MESSAGE(last(u) == V("(return (sized 32 7))"), dump_trace(u));
}

TEST_CASE("r8 join names: joins in joins, and in a loop's body") {
    Fixture fx;
    // (a word at a place that isn't a constant: one at a constant place
    // gets no name)
    const std::string at = "{(setvar tmp1 (add 512 (and 4064 (calldataload 100))))";
    Value u = mems((at + " (if (calldataload 4)"
                         " {(if (calldataload 36) {(setmem (range tmp1 32) (sized 32 1))} {(setmem (range tmp1 32) (sized 32 2))})}"
                         " {(setmem (range tmp1 32) (sized 32 3))})"
                         " (return (mem (range tmp1 32)))}")
                       .c_str());
    CHECK_MESSAGE(!has_op(last(u), Op::MEM), dump_trace(u));
    // (tmp1, and the inner join's name set in the three branches - the
    // outer join's too: r8_memory_refs_test.cpp)
    CHECK_MESSAGE(count_op(u, Op::SETVAR) == 4, dump_trace(u));
    // each iteration's join sets its name again; the word past the loop is
    // what the loop left (raw: the loop may run no time)
    u = mems((at + " (setmem (range tmp1 32) (sized 32 9))"
                   " (while (lt loop0 (and 3 (calldataload 4)))"
                   " {(if (and 1 loop0) {(setmem (range tmp1 32) (sized 32 loop0))} {(setmem (range tmp1 32) (sized 32 7))})"
                   " (log1 (mem (range tmp1 32)) 5)"
                   " (continue loopid1 {(setvar loop0 (add 1 loop0))})} loopid1 {(setvar loop0 0)})"
                   " (return (mem (range tmp1 32)))}")
                 .c_str());
    const Value w = find_line(u, Op::WHILE);
    REQUIRE(!w.nil());
    const Value log = find_line(w, Op::LOG1);
    REQUIRE(!log.nil());
    CHECK_MESSAGE(!has_op(log, Op::MEM), dump_trace(u));
    CHECK_MESSAGE(has_op(last(u), Op::MEM), dump_trace(u));
}
