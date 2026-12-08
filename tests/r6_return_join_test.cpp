// Round 6 (package 38): a piece a condition changes, written again with
// that condition (mems.cpp constrained) - the raw_args count regression the
// strict baselines list for repo_BSC_target unknown3ecba7f8 (`args caller,
// mem[160]`, 10 raw arguments where the old texts had 8), r6_35's candidate.
//
// A call's optional return value: its first word copied at p, `mem[p len
// min(32, return_data.size)]`, then `if not return_data.size: ... else:
// ...` (the token's transfer returning nothing, or a bool checked). In the
// branch where return_data.size is 0, the piece is written again as the
// copy of return_data.size bytes - which, decided without the condition,
// may reach any word: every word of memory was lost past the join. Decided
// with it, the copy has no bytes there, and the words the function wrote
// before the call (BSC_target's mem[160] = _param6) are known past the join.
//
// Each memory pass is checked by running the trace before and after in the
// trace machine on random worlds.
#include <doctest/doctest.h>

#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "algebra/construct.hpp"
#include "algebra/ranges.hpp"
#include "core/budget.hpp"
#include "core/context.hpp"
#include "core/contract.hpp"
#include "core/dump.hpp"
#include "core/order.hpp"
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

// a random world: calldata words, a call's answer of 0, 32 or 64 bytes
struct World final : exec::SimpleHost {
    explicit World(u64 seed) {
        calldata.resize(4 + 32 * 4);
        for (usize i = 0; i < calldata.size(); ++i) calldata[i] = u8(mix(seed * 1315423911u + i));
        call_env.caller = Word256::of(0x1234);
        call_env.address = Word256::of(0x5678);
        std::vector<u8> data(32 * (seed % 3), 0);
        if (!data.empty()) data[31] = u8(seed % 2);
        call_answer = exec::CallResult{true, data};
    }
};

std::string show(const exec::Outcome& o) {
    std::string s = exec::status_name(o.status);
    s += " data " + std::to_string(o.data.size());
    if (!o.note.empty()) s += " (" + o.note + ")";
    return s;
}

bool same_runs(Value t, Value u, int n = 48) {
    FunctionInfo fn;
    fn.kind = FunctionInfo::Kind::Selector;
    exec::Program p;
    exec::Machine m(p);
    for (int s = 0; s < n; ++s) {
        World w1{u64(s)}, w2{u64(s)};
        const exec::Outcome a = m.run(w1, fn, t), b = m.run(w2, fn, u);
        if (a.status == exec::Status::Bug || b.status == exec::Status::Bug) {
            MESSAGE("bug: " << show(a) << " / " << show(b));
            return false;
        }
        if (a.status == exec::Status::Exhausted || b.status == exec::Status::Exhausted) continue;
        if (a.status != b.status || a.data != b.data || w1.effects != w2.effects) {
            MESSAGE("world " << s << ": " << show(a) << " vs " << show(b));
            return false;
        }
    }
    return true;
}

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

Value mems(const std::string& text) {
    Value t = V(text);
    Vars vars(t);
    Value u = S::cleanup_mems(t);
    CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
    return u;
}

bool has_op(Value v, Op op) {
    if (!(v.is_expr() || v.is_list())) return false;
    if (v.is_expr() && v.op() == op) return true;
    for (Value a : v.args())
        if (has_op(a, op)) return true;
    return false;
}

Value last(Value t) { return t.is_list() && t.size() > 0 ? t[t.size() - 1] : Value(); }

// the token's transfer: its optional bool copied at 0, then checked
const std::string kCall =
    "(call 1 (gas 1) 0xbeef 0 (sized 4 0xa9059cbb) (sized 32 caller)) "
    "(setmem (range 0 (min 32 (returndatasize 1))) (returndata_bytes 1 0 (min 32 (returndatasize 1)))) ";
const std::string kJoin =
    "(if (iszero (returndatasize 1)) {(setvar tmp5 (iszero (extcodesize 0xbeef)))} "
    "{(setvar tmp5 (iszero (eq (mem (range 0 32)) 1)))}) (if tmp5 {(revert None)} {}) ";

}  // namespace

TEST_CASE("r6 return join: the words written before a call's optional return value known past its join") {
    Fixture fx;
    // the word at 160 written before the call: known past the join
    Value u = mems("{(setmem (range 160 32) (sized 32 (calldataload 4))) " + kCall + kJoin +
                   "(log1 (data (sized 32 (mem (range 160 32)))) 7)}");
    CHECK_MESSAGE(last(u) == V("(log1 (data (sized 32 (calldataload 4))) 7)"), dump_trace(u));
    // ... a word the copy may reach (at 16): raw
    u = mems("{(setmem (range 16 32) (sized 32 (calldataload 4))) " + kCall + kJoin +
             "(log1 (data (sized 32 (mem (range 16 32)))) 7)}");
    CHECK_MESSAGE(has_op(last(u), Op::MEM), dump_trace(u));
}
