// The floors across loops (review round 5, package 10; docs/alloc-floor.md
// part 1): a rising loop variable whose start reads a word the loop leaves,
// a positive multiple of a floored word, a loop that writes where a word it
// moves points; and the floors a line or a loop's body changes kept as what
// they are at least - a floor that reads a word or a variable the line sets
// read as that word's or variable's floor there, a loop's candidate that a
// walk of its body spoiled replaced by what is left of it. Each pass is
// checked by running the trace before and after in the trace machine.
#include <doctest/doctest.h>

#include <optional>
#include <string>

#include "algebra/compare.hpp"
#include "algebra/facts.hpp"
#include "core/budget.hpp"
#include "core/context.hpp"
#include "core/dump.hpp"
#include "exec/machine.hpp"
#include "mem/memory.hpp"
#include "simplify/floor.hpp"
#include "simplify/simplify.hpp"

using namespace pan;
namespace S = pan::simplify;

namespace {

struct Fixture {
    Budget budget{Budget::Limits{}};
    std::unique_ptr<Context> ctx;
    std::optional<ContextScope> scope;
    Fixture() {
        init();
        budget.attach_thread();
        ctx = Context::create(budget);
        scope.emplace(*ctx);
    }
    ~Fixture() {
        scope.reset();
        ctx.reset();
        budget.detach_thread();
    }
};

u64 mix(u64 x) {
    x ^= x >> 33;
    x *= 0xff51afd7ed558ccdull;
    x ^= x >> 33;
    x *= 0xc4ceb9fe1a85ec53ull;
    x ^= x >> 33;
    return x;
}

// calldata of random words (small ones often)
struct World final : exec::SimpleHost {
    explicit World(u64 seed) {
        calldata.resize(4 + 32 * 6);
        for (usize i = 0; i < calldata.size(); ++i) {
            const u64 r = mix(seed * 1315423911u + i);
            calldata[i] = (i >= 4 && (i - 4) % 32 < 28 && (seed & 1)) ? 0 : u8(r);
        }
        call_env.caller = Word256::of(0x1234);
        call_env.address = Word256::of(0x5678);
    }
};

bool same_runs(Value t, Value u, int n = 32) {
    FunctionInfo fn;
    fn.kind = FunctionInfo::Kind::Selector;
    exec::Program p;
    exec::Machine m(p);
    for (int s = 0; s < n; ++s) {
        World w1{u64(s)}, w2{u64(s)};
        exec::Outcome a = m.run(w1, fn, t);
        exec::Outcome b = m.run(w2, fn, u);
        if (a.status == exec::Status::Bug || b.status == exec::Status::Bug) return false;
        if (a.status == exec::Status::Exhausted || b.status == exec::Status::Exhausted) continue;
        if (a.status != b.status || a.data != b.data || w1.effects != w2.effects) return false;
    }
    return true;
}

Value check_pass(const std::string& text, Value (*pass)(Value)) {
    Value t = V(text);
    Value u = pass(t);
    CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
    return u;
}

bool has_op(Value v, Op op) {
    if (!(v.is_expr() || v.is_list())) return false;
    if (v.is_expr() && v.op() == op) return true;
    for (Value a : v.args())
        if (has_op(a, op)) return true;
    return false;
}

Value last(Value trace) { return trace[trace.size() - 1]; }

}  // namespace

TEST_CASE("r5 loop floors: a rising variable whose start reads a word the loop leaves is at least that start") {
    Fixture fx;
    // uniswap's test contracts (round 4): the return's encoding - a header
    // at p = mem[64], then a loop writing at v from p + 32 on. The word
    // unknown but at least 160: v's floor from the word's (192) says
    // nothing against p itself (p may be 400, the header at 400, v from
    // 432); the start `mem[64] + 32`, read as it is, does - the body leaves
    // the word, which its walk checks with that very floor. What was
    // written at p is still known after the loop.
    const std::string head =
        "(setmem (range 64 32) (sized 32 160)) "
        "(if (calldataload 100) {(setmem (range 64 32) (sized 32 (add 192 (mask_shl 7 5 0 (calldataload 132)))))} {}) "
        "(setmem (range (mem (range 64 32)) 32) (sized 32 7)) ";
    const std::string loop =
        "(while (lt loop1 (mask_shl 4 0 0 (calldataload 36))) {(setmem (range loop2 32) (sized 32 loop1)) "
        "(continue loopid1 [(setvar loop1 (add 1 loop1)) (setvar loop2 (add 32 loop2))])} "
        "loopid1 [(setvar loop1 0) (setvar loop2 (add 32 (mem (range 64 32))))]) ";
    const std::string text = "{" + head + loop + "(return (mem (range (mem (range 64 32)) 32)))}";
    const Value t = V(text);
    alg::Facts f = S::floor_walk(alg::Facts{}, mk_trace(t.args().subspan(0, 3)));
    REQUIRE(f.floor_of(64) == Value::small(160));
    CHECK(S::floor_loop(f, t[3]).floor_of(V("loop2")) == V("(add 32 (mem (range 64 32)))"));
    Value u = check_pass(text, S::cleanup_mems);
    CHECK(last(u) == V("(return (sized 32 7))"));
    // a body that moves the word (it allocates): the start isn't what it
    // was at the next iteration - the floor of its value at the entry, as
    // before (160 + 32), and the header may be anywhere above it: kept raw
    const std::string alloc =
        "(while (lt loop1 (mask_shl 4 0 0 (calldataload 36))) {(setmem (range loop2 32) (sized 32 loop1)) "
        "(setmem (range 64 32) (sized 32 (add 64 (mem (range 64 32))))) "
        "(continue loopid1 [(setvar loop1 (add 1 loop1)) (setvar loop2 (add 32 loop2))])} "
        "loopid1 [(setvar loop1 0) (setvar loop2 (add 32 (mem (range 64 32))))]) ";
    const std::string text2 = "{" + head + alloc + "(return (mem (range (mem (range 64 32)) 32)))}";
    const Value t2 = V(text2);
    CHECK(S::floor_loop(f, t2[3]).floor_of(V("loop2")) == Value::small(192));
    u = check_pass(text2, S::cleanup_mems);
    CHECK(has_op(last(u), Op::MEM));
}

TEST_CASE("r5 loop floors: a variable set to a multiple of a floored word is at least that multiple of its floor") {
    Fixture fx;
    // v = mem[64] + 32 * mem[128] + 64, the word at 128 a length at least
    // n: v is at least the floors' sum (32 * d is at least 0 as d is)
    const alg::Facts f = alg::Facts().with_floor(u64(64), V("160")).with_floor(u64(128), V("(calldataload 4)"));
    CHECK(S::floor_transfer(f, V("(setvar tmp7 (add 64 (mem (range 64 32)) (mul 32 (mem (range 128 32)))))"))
              .floor_of(V("tmp7")) == V("(add 224 (mul 32 (calldataload 4)))"));
    // (a negative multiple says nothing)
    CHECK(S::floor_transfer(f, V("(setvar tmp8 (add 640 (mem (range 64 32)) (mul -32 (mem (range 128 32)))))"))
              .floor_of(V("tmp8"))
              .nil());
}

TEST_CASE("r5 loop floors: a loop that writes at a word it moves forgets what its writes may reach, not everything") {
    Fixture fx;
    // a loop that allocates: it writes at mem[64] and moves the word up.
    // The word has a floor at every point of its body (160: its
    // allocations only raise it), so its writes are at the floor plus some
    // d >= 0 - above the word at 128, whose value is still known after the
    // loop (uniswap's test contracts: the length at mem[128], read by the
    // loop that encodes the return)
    const std::string text =
        "{(setmem (range 64 32) (sized 32 160)) (setmem (range 128 32) (sized 32 (calldataload 4))) "
        "(while (lt loop1 (mask_shl 4 0 0 (calldataload 36))) {(setmem (range (mem (range 64 32)) 32) (sized 32 loop1)) "
        "(setmem (range 64 32) (sized 32 (add 32 (mem (range 64 32))))) "
        "(continue loopid1 [(setvar loop1 (add 1 loop1))])} loopid1 [(setvar loop1 0)]) "
        "(return (mem (range 128 32)))}";
    Value u = check_pass(text, S::cleanup_mems);
    CHECK(last(u) == V("(return (sized 32 (calldataload 4)))"));
    // a word below the first buffer but which the floor doesn't keep the
    // writes from (the word at 160 itself, where the first write lands): raw
    const std::string text2 =
        "{(setmem (range 64 32) (sized 32 160)) (setmem (range 160 32) (sized 32 (calldataload 4))) "
        "(while (lt loop1 (mask_shl 4 0 0 (calldataload 36))) {(setmem (range (mem (range 64 32)) 32) (sized 32 loop1)) "
        "(setmem (range 64 32) (sized 32 (add 32 (mem (range 64 32))))) "
        "(continue loopid1 [(setvar loop1 (add 1 loop1))])} loopid1 [(setvar loop1 0)]) "
        "(return (mem (range 160 32)))}";
    u = check_pass(text2, S::cleanup_mems);
    CHECK(has_op(last(u), Op::MEM));
}

TEST_CASE("r5 loop floors: a floor reading a word or a variable the line sets is at least that one's floor there") {
    Fixture fx;
    // a loop's rising variable at least `mem[64] + 352` (its start, read as
    // it is), then the allocation after the loop: the word written - the
    // variable is still at least the word's floor before the write plus
    // 352, not 352 (the review's c00658 setConfig: what was written below
    // the buffers was lost at the next loop, its writes placed from 352 on)
    const alg::Facts f = alg::Facts().with_floor(u64(64), V("160")).with_floor(V("loop2"), V("(add 352 (mem (range 64 32)))"));
    alg::Facts g = S::floor_transfer(f, V("(setmem (range 64 32) (add 64 (mem (range 64 32))))"));
    CHECK(g.floor_of(V("loop2")) == Value::small(512));
    CHECK(g.floor_of(64) == Value::small(224));
    // a write that may change the word, its floor before it unknown: what
    // is left (352)
    const alg::Facts f2 = alg::Facts().with_floor(V("loop2"), V("(add 352 (mem (range 64 32)))"));
    CHECK(S::floor_transfer(f2, V("(setmem (range 64 32) (add 64 (mem (range 64 32))))")).floor_of(V("loop2")) ==
          Value::small(352));
    // a variable set again: a floor reading it is at least its floor there
    const alg::Facts h = alg::Facts().with_floor(V("tmp2"), V("100")).with_floor(V("tmp1"), V("(add 32 tmp2)"));
    g = S::floor_transfer(h, V("(setvar tmp2 (calldataload 4))"));
    CHECK(g.floor_of(V("tmp1")) == Value::small(132));
    CHECK(g.floor_of(V("tmp2")).nil());
    // (the other terms kept as they are)
    const alg::Facts k = h.with_floor(V("tmp3"), V("(add 32 tmp2 (mask_shl 64 0 0 (calldataload 36)))"));
    CHECK(S::floor_transfer(k, V("(setvar tmp2 (calldataload 4))")).floor_of(V("tmp3")) ==
          V("(add 132 (mask_shl 64 0 0 (calldataload 36)))"));
}

TEST_CASE("r5 loop floors: a loop's writes placed by a floor that read the word before its next allocation") {
    Fixture fx;
    // c00658 setConfig's shape: a length below the buffers (at 128), a loop
    // encoding from mem[64] + 32 on, the allocation past what it wrote, then
    // a loop writing from there: its writes are above the first loop's
    // start, which is above the word's floor before the allocation - the
    // length at 128 is still known after both
    const std::string text =
        "{(setmem (range 64 32) (sized 32 (add 160 (mask_shl 7 5 0 (calldataload 132))))) "
        "(setmem (range 128 32) (sized 32 (calldataload 4))) "
        "(while (lt loop1 (mask_shl 4 0 0 (calldataload 36))) {(setmem (range loop2 32) (sized 32 loop1)) "
        "(continue loopid1 [(setvar loop1 (add 1 loop1)) (setvar loop2 (add 32 loop2))])} "
        "loopid1 [(setvar loop1 0) (setvar loop2 (add 32 (mem (range 64 32))))]) "
        "(setmem (range 64 32) (add 64 loop2)) "
        "(while (lt loop3 (mask_shl 4 0 0 (calldataload 68))) {(setmem (range loop4 32) (sized 32 loop3)) "
        "(continue loopid2 [(setvar loop3 (add 1 loop3)) (setvar loop4 (add 32 loop4))])} "
        "loopid2 [(setvar loop3 0) (setvar loop4 (add 32 loop2))]) "
        "(return (mem (range 128 32)))}";
    const Value t = V(text);
    // (the first loop's variable after the allocation: at least the word's
    // floor before it plus 32)
    alg::Facts f = S::floor_walk(alg::Facts{}, mk_trace(t.args().subspan(0, 4)));
    CHECK(f.floor_of(V("loop2")) == V("(add 192 (mask_shl 7 5 0 (calldataload 132)))"));
    const Value u = check_pass(text, S::cleanup_mems);
    CHECK(last(u) == V("(return (sized 32 (calldataload 4)))"));
}

TEST_CASE("r5 loop floors: a loop variable whose floor a write weakens keeps what is left of it") {
    Fixture fx;
    // c00680's maxWithdraw (the review's second tranche): an array copied
    // into the call's data, v from mem[64] + 32 * n + 164 on, n the length
    // at p, an older buffer the floors don't place: a write at v may reach
    // n, so v's start, read as it is, doesn't hold through the body - but
    // mem[64] + 164 does. Dropping v's floor left the write anywhere, the
    // word's floor gone with it and the header written at mem[64] before
    // the loop lost.
    const std::string head =
        "(setmem (range 64 32) (sized 32 (add 256 (mask_shl 7 5 0 (calldataload 132))))) "
        "(setvar tmp10 (calldataload 4)) "
        "(setmem (range (mem (range 64 32)) 32) (sized 32 7)) ";
    const std::string loop =
        "(while (lt loop1 (mem (range tmp10 32))) {(setmem (range loop2 32) (mem (range loop3 32))) "
        "(continue loopid1 [(setvar loop1 (add 1 loop1)) (setvar loop2 (add 32 loop2)) (setvar loop3 (add 32 loop3))])} "
        "loopid1 [(setvar loop1 0) (setvar loop2 (add 164 (mem (range 64 32)) (mul 32 (mem (range tmp10 32))))) "
        "(setvar loop3 (add 32 tmp10))]) ";
    const std::string text = "{" + head + loop + "(return (mem (range (mem (range 64 32)) 32)))}";
    const Value t = V(text);
    const alg::Facts f = S::floor_walk(alg::Facts{}, mk_trace(t.args().subspan(0, 3)));
    REQUIRE(f.floor_of(64) == V("(add 256 (mask_shl 7 5 0 (calldataload 132)))"));
    const alg::Facts h = S::floor_loop(f, t[3]);
    CHECK(h.floor_of(64) == V("(add 256 (mask_shl 7 5 0 (calldataload 132)))"));
    CHECK(h.floor_of(V("loop2")) == V("(add 164 (mem (range 64 32)))"));
    const Value u = check_pass(text, S::cleanup_mems);
    CHECK(last(u) == V("(return (sized 32 7))"));
}

TEST_CASE("r5 loop floors: a word whose floor a loop's write weakens keeps what is left of it, not only a constant") {
    Fixture fx;
    // mem[64] = p + mem[128] + 32 (an allocation by a length kept in memory,
    // p a pointer taken before), then a loop that writes over the length:
    // the word is still at least p + 32 at the loop's head and after it -
    // not only the constant p's floor gives (which says nothing against p)
    const std::string head =
        "(setmem (range 64 32) (sized 32 (add 128 (mask_shl 7 5 0 (calldataload 132))))) "
        "(setvar tmp5 (mem (range 64 32))) "
        "(setmem (range 128 32) (sized 32 (mask_shl 8 0 0 (calldataload 4)))) "
        "(setmem (range 64 32) (sized 32 (add 32 tmp5 (mem (range 128 32))))) ";
    const std::string loop =
        "(while (lt loop1 (mask_shl 4 0 0 (calldataload 36))) {(setmem (range 128 32) (sized 32 loop1)) "
        "(continue loopid1 [(setvar loop1 (add 1 loop1))])} loopid1 [(setvar loop1 0)]) ";
    const std::string text = "{" + head + loop + "(return (sized 32 1))}";
    const Value t = V(text);
    const alg::Facts f = S::floor_walk(alg::Facts{}, mk_trace(t.args().subspan(0, 4)));
    REQUIRE(f.floor_of(64) == V("(add 32 tmp5 (mem (range 128 32)))"));
    CHECK(S::floor_loop(f, t[4]).floor_of(64) == V("(add 32 tmp5)"));
}

TEST_CASE("r5 loop floors: the variables of a large function's later loops have floors too") {
    Fixture fx;
    // a loop variable's id is its loop's key << 12 | its place: past a
    // function's 256th loop (Harvest's doHardWork has 366) it is above 2^20,
    // where the floors' atoms had no room - no floor, the loop's writes
    // placed anywhere and what was written at the pointer before the loop
    // lost (the first case's trace, its loop's variables of such ids)
    CHECK(alg::var_floor_key(V("loop1392642")));
    const std::string head =
        "(setmem (range 64 32) (sized 32 160)) "
        "(if (calldataload 100) {(setmem (range 64 32) (sized 32 (add 192 (mask_shl 7 5 0 (calldataload 132)))))} {}) "
        "(setmem (range (mem (range 64 32)) 32) (sized 32 7)) ";
    const std::string loop =
        "(while (lt loop1392643 (mask_shl 4 0 0 (calldataload 36))) {(setmem (range loop1392642 32) (sized 32 loop1392643)) "
        "(continue loopid340 [(setvar loop1392643 (add 1 loop1392643)) (setvar loop1392642 (add 32 loop1392642))])} "
        "loopid340 [(setvar loop1392643 0) (setvar loop1392642 (add 32 (mem (range 64 32))))]) ";
    const std::string text = "{" + head + loop + "(return (mem (range (mem (range 64 32)) 32)))}";
    const Value t = V(text);
    const alg::Facts f = S::floor_walk(alg::Facts{}, mk_trace(t.args().subspan(0, 3)));
    REQUIRE(f.floor_of(64) == Value::small(160));
    CHECK(S::floor_loop(f, t[3]).floor_of(V("loop1392642")) == V("(add 32 (mem (range 64 32)))"));
    const Value u = check_pass(text, S::cleanup_mems);
    CHECK(last(u) == V("(return (sized 32 7))"));
}
