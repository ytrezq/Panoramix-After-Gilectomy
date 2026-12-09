// Round 6, package 48: an allocation's check that reads a sum twice - `if p +
// ceil32(n) + 160 > 2^64 - 1 or p + ceil32(n) + 160 < p + 128`, the new free
// pointer against the old - gets the sum's position terms named there
// (vars.cpp name_rounded_exprs: a sum a line reads twice is a base too, with
// itself), and the next allocations' checks read the name. In the uniswa410
// tests' console.log calls the copy of the string decoded from vm.toString's
// return data kept the free pointer a name of the trace (`_6 + 224`); read
// again from the return data (mems.cpp called_data), the copy is dead, the
// pointer known: its sums were written out, four rounded lengths a line -
// and the base of the line after the first check was not named, the check
// before it reading it (lot 8's guard, checked_parts).
//
// Run before and after in the trace machine.
#include <doctest/doctest.h>

#include <memory>
#include <optional>
#include <string>
#include <vector>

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

u64 mix(u64 x) {
    x ^= x >> 33;
    x *= 0xff51afd7ed558ccdull;
    x ^= x >> 33;
    x *= 0xc4ceb9fe1a85ec53ull;
    x ^= x >> 33;
    return x;
}

// calldata of small words: the lengths
struct World final : exec::SimpleHost {
    explicit World(u64 seed) {
        calldata.resize(4 + 32 * 4);
        for (usize i = 4; i < calldata.size(); ++i)
            calldata[i] = (i - 4) % 32 == 31 ? u8(mix(seed * 1315423911u + i) % 200) : 0;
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

bool holds(Value v, Value part) {
    if (v == part) return true;
    if (!(v.is_expr() || v.is_list())) return false;
    for (Value a : v.args())
        if (holds(a, part)) return true;
    return false;
}

void lines_of(Value v, Op op, std::vector<Value>& out) {
    if (!(v.is_expr() || v.is_list())) return;
    if (v.is_expr() && v.op() == op) out.push_back(v);
    for (Value a : v.args()) lines_of(a, op, out);
}

// the rounded terms (ceil32: a mask clearing the low 5 bits) of v
usize rounded_of(Value v) {
    if (!(v.is_expr() || v.is_list())) return 0;
    usize n = v.is(Op::MASK_SHL, 4) && v[1] == Value::small(5);
    for (Value a : v.args()) n += rounded_of(a);
    return n;
}

}  // namespace

TEST_CASE("r6 repeated sums: an allocation's check reading a sum twice gets its base named, the next checks read it") {
    Fixture fx;
    // p = ceil32(a) + ceil32(n) past the string, then the console's buffer
    // allocated past it: `if p + 160 > 2^64 - 1 or p + 160 < ceil32(a) + 128`
    // (five rounded lengths), `if p + 224 > 2^64 - 1 or p + 224 < p + 160`
    // (six); the sum the first one reads twice named there - the second one,
    // a check after the first, reads the name too
    const std::string ca = "(mask_shl 251 5 0 (add 31 (calldataload 4)))";
    const std::string cn = "(mask_shl 251 5 0 (add 31 (calldataload 36)))";
    auto sum = [&](int k) { return "(add " + std::to_string(k) + " " + ca + " " + cn + ")"; };
    const std::string text =
        "{(if (or (gt " + sum(160) + " 0xffffffffffffffff) (lt " + sum(160) + " (add 128 " + ca + "))) {(revert None)} {}) "
        "(if (or (gt " + sum(224) + " 0xffffffffffffffff) (lt " + sum(224) + " " + sum(160) + ")) {(revert None)} {}) "
        "(setmem (range " + sum(224) + " 32) (sized 32 7)) "
        "(return (mem (range " + sum(224) + " 32)))}";
    Value t = V(text.c_str());
    Value u = S::name_values(t);
    CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
    std::vector<Value> sets, ifs;
    lines_of(u, Op::SETVAR, sets);
    lines_of(u, Op::IF, ifs);
    REQUIRE_MESSAGE(sets.size() >= 1, dump_trace(u));
    REQUIRE(ifs.size() == 2);
    // the base named before the first check, both checks reading it: one
    // rounded length left in them (the first check's `ceil32(a) + 128`)
    CHECK_MESSAGE(V(("(add " + ca + " " + cn + ")").c_str()) == sets[0][1], dump_trace(u));
    CHECK_MESSAGE(holds(ifs[0][0], sets[0][0]), dump_trace(u));
    CHECK_MESSAGE(holds(ifs[1][0], sets[0][0]), dump_trace(u));
    CHECK_MESSAGE(rounded_of(ifs[0][0]) + rounded_of(ifs[1][0]) <= 1, dump_trace(u));
}
