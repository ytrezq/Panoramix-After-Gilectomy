// The free-memory floors (docs/alloc-floor.md part 1, simplify/floor.hpp):
// the transfer rules on the facts, then the forward memory pass using them,
// each pass checked by running the trace before and after in the trace
// machine on random worlds; and part 3: nothing assumed of mem[64].
#include <doctest/doctest.h>

#include <optional>
#include <string>

#include "algebra/compare.hpp"
#include "algebra/facts.hpp"
#include "algebra/ranges.hpp"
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

// calldata of random words (small ones often), storage from the slot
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

Value check_pass(const char* text, Value (*pass)(Value)) {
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

Value whole(Value t) { return S::simplify_trace(t); }

}  // namespace

TEST_CASE("floor: the transfer rules") {
    Fixture fx;
    alg::Facts f;
    // a write of the word gives it its floor: the value written
    f = S::floor_transfer(f, V("(setmem (range 64 32) (sized 32 128))"));
    CHECK(f.floor_of(64) == Value::small(128));
    // a write above it (at mem[64], which is >= 128): the floor stays
    alg::Facts g = S::floor_transfer(f, V("(setmem (range (mem (range 64 32)) 32) 7)"));
    CHECK(g.floor_of(64) == Value::small(128));
    // a write at a place the floor can't place: gone
    g = S::floor_transfer(f, V("(setmem (range (calldataload 4) 32) 7)"));
    CHECK(g.floor_of(64).nil());
    // over the word itself (a part of it): gone
    g = S::floor_transfer(f, V("(setmem (range 80 1) 7)"));
    CHECK(g.floor_of(64).nil());
    // an allocation from the word: the old floor plus the size
    g = S::floor_transfer(f, V("(setmem (range 64 32) (add 96 (mem (range 64 32))))"));
    CHECK(g.floor_of(64) == Value::small(224));
    // a value of the word that isn't an addition to it: nothing known
    g = S::floor_transfer(f, V("(setmem (range 64 32) (and 4095 (mem (range 64 32))))"));
    CHECK(g.floor_of(64).nil());
    // a floor reading a variable set again: what it leaves of it (64 + tmp1
    // >= 64, tmp1 a word of an address), or nothing
    alg::Facts h = S::floor_transfer(alg::Facts{}, V("(setmem (range 64 32) (add 64 tmp1))"));
    CHECK(!h.floor_of(64).nil());
    CHECK(S::floor_transfer(h, V("(setvar tmp1 3)")).floor_of(64) == Value::small(64));
    h = S::floor_transfer(alg::Facts{}, V("(setmem (range 64 32) (sized 32 tmp1))"));
    CHECK(S::floor_transfer(h, V("(setvar tmp1 3)")).floor_of(64).nil());
    // a store, a call: the word stays (no memory written)
    CHECK(S::floor_transfer(f, V("(store 256 0 3 7)")).floor_of(64) == Value::small(128));
}

TEST_CASE("floor: a floor that says nothing isn't kept") {
    Fixture fx;
    // 0: any word is at least that (and floored() would read the word as a
    // fresh atom, the conditions about it lost)
    CHECK(S::floor_transfer(alg::Facts{}, V("(setmem (range 64 32) (sized 32 0))")).floor_of(64).nil());
    CHECK(alg::Facts{}.with_floor(V("tmp1"), Value::small(0)).floor_of(V("tmp1")).nil());
    // 2^64: past every address of the memory model (a word of data)
    CHECK(S::floor_transfer(alg::Facts{}, V("(setmem (range 160 32) (sized 32 18446744073709551616))"))
              .floor_of(160)
              .nil());
    // what says something is kept
    CHECK(S::floor_transfer(alg::Facts{}, V("(setmem (range 64 32) (sized 32 128))")).floor_of(64) ==
          Value::small(128));
    CHECK(alg::Facts{}.with_floor(V("tmp1"), Value::small(32)).floor_of(V("tmp1")) == Value::small(32));
}

TEST_CASE("floor: what holds whatever the words are is decided before the floors") {
    Fixture fx;
    // tmp1 is 100 wherever it's read (a variable the ranges know); its floor
    // 50 reads it as 50 + d, d unbounded: tmp1 + 32 <= 200 holds, and
    // holds with the floor too
    const std::pair<Value, Value> pairs[] = {{V("tmp1"), Value::small(100)}};
    alg::set_variables(pairs, {});
    const alg::Facts f = alg::Facts{}.with_floor(V("tmp1"), Value::small(50));
    CHECK(mem::overlaps(V("(range tmp1 32)"), V("(range 200 32)"), &f) == Tri::False);
    alg::clear_variables();
}

TEST_CASE("floor: a pass makes no floor of a word its trace never reads nor gives a value") {
    Fixture fx;
    {
        // the word at 0 given a constant (a selector) and never read; the
        // word at 64 read; the word at 288 given a value that isn't a
        // constant (a variable set to it would get its floor)
        const S::FloorScope scope(
            V("{(setmem (range 0 32) (sized 32 7)) (setmem (range 288 32) (sized 32 (add 64 (calldataload 4)))) "
              "(return (mem (range 64 32)))}"));
        CHECK(S::floor_transfer(alg::Facts{}, V("(setmem (range 0 32) (sized 32 7))")).floor_of(0).nil());
        CHECK(S::floor_transfer(alg::Facts{}, V("(setmem (range 64 32) (sized 32 128))")).floor_of(64) ==
              Value::small(128));
        CHECK(!S::floor_transfer(alg::Facts{}, V("(setmem (range 288 32) (sized 32 (add 64 (calldataload 4))))"))
                   .floor_of(288)
                   .nil());
    }
    // outside a pass: every word's
    CHECK(S::floor_transfer(alg::Facts{}, V("(setmem (range 0 32) (sized 32 7))")).floor_of(0) == Value::small(7));
}

TEST_CASE("floor: the transfer's results, remembered per line, facts and scope, go with the scope and the variables") {
    Fixture fx;
    const Value line = V("(setmem (range 0 32) (sized 32 7))");
    // passes in turn whose traces read the word at 0 or don't: each its own
    // floors (a scope's id names its words exactly)
    const char* misses = "{(setmem (range 0 32) (sized 32 7)) (return (mem (range 64 32)))}";
    const char* reads = "{(return (mem (range 0 32)))}";
    for (int round = 0; round < 2; ++round) {
        {
            const S::FloorScope scope(V(misses));
            CHECK(S::floor_transfer(alg::Facts{}, line).floor_of(0).nil());
        }
        {
            const S::FloorScope scope(V(reads));
            CHECK(S::floor_transfer(alg::Facts{}, line).floor_of(0) == Value::small(7));
        }
        CHECK(S::floor_transfer(alg::Facts{}, line).floor_of(0) == Value::small(7));
    }
    // a write at tmp1, over the word or not as the variables say
    const alg::Facts f = S::floor_transfer(alg::Facts{}, V("(setmem (range 64 32) (sized 32 128))"));
    const Value w = V("(setmem (range tmp1 32) 7)");
    const std::pair<Value, Value> far[] = {{V("tmp1"), Value::small(200)}}, over[] = {{V("tmp1"), Value::small(80)}};
    alg::set_variables(far, {});
    CHECK(S::floor_transfer(f, w).floor_of(64) == Value::small(128));
    alg::set_variables(over, {});
    CHECK(S::floor_transfer(f, w).floor_of(64).nil());
    alg::set_variables(far, {});
    CHECK(S::floor_transfer(f, w).floor_of(64) == Value::small(128));
    alg::clear_variables();
    CHECK(S::floor_transfer(f, w).floor_of(64).nil());
}

TEST_CASE("floor: the conditions a line keeps, remembered per line and facts, go with the variables") {
    Fixture fx;
    // a condition reading mem[128..160), a write at tmp1: kept where the
    // write misses it
    const alg::Facts c = alg::Facts{}.with_cond(V("(lt (mem (range 128 32)) 5)")).with_floor(64, Value::small(128));
    const Value w = V("(setmem (range tmp1 32) 7)");
    const std::pair<Value, Value> far[] = {{V("tmp1"), Value::small(200)}}, over[] = {{V("tmp1"), Value::small(140)}};
    alg::set_variables(far, {});
    CHECK(S::kept_conditions(c, w) == c);
    alg::set_variables(over, {});
    CHECK(S::kept_conditions(c, w) == alg::Facts{}.with_floor(64, Value::small(128)));
    alg::set_variables(far, {});
    CHECK(S::kept_conditions(c, w) == c);
    alg::clear_variables();
    CHECK(S::kept_conditions(c, w) == alg::Facts{}.with_floor(64, Value::small(128)));
    // a line that writes nothing: all of them; one that writes what they
    // don't read: all of them too
    CHECK(S::kept_conditions(c, V("(return 1)")) == c);
    CHECK(S::kept_conditions(c, V("(store 256 0 3 7)")) == c);
}

TEST_CASE("floor: joins and loops") {
    Fixture fx;
    const alg::Facts before = S::floor_transfer(alg::Facts{}, V("(setmem (range 64 32) (add 100 tmp1))"));
    const alg::Facts t = S::floor_transfer(before, V("(setmem (range 64 32) (add 292 tmp1))"));
    const alg::Facts e = S::floor_transfer(before, V("(setmem (range 64 32) (add 320 tmp1))"));
    // the least of the branches' floors, proven at most both
    CHECK(S::floor_join(alg::Facts{}, before, t, e).floor_of(64) == V("(add 292 tmp1)"));
    CHECK(S::floor_join(alg::Facts{}, before, e, t).floor_of(64) == V("(add 292 tmp1)"));
    // a branch without a floor: none after
    CHECK(S::floor_join(alg::Facts{}, before, t, alg::Facts{}).floor_of(64).nil());
    // floors that can't be ordered: the one before, when it is below both;
    // else the least of the constants each is at least (tmp1 + 292 >= 292,
    // tmp2 + 300 >= 300: the word is at least 292 after the join)
    const alg::Facts e2 = S::floor_transfer(before, V("(setmem (range 64 32) (add 300 tmp2))"));
    CHECK(S::floor_join(alg::Facts{}, before, t, e2).floor_of(64) == Value::small(292));
    // (before's floor tmp1 + 100 is below t's, not provably below e2's)
    // the constants read the branches' floors: tmp1 >= 128 there
    const alg::Facts t3 = t.with_floor(V("tmp1"), Value::small(128));
    CHECK(S::floor_join(alg::Facts{}, before, t3, e2).floor_of(64) == Value::small(300));
    // a branch whose floor says nothing more than 0: none
    const alg::Facts e4 = S::floor_transfer(before, V("(setmem (range 64 32) (sized 32 tmp2))"));
    CHECK(S::floor_join(alg::Facts{}, before, t, e4).floor_of(64).nil());
    // a loop that writes where the floor places away from the word: kept;
    // one that may write anywhere: gone
    const alg::Facts f128 = S::floor_transfer(alg::Facts{}, V("(setmem (range 64 32) (sized 32 128))"));
    Value keeps = V(
        "(while (lt loop1 4) {(setmem (range (add (mem (range 64 32)) (mul 32 loop1)) 32) loop1) (continue loopid1 "
        "[(setvar loop1 (add 1 loop1))])} loopid1 [(setvar loop1 0)])");
    CHECK(S::floor_loop(f128, keeps).floor_of(64) == Value::small(128));
    Value anywhere = V(
        "(while (lt loop1 4) {(setmem (range (calldataload (mul 32 loop1)) 32) loop1) (continue loopid1 [(setvar "
        "loop1 (add 1 loop1))])} loopid1 [(setvar loop1 0)])");
    CHECK(S::floor_loop(f128, anywhere).floor_of(64).nil());
}

TEST_CASE("floor: a walk through branches doesn't use the facts their lines may make wrong") {
    Fixture fx;
    // tmp1 > 300 before the IF, the word >= 250; the then branch sets tmp1
    // to 0 and the word to tmp1 + 5 = 5, the else branch the word to 260:
    // after the IF, no floor above 5 holds on both paths - the condition
    // isn't true in the then branch any more (5: the least constant the two
    // branches' floors are at least, tmp1 + 5 and 260)
    alg::Facts f = alg::Facts{}.with_cond(V("(lt 300 tmp1)"));
    f = S::floor_transfer(f, V("(setmem (range 64 32) (sized 32 250))"));
    REQUIRE(f.floor_of(64) == Value::small(250));
    const alg::Facts after = S::floor_walk(
        f, V("(if (calldataload 4) {(setvar tmp1 0) (setmem (range 64 32) (add 5 tmp1))} {(setmem (range 64 32) "
             "(sized 32 260))})"));
    CHECK(after.floor_of(64) == Value::small(5));
    // the facts other than floors come back as they were given (the caller
    // forgets what the IF changes)
    CHECK(after.without_floors() == f.without_floors());
}

TEST_CASE("floor: the comparisons of positions read the word as its floor plus d") {
    Fixture fx;
    const alg::Facts f = alg::Facts{}.with_floor(64, V("(add 292 (and 65535 (calldataload 4)))"));
    // mem[64] >= x + 292 > x + 260
    CHECK(alg::lt(V("(add 260 (and 65535 (calldataload 4)))"), V("(mem (range 64 32))"), alg::Top::Memory, &f) ==
          Tri::True);
    // nothing about words that aren't positions (Top::Word)
    CHECK(alg::lt(V("(add 260 (and 65535 (calldataload 4)))"), V("(mem (range 64 32))"), alg::Top::Word, &f) ==
          Tri::None);
    // nor without the floor
    CHECK(alg::lt(V("(add 260 (and 65535 (calldataload 4)))"), V("(mem (range 64 32))"), alg::Top::Memory, nullptr) ==
          Tri::None);
}

TEST_CASE("floor: forwarding past a write at the free word, through a join") {
    Fixture fx;
    // (OpenZeppelin's TokenTimelock shape: the word set to different values in
    // two branches, then a write where it points; the piece below survives)
    Value u = check_pass(
        "{(setvar tmp1 (and 65535 (calldataload 4))) (setmem (range (add 228 tmp1) 32) 7) "
        "(if (calldataload 36) {(setmem (range 64 32) (add 292 tmp1))} {(setmem (range 64 32) (add 320 tmp1))}) "
        "(setmem (range (mem (range 64 32)) 32) 9) (return (mem (range (add 228 tmp1) 32)))}",
        S::cleanup_mems);
    CHECK(!has_op(last(u), Op::MEM));
    // the word lowered in a branch below the piece: the read stays a read
    u = check_pass(
        "{(setvar tmp1 (and 65535 (calldataload 4))) (setmem (range (add 228 tmp1) 32) 7) "
        "(if (calldataload 36) {(setmem (range 64 32) (add 292 tmp1))} {(setmem (range 64 32) (add 100 tmp1))}) "
        "(setmem (range (mem (range 64 32)) 32) 9) (return (mem (range (add 228 tmp1) 32)))}",
        S::cleanup_mems);
    CHECK(has_op(last(u), Op::MEM));
    // a write at an unknown place between: nothing known of the word after
    u = check_pass(
        "{(setvar tmp1 (and 65535 (calldataload 4))) (setmem (range (add 228 tmp1) 32) 7) "
        "(setmem (range 64 32) (add 292 tmp1)) (setmem (range (calldataload 68) 32) 1) "
        "(setmem (range (mem (range 64 32)) 32) 9) (return (mem (range (add 228 tmp1) 32)))}",
        S::cleanup_mems);
    CHECK(has_op(last(u), Op::MEM));
}

TEST_CASE("floor: nothing assumed of mem[64] (part 3)") {
    Fixture fx;
    // the word set below 0x60: compared as the machine runs it
    Value u = check_pass(
        "{(setmem (range 64 32) (and 255 (calldataload 4))) (if (lt (mem (range 64 32)) 96) {(return (sized 32 1))} "
        "{(return (sized 32 2))})}",
        whole);
    CHECK(has_op(u, Op::IF));
    // never written: the word is what the memory holds (zeroes at a call's start)
    check_pass("{(if (lt (mem (range 64 32)) 96) {(return (sized 32 1))} {(return (sized 32 2))})}", whole);
}

// ---- the floors of variables, and the walks that read them (the decisions the
// old range mem[64] >= 0x60 made: cleanup_vars, the memory pass both ways,
// cleanup_conds) ------------------------------------------------------------------

namespace {

usize count_op(Value v, Op op) {
    if (!(v.is_expr() || v.is_list())) return 0;
    usize n = v.is_expr() && v.op() == op ? 1 : 0;
    for (Value a : v.args()) n += count_op(a, op);
    return n;
}

// the variables set to the free memory pointer word in v
usize count_setvars_of_word(Value v) {
    if (v.is(Op::SETVAR, 2) && v[1].is(Op::MEM, 1) && v[1][0] == V("(range 64 32)")) return 1;
    if (!(v.is_expr() || v.is_list())) return 0;
    usize n = 0;
    for (Value a : v.args()) n += count_setvars_of_word(a);
    return n;
}

bool reads_name(Value v, Value name) {
    if (v == name) return true;
    if (!(v.is_expr() || v.is_list())) return false;
    for (Value a : v.args())
        if (reads_name(a, name)) return true;
    return false;
}

}  // namespace

TEST_CASE("floor: a variable set to a floored word has the word's floor") {
    Fixture fx;
    const Value x = V("tmp1"), y = V("tmp2");
    alg::Facts f = S::floor_transfer(alg::Facts{}, V("(setmem (range 64 32) (sized 32 128))"));
    // the pointer taken before the word moves on: at least the floor
    alg::Facts g = S::floor_transfer(f, V("(setvar tmp1 (mem (range 64 32)))"));
    CHECK(g.floor_of(x) == Value::small(128));
    // (r12) and the word at least the variable: moved on, past what is there;
    // the variable set again, the number it was at least
    CHECK(g.floor_of(u64(64)) == x);
    CHECK(S::floor_transfer(g, V("(setmem (range 64 32) (sized 32 (add 96 (mem (range 64 32)))))")).floor_of(u64(64)) == V("(add 96 tmp1)"));
    CHECK(S::floor_transfer(g, V("(setvar tmp1 (calldataload 4))")).floor_of(u64(64)) == Value::small(128));
    // what it adds, added (r12: to the word as it is, as long as no line moves
    // it: past_pointer)
    const alg::Facts moved = S::floor_transfer(f, V("(setvar tmp1 (add 32 (mem (range 64 32))))"));
    CHECK(moved.floor_of(x) == V("(add 32 (mem (range 64 32)))"));
    CHECK(S::floor_transfer(moved, V("(setmem (range 64 32) (calldataload 4))")).floor_of(x) == Value::small(160));
    // from another variable that has a floor: that variable plus it, the order of
    // the two kept (r12) - at least the constant all the same
    const alg::Facts past = S::floor_transfer(g, V("(setvar tmp2 (add 64 tmp1))"));
    CHECK(past.floor_of(y) == V("(add 64 tmp1)"));
    CHECK(alg::le(Value::small(192), y, alg::Top::Memory, &past) == Tri::True);
    CHECK(alg::lt(V("(add 32 tmp1)"), y, alg::Top::Memory, &past) == Tri::True);
    // a multiple of the word: that multiple of its floor (round 4); not a
    // sum of the word (a mask of it): itself, past a constant (r12)
    CHECK(S::floor_transfer(f, V("(setvar tmp1 (mul 2 (mem (range 64 32))))")).floor_of(x) == Value::small(256));
    CHECK(S::floor_transfer(f, V("(setvar tmp1 (mask_shl 251 5 0 (mem (range 64 32))))")).floor_of(x) == V("(mask_shl 251 5 0 (mem (range 64 32)))"));
    // the value the word's floor is (as the forward pass resolves the read)
    CHECK(S::floor_transfer(f, V("(setvar tmp1 128)")).floor_of(x) == Value::small(128));
    // set again: gone (and the floors reading it keep what's left of them,
    // the variable read as its floor before the line - round 5)
    alg::Facts h = S::floor_transfer(g, V("(setmem (range 64 32) (add 64 tmp1))"));
    REQUIRE(h.floor_of(64) == V("(add 64 tmp1)"));
    h = S::floor_transfer(h, V("(setvar tmp1 (and 127 (calldataload 4)))"));
    CHECK(h.floor_of(x).nil());
    CHECK(h.floor_of(64) == Value::small(192));
    // the word moved on: the variable keeps its floor, the word gets its own
    alg::Facts k = S::floor_transfer(g, V("(setmem (range 64 32) (add 96 (mem (range 64 32))))"));
    CHECK(k.floor_of(x) == Value::small(128));
    // (r12: past the variable that read it)
    CHECK(k.floor_of(64) == V("(add 96 tmp1)"));
    CHECK(alg::le(V("224"), V("(mem (range 64 32))"), alg::Top::Memory, &k) == Tri::True);
    // a position made of it is decided with it: tmp1 + 32 >= 160 > 96
    CHECK(alg::lt(V("96"), V("(add 32 tmp1)"), alg::Top::Memory, &k) == Tri::True);
    CHECK(alg::lt(V("96"), V("(add 32 tmp1)"), alg::Top::Memory, nullptr) == Tri::None);
}

TEST_CASE("floor: a write that moves a word another floor places: decided without that floor") {
    Fixture fx;
    // the words at 64 and 96 floored at 128 and 200; an IF that sets the
    // word at 96 to 64 and then writes where it points - over the word at
    // 64: neither floor holds after it (the second write isn't decided with
    // the floor of 96 it changed)
    alg::Facts f = S::floor_transfer(alg::Facts{}, V("(setmem (range 64 32) (sized 32 128))"));
    f = S::floor_transfer(f, V("(setmem (range 96 32) (sized 32 200))"));
    const alg::Facts g = S::floor_transfer(
        f, V("(if (calldataload 4) {(setmem (range 96 32) (sized 32 64)) (setmem (range (mem (range 96 32)) 32) 7)} "
             "{})"));
    CHECK(g.floor_of(96).nil());
    CHECK(g.floor_of(64).nil());
    CHECK(S::floors_through(f, V("(if (calldataload 4) {(setmem (range 96 32) (sized 32 64)) (setmem (range (mem "
                                 "(range 96 32)) 32) 7)} {})"))
              .floor_of(64)
              .nil());
}

TEST_CASE("floor: cleanup_vars keeps the pointer past a write the floors place above the word") {
    Fixture fx;
    // solidity's `return x`: p = mload(0x40); mstore(p, x); return(mload(0x40),
    // p + 32 - mload(0x40)) - after a join that leaves the word unknown but
    // at least 128: the write at p misses the word, p is still mem[64]
    Value u = check_pass(
        "{(setmem (range 64 32) (sized 32 128)) "
        "(if (calldataload 4) {(setmem (range 64 32) (add 128 (and 65504 (calldataload 36))))} {}) "
        "(setvar tmp3 (mem (range 64 32))) (setmem (range tmp3 32) (sized 32 (calldataload 68))) "
        "(setvar tmp4 (mem (range 64 32))) (return (mem (range tmp4 (add 32 tmp3 (mul -1 tmp4)))))}",
        S::cleanup_vars);
    CHECK(!reads_name(last(u), V("tmp3")));
    // (p + 32 - mload(0x40): 32 once simplify_exps folds it)
    CHECK(last(S::simplify_exps(u)) == V("(return (mem (range (mem (range 64 32)) 32)))"));
    // the word lowered in a branch to where the write lands on it: kept
    u = check_pass(
        "{(setmem (range 64 32) (sized 32 128)) "
        "(if (calldataload 4) {(setmem (range 64 32) (sized 32 64))} {}) "
        "(setvar tmp3 (mem (range 64 32))) (setmem (range tmp3 32) (sized 32 (calldataload 68))) "
        "(setvar tmp4 (mem (range 64 32))) (return (mem (range tmp4 (add 32 tmp3 (mul -1 tmp4)))))}",
        S::cleanup_vars);
    CHECK(reads_name(last(u), V("tmp3")));
}

TEST_CASE("floor: the forward memory pass places a write at a pointer taken from the word") {
    Fixture fx;
    // p = mload(0x40); mstore(0x40, p + 64); mstore(p, a); mstore(p + 32, b):
    // the writes at p are at least the word's floor when p was taken, above
    // the word: the word's value stays known
    Value u = check_pass(
        "{(setmem (range 64 32) (add 1504 (and 65504 (calldataload 4)))) (setvar tmp12 (mem (range 64 32))) "
        "(setmem (range 64 32) (add 64 tmp12)) (setmem (range tmp12 32) (sized 32 (calldataload 36))) "
        "(setmem (range (add 32 tmp12) 32) (sized 32 (calldataload 68))) (return (mem (range 64 32)))}",
        S::cleanup_mems);
    CHECK(!has_op(last(u), Op::MEM));
    // the pointer set again below the word: the read stays
    u = check_pass(
        "{(setmem (range 64 32) (add 1504 (and 65504 (calldataload 4)))) (setvar tmp12 (mem (range 64 32))) "
        "(setvar tmp12 (and 127 (calldataload 100))) (setmem (range 64 32) (add 64 (and 65504 (calldataload 4)))) "
        "(setmem (range tmp12 32) (sized 32 (calldataload 36))) (return (mem (range 64 32)))}",
        S::cleanup_mems);
    CHECK(has_op(last(u), Op::MEM));
}

TEST_CASE("floor: the forward memory pass finds a write at the word's value by the variable that read it") {
    Fixture fx;
    // p = mload(0x40); mstore(mload(0x40), selector); a read at p: nothing
    // places the word (the write may overwrite it), but the write is where
    // p is - p read the word before it: the read at p is the selector
    Value u = check_pass(
        "{(setvar tmp1 (mem (range 64 32))) "
        "(setmem (range (mem (range 64 32)) 32) "
        "(sized 32 0xb60d428800000000000000000000000000000000000000000000000000000000)) "
        "(return (mem (range tmp1 4)))}",
        S::cleanup_mems);
    CHECK(!has_op(last(u), Op::MEM));
    // p set again between: the read stays
    u = check_pass(
        "{(setvar tmp1 (mem (range 64 32))) (setmem (range (mem (range 64 32)) 32) (sized 32 7)) "
        "(setvar tmp1 (and 255 (calldataload 4))) (return (mem (range tmp1 4)))}",
        S::cleanup_mems);
    CHECK(has_op(last(u), Op::MEM));
    // the word written between p's read and the write where it points: the
    // write isn't at p
    u = check_pass(
        "{(setvar tmp1 (mem (range 64 32))) (setmem (range 64 32) (sized 32 (and 255 (calldataload 4)))) "
        "(setmem (range (mem (range 64 32)) 32) (sized 32 7)) (return (mem (range tmp1 32)))}",
        S::cleanup_mems);
    CHECK(has_op(last(u), Op::MEM));
    // after a join the word is unknown but at least 160: p = mload(0x40);
    // mstore(mload(0x40), 68); mstore(0x40, mload(0x40) + 100): the piece
    // where the word pointed stays as at p, the word is p + 100
    u = check_pass(
        "{(if (calldataload 4) {(setmem (range 64 32) (sized 32 160))} {(setmem (range 64 32) (sized 32 192))}) "
        "(setvar tmp1 (mem (range 64 32))) (setmem (range (mem (range 64 32)) 32) (sized 32 68)) "
        "(setmem (range 64 32) (add 100 (mem (range 64 32)))) "
        "(return (data (mem (range tmp1 32)) (mem (range 64 32))))}",
        S::cleanup_mems);
    CHECK(!has_op(last(u), Op::MEM));
    // the word lowered in a branch to where the write lands on it: the read
    // stays
    u = check_pass(
        "{(if (calldataload 4) {(setmem (range 64 32) (sized 32 160))} {(setmem (range 64 32) (sized 32 64))}) "
        "(setvar tmp1 (mem (range 64 32))) (setmem (range (mem (range 64 32)) 32) (sized 32 68)) "
        "(setmem (range 64 32) (add 100 (mem (range 64 32)))) "
        "(return (data (mem (range tmp1 32)) (mem (range 64 32))))}",
        S::cleanup_mems);
    CHECK(has_op(last(u), Op::MEM));
}

namespace {

// the first line of op in a trace, its nested lists searched (NIL: none)
Value find_line(Value v, Op op) {
    if (!(v.is_expr() || v.is_list())) return Value();
    if (v.is_expr() && v.op() == op) return v;
    for (Value a : v.args())
        if (Value r = find_line(a, op); !r.nil()) return r;
    return Value();
}

}  // namespace

TEST_CASE("floor: a call whose data is built where the word points keeps its function and arguments") {
    Fixture fx;
    // after a join the word is unknown (at least 160): p = mload(0x40);
    // mstore(mload(0x40), selector); mstore(p + 4, x); call(..., p, 36) -
    // the selector and the argument are read back where they were written
    Value u = check_pass(
        "{(setmem (range 64 32) (sized 32 128)) "
        "(if (calldataload 4) {(setmem (range 64 32) (add 160 (and 4064 (calldataload 36))))} "
        "{(setmem (range 64 32) (add 192 (and 4064 (calldataload 68))))}) "
        "(setvar tmp1 (mem (range 64 32))) "
        "(setmem (range (mem (range 64 32)) 32) "
        "(sized 32 0xa9059cbb00000000000000000000000000000000000000000000000000000000)) "
        "(setmem (range (add 4 tmp1) 32) (sized 32 (calldataload 100))) "
        "(call 1 gas 0xdead 0 (mem (range tmp1 4)) (mem (range (add 4 tmp1) 32))) (stop)}",
        whole);
    const Value call = find_line(u, Op::CALL);
    REQUIRE(!call.nil());
    CHECK(!has_op(call, Op::MEM));
}

TEST_CASE("floor: a copy from a buffer allocated where the word points is no loop") {
    Fixture fx;
    // a string of 64 bytes allocated at p = mload(0x40) (its length written
    // where the word points, then the word moved past it), copied word by
    // word to the next allocation: the length is known, the loop a copy
    Value u = check_pass(
        "{(setmem (range 64 32) (sized 32 128)) "
        "(if (calldataload 4) {(setmem (range 64 32) (add 160 (and 4064 (calldataload 36))))} {}) "
        "(setvar tmp1 (mem (range 64 32))) (setmem (range (mem (range 64 32)) 32) (sized 32 64)) "
        "(setmem (range 64 32) (add 96 (mem (range 64 32)))) "
        "(setmem (range (add 32 tmp1) 32) (sized 32 (calldataload 100))) "
        "(setmem (range (add 64 tmp1) 32) (sized 32 (calldataload 132))) "
        "(setvar tmp2 (mem (range 64 32))) "
        "(while (lt loop1 (mem (range tmp1 32))) "
        "{(setmem (range (add loop1 tmp2) 32) (mem (range (add 32 loop1 tmp1) 32))) "
        "(continue loopid1 [(setvar loop1 (add 32 loop1))])} "
        "loopid1 [(setvar loop1 0)]) "
        "(return (mem (range tmp2 64)))}",
        whole);
    CHECK(!has_op(u, Op::WHILE));
}

TEST_CASE("floor: the backward memory pass drops what the floors place apart from every read") {
    Fixture fx;
    // after a join the word is a variable at least 128 (r12): the return
    // reads what was written at it, and 32 bytes past; the writes at it, of
    // the word itself and of the scratch word at 0 are read by nothing
    Value u = check_pass(
        "{(setmem (range 64 32) (sized 32 128)) "
        "(if (calldataload 4) {(setmem (range 64 32) (add 160 (and 65504 (calldataload 36))))} {}) "
        "(setmem (range 0 32) (sized 32 (calldataload 68))) (setmem (range (mem (range 64 32)) 32) (sized 32 5)) "
        "(return (mem (range (mem (range 64 32)) 64)))}",
        S::cleanup_mems);
    CHECK(count_op(u, Op::SETMEM) == 0);
    // the word lowered to 0 in a branch: the scratch write may be what's read
    u = check_pass(
        "{(setmem (range 64 32) (sized 32 128)) "
        "(if (calldataload 4) {(setmem (range 64 32) (sized 32 0))} {}) "
        "(setmem (range 0 32) (sized 32 (calldataload 68))) (setmem (range (mem (range 64 32)) 32) (sized 32 5)) "
        "(return (mem (range (mem (range 64 32)) 64)))}",
        S::cleanup_mems);
    CHECK(count_op(u, Op::SETMEM) == 4);
}

TEST_CASE("floor: an allocation whose size reads the word keeps the floor where the sum isn't below the word") {
    Fixture fx;
    // solc's allocation of a buffer it filled: mem[64] = p + floor32(end -
    // p + 31) after `if p + .. > 2^64 - 1 or p + .. < p: revert` - the new
    // value is at least the word's, so at least its floor (uniswap's test
    // contracts: the loop's floor of mem[64], the reads of it after a write
    // at p placed apart from the word)
    const char* v = "(add (mask_shl 251 5 0 (add 31 tmp17 (mul -1 (mem (range 64 32))))) (mem (range 64 32)))";
    const Value line = V((std::string("(setmem (range 64 32) (sized 32 ") + v + "))").c_str());
    const Value cond = V((std::string("(or (gt ") + v + " 18446744073709551615) (lt " + v + " (mem (range 64 32))))").c_str());
    const alg::Facts f = alg::Facts().with_floor(u64(64), V("128"));
    CHECK(S::floor_transfer(f.with(cond, false), line).floor_of(u64(64)) == V("128"));
    // without the check the sum may wrap below the word: no floor
    CHECK(S::floor_transfer(f, line).floor_of(u64(64)).nil());
    // the loop: its head keeps the word's floor, and the write at the
    // pointer taken from the word leaves the word as it was - the word is a
    // variable of the loop (r12), no read of it left in the body
    const std::string a = "(add (mask_shl 251 5 0 (add 31 tmp17 (mul -1 (mem (range 64 32))))) (mem (range 64 32)))";
    const std::string loop =
        "{(setmem (range 64 32) (sized 32 128)) (while (lt loop1 (calldataload 4)) {(setvar tmp9 (mem (range 64 32))) "
        "(setmem (range tmp9 32) (sized 32 loop1)) "
        "(if (calldataload 68) {(setvar tmp17 (add 32 (mem (range 64 32))))} {(setvar tmp17 (add 64 (mem (range 64 32))))}) "
        "(if (or (gt " + a + " 18446744073709551615) (lt " + a + " (mem (range 64 32)))) {(revert None)} "
        "{(setmem (range 64 32) (sized 32 " + a + ")) (continue loopid1 [(setvar loop1 (add 1 loop1))])})} "
        "loopid1 [(setvar loop1 0)]) (return (mem (range 128 32)))}";
    const Value t = V(loop.c_str());
    const Value u = whole(t);
    INFO(dump_trace(u));
    CHECK(same_runs(t, u));
    Value w;
    for (Value l : u.args())
        if (l.is(Op::WHILE)) w = l;
    REQUIRE(!w.nil());
    CHECK(count_setvars_of_word(w[1]) == 0);
    CHECK(count_op(w[1], Op::MEM) == 0);
}

TEST_CASE("floor: the backward memory pass asks for the floors of each place a shared list is at") {
    Fixture fx;
    // one list (hash-consed) at two places: after a join that keeps the
    // word at least 128, and after one where it may be 0. Its write at the
    // word's value is read by nothing where the word is at least 128 (the
    // return reads the word and 32 bytes past where it points): dropped
    // there - the floors of the other place, where the write may move the
    // word, don't hold there (the floors both places had: none)
    const std::string block =
        "{(setmem (range (mem (range 64 32)) 32) (sized 32 5)) "
        "(return (data (sized 32 5) (mem (range (add 32 (mem (range 64 32))) 32))))}";
    const std::string text =
        "{(setmem (range 64 32) (sized 32 128)) (if (calldataload 100) "
        "{(if (calldataload 4) {(setmem (range 64 32) (add 160 (and 65504 (calldataload 36))))} {}) "
        "(if (calldataload 132) " + block + " {(stop)})} "
        "{(if (calldataload 4) {(setmem (range 64 32) (sized 32 0))} {}) "
        "(if (calldataload 132) " + block + " {(stop)})})}";
    Value u = check_pass(text.c_str(), S::cleanup_mems);
    REQUIRE(u.is_list());
    const Value outer = last(u);
    REQUIRE(outer.is(Op::IF));
    // the place the floors keep apart: the write is gone, and with it the
    // join's own (the word a variable past it: r12); the other keeps it
    CHECK(count_op(outer[1], Op::SETMEM) == 0);
    CHECK(count_op(outer[2], Op::SETMEM) == 2);
}

TEST_CASE("floor: cleanup_conds keeps a condition across a write the floors place apart") {
    Fixture fx;
    // the pointer p >= 128 (taken from the word): a write at 0 doesn't change
    // mem[p], the inner check is the outer one
    Value u = check_pass(
        "{(setmem (range 64 32) (sized 32 128)) (setvar tmp1 (mem (range 64 32))) "
        "(setmem (range tmp1 32) (sized 32 (and 15 (calldataload 4)))) "
        "(if (lt (mem (range tmp1 32)) 10) {(setmem (range 0 32) (sized 32 1)) "
        "(if (lt (mem (range tmp1 32)) 10) {(return (sized 32 1))} {(return (sized 32 2))})} "
        "{(return (sized 32 3))})}",
        S::cleanup_conds);
    CHECK(count_op(u, Op::IF) == 1);
    // the pointer from a word that may be anything: both checks stay
    u = check_pass(
        "{(setvar tmp1 (mem (range 64 32))) (setmem (range tmp1 32) (sized 32 (and 15 (calldataload 4)))) "
        "(if (lt (mem (range tmp1 32)) 10) {(setmem (range 0 32) (sized 32 1)) "
        "(if (lt (mem (range tmp1 32)) 10) {(return (sized 32 1))} {(return (sized 32 2))})} "
        "{(return (sized 32 3))})}",
        S::cleanup_conds);
    CHECK(count_op(u, Op::IF) == 2);
}

TEST_CASE("floor: a loop's iterations that revert don't change what's known at its head") {
    Fixture fx;
    // a check in a loop whose failing branch copies data of any length to
    // memory before reverting with it: that iteration reverts, so the words
    // known before the loop are known at its head and after it
    Value u = check_pass(
        "{(setmem (range 64 32) (sized 32 224)) (setmem (range 128 32) (sized 32 42)) "
        "(while (lt loop1 (and 7 (calldataload 4))) "
        "{(if (lt (calldataload (add 36 (mul 32 loop1))) 1000) "
        "{(setmem (range 0 32) (sized 32 loop1)) (continue loopid1 [(setvar loop1 (add 1 loop1))])} "
        "{(setmem (range 0 (and 255 (calldataload 100))) (calldata_bytes 0 (and 255 (calldataload 100)))) "
        "(revert (mem (range 0 (and 255 (calldataload 100)))))})} "
        "loopid1 [(setvar loop1 0)]) "
        "(return (mem (range 128 32)))}",
        S::cleanup_mems);
    CHECK(!has_op(last(u), Op::MEM));
    // the message written where the word points (an Error(string) at
    // mload(0x40)) - above the word at 128 anyway
    u = check_pass(
        "{(setmem (range 64 32) (sized 32 224)) (setmem (range 128 32) (sized 32 42)) "
        "(while (lt loop1 (and 7 (calldataload 4))) "
        "{(if (lt (calldataload (add 36 (mul 32 loop1))) 1000) "
        "{(setmem (range 0 32) (sized 32 loop1)) (continue loopid1 [(setvar loop1 (add 1 loop1))])} "
        "{(setvar tmp44 (mem (range 64 32))) (setmem (range tmp44 32) (sized 32 0x08c379a0)) "
        "(setmem (range (add 4 tmp44) 32) (sized 32 32)) (revert (mem (range tmp44 36)))})} "
        "loopid1 [(setvar loop1 0)]) "
        "(return (mem (range 128 32)))}",
        S::cleanup_mems);
    CHECK(!has_op(last(u), Op::MEM));
    // the same write on the path that goes on: the word at 128 may be what it hits
    u = check_pass(
        "{(setmem (range 64 32) (sized 32 224)) (setmem (range 128 32) (sized 32 42)) "
        "(while (lt loop1 (and 7 (calldataload 4))) "
        "{(setvar tmp44 (and 255 (calldataload (add 36 (mul 32 loop1))))) (setmem (range tmp44 32) (sized 32 1)) "
        "(continue loopid1 [(setvar loop1 (add 1 loop1))])} "
        "loopid1 [(setvar loop1 0)]) "
        "(return (mem (range 128 32)))}",
        S::cleanup_mems);
    CHECK(has_op(last(u), Op::MEM));
}

TEST_CASE("floor: a loop writing where the word points leaves the words it misses known") {
    Fixture fx;
    // the loop writes at mem[64] + 32 i: what that range reads (the word)
    // isn't changed by the loop - the floors place every write above it -,
    // so the range doesn't go anywhere, and the word at 128 stays
    Value u = check_pass(
        "{(setmem (range 64 32) (sized 32 256)) (setmem (range 128 32) (sized 32 42)) "
        "(while (lt loop1 (and 7 (calldataload 4))) "
        "{(setmem (range (add (mem (range 64 32)) (mul 32 loop1)) 32) (sized 32 loop1)) "
        "(continue loopid1 [(setvar loop1 (add 1 loop1))])} "
        "loopid1 [(setvar loop1 0)]) "
        "(return (mem (range 128 32)))}",
        S::cleanup_mems);
    CHECK(!has_op(last(u), Op::MEM));
    // the word low enough for the writes to reach the word at 128: the read stays
    u = check_pass(
        "{(setmem (range 64 32) (sized 32 96)) (setmem (range 128 32) (sized 32 42)) "
        "(while (lt loop1 (and 7 (calldataload 4))) "
        "{(setmem (range (add (mem (range 64 32)) (mul 32 loop1)) 32) (sized 32 loop1)) "
        "(continue loopid1 [(setvar loop1 (add 1 loop1))])} "
        "loopid1 [(setvar loop1 0)]) "
        "(return (mem (range 128 32)))}",
        S::cleanup_mems);
    CHECK(has_op(last(u), Op::MEM));
}

TEST_CASE("floor: a loop variable that never goes down is at least its start") {
    Fixture fx;
    // loop2 starts at 160 and steps up by 32 to 1024 (not a constant step:
    // no hull of its writes): every write at loop2 is above the word at 64
    Value u = check_pass(
        "{(setmem (range 64 32) (sized 32 128)) "
        "(while (lt loop1 (and 7 (calldataload 4))) "
        "{(setmem (range loop2 32) (sized 32 loop1)) "
        "(continue loopid1 [(setvar loop1 (add 1 loop1)) "
        "(setvar loop2 (add 32 loop2 (and 992 (calldataload (add 36 (mul 32 loop1))))))])} "
        "loopid1 [(setvar loop1 0) (setvar loop2 160)]) "
        "(return (mem (range 64 32)))}",
        S::cleanup_mems);
    CHECK(!has_op(last(u), Op::MEM));
    // a step that may go down (a word of calldata, 2^256 - 32 wraps it to
    // loop2 - 32): the read stays
    u = check_pass(
        "{(setmem (range 64 32) (sized 32 128)) "
        "(while (lt loop1 (and 7 (calldataload 4))) "
        "{(setmem (range loop2 32) (sized 32 loop1)) "
        "(continue loopid1 [(setvar loop1 (add 1 loop1)) "
        "(setvar loop2 (add loop2 (calldataload (add 36 (mul 32 loop1)))))])} "
        "loopid1 [(setvar loop1 0) (setvar loop2 160)]) "
        "(return (mem (range 64 32)))}",
        S::cleanup_mems);
    CHECK(has_op(last(u), Op::MEM));
}

TEST_CASE("floor: a loop that allocates (the word only grows) keeps the word's floor") {
    Fixture fx;
    // abi.decode of an array of bytes: mstore(0x40, add(mload(0x40), s)) in
    // each iteration - the word never goes down, its floor holds after the
    // loop: the pointer taken then is above the scratch word at 0
    Value u = check_pass(
        "{(setmem (range 64 32) (sized 32 128)) "
        "(while (lt loop1 (and 7 (calldataload 4))) "
        "{(setmem (range 64 32) (add 64 (mem (range 64 32)))) (continue loopid1 [(setvar loop1 (add 1 loop1))])} "
        "loopid1 [(setvar loop1 0)]) "
        "(setvar tmp28 (mem (range 64 32))) (setmem (range tmp28 32) (sized 32 (calldataload 36))) "
        "(setmem (range 0 32) (sized 32 7)) (return (mem (range tmp28 32)))}",
        S::cleanup_mems);
    CHECK(!has_op(last(u), Op::MEM));
    // the allocation by a length of calldata the iteration checked first
    // (abi.decode's `require len <= 2^64 - 1`): it never goes down either
    u = check_pass(
        "{(setmem (range 64 32) (sized 32 128)) "
        "(while (lt loop1 (and 7 (calldataload 4))) "
        "{(if (gt (calldataload (add 36 (mul 32 loop1))) 65535) {(revert None)} {}) "
        "(setmem (range 64 32) (add 32 (mem (range 64 32)) (calldataload (add 36 (mul 32 loop1))))) "
        "(continue loopid1 [(setvar loop1 (add 1 loop1))])} "
        "loopid1 [(setvar loop1 0)]) "
        "(setvar tmp28 (mem (range 64 32))) (setmem (range tmp28 32) (sized 32 (calldataload 36))) "
        "(setmem (range 0 32) (sized 32 7)) (return (mem (range tmp28 32)))}",
        S::cleanup_mems);
    CHECK(!has_op(last(u), Op::MEM));
    // a loop that may lower the word (to a word of calldata): the read stays
    u = check_pass(
        "{(setmem (range 64 32) (sized 32 128)) "
        "(while (lt loop1 (and 7 (calldataload 4))) "
        "{(setmem (range 64 32) (and 255 (calldataload (add 68 (mul 32 loop1))))) "
        "(continue loopid1 [(setvar loop1 (add 1 loop1))])} "
        "loopid1 [(setvar loop1 0)]) "
        "(setvar tmp28 (mem (range 64 32))) (setmem (range tmp28 32) (sized 32 (calldataload 36))) "
        "(setmem (range 0 32) (sized 32 7)) (return (mem (range tmp28 32)))}",
        S::cleanup_mems);
    CHECK(has_op(last(u), Op::MEM));
}

TEST_CASE("floor: a join of floors no one of which is below the other keeps a constant below both") {
    Fixture fx;
    // two branches setting the word from two lengths: neither floor is
    // proven below the other, but both are at least 160 - above the piece
    // at 96, which a write where the word points then can't touch
    Value u = check_pass(
        "{(setmem (range 96 32) (sized 32 7)) "
        "(if (calldataload 4) {(setmem (range 64 32) (add 224 (and 4064 (calldataload 36))))} "
        "{(setmem (range 64 32) (add 160 (and 4064 (calldataload 68))))}) "
        "(setmem (range (mem (range 64 32)) 32) (sized 32 9)) (return (mem (range 96 32)))}",
        S::cleanup_mems);
    CHECK(!has_op(last(u), Op::MEM));
    // a branch that may lower the word onto the piece: the read stays
    u = check_pass(
        "{(setmem (range 96 32) (sized 32 7)) "
        "(if (calldataload 4) {(setmem (range 64 32) (add 224 (and 4064 (calldataload 36))))} "
        "{(setmem (range 64 32) (add 64 (and 4064 (calldataload 68))))}) "
        "(setmem (range (mem (range 64 32)) 32) (sized 32 9)) (return (mem (range 96 32)))}",
        S::cleanup_mems);
    CHECK(has_op(last(u), Op::MEM));
}

TEST_CASE("floor: a loop allocating from a pointer it took from the word keeps the word's floor") {
    Fixture fx;
    // p = mload(0x40); mstore(p, i); mstore(0x40, p + 64) in each iteration
    // (via-IR's allocations: the new value is the pointer plus the size, not
    // the word plus it): the word is at least 512 at every head, the writes
    // at p miss the word at 288
    Value u = check_pass(
        "{(setmem (range 64 32) (sized 32 512)) (setmem (range 288 32) (sized 32 5)) "
        "(while (lt loop1 (and 7 (calldataload 4))) "
        "{(setvar tmp1 (mem (range 64 32))) (setmem (range tmp1 32) (sized 32 loop1)) "
        "(setmem (range 64 32) (add 64 tmp1)) (continue loopid1 [(setvar loop1 (add 1 loop1))])} "
        "loopid1 [(setvar loop1 0)]) "
        "(return (mem (range 288 32)))}",
        S::cleanup_mems);
    CHECK(!has_op(last(u), Op::MEM));
    // the pointer lowered in the loop (onto the word at 288 at the second
    // iteration): the read stays
    u = check_pass(
        "{(setmem (range 64 32) (sized 32 512)) (setmem (range 288 32) (sized 32 5)) "
        "(while (lt loop1 (and 7 (calldataload 4))) "
        "{(setvar tmp1 (mem (range 64 32))) (setmem (range tmp1 32) (sized 32 loop1)) "
        "(setmem (range 64 32) (add -224 tmp1)) (continue loopid1 [(setvar loop1 (add 1 loop1))])} "
        "loopid1 [(setvar loop1 0)]) "
        "(return (mem (range 288 32)))}",
        S::cleanup_mems);
    CHECK(has_op(last(u), Op::MEM));
}

TEST_CASE("floor: a write over what a floor reads leaves the rest of it") {
    Fixture fx;
    // mem[64] = 160 + mem[128] (an allocation by a length kept in memory);
    // the length overwritten: the word is still at least 160 plus the
    // length's floor before the write (its value: round 5), a write where it
    // points misses it - and 160 when the length had no floor
    alg::Facts f = S::floor_transfer(alg::Facts{}, V("(setmem (range 64 32) (sized 32 128))"));
    f = S::floor_transfer(f, V("(setmem (range 128 32) (sized 32 (and 65535 (calldataload 4))))"));
    f = S::floor_transfer(f, V("(setmem (range 64 32) (add 160 (mem (range 128 32))))"));
    REQUIRE(f.floor_of(64) == V("(add 160 (mem (range 128 32)))"));
    CHECK(S::floor_transfer(f, V("(setmem (range 128 32) (sized 32 0))")).floor_of(64) ==
          V("(add 160 (and 65535 (calldataload 4)))"));
    CHECK(S::floor_transfer(f.without_floor(u64(128)), V("(setmem (range 128 32) (sized 32 0))")).floor_of(64) ==
          Value::small(160));
    Value u = check_pass(
        "{(setmem (range 64 32) (sized 32 128)) (setmem (range 128 32) (sized 32 (and 65535 (calldataload 4)))) "
        "(setmem (range 64 32) (add 160 (mem (range 128 32)))) (setmem (range 128 32) (sized 32 0)) "
        "(setmem (range (mem (range 64 32)) 32) (sized 32 5)) (return (mem (range (mem (range 64 32)) 32)))}",
        S::cleanup_mems);
    CHECK(!has_op(last(u), Op::MEM));
}


TEST_CASE("floor: a loop's body is walked with its path's conditions") {
    Fixture fx;
    // a pointer stepping up (loop2, from 160) and a length of calldata the
    // iteration checks before writing past it (the padding after a copy):
    // the write misses the word at 64 because of the check - and the offset
    // of that calldata word reads the loop's variable, which the floors
    // read as its floor plus d only where it is a position, not inside the
    // offset the check is about
    Value u = check_pass(
        "{(setmem (range 64 32) (sized 32 128)) "
        "(while (lt loop1 (and 7 (calldataload 4))) "
        "{(if (gt (calldataload loop2) 65535) {(revert None)} {}) "
        "(setmem (range (add 160 (calldataload loop2)) 32) (sized 32 0)) "
        "(continue loopid1 [(setvar loop1 (add 1 loop1)) (setvar loop2 (add 32 loop2))])} "
        "loopid1 [(setvar loop1 0) (setvar loop2 36)]) "
        "(setvar tmp28 (mem (range 64 32))) (setmem (range tmp28 32) (sized 32 (calldataload 36))) "
        "(setmem (range 0 32) (sized 32 7)) (return (mem (range tmp28 32)))}",
        S::cleanup_mems);
    CHECK(!has_op(last(u), Op::MEM));
    // without the check: the write may land anywhere, on the word too
    u = check_pass(
        "{(setmem (range 64 32) (sized 32 128)) "
        "(while (lt loop1 (and 7 (calldataload 4))) "
        "{(setmem (range (add 160 (calldataload loop2)) 32) (sized 32 0)) "
        "(continue loopid1 [(setvar loop1 (add 1 loop1)) (setvar loop2 (add 32 loop2))])} "
        "loopid1 [(setvar loop1 0) (setvar loop2 36)]) "
        "(setvar tmp28 (mem (range 64 32))) (setmem (range tmp28 32) (sized 32 (calldataload 36))) "
        "(setmem (range 0 32) (sized 32 7)) (return (mem (range tmp28 32)))}",
        S::cleanup_mems);
    CHECK(has_op(last(u), Op::MEM));
}

TEST_CASE("floor: what a loop writes through pointers its body takes from the word") {
    Fixture fx;
    // p = mload(0x40); mstore(0x40, p + 64); mstore(p, i) in each iteration:
    // p, set in the body, is at least the word's floor wherever it is used -
    // the loop's writes miss the word at 128, known at its head and after it
    Value u = check_pass(
        "{(setmem (range 64 32) (sized 32 256)) (setmem (range 128 32) (sized 32 42)) "
        "(while (lt loop1 (and 7 (calldataload 4))) "
        "{(setvar tmp22 (mem (range 64 32))) (setmem (range 64 32) (add 64 (mem (range 64 32)))) "
        "(setmem (range tmp22 32) (sized 32 loop1)) (continue loopid1 [(setvar loop1 (add 1 loop1))])} "
        "loopid1 [(setvar loop1 0)]) "
        "(return (mem (range 128 32)))}",
        S::cleanup_mems);
    CHECK(!has_op(last(u), Op::MEM));
    // the word starting below the word at 128: the read stays
    u = check_pass(
        "{(setmem (range 64 32) (sized 32 96)) (setmem (range 128 32) (sized 32 42)) "
        "(while (lt loop1 (and 7 (calldataload 4))) "
        "{(setvar tmp22 (mem (range 64 32))) (setmem (range 64 32) (add 64 (mem (range 64 32)))) "
        "(setmem (range tmp22 32) (sized 32 loop1)) (continue loopid1 [(setvar loop1 (add 1 loop1))])} "
        "loopid1 [(setvar loop1 0)]) "
        "(return (mem (range 128 32)))}",
        S::cleanup_mems);
    CHECK(has_op(last(u), Op::MEM));
}

// ---- round 3: the regressions of the free memory pointer (corpus/review/r2) ----------------

TEST_CASE("floor: a loop variable that starts at a read of the word is at least the word's floor and the rest") {
    Fixture fx;
    // after hashProposal's first encoding loop (Governor's execute, the
    // review's c00033): u = mload(0x40) + 192, cleanup_vars having put the
    // word's read for the variable that held it in the loop's start, the loop
    // writing at u. The start reads memory the loop writes, but its value at
    // the entry is at least the word's floor plus 192 - and that is the same
    // at every iteration: u's floor, which keeps the loop's writes above the
    // word, the word's floor through the loop, the pointer taken before it
    const char* text =
        "{(setmem (range 64 32) (sized 32 128)) "
        "(if (calldataload 4) {(setmem (range 64 32) (add 160 (and 4064 (calldataload 36))))} {}) "
        "(setvar tmp1 (mem (range 64 32))) "
        "(while (lt loop1 (and 7 (calldataload 68))) "
        "{(setmem (range loop2 32) (sized 32 loop1)) "
        "(continue loopid1 [(setvar loop1 (add 1 loop1)) (setvar loop2 (add 32 loop2))])} "
        "loopid1 [(setvar loop1 0) (setvar loop2 (add 192 (mem (range 64 32))))]) "
        "(return (sized 32 (add tmp1 (mul -1 (mem (range 64 32))))))}";
    // the floors at the loop's head: the word's, and u's (128 + 192)
    const Value t = V(text);
    alg::Facts f = S::floor_walk(alg::Facts{}, mk_trace(t.args().subspan(0, 3)));
    // (r12: the word at least tmp1, which read it, and tmp1 at least 128)
    REQUIRE(f.floor_of(64) == V("tmp1"));
    REQUIRE(f.floor_of(V("tmp1")) == Value::small(128));
    const alg::Facts h = S::floor_loop(f, t[3]);
    CHECK(alg::le(V("128"), V("(mem (range 64 32))"), alg::Top::Memory, &h) == Tri::True);
    // (the body leaves the word: the start as it is - round 4, the next test)
    CHECK(h.floor_of(V("loop2")) == V("(add 192 (mem (range 64 32)))"));
    // so the pointer taken before the loop is the word after it: 0 returned
    Value u = check_pass(text, whole);
    CHECK(!has_op(last(u), Op::MEM));
    CHECK(!reads_name(last(u), V("tmp1")));
}

TEST_CASE("floor: a question the floors leave open is asked again with the conditions") {
    Fixture fx;
    // a copy out of a return data buffer (Balancer's exitPool, the npm
    // corpus' c00047): the source is at p + off + 32, the destination at p +
    // ceil32(rds) + 32, the decoder's check rds + p >= p + off + 32 n + 32.
    // With p's floor the question reads p as F + d, which the check (about p
    // itself) doesn't bound: decided without the floors, the ranges are apart
    alg::Facts f = alg::Facts{}.with_floor(V("tmp1"), V("416"));
    f = f.with(V("(iszero (lt (add (returndatasize 1) tmp1) (add 32 tmp1 tmp2 (mul 32 tmp3))))"), true);
    const Value src_end = V("(add 32 tmp1 tmp2 (mul 32 tmp3))");
    const Value dst = V("(add 32 tmp1 (mask_shl 251 5 0 (add 31 (returndatasize 1))))");
    CHECK(alg::le(src_end, dst, alg::Top::Memory, &f) == Tri::True);
    CHECK(mem::overlaps(V("(range (add 32 tmp1 (mask_shl 251 5 0 (add 31 (returndatasize 1)))) (mul 32 tmp3))"),
                        V("(range (add 32 tmp1 tmp2) (mul 32 tmp3))"), &f) == Tri::False);
    // without the check: open
    const alg::Facts g = alg::Facts{}.with_floor(V("tmp1"), V("416"));
    CHECK(alg::le(src_end, dst, alg::Top::Memory, &g) != Tri::True);
}
