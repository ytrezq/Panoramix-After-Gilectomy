// Round 6, package 43 (r6 36's candidate): a loop's floors are made from the
// floors before it and from the conditions of the path no iteration changes
// (simplify/floor.cpp loop_conditions, loop_floors_of's candidates). A bound
// checked before the loop on a word its positions read - `require n <= 2^64
// - 1` - keeps `p + 32 * n + 320` from wrapping: the loop's writes there
// miss the free pointer's word, whose floor then holds at every iteration
// and past the loop. Without it the walk of the body found the writes
// anywhere and dropped the floors (c00764's nested loops: the outer loop's
// floors lost for the passes after, its calls' data and errors raw).
//
// Each pass is checked by running the trace before and after in the trace
// machine.
#include <doctest/doctest.h>

#include <memory>
#include <optional>
#include <string>

#include "algebra/facts.hpp"
#include "core/budget.hpp"
#include "core/context.hpp"
#include "core/dump.hpp"
#include "exec/machine.hpp"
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

// the calldata: a selector, a word at 4 (the loop's count, small), the
// length n at 36 (below 1500: past the bound 1024 in some worlds), a word at 68
struct World final : exec::SimpleHost {
    explicit World(u64 seed) {
        calldata.assign(4 + 32 * 3, 0);
        calldata[4 + 31] = u8(seed % 5);
        const u64 n = (seed * 397) % 1500;
        calldata[36 + 30] = u8(n >> 8);
        calldata[36 + 31] = u8(n);
        for (int i = 0; i < 32; ++i) calldata[68 + i] = u8(seed * 31 + u64(i) * 7 + 1);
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
        if (a.status != b.status || a.data != b.data || w1.effects != w2.effects) return false;
    }
    return true;
}

Value last(Value trace) { return trace[trace.size() - 1]; }

// the loop: each iteration writes past an array of n words above the free
// pointer (`mem[mem[64] + 32 * n + 320] = i`)
const std::string LOOP =
    "(while (lt loop1 (mask_shl 3 0 0 (calldataload 4))) {(setmem (range (add 320 (mem (range 64 32)) (mul 32 "
    "(calldataload 36))) 32) (sized 32 loop1)) (continue loopid1 [(setvar loop1 (add 1 loop1))])} loopid1 "
    "[(setvar loop1 0)])";

}  // namespace

TEST_CASE("r6 loop conditions: a loop's floors hold with the path's bound on what its places read") {
    Fixture fx;
    const Value loop = V(LOOP);
    const alg::Facts floors = alg::Facts().with_floor(u64(64), Value::small(160));
    // n below 1024 on the path: the writes at >= 160 + 320, the free
    // pointer's word never reached - its floor at the head and after
    const alg::Facts bounded = floors.with(V("(lt (calldataload 36) 1024)"), true);
    CHECK(S::floor_loop(bounded, loop).floor_of(u64(64)) == Value::small(160));
    CHECK(S::floor_loop_inside(bounded, loop).floor_of(u64(64)) == Value::small(160));
    // no bound: 32 * n may wrap, the writes may be at 64
    CHECK(S::floor_loop(floors, loop).floor_of(u64(64)) != Value::small(160));
    // a bound the loop changes (a condition on its own variable) says nothing
    const alg::Facts own = floors.with(V("(lt loop1 1024)"), true);
    CHECK(S::floor_loop(own, loop).floor_of(u64(64)) != Value::small(160));
}

TEST_CASE("r6 loop conditions: past an outer loop whose inner loop's writes the path's bound places") {
    Fixture fx;
    // c00764's shape: an outer loop whose body checks the bound, then runs
    // the inner loop - the outer loop's walk makes the inner loop's floors
    // with the path's conditions there, and the free pointer's floor holds
    // past both: a write at the free pointer after them misses the word at
    // 128 written before it
    const std::string outer = "(while (lt loop2 2) {(if (lt (calldataload 36) 1024) {} {(revert (data))}) " + LOOP +
                              " (continue loopid2 [(setvar loop2 (add 1 loop2))])} loopid2 [(setvar loop2 0)])";
    const std::string after = " (setmem (range 128 32) (sized 32 (calldataload 68))) (setmem (range (mem (range 64 32)) 32)"
                              " (sized 32 7)) (return (mem (range 128 32)))}";
    const std::string text = "{(setmem (range 64 32) (sized 32 160)) " + outer + after;
    const Value t = V(text);
    CHECK(S::floor_loop(alg::Facts().with_floor(u64(64), Value::small(160)), t[1]).floor_of(u64(64)) == Value::small(160));
    const Value u = S::cleanup_mems(t);
    CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
    CHECK_MESSAGE(last(u) == V("(return (sized 32 (calldataload 68)))"), dump_trace(u));
    // no bound checked: the free pointer may be anywhere past the loops, the
    // word read as memory
    const std::string outer2 = "(while (lt loop2 2) {" + LOOP +
                               " (continue loopid2 [(setvar loop2 (add 1 loop2))])} loopid2 [(setvar loop2 0)])";
    const Value t2 = V("{(setmem (range 64 32) (sized 32 160)) " + outer2 + after);
    const Value u2 = S::cleanup_mems(t2);
    CHECK_MESSAGE(same_runs(t2, u2), dump_trace(t2) << "\n->\n" << dump_trace(u2));
    CHECK_MESSAGE(last(u2) != V("(return (sized 32 (calldataload 68)))"), dump_trace(u2));
}
