// What the round 12 storage tests share: hand-made traces through the
// storage analysis, run by the trace machine before and after it on storage
// worlds (the same ends, the same writes), and the text of its forms.
#pragma once

#include <doctest/doctest.h>

#include <optional>
#include <string>
#include <vector>

#include "core/budget.hpp"
#include "core/context.hpp"
#include "core/contract.hpp"
#include "core/dump.hpp"
#include "core/evmint.hpp"
#include "exec/machine.hpp"
#include "output/output.hpp"
#include "output/print.hpp"
#include "storage/storage.hpp"

namespace r12_storage {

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

// a world of random storage words (small ones in odd worlds: a loop's
// counter ends, an array's length) and a calldata of four words
class World final : public exec::SimpleHost {
public:
    World(u64 seed, u32 selector) : seed_(seed) {
        calldata = {u8(selector >> 24), u8(selector >> 16), u8(selector >> 8), u8(selector)};
        for (int i = 0; i < 4; ++i) {
            u8 w[32];
            Word256::of(seed & 2 ? (seed >> 1) * u64(i + 1) % 5 : 0x1234567 * u64(i + 1) + seed).to_be(w);
            calldata.insert(calldata.end(), w, w + 32);
        }
        call_env.caller = Word256{{0xaaaabbbbccccddddull + seed, 0x1111, 0x22, 0}};
    }
    Word256 initial(const Word256& slot) override {
        u8 buf[32];
        slot.to_be(buf);
        Word256 h = exec::keccak256(std::span<const u8>(buf, 32));
        h.limb[0] ^= seed_;
        return seed_ & 1 ? Word256::of(h.limb[0] & 7) : h;
    }

private:
    u64 seed_;
};

inline bool same_effects(exec::SimpleHost& a, exec::SimpleHost& b) {
    auto events = [](const exec::SimpleHost& h) {
        std::vector<exec::SimpleHost::Effect> e;
        for (const auto& x : h.effects)
            if (!std::holds_alternative<exec::SimpleHost::Sstore>(x)) e.push_back(x);
        return e;
    };
    if (events(a) != events(b)) return false;
    for (const auto* h : {&a, &b})
        for (const auto& [slot, value] : h->storage) {
            (void)value;
            if (a.sload(slot) != b.sload(slot)) return false;
        }
    return true;
}

// a function of four params, the calldata's words (param0 .. param3)
inline FunctionInfo fn(u32 selector, std::string_view trace) {
    FunctionInfo f;
    f.kind = FunctionInfo::Kind::Selector;
    f.selector = selector;
    f.entry.selector = selector;
    for (u32 k = 0; k < 4; ++k) {
        ParamInfo p;
        p.calldata_offset = 4 + 32 * k;
        f.params.push_back(p);
    }
    f.trace = V(trace);
    return f;
}

struct Analysed {
    std::vector<FunctionInfo> before, after;
    std::shared_ptr<const StorageLayout> layout;
};

inline Analysed analyse(std::vector<FunctionInfo> fns) {
    Analysed a;
    a.before = fns;
    a.after = fns;
    ContractShared shared;
    std::vector<FunctionInfo> internals;
    a.layout = storage::analyse(a.after, internals, shared);
    return a;
}

// every function, raw and rewritten, the same in 16 worlds
inline void same_runs(const Analysed& a) {
    REQUIRE(a.before.size() == a.after.size());
    for (usize i = 0; i < a.before.size(); ++i) {
        exec::Program p0, p1;
        p0.functions = a.before;
        p1.functions = a.after;
        p1.layout = a.layout.get();
        exec::Machine m0(p0), m1(p1);
        for (u64 seed = 0; seed < 16; ++seed) {
            World w0(seed, a.before[i].selector), w1(seed, a.before[i].selector);
            const exec::Outcome o0 = m0.run(w0, a.before[i]);
            const exec::Outcome o1 = m1.run(w1, a.after[i]);
            INFO("function ", i, " seed ", seed, ": ", dump(a.after[i].trace), " / ", o0.note, " / ", o1.note);
            CHECK(o0.status != exec::Status::Bug);
            CHECK(o1.status != exec::Status::Bug);
            CHECK(o0.status == o1.status);
            CHECK(o0.data == o1.data);
            CHECK(same_effects(w0, w1));
        }
    }
}

inline bool has(Value v, Value part) {
    if (v == part) return true;
    for (Value c : v.children())
        if (has(c, part)) return true;
    return false;
}

inline bool has_op(Value v, Op op) {
    if (v.is(op)) return true;
    for (Value c : v.children())
        if (has_op(c, op)) return true;
    return false;
}

// the lines of the function i as they print (its parameters _param1...)
inline std::string text(const Analysed& a, usize i) {
    const output::TraceContext c{&a.after[i], nullptr, false, a.layout.get(), nullptr};
    return output::print_trace(a.after[i].trace, c);
}

// the `def storage:` block
inline std::string storage_text(const StorageLayout& l) {
    output::detail::Out o(false);
    const output::detail::ContractNames names = output::detail::contract_names(&l, nullptr, nullptr);
    output::detail::storage_block(o, names);
    return o.s;
}

}  // namespace r12_storage
