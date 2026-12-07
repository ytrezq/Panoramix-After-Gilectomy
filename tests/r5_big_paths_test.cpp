// Round 5, package 25: the functions the VM cut or copied. Hand-made
// bytecode, assembled with labels:
//  - a loop whose two paths both go back to its head through the same
//    internal routine (ABDK's powu: x = mul(x, x); if y & 1: result =
//    mul(result, x)) - the odd-bit path's back edge is the loop's, not an
//    exit (c00964);
//  - a long path explored one block after the other, finished by the
//    retries with more nodes (the governance proposals' hundreds of calls,
//    c00979 and three others; c00778).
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
    Asm& chain(const std::string& name, u32 n) {
        for (u32 i = 0; i < n; ++i) jump(name + std::to_string(i)).label(name + std::to_string(i));
        return *this;
    }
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

constexpr u8 STOP = 0x00, MUL = 0x02, AND = 0x16, ISZERO = 0x15, CALLDATALOAD = 0x35, SHR = 0x1c, POP = 0x50,
             SSTORE = 0x55, DUP1 = 0x80, DUP3 = 0x82, DUP4 = 0x83, SWAP1 = 0x90, SWAP2 = 0x91, SWAP3 = 0x92;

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

// a straight path of n blocks (a JUMPDEST, a PUSH3 of the next, a JUMP), a
// stop
Code straight(u32 blocks) {
    std::vector<u8> code;
    for (u32 k = 0; k < blocks; ++k) {
        const u32 next = 6 * (k + 1);
        code.insert(code.end(), {u8(0x5b), u8(0x62), u8(next >> 16), u8(next >> 8), u8(next), u8(0x56)});
    }
    code.insert(code.end(), {u8(0x5b), u8(0x00)});
    Asm a;
    a.code = code;
    return Code(a);
}

}  // namespace

TEST_CASE("r5 big paths: powu - both paths of the loop go back to its head through the routine's return (c00964)") {
    Fixture fx;
    // result = cd[64], x = cd[0], y = cd[32] on the stack, then
    //   while y != 0: x = mul(x, x); if y & 1: result = mul(result, x); y >>= 1
    //   sstore(0, result)
    // mul is a routine called from two places (a return address, a, b)
    Asm a;
    a.push(64).op(CALLDATALOAD).push(0).op(CALLDATALOAD).push(32).op(CALLDATALOAD);
    a.label("L");
    a.op(DUP1).op(ISZERO).jumpi("DONE");
    a.push("R1").op(DUP3).op(DUP1).jump("M");  // x = mul(x, x)
    a.label("R1").op(SWAP2).op(POP);
    a.op(DUP1).push(1).op(AND).jumpi("ODD");
    a.push(1).op(SHR).jump("L");
    a.label("ODD");
    a.push("R2").op(DUP4).op(DUP4).jump("M");  // result = mul(result, x)
    a.label("R2").op(SWAP3).op(POP);
    a.push(1).op(SHR).jump("L");
    a.label("DONE").op(POP).op(POP).push(0).op(SSTORE).op(STOP);
    a.label("M").op(MUL).op(SWAP1).op(0x56);  // mul; swap1; jump (to the return address)
    Code c(a);
    const vm::VmResult r = run(c);
    INFO(dump_trace(r.trace));
    CHECK(r.complete);
    CHECK(count_op(r.trace, Op::UNDEFINED) == 0);
    // one loop, its head's test, both paths back (the even one and the odd one),
    // the result stored once, at the exit
    CHECK(count_op(r.trace, Op::LABEL) == 1);
    CHECK(count_op(r.trace, Op::GOTO) == 2);
    CHECK(count_op(r.trace, Op::STORE) == 1);
    CHECK(r.loops.size() == 1);
}

TEST_CASE("r5 big paths: a path longer than the nodes limit is followed to its end, three tries at most") {
    Fixture fx;
    // 70,000 blocks: a node a step. The plain run and the joined one stop at
    // 20,000 nodes with one node to explore - the third, with 4 times the
    // nodes, finishes (the governance executes' hundreds of calls)
    {
        const Code c = straight(70000);
        const vm::VmResult r = run(c);
        CHECK(r.complete);
        CHECK(r.nodes > 2 * limits::MAX_NODE_COUNT);
        REQUIRE(r.trace.is_trace());
        CHECK(r.trace[r.trace.size() - 1].is(Op::STOP));
    }
    // more than the last try's nodes (8 times the limit): cut, as before, and bounded
    {
        const Code c = straight(limits::MAX_NODE_COUNT * 8 + 3000);
        const vm::VmResult r = run(c);
        CHECK(!r.complete);
        CHECK(count_op(r.trace, Op::UNDEFINED) >= 1);
    }
    // a caller's own limit: no retry
    {
        const Code c = straight(70000);
        vm::VmOptions o;
        o.max_nodes = limits::MAX_NODE_COUNT;
        CHECK(!run(c, o).complete);
    }
}
