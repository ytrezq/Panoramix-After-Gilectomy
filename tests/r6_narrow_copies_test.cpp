// Round 6, package 48: a function whose arms each run the same code - an
// internal function called in each arm of a fork, its return address the
// only difference of their stacks (uniswa410's PoolTest test_fuzz_swap: six
// arms, each calling Pool.swap) - explored one path after the other in each
// arm: the joined run stops at the node limit with the frontier made of the
// arms' copies of a few blocks, too many paths for package 25's narrow test
// (fewer than one of 256 nodes still to explore) though each arm's are few.
// Counted by the blocks they are at (pc, switch case, stack length), the
// paths are narrow: the retries with more nodes run, and finish it.
// Hand-made bytecode, assembled with labels.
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
#include "evm/decoder.hpp"
#include "vm/vm.hpp"
#include "vm/vm_impl.hpp"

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

// EVM code with labels: a JUMPDEST at each label, a PUSH3 of a label's pc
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
        code.push_back(0x62);  // PUSH3
        fixups.push_back({u32(code.size()), label});
        code.insert(code.end(), {0, 0, 0});
        return *this;
    }
    Asm& label(const std::string& l) {
        labels[l] = u32(code.size());
        return op(0x5b);
    }
    Asm& jump(const std::string& l) { return push(l).op(0x56); }
    Asm& jumpi(const std::string& l) { return push(l).op(0x57); }
    std::vector<u8> bytes() const {
        std::vector<u8> out = code;
        for (const auto& [at, l] : fixups) {
            const u32 pc = labels.at(l);
            out[at] = u8(pc >> 16);
            out[at + 1] = u8(pc >> 8);
            out[at + 2] = u8(pc);
        }
        return out;
    }
};

constexpr u8 STOP = 0x00, CALLDATALOAD = 0x35;

struct Code {
    std::vector<u8> bytes;
    CodeMap map;
    ContractShared shared;
    explicit Code(const Asm& a) : bytes(a.bytes()), map(analyse(bytes)) {
        shared.code = bytes;
        shared.map = &map;
    }
};

vm::VmResult run(const Code& c, vm::VmOptions o = {}) {
    FunctionInfo f;
    f.kind = FunctionInfo::Kind::Fallback;
    f.entry_pc = 0;
    return vm::run_function(c.shared, f, o);
}

usize count_op(Value v, Op op) {
    if (!(v.is_expr() || v.is_list())) return 0;
    usize n = v.is_expr() && v.op() == op ? 1 : 0;
    for (Value a : v.args()) n += count_op(a, op);
    return n;
}

// A balanced tree of tests of calldata words (word `cd` at the root, the
// next one a level below): its 2^levels leaves labelled prefix + 0, 1...,
// each reached after `levels` tests and as many blocks - at the same step
// (each branch a block that jumps to the child: the fall-through, or one
// the JUMPI goes to)
void tree(Asm& a, const std::string& prefix, u32 levels, u32 cd) {
    for (u32 j = 0; j < levels; ++j)
        for (u32 t = 0; t < (1u << j); ++t) {
            const std::string me = prefix + std::string(j, '.') + std::to_string(t);
            const std::string kid = prefix + std::string(j + 1, '.');
            a.label(me);
            a.push(32 * (cd + j)).op(CALLDATALOAD).jumpi(me + "+");
            a.jump(kid + std::to_string(2 * t));
            a.label(me + "+").jump(kid + std::to_string(2 * t + 1));
        }
}
std::string leaf(const std::string& prefix, u32 levels, u32 t) {
    return prefix + std::string(levels, '.') + std::to_string(t);
}

// 2^arm_levels arms (the leaves of a tree of tests, each reached at the
// same step), each pushing its own return address and jumping to one body:
// another tree of tests (2^levels leaves), each leaf a straight chain of
// `blocks` blocks, then a stop - every arm's paths at the same blocks, step
// after step, their stacks differing in the return address only
Code copies(u32 arm_levels, u32 levels, u32 blocks) {
    Asm a;
    a.jump("A0");
    tree(a, "A", arm_levels, 0);
    const u32 arms = 1u << arm_levels;
    for (u32 i = 0; i < arms; ++i) a.label(leaf("A", arm_levels, i)).push("R" + std::to_string(i)).jump("B");
    // (the return addresses: never jumped to - the chains stop)
    for (u32 i = 0; i < arms; ++i) a.label("R" + std::to_string(i)).op(STOP);
    a.label("B").jump("T0");
    tree(a, "T", levels, arm_levels);
    for (u32 t = 0; t < (1u << levels); ++t) {
        const std::string l = leaf("T", levels, t);
        a.label(l);
        for (u32 k = 0; k < blocks; ++k) {
            const std::string next = l + "_" + std::to_string(k);
            a.jump(next).label(next);
        }
        a.op(STOP);
    }
    return Code(a);
}

}  // namespace

TEST_CASE("r6 narrow copies: the frontier counted by its blocks, as many copies of them as the tries reach") {
    using vm::FrontierBlock;
    auto blocks = [](u32 distinct, u32 copies, u32 extra) {
        std::vector<FrontierBlock> v;
        for (u32 c = 0; c < copies; ++c)
            for (u32 d = 0; d < distinct; ++d) v.push_back(FrontierBlock{1000 + 7 * d, 0, 20 + d % 3});
        for (u32 e = 0; e < extra; ++e) v.push_back(FrontierBlock{50000 + e, 0, 30});
        return v;
    };
    // package 25's: fewer than one of 256 nodes still to explore
    {
        auto v = blocks(70, 1, 0);
        CHECK(vm::narrow_frontier(20003, v));
    }
    // PoolTest's joined run: 102 paths at 20 blocks (6 arms at the same
    // blocks, a few ahead of the others), 20,003 nodes
    {
        auto v = blocks(14, 6, 6);
        REQUIRE(v.size() == 90);
        CHECK(vm::narrow_frontier(20003, v));
        auto w = blocks(14, 6, 18);  // (102 paths at 32 blocks: 8192 < 20003)
        CHECK(vm::narrow_frontier(20003, w));
    }
    // c00713's: 98 paths at 88 blocks - each path its own block, too many
    {
        auto v = blocks(78, 1, 10);
        v.insert(v.end(), v.begin(), v.begin() + 10);
        REQUIRE(v.size() == 98);
        CHECK(!vm::narrow_frontier(20002, v));
    }
    // more copies than the tries' nodes reach (8 times the limit): not narrow
    {
        auto v = blocks(10, 9, 0);
        CHECK(!vm::narrow_frontier(20000, v));
        auto w = blocks(10, 8, 0);
        CHECK(vm::narrow_frontier(20000, w));
    }
    // the blocks are the same pc, switch case and stack length: 96 paths
    // at one pc of 12 stack lengths are 12 blocks (narrow), at one block 96
    // copies (not)
    {
        std::vector<FrontierBlock> v, w, x, y;
        for (u32 c = 0; c < 96; ++c) {
            v.push_back(FrontierBlock{1000, 0, 20 + c % 12});
            w.push_back(FrontierBlock{1000, 1 + c % 12, 20});
            x.push_back(FrontierBlock{1000 + c % 12, 0, 20});
            y.push_back(FrontierBlock{1000, 0, 20});
        }
        CHECK(vm::narrow_frontier(20000, v));
        CHECK(vm::narrow_frontier(20000, w));
        CHECK(vm::narrow_frontier(20000, x));
        CHECK(!vm::narrow_frontier(20000, y));
    }
}

TEST_CASE("r6 narrow copies: arms running the same code are explored again with more nodes, whole") {
    Fixture fx;
    // 8 arms x 16 chains of 200 blocks: 128 paths, each arm's at the same
    // blocks as the others', step after step - 25,600 nodes and more: the
    // plain run and the joined one stop at the limit with 128 paths (more
    // than one of 256 of 20,000 nodes) at few blocks, the retry with twice
    // the nodes finishes
    const Code c = copies(3, 4, 200);
    const vm::VmResult r = run(c);
    INFO("nodes " << r.nodes);
    CHECK(r.complete);
    CHECK(r.nodes > limits::MAX_NODE_COUNT);
    CHECK(count_op(r.trace, Op::UNDEFINED) == 0);
    // each arm's 16 paths to their stop
    CHECK(count_op(r.trace, Op::STOP) == 8 * 16);
    // more copies than the tries reach (16 arms of 8 chains: 128 paths at
    // fewer than 16 blocks, more than 8 times as many): cut, as before
    const Code d = copies(4, 3, 200);
    const vm::VmResult s = run(d);
    CHECK(!s.complete);
    CHECK(count_op(s.trace, Op::UNDEFINED) >= 1);
    // a caller's own limit: no retry
    vm::VmOptions o;
    o.max_nodes = limits::MAX_NODE_COUNT;
    CHECK(!run(c, o).complete);
}
