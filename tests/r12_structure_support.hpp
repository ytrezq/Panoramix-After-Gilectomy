// The r12_structure tests' tools: hand-made bytecode assembled with labels,
// its exploration by the VM, the text of the whole pipeline - and that text
// run by its interpreter as evmone runs the code.
#pragma once

#include <doctest/doctest.h>

#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "core/budget.hpp"
#include "core/context.hpp"
#include "core/contract.hpp"
#include "core/dump.hpp"
#include "core/smallvec.hpp"
#include "driver/pipeline.hpp"
#include "evm/decoder.hpp"
#include "validate/calls.hpp"
#include "validate/evm_runner.hpp"
#include "validate/text_interp.hpp"
#include "validate/text_parser.hpp"
#include "vm/flow.hpp"
#include "vm/vm.hpp"

namespace r12s {

using namespace pan;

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

inline constexpr u8 STOP = 0x00, ADD = 0x01, SUB = 0x03, LT = 0x10, EQ = 0x14, ISZERO = 0x15, CALLDATALOAD = 0x35,
                    POP = 0x50, MLOAD = 0x51, MSTORE = 0x52, SLOAD = 0x54, SSTORE = 0x55, JUMP = 0x56, JUMPI = 0x57,
                    GAS = 0x5a, DUP1 = 0x80, DUP2 = 0x81, DUP3 = 0x82, SWAP1 = 0x90, SWAP2 = 0x91, RETURN = 0xf3,
                    REVERT = 0xfd;

// EVM code with labels: a JUMPDEST at each label, a PUSH2 of a label's pc
struct Asm {
    std::vector<u8> code;
    std::map<std::string, u32> labels;
    std::vector<std::pair<u32, std::string>> fixups;

    Asm& op(u8 b) {
        code.push_back(b);
        return *this;
    }
    Asm& ops(std::initializer_list<u8> bytes) {
        code.insert(code.end(), bytes);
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
    Asm& jump(const std::string& l) { return push(l).op(JUMP); }
    Asm& jumpi(const std::string& l) { return push(l).op(JUMPI); }
    // n blocks one after the other (a path that takes n steps)
    Asm& chain(const std::string& name, u32 n) {
        for (u32 i = 0; i < n; ++i) jump(name + std::to_string(i)).label(name + std::to_string(i));
        return *this;
    }
    Asm& cd(u32 at) { return push(at).op(CALLDATALOAD); }
    Asm& store(u32 slot, u64 v) { return push(v).push(slot).op(SSTORE); }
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

struct Code {
    std::vector<u8> bytes;
    CodeMap map;
    ContractShared shared;
    explicit Code(const Asm& a) : bytes(a.bytes()), map(analyse(bytes)) {
        shared.code = bytes;
        shared.map = &map;
    }
};

// the exploration of the code from its first instruction
inline vm::VmResult run_at(const Code& c, vm::VmOptions o = {}) {
    FunctionInfo f;
    f.kind = FunctionInfo::Kind::Fallback;
    f.entry_pc = 0;
    return vm::run_function(c.shared, f, o);
}

inline vm::VmResult run_joined(const Code& c, u32 max_nodes = 0) {
    vm::VmOptions o;
    o.joins = true;
    o.max_nodes = max_nodes;
    return run_at(c, o);
}

inline usize count_op(Value v, Op op) {
    if (!(v.is_expr() || v.is_list())) return 0;
    usize n = v.is_expr() && v.op() == op ? 1 : 0;
    for (Value a : v.args()) n += count_op(a, op);
    return n;
}

// the text of the whole contract
inline std::string text_of(const Asm& a) {
    DecompileOptions o;
    o.color = false;
    return driver::decompile(a.bytes(), o).text;
}

inline usize count_of(std::string_view text, std::string_view what) {
    usize n = 0;
    for (usize at = text.find(what); at != std::string_view::npos; at = text.find(what, at + what.size())) ++n;
    return n;
}

// The text of the contract parsed whole, and each call - its calldata these
// words, from byte 0 - run from it as evmone runs the code: the end, its
// data, the storage, the events.
inline void runs_as_evm(const Asm& a, const std::vector<std::vector<u64>>& calls) {
    const std::vector<u8> made = a.bytes();
    const validate::Bytes code(made.begin(), made.end());
    const std::string text = text_of(a);
    INFO(text);
    const validate::text::Program program = validate::text::parse(text);
    for (const auto& e : program.errors) MESSAGE(e);
    CHECK(program.errors.empty());
    const validate::SeededWorld world{validate::WorldConfig{.seed = 1, .random = false}};
    for (const auto& words : calls) {
        validate::CallContext call;
        for (const u64 w : words)
            for (int i = 31; i >= 0; --i) call.calldata.push_back(u8(i < 8 ? w >> (8 * i) : 0));
        validate::EvmRunner runner{code};
        validate::text::Interpreter interp{program};
        validate::State evm{world, world.contract_address(), code}, mine{world, world.contract_address(), code};
        const validate::Effects e = runner.run(evm, call), m = interp.run(mine, call);
        CHECK(!e.end.inconclusive());
        const auto c = validate::compare(e, m);
        CHECK_MESSAGE(c.verdict == validate::Verdict::same,
                      validate::hex(call.calldata) << ": " << c.message << "\nevm:\n"
                                                   << validate::to_string(e) << "text:\n"
                                                   << validate::to_string(m));
    }
}

}  // namespace r12s
