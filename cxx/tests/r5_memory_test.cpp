// Round 5, package 05: small memory forms the review of tranche 2 found
// (corpus/review/t02), each checked by execution in lot 11's trace machine.
//
//  - Of the ABI readings of a data with heads of several sizes, the one
//    whose offsets are all the others' (c00627's flashLoan arguments, its
//    token an address word: a head of 4 words and 3 tails, not of 6 or 8).
#include <doctest/doctest.h>

#include <algorithm>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "core/budget.hpp"
#include "core/context.hpp"
#include "core/dump.hpp"
#include "core/evmint.hpp"
#include "core/order.hpp"
#include "algebra/ranges.hpp"
#include "exec/machine.hpp"
#include "loops/loops.hpp"
#include "output/output.hpp"
#include "simplify/effects.hpp"
#include "simplify/simplify.hpp"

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

u64 mix(u64 x) {
    x ^= x >> 33;
    x *= 0xff51afd7ed558ccdull;
    x ^= x >> 33;
    x *= 0xc4ceb9fe1a85ec53ull;
    x ^= x >> 33;
    return x;
}

// a random world: storage words from the slot, calldata of words, call answers
struct World final : exec::SimpleHost {
    explicit World(u64 seed) : seed_(seed) {
        calldata.resize(4 + 32 * 6);
        for (usize i = 0; i < calldata.size(); ++i) calldata[i] = u8(mix(seed * 1315423911u + i));
        call_env.caller = Word256::of(0x1234);
        call_env.address = Word256::of(0x5678);
        call_answer = exec::CallResult{(seed % 2) == 0, std::vector<u8>(seed % 5 == 0 ? 0 : 64, u8(seed))};
    }
    Word256 initial(const Word256& slot) override {
        u8 b[32];
        slot.to_be(b);
        u64 h = seed_;
        for (u8 x : b) h = mix(h ^ x);
        Word256 w{};
        w.limb[0] = h;
        w.limb[2] = mix(h);
        return w;
    }

private:
    u64 seed_;
};

std::string show(const exec::Outcome& o) {
    std::string s = exec::status_name(o.status);
    s += " data " + std::to_string(o.data.size());
    if (!o.note.empty()) s += " (" + o.note + ")";
    return s;
}

// t and u (a function's traces) run the same on n worlds: their ends, their effects
bool same_runs(Value t, Value u, FunctionInfo::Kind kind = FunctionInfo::Kind::Selector, int n = 32) {
    FunctionInfo fn;
    fn.kind = kind;
    exec::Program p;
    exec::Machine m(p);
    for (int s = 0; s < n; ++s) {
        World w1{u64(s)}, w2{u64(s)};
        const exec::Outcome a = m.run(w1, fn, t), b = m.run(w2, fn, u);
        if (a.status == exec::Status::Bug || b.status == exec::Status::Bug) {
            MESSAGE("bug: " << show(a) << " / " << show(b));
            return false;
        }
        if (a.status != b.status || a.data != b.data || w1.effects != w2.effects) {
            MESSAGE("world " << s << ": " << show(a) << " vs " << show(b));
            return false;
        }
    }
    return true;
}

// the trace's variables installed in the algebra, as lot 7's simplify_trace
// does (the loop rewrites' inductions read them)
struct Vars {
    explicit Vars(Value trace) {
        std::vector<std::pair<Value, Value>> pairs;
        std::vector<Value> todo{trace};
        while (!todo.empty()) {
            Value v = todo.back();
            todo.pop_back();
            if (!(v.is_list() || v.is_expr())) continue;
            if (v.is(Op::SETVAR, 2)) {
                std::pair<Value, Value> p{v[0], v[1]};
                if (std::find(pairs.begin(), pairs.end(), p) == pairs.end()) pairs.push_back(p);
                continue;
            }
            if (v.is_expr() && !has(v.op(), LINE)) continue;
            for (Value x : v.children()) todo.push_back(x);
        }
        std::sort(pairs.begin(), pairs.end(), [](const auto& a, const auto& b) {
            int c = compare(a.first, b.first);
            return c != 0 ? c < 0 : compare(a.second, b.second) < 0;
        });
        alg::set_variables(pairs, {});
    }
    ~Vars() { alg::clear_variables(); }
    Vars(const Vars&) = delete;
    Vars& operator=(const Vars&) = delete;
};

// the pass on the trace, checked by execution: what it made
[[maybe_unused]] Value checked(const char* text, Value (*pass)(Value)) {
    Value t = V(text);
    Vars vars(t);
    Value u = pass(t);
    CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
    return u;
}

[[maybe_unused]] bool has_op(Value v, Op op) {
    if (!(v.is_expr() || v.is_list())) return false;
    if (v.is_expr() && v.op() == op) return true;
    for (Value a : v.args())
        if (has_op(a, op)) return true;
    return false;
}

// the last line of a trace (its RETURN here) reads memory
[[maybe_unused]] bool last_reads_memory(Value t) { return t.is_list() && t.size() > 0 && has_op(t[t.size() - 1], Op::MEM); }

// e is x or holds it
[[maybe_unused]] bool mentions_value(Value e, Value x) {
    if (e == x) return true;
    if (!(e.is_expr() || e.is_list())) return false;
    for (Value a : e.args())
        if (mentions_value(a, x)) return true;
    return false;
}

[[maybe_unused]] Value mems(Value t) { return simplify::cleanup_mems(t); }
[[maybe_unused]] Value setmems(Value t) { return loops::loops_to_setmems(t); }
[[maybe_unused]] Value whole(Value t) { return simplify::simplify_trace(t); }

}  // namespace

TEST_CASE("r5 memory: of the ABI readings of several head sizes, the one with every offset of the others") {
    Fixture f;
    // c00627's flashLoan(recipient, tokens, amounts, userData), the token an
    // address word now that its memory is known: a head of 4 words and 3
    // tails - also a head of 6 words (128 a word pointing into it) and 2
    // tails, or of 8 and 1: the reading of 4, whose offsets are all of theirs
    Value u = checked("{(return (data (sized 32 caller) (sized 32 128) (sized 32 192) (sized 32 256) (sized 32 1) (sized 32"
                      " (mask_shl 160 0 0 (calldataload 4))) (sized 32 1) (sized 32 (calldataload 36)) (sized 32 32) (sized 32"
                      " 0)))}",
                      simplify::postprocess_exps);
    REQUIRE(u[0][0].is(Op::DATA));
    CHECK(u[0][0].size() == 4);
    CHECK(u[0][0][1].is(Op::ARR));
    CHECK(u[0][0][2].is(Op::ARR));
    CHECK(u[0][0][3].is(Op::ARR));
    // two readings neither of which has the other's offsets: as it is
    u = checked("{(return (data (sized 32 caller) (sized 32 64) (sized 32 128) (sized 32 1) (sized 32 2) (sized 32 3) (sized"
                " 32 4)))}",
                simplify::postprocess_exps);
    CHECK_FALSE(has_op(u, Op::ARR));
}
