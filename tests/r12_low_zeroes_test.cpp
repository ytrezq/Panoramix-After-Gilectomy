// Round 12: the low memory nothing wrote (mem/memory.hpp MemState::low_,
// simplify/mems.cpp verified_head).
//
// Memory is zeroes where a call wrote nothing. The state kept the places
// written since the start - ranges - and forgot all of it as soon as one of
// them no longer said where its write was: a variable it reads set again (the
// next iteration's buffer), the word it reads written over (`mem[mem[64]] =
// x`, then the pointer moved), a loop. What was lost with it is the one thing
// a merge of buffers needs: `if not return_data.size: p = 96 else: p = <a
// buffer>` - the empty bytes are the word at 96, zero because nothing ever
// writes it - and the reads through p stayed raw memory in every loop, past
// every loop (3,985 such variables in 247 texts of the review's third
// tranche).
//
// Each such write leaves the constant it started at or past, as the floors
// where it was made say: below the least of them, the bytes at constant
// places that no line wrote are zeroes. At a loop's head it is a hypothesis
// a walk of the body checks.
//
// Every pass is checked by running the trace before and after in the trace
// machine on random worlds.
#include "r8_support.hpp"

#include "algebra/facts.hpp"
#include "simplify/internal.hpp"

using namespace pan;
using namespace r8;

namespace {

// memory zeroes where nothing wrote, as at a function's start (simplify_trace's
// fresh_memory)
struct Fresh {
    Fresh() { simplify::run_flags().fresh = true; }
    ~Fresh() { simplify::run_flags().fresh = false; }
    Fresh(const Fresh&) = delete;
    Fresh& operator=(const Fresh&) = delete;
};

Value num(i64 n) { return Value::small(n); }
Value rng(Value p, i64 n) { return mem::make_range(p, num(n)); }
Value tmp(u32 k) { return Value::name(NameKind::TMP, k); }

// the free pointer at `at`, then `lines`, then the word at 96 returned
std::string traced(const std::string& at, const std::string& lines) {
    return "{(setmem (range 64 32) (sized 32 " + at + "))" + lines + " (return (mem (range 96 32)))}";
}
// what the trace returns, the memory pass run (checked by execution)
Value returned(const std::string& text) {
    const Value u = mems(text.c_str());
    const Value r = last(u);
    REQUIRE(r.is(Op::RETURN));
    return r[0];
}
bool zero(Value v) { return v == V("(sized 32 0)"); }

// 64 bytes allocated at the free pointer (named tmp1) and written, 3 times
std::string loop(const std::string& more = "") {
    return " (while (lt loop0 3) {(setvar tmp1 (mem (range 64 32))) (setmem (range 64 32) (sized 32 (add 64 tmp1)))"
           " (setmem (range tmp1 32) (sized 32 loop0)) (setmem (range (add 32 tmp1) 32) (sized 32 (calldataload 4)))" +
           more + " (continue loopid1 {(setvar loop0 (add 1 loop0))})} loopid1 {(setvar loop0 0)})";
}

}  // namespace

TEST_CASE("r12 low zeroes: a write whose place is no longer known leaves the constant it started at") {
    Fixture fx;
    mem::MemState st(true);
    const Value w = rng(num(96), 32);
    // (the floor of tmp1 where it is written: 128)
    const alg::Facts f = alg::Facts{}.with_floor(tmp(1), num(128));
    st.set_facts(&f);
    st.write(rng(tmp(1), 32), num(7));
    CHECK(st.read_word(w) == std::optional<Value>(num(0)));
    // tmp1 set again: where the write was isn't tmp1 any more - at 128 or
    // past it still
    st.set_facts(nullptr);
    st.forget_name(tmp(1));
    CHECK(st.read_word(w) == std::optional<Value>(num(0)));
    CHECK(st.read_word(rng(num(0), 32)) == std::optional<Value>(num(0)));
    CHECK_FALSE(st.read_word(rng(num(128), 32)).has_value());
    CHECK_FALSE(st.read_word(rng(num(97), 32)).has_value());
    // a word written at a constant place isn't zero
    st.write(rng(num(32), 32), num(5));
    CHECK(st.read_word(rng(num(32), 32)) == std::optional<Value>(num(5)));
    CHECK(st.read_word(rng(num(0), 32)) == std::optional<Value>(num(0)));
    // a write that nothing places: nothing is known any more
    st.write(rng(tmp(2), 32), num(9));
    CHECK_FALSE(st.read_word(w).has_value());
    st.forget_name(tmp(2));
    CHECK_FALSE(st.fresh());
    CHECK_FALSE(st.read_word(w).has_value());
}

TEST_CASE("r12 low zeroes: two paths, what neither wrote") {
    Fixture fx;
    const alg::Facts fa = alg::Facts{}.with_floor(tmp(1), num(160)), fb = alg::Facts{}.with_floor(tmp(1), num(128));
    mem::MemState a(true), b(true);
    a.set_facts(&fa);
    b.set_facts(&fb);
    // (one range on both paths, at 160 or past it on one, 128 on the other)
    a.write(rng(tmp(1), 32), num(1));
    b.write(rng(tmp(1), 32), num(2));
    b.write(rng(num(96), 32), num(3));
    a.set_facts(nullptr);
    b.set_facts(nullptr);
    a.meet(b);
    a.forget_name(tmp(1));
    CHECK_FALSE(a.read_word(rng(num(96), 32)).has_value());
    CHECK(a.read_word(rng(num(64), 32)) == std::optional<Value>(num(0)));
    CHECK_FALSE(a.read_word(rng(num(128), 32)).has_value());
    // (what a loop's head takes as its hypothesis, and gives back)
    const auto z = a.low_zeroes();
    CHECK(z.low == 128);
    REQUIRE(z.spans.size() == 1);
    CHECK(z.spans[0] == std::pair<u64, u64>(96, 128));
    mem::MemState c;
    c.set_low_zeroes(z);
    CHECK(c.read_word(rng(num(64), 32)) == std::optional<Value>(num(0)));
    CHECK_FALSE(c.read_word(rng(num(96), 32)).has_value());
}

TEST_CASE("r12 low zeroes: the word at 96 past the pointer moved, past a loop that allocates") {
    Fixture fx;
    Fresh fresh;
    // written through the word itself, then the word moved
    CHECK(zero(returned(traced("128", " (setmem (range (mem (range 64 32)) 32) (sized 32 (calldataload 4)))"
                                      " (setmem (range 64 32) (sized 32 (add 32 (mem (range 64 32)))))"
                                      " (setmem (range (mem (range 64 32)) 32) (sized 32 (calldataload 36)))"))));
    // a variable set again, each time to the next buffer
    CHECK(zero(returned(traced("(add 128 (and 4064 (calldataload 4)))",
                               " (setvar tmp1 (mem (range 64 32))) (setmem (range tmp1 32) (sized 32 1))"
                               " (setmem (range 64 32) (sized 32 (add 64 tmp1)))"
                               " (setvar tmp1 (mem (range 64 32))) (setmem (range tmp1 32) (sized 32 2))"))));
    // a loop that allocates and fills buffers
    CHECK(zero(returned(traced("128", loop()))));
    // ... reading the word at 96 in its body
    {
        const Value u = mems(traced("128", loop(" (log1 (mem (range 96 32)) 7)")).c_str());
        const Value log = find_line(u, Op::LOG1);
        REQUIRE(!log.nil());
        CHECK_MESSAGE(zero(log[0]), dump_trace(u));
    }
    // ... whose body writes through a pointer it stored in a buffer (the
    // summary places it nowhere: a walk of the body does)
    CHECK(zero(returned(traced("128", loop(" (setmem (range tmp1 32) (sized 32 (add 32 tmp1)))"
                                           " (setmem (range (mem (range tmp1 32)) 32) (sized 32 5))")))));
}

TEST_CASE("r12 low zeroes: not where something may have written it") {
    Fixture fx;
    Fresh fresh;
    // the pointer starts at 64 + 16: the buffer is over the word
    CHECK_FALSE(zero(returned(traced("80", " (setvar tmp1 (mem (range 64 32))) (setmem (range tmp1 32) (sized 32 (calldataload 4)))"
                                           " (setvar tmp1 5)"))));
    // a write at a place the calldata says
    CHECK_FALSE(zero(returned(traced("128", loop() + " (setmem (range (and 255 (calldataload 4)) 32) (sized 32 7))"))));
    CHECK_FALSE(zero(returned(traced("128", loop(" (setmem (range (and 255 (calldataload 4)) 32) (sized 32 7))")))));
    // the word written in an iteration
    CHECK_FALSE(zero(returned(traced("128", loop(" (setmem (range 96 32) (sized 32 (calldataload 36)))")))));
    // the pointer brought back below it in an iteration: the next buffer is
    // over the word
    CHECK_FALSE(zero(returned(traced("128", loop(" (setmem (range 64 32) (sized 32 72))")))));
    // the pointer lowered on the way, then moved up again before the head
    CHECK_FALSE(zero(returned(traced("128", loop(" (setmem (range 64 32) (sized 32 (calldataload 4)))"
                                                 " (setmem (range (and 1023 (mem (range 64 32))) 32) (sized 32 7))"
                                                 " (setmem (range 64 32) (sized 32 (add 64 tmp1)))")))));
    // a field that holds 96: the write through it is the word
    CHECK_FALSE(zero(returned(traced("128", loop(" (setmem (range tmp1 32) (sized 32 96))"
                                                 " (setmem (range (mem (range tmp1 32)) 32) (sized 32 5))")))));
}

// The bytes a call returned in a loop's body: the empty bytes' word at 96 is
// zero at every iteration, so both paths leave the length at the merge
// variable (join_bases, round 11).
TEST_CASE("r12 low zeroes: the bytes a call returned, in a loop and past one") {
    Fixture fx;
    Fresh fresh;
    const std::string call =
        " (call 1 gas 0xdead 0 None None)"
        " (if (iszero (returndatasize 1))"
        " {(setvar tmp194 96)}"
        " {(setvar tmp133 (mem (range 64 32)))"
        " (setmem (range 64 32) (sized 32 (add 32 tmp133 (mask_shl 251 5 0 (add 31 (returndatasize 1))))))"
        " (setmem (range tmp133 32) (sized 32 (returndatasize 1)))"
        " (setmem (range (add 32 tmp133) (returndatasize 1)) (returndata_bytes 1 0 (returndatasize 1)))"
        " (setvar tmp194 tmp133)})";
    {
        // past a loop that allocates
        const Value u = mems(("{(setmem (range 64 32) (sized 32 128))" + loop() + call + " (return (mem (range tmp194 32)))}").c_str());
        CHECK_MESSAGE(last(u) == V("(return (sized 32 (returndatasize 1)))"), dump_trace(u));
    }
    {
        // in the body
        const Value u = mems(("{(setmem (range 64 32) (sized 32 128)) (while (lt loop0 3) {" + call +
                              " (log1 (mem (range tmp194 32)) 7)"
                              " (continue loopid1 {(setvar loop0 (add 1 loop0))})} loopid1 {(setvar loop0 0)}) (stop)}")
                                 .c_str());
        const Value log = find_line(u, Op::LOG1);
        REQUIRE(!log.nil());
        CHECK_MESSAGE(log[0] == V("(sized 32 (returndatasize 1))"), dump_trace(u));
    }
}
