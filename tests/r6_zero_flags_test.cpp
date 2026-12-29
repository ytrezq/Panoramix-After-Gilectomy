// Round 6, package 47: a word one branch of an if writes where it held zero
// (simplify/mems.cpp, Forward::zero_flags). A memory struct of a flag and
// its field - `if c: mem[352] = x; mem[384] = 1`, both zero before (c00884's
// lookups, Odos's swapCompact decoder: `if (lookup.needsLookup)
// addressList(lookup.tokenIndex)`) - was unknown past the join, the flag's
// check `if mem[384]` and the call's argument `mem[352]` printed as raw
// memory; past the join the word is bool(c) * x - the flag c itself, the
// field x where the flag holds.
//
// The memory pass is run before and after in the trace machine.
#include <doctest/doctest.h>

#include <memory>
#include <optional>
#include <string>

#include "core/budget.hpp"
#include "core/context.hpp"
#include "core/dump.hpp"
#include "exec/machine.hpp"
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

struct World final : exec::SimpleHost {
    explicit World(u64 seed) {
        calldata.assign(4 + 32 * 3, 0);
        calldata[4 + 31] = u8(5 + seed % 4);  // (7 on one seed in four)
        for (int i = 0; i < 32; ++i) calldata[36 + i] = u8(seed * 11 + u64(i) * 3 + 1);
        call_env.caller = Word256::of(0x1234);
        call_env.address = Word256::of(0x5678);
    }
};

bool same_runs(Value t, Value u, int n = 16) {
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

bool has_op(Value v, Op op) {
    if (v.is(op)) return true;
    if (!(v.is_expr() || v.is_list())) return false;
    for (Value a : v.args())
        if (has_op(a, op)) return true;
    return false;
}

// the flag's check after the join, and the trace's last line
Value check_of(Value t) {
    Value c;
    for (Value l : t.args())
        if (l.is(Op::IF)) c = l;
    return c;
}

const std::string USE =
    " (if (mem (range 384 32)) {(staticcall 1 (gas 1) 0xbeef (sized 4 0x12345678) (sized 32 (mem (range 352 32))))} {})"
    " (return (sized 32 (mem (range 352 32))))}";

}  // namespace

TEST_CASE("r6 zero flags: a flag and its field written where they held zero are known past the join") {
    Fixture fx;
    const Value t = V(("{(setmem (range 352 32) (sized 32 0)) (setmem (range 384 32) (sized 32 0))"
                       " (if (eq (calldataload 4) 7) {(setmem (range 352 32) (sized 32 (calldataload 36)))"
                       " (setmem (range 384 32) (sized 32 1))} {})" +
                       USE)
                          .c_str());
    const Value u = S::cleanup_mems(t);
    CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
    // the flag's check reads the condition, the call in it the field
    const Value c = check_of(u);
    REQUIRE_MESSAGE(!c.nil(), dump_trace(u));
    CHECK_MESSAGE(!has_op(c, Op::MEM), dump_trace(u));
    // (the return, past the join where the flag isn't decided: the read as
    // it is - not `bool(c) * x` written in its place)
    CHECK_MESSAGE(has_op(u[u.size() - 1], Op::MEM), dump_trace(u));
}

TEST_CASE("r6 zero flags: not a word that held another value, nor a condition reading memory") {
    Fixture fx;
    // the flag held 5 before: no zero past the join, a variable set in both
    // arms (r12), that the field's reading says nothing of
    const Value t = V(("{(setmem (range 352 32) (sized 32 0)) (setmem (range 384 32) (sized 32 5))"
                       " (if (eq (calldataload 4) 7) {(setmem (range 352 32) (sized 32 (calldataload 36)))"
                       " (setmem (range 384 32) (sized 32 1))} {})" +
                       USE)
                          .c_str());
    const Value u = S::cleanup_mems(t);
    CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
    const Value c = check_of(u);
    REQUIRE_MESSAGE(!c.nil(), dump_trace(u));
    CHECK_MESSAGE(c[0].is_name(NameKind::TMP), dump_trace(u));
    // a condition that reads memory: not in the word's place - its variable
    const Value t2 = V(("{(setmem (range 352 32) (sized 32 0)) (setmem (range 384 32) (sized 32 0))"
                        " (if (eq (mem (range (add 600 (mask_shl 8 0 0 (calldataload 68))) 32)) 7) {(setmem (range 352 32)"
                        " (sized 32 (calldataload 36)))"
                        " (setmem (range 384 32) (sized 32 1))} {})" +
                        USE)
                           .c_str());
    const Value u2 = S::cleanup_mems(t2);
    CHECK_MESSAGE(same_runs(t2, u2), dump_trace(t2) << "\n->\n" << dump_trace(u2));
    const Value c2 = check_of(u2);
    REQUIRE_MESSAGE(!c2.nil(), dump_trace(u2));
    CHECK_MESSAGE(c2[0].is_name(NameKind::TMP), dump_trace(u2));
}
