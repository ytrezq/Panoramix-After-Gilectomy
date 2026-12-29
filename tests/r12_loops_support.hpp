// The harness of round 12's loop tests (r12_loops_*_test.cpp): a trace given
// as text, a pass on it, both run in the trace machine on the same worlds.
#pragma once

#include <doctest/doctest.h>

#include <algorithm>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "algebra/ranges.hpp"
#include "core/budget.hpp"
#include "core/context.hpp"
#include "core/contract.hpp"
#include "core/dump.hpp"
#include "core/evmint.hpp"
#include "core/order.hpp"
#include "exec/machine.hpp"
#include "loops/loops.hpp"
#include "simplify/simplify.hpp"

namespace r12 {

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

inline u64 mix(u64 x) {
    x ^= x >> 33;
    x *= 0xff51afd7ed558ccdull;
    x ^= x >> 33;
    x *= 0xc4ceb9fe1a85ec53ull;
    x ^= x >> 33;
    return x;
}

// a call of six words - small numbers in the first two (0 to 11, the seed's:
// lengths, counters), random ones after -, a random storage of small numbers
struct World final : exec::SimpleHost {
    u64 seed;
    // the storage's words random ones, all their bytes (packed values)
    static inline bool full_words = false;
    // each call answers a string of seed % 40 bytes: its place, its length, the bytes
    static inline bool strings = false;
    explicit World(u64 s) : seed(s) {
        if (strings) {
            std::vector<u8> r(128);
            r[31] = 32;
            r[63] = u8(seed % 40);
            for (usize i = 64; i < 64 + seed % 40; ++i) r[i] = u8(mix(seed * 77u + i));
            call_answer = exec::CallResult{true, r};
        }
        calldata.resize(4 + 32 * 6);
        for (usize i = 4 + 64; i < calldata.size(); ++i) calldata[i] = u8(mix(seed * 1315423911u + i));
        calldata[4 + 31] = u8(seed % 12);
        calldata[4 + 63] = u8(mix(seed) % 12);
    }
    Word256 initial(const Word256& slot) override {
        u8 b[32];
        slot.to_be(b);
        u64 h = seed;
        for (u8 x : b) h = mix(h ^ x);
        if (!full_words) return Word256::of(h % 7);
        Word256 w;
        for (int k = 0; k < 4; ++k) w.limb[k] = mix(h + u64(k) * 0x9e3779b97f4a7c15ull);
        return w;
    }
};

inline bool same_runs(Value t, Value u, int n = 60) {
    FunctionInfo fn;
    fn.kind = FunctionInfo::Kind::Selector;
    exec::Program p;
    exec::Machine m(p);
    for (int s = 0; s < n; ++s) {
        World w1{u64(s)}, w2{u64(s)};
        const exec::Outcome a = m.run(w1, fn, t), b = m.run(w2, fn, u);
        if (a.status == exec::Status::Bug || b.status == exec::Status::Bug || a.status != b.status || a.data != b.data ||
            w1.effects != w2.effects) {
            MESSAGE("world " << s << ": " << exec::status_name(a.status) << " " << a.note << " / " << exec::status_name(b.status)
                             << " " << b.note);
            return false;
        }
    }
    return true;
}

// the trace's variables installed in the algebra (as simplify_trace does)
struct Vars {
    explicit Vars(Value trace) {
        std::vector<std::pair<Value, Value>> pairs;
        std::vector<Value> todo{trace};
        while (!todo.empty()) {
            Value v = todo.back();
            todo.pop_back();
            if (!(v.is_list() || v.is_expr())) continue;
            if (v.is(Op::SETVAR, 2)) {
                const std::pair<Value, Value> p{v[0], v[1]};
                if (std::find(pairs.begin(), pairs.end(), p) == pairs.end()) pairs.push_back(p);
                continue;
            }
            if (v.is_expr() && !has(v.op(), LINE)) continue;
            for (Value x : v.children()) todo.push_back(x);
        }
        std::sort(pairs.begin(), pairs.end(), [](const auto& a, const auto& b) {
            const int c = compare(a.first, b.first);
            return c != 0 ? c < 0 : compare(a.second, b.second) < 0;
        });
        alg::set_variables(pairs, {});
    }
    ~Vars() { alg::clear_variables(); }
    Vars(const Vars&) = delete;
    Vars& operator=(const Vars&) = delete;
};

inline u32 count_op(Value v, Op op) {
    if (!(v.is_expr() || v.is_list())) return 0;
    u32 n = v.is(op) ? 1 : 0;
    for (Value a : v.children()) n += count_op(a, op);
    return n;
}
inline bool has_op(Value v, Op op) { return count_op(v, op) != 0; }

// the pass on the trace, both run
template <class F>
Value passed(const std::string& text, F&& pass) {
    const Value t = V(text.c_str());
    Vars vars(t);
    const Value u = pass(t);
    INFO(text << "\n->\n" << dump_trace(u));
    CHECK(same_runs(t, u));
    return u;
}

// the pass on the trace in its normal form (as the rounds' are)
template <class F>
auto normal(F pass) {
    return [pass](Value t) { return pass(simplify::simplify_exps(t)); };
}

inline Value setmems(Value t) { return loops::loops_to_setmems(t); }
inline Value unrolls(Value t) {
    loops::RewriteOptions o;
    o.unroll = true;
    return loops::loops_to_setmems(t, o);
}
inline Value whole(Value t) { return simplify::simplify_trace(t); }

}  // namespace r12
