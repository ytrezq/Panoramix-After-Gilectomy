// Round 5, package 16: the arms of a test joined again - the code after an
// IF explored once where its paths meet, however long each arm takes to get
// there (vm/flow.hpp: the paths that got there wait for the others; the
// merge at the outermost IF whose paths all got there): the exploration
// run_function makes again when the plain one didn't finish, or the one a
// caller asks for (VmOptions::joins). Hand-made bytecode, assembled with
// labels.
#include <doctest/doctest.h>

#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "core/budget.hpp"
#include "core/context.hpp"
#include "core/contract.hpp"
#include "core/dump.hpp"
#include "core/smallvec.hpp"
#include "evm/decoder.hpp"
#include "vm/flow.hpp"
#include "vm/vm.hpp"

using namespace pan;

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

// EVM code with labels: a JUMPDEST at each label, a PUSH2 of a label's pc
struct Asm {
    std::vector<u8> code;
    std::map<std::string, u32> labels;
    std::vector<std::pair<u32, std::string>> fixups;

    Asm& op(u8 b) {
        code.push_back(b);
        return *this;
    }
    Asm& push(u64 v) {
        u32 n = 1;
        while (n < 8 && (v >> (8 * n))) ++n;
        code.push_back(u8(0x5f + n));
        for (u32 i = n; i-- > 0;) code.push_back(u8(v >> (8 * i)));
        return *this;
    }
    Asm& push(const std::string& label) {
        code.push_back(0x61);  // PUSH2
        fixups.push_back({u32(code.size()), label});
        code.push_back(0);
        code.push_back(0);
        return *this;
    }
    Asm& label(const std::string& l) {
        labels[l] = u32(code.size());
        return op(0x5b);
    }
    Asm& jump(const std::string& l) { return push(l).op(0x56); }
    Asm& jumpi(const std::string& l) { return push(l).op(0x57); }
    // n blocks one after the other (a path that takes n steps)
    Asm& chain(const std::string& name, u32 n) {
        for (u32 i = 0; i < n; ++i) jump(name + std::to_string(i)).label(name + std::to_string(i));
        return *this;
    }
    // what follows a join in the brief's cases: it branches on a value no
    // arm decides (cd[64]: sstore(7, 7) or sstore(8, 8)), then goes on (70
    // blocks) and stops
    Asm& rest(const std::string& name) {
        push(64).op(0x35).jumpi(name + "b");
        push(7).push(7).op(0x55).jump(name + "j");
        label(name + "b").push(8).push(8).op(0x55);
        label(name + "j").chain(name + "c", 70);
        return op(0x00);
    }
    std::vector<u8> bytes() const {
        std::vector<u8> out = code;
        for (const auto& [at, l] : fixups) {
            const u32 pc = labels.at(l);
            out[at] = u8(pc >> 8);
            out[at + 1] = u8(pc);
        }
        return out;
    }
};

constexpr u8 STOP = 0x00, EQ = 0x14, ISZERO = 0x15, CALLDATALOAD = 0x35, SSTORE = 0x55, DUP1 = 0x80,
             REVERT = 0xfd;

struct Code {
    std::vector<u8> bytes;
    CodeMap map;
    ContractShared shared;
    explicit Code(const Asm& a) : bytes(a.bytes()), map(analyse(bytes)) {
        shared.code = bytes;
        shared.map = &map;
    }
};

// joins: the exploration that joins the arms from the start
vm::VmResult run_at(const Code& c, u32 max_nodes = 0, bool joins = false) {
    FunctionInfo f;
    f.kind = FunctionInfo::Kind::Fallback;
    f.entry_pc = 0;
    vm::VmOptions o;
    o.max_nodes = max_nodes;
    o.joins = joins;
    return vm::run_function(c.shared, f, o);
}

usize count_op(Value v, Op op) {
    if (!(v.is_expr() || v.is_list())) return 0;
    usize n = v.is_expr() && v.op() == op ? 1 : 0;
    for (Value a : v.args()) n += count_op(a, op);
    return n;
}

// the SETVARs whose value is another variable (a merge's variable copied
// into an outer merge's)
usize copied_vars(Value v) {
    if (!(v.is_expr() || v.is_list())) return 0;
    usize n = v.is_expr() && v.is(Op::SETVAR, 2) && v[1].is_name() ? 1 : 0;
    for (Value a : v.args()) n += copied_vars(a);
    return n;
}

}  // namespace

TEST_CASE("r5 joins: a slow arm's continuation explored once (if without else, chained)") {
    Fixture fx;
    // twelve times: if cd[32 k]: skip; else a body of 30 blocks, then
    // sstore(k, k); the skip arm gets to the join 30 steps before the body
    Asm a;
    const u32 levels = 12, body = 30;
    for (u32 k = 1; k <= levels; ++k) {
        const std::string s = "skip" + std::to_string(k);
        a.push(32 * k).op(CALLDATALOAD).jumpi(s);
        a.chain("body" + std::to_string(k) + "_", body);
        a.push(k).push(k).op(SSTORE);
        a.label(s);
    }
    a.op(STOP);
    Code c(a);
    // the paths explored: each block of each level about once (the skip
    // arm waited at the join instead of exploring what follows it, once
    // more for each body it got past) - the plain exploration, which copies
    // what follows each join, doesn't finish within 800 nodes: made again
    auto r = run_at(c, 800);
    INFO(dump_trace(r.trace));
    CHECK(r.complete);
    CHECK(count_op(r.trace, Op::STORE) == levels);
    CHECK(count_op(r.trace, Op::IF) == levels);
    CHECK(r.nodes <= levels * (body + 26));
}

TEST_CASE("r5 joins: an arm that got to the join first, the other arm's own IF merged there too") {
    Fixture fx;
    // if cd[0]: (taken, slow) 20 blocks, then x = cd[32] ? 2 : 1
    // else (fast): x = 3
    // join: sstore(0, x), then the rest (its own branch, 70 blocks)
    Asm a;
    a.push(0).op(CALLDATALOAD).jumpi("B");
    a.push(3).jump("J");
    a.label("B").chain("b", 20);
    a.push(32).op(CALLDATALOAD).jumpi("B2");
    a.push(1).jump("J");
    a.label("B2").push(2).jump("J");
    a.label("J").push(0).op(SSTORE).rest("r");
    Code c(a);
    auto r = run_at(c, 0, true);
    INFO(dump_trace(r.trace));
    CHECK(r.complete);
    // the code after the join once, its value one variable set in each of
    // the three paths (not a variable of the inner IF's copied into the
    // outer one's)
    CHECK(count_op(r.trace, Op::STORE) == 3);
    CHECK(count_op(r.trace, Op::SETVAR) == 3);
    CHECK(copied_vars(r.trace) == 0);
}

TEST_CASE("r5 joins: the arms of a switch merged once the path that reverts has ended") {
    Fixture fx;
    // x = cd[0]; x == 0, 1, 2: y = 10, 11, 12, then the join; else 15
    // blocks, then a revert; join: sstore(0, y), then the rest
    Asm a;
    a.push(0).op(CALLDATALOAD);
    a.op(DUP1).op(ISZERO).jumpi("C0");
    a.op(DUP1).push(1).op(EQ).jumpi("C1");
    a.op(DUP1).push(2).op(EQ).jumpi("C2");
    a.chain("e", 15).push(0).op(DUP1).op(REVERT);
    a.label("C0").push(10).jump("J");
    a.label("C1").push(11).jump("J");
    a.label("C2").push(12).jump("J");
    a.label("J").push(0).op(SSTORE).rest("r");
    Code c(a);
    auto r = run_at(c, 0, true);
    INFO(dump_trace(r.trace));
    CHECK(r.complete);
    CHECK(count_op(r.trace, Op::STORE) == 3);
}

TEST_CASE("r5 joins: the flow - its blocks by the code addresses on the stack, joins, ancestors") {
    Fixture fx;
    // main calls f twice (the return addresses R1, R2): f's blocks are two
    // states each; in f, if cd[0]: A else B, both to F (a join)
    Asm a;
    a.push("R1").jump("f").label("R1");
    a.push("R2").jump("f").label("R2");
    a.op(STOP);
    a.label("f").push(0).op(CALLDATALOAD).jumpi("A");
    a.chain("b", 3).jump("F");
    a.label("A").jump("F");
    a.label("F").op(0x56);  // JUMP to the return address
    Code c(a);
    vm::Flow flow(c.map, {}, 0, mk_list({}), cx().budget.resource());
    REQUIRE(flow.ok());
    const Asm& l = a;
    auto at = [&](const std::string& label, std::vector<u32> ret) {
        SmallVec<Value, 4> st;
        for (u32 r : ret) st.push_back(Value::small(r));
        return flow.state(l.labels.at(label), mk_list(st.span()));
    };
    const u32 r1 = l.labels.at("R1"), r2 = l.labels.at("R2");
    const u32 f1 = at("F", {r1}), f2 = at("F", {r2}), a1 = at("A", {r1}), b1 = at("b0", {r1});
    REQUIRE(f1 != vm::Flow::kNone);
    REQUIRE(f2 != vm::Flow::kNone);
    CHECK(f1 != f2);  // the same block, another return address: another state
    CHECK(flow.join(f1));
    CHECK(!flow.join(a1));
    const u64* anc = flow.ancestors(f1);
    REQUIRE(anc);
    auto has = [&](u32 s) { return (anc[s >> 6] >> (s & 63) & 1) != 0; };
    CHECK(has(a1));
    CHECK(has(b1));
    CHECK(!has(f1));
    CHECK(!has(at("A", {r2})));  // f's second call doesn't get to its first one's F
    // a stack the flow never has
    CHECK(flow.state(l.labels.at("F"), mk_list({})) == vm::Flow::kNone);
}

TEST_CASE("r5 joins: the default function reached through the selector groups' jumps to it") {
    Fixture fx;
    // calldata shorter than 4 bytes jumps to F (the stack empty); the
    // selectors' tests, split in two groups, end each with a jump to F (the
    // selector left on the stack): F is where every call no selector takes
    // goes, the default function's start, its stack the empty one (the word
    // the other paths leave below it: stack_below)
    Asm a;
    a.push(0x80).push(0x40).op(0x52);
    a.push(4).op(0x36).op(0x10).jumpi("F");             // calldatasize < 4
    a.push(0).op(CALLDATALOAD).push(0xe0).op(0x1c);    // the selector
    a.op(DUP1).push(0x20000000).op(0x11).jumpi("G2");  // 0x20000000 > selector
    a.op(DUP1).push(0x22222222).op(EQ).jumpi("f2");
    a.jump("F");
    a.label("G2").op(DUP1).push(0x11111111).op(EQ).jumpi("f1");
    a.jump("F");
    a.label("F").op(0x34).push(0).op(SSTORE).op(STOP);  // sstore(0, callvalue)
    a.label("f1").push(1).push(0).op(SSTORE).op(STOP);
    a.label("f2").push(2).push(0).op(SSTORE).op(STOP);
    Code c(a);
    Budget b{Budget::Limits{}};
    auto fns = vm::discover(c.shared, b);
    REQUIRE(fns.size() == 3);
    CHECK(fns[2].kind == FunctionInfo::Kind::Fallback);
    CHECK(fns[2].entry_pc == a.labels.at("F"));
    CHECK(fns[2].entry.stack_below == 1);
    // its body once
    auto r = vm::run_function(c.shared, fns[2], {});
    INFO(dump_trace(r.trace));
    CHECK(r.complete);
    CHECK(count_op(r.trace, Op::STORE) == 1);
}

TEST_CASE("r5 joins: two words with the same value on every path merged into one variable") {
    Fixture fx;
    // x = cd[0] ? 1000 : 2000, held twice on the stack; sstore(x, x), then
    // the rest
    Asm a;
    a.push(0).op(CALLDATALOAD).jumpi("B");
    a.push(2000).op(DUP1).jump("J");
    a.label("B").push(1000).op(DUP1).jump("J");
    a.label("J").op(SSTORE).rest("r");
    Code c(a);
    auto r = run_at(c, 0, true);
    INFO(dump_trace(r.trace));
    CHECK(r.complete);
    CHECK(count_op(r.trace, Op::SETVAR) == 2);  // one variable, set on each path
    CHECK(count_op(r.trace, Op::STORE) == 3);
}

TEST_CASE("r5 joins: a path that ends soon past the join stays where it is") {
    Fixture fx;
    // an inlined function's early returns of an error code (9, 8) and its
    // last one (0), to the caller's test of the code: the errors end at once
    // (`return code`, a line), the last goes on for 70 blocks. Merged, the
    // code would be a variable and the test one more IF around all of it;
    // left as they are, each error path ends in its branch (a path that
    // prints more than a line past the join is merged: r12_structure_joins)
    Asm a;
    a.push(0).op(CALLDATALOAD).jumpi("E1");
    a.push(32).op(CALLDATALOAD).jumpi("E2");
    a.chain("m", 10).push(0).jump("R");
    a.label("E1").push(9).jump("R");
    a.label("E2").push(8).jump("R");
    a.label("R").op(DUP1).op(ISZERO).jumpi("OK");
    a.push(0).op(0x52).push(32).push(0).op(0xf3);  // mem[0] = code, return it
    a.label("OK").chain("c", 70).push(7).push(7).op(SSTORE).op(STOP);
    Code c(a);
    auto r = run_at(c, 0, true);
    INFO(dump_trace(r.trace));
    CHECK(r.complete);
    CHECK(count_op(r.trace, Op::SETVAR) == 0);
    CHECK(count_op(r.trace, Op::RETURN) == 2);
    CHECK(count_op(r.trace, Op::STORE) == 1);
}
