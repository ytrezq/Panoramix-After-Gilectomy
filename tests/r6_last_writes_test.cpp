// Round 6 (package 38): a loop's last write known after it - the raw_args
// count regressions the strict baselines list for UniswapV2Router's
// swapTokensForExactTokens (repo_UniV2Router02, repo_PancakeRouterV2,
// uniswa211_UniswapV2Router01/02): the transfer's amount, amounts[0],
// printed as two slices of raw memory, `mem[32 * path.length + 192 len 28],
// Bytes(4, uint32(mem[32 * path.length + 220 len 4]))`.
//
// getAmountsIn fills amounts from its end: `amounts[i - 1] = f(amounts[i],
// ...)` for i from n - 1 down to 1, n = path.length >= 2 checked before the
// loop. The memory pass forgets the words a loop writes at a place made of
// its counter; but the last iteration (i = 1, the counter's last value less
// its step) wrote amounts[0], and nothing after that write in it writes
// memory: past the loop, that word holds what the last iteration wrote - a
// name set right before the write in the loop (`_4 = ...`, `mem[...] =
// _4`), read past the loop as `_4`. Only where the path's conditions say the
// body runs (trips > 0), the loop is left by its condition alone, the write
// is on every iteration's path to its CONTINUE (the body, and the branch
// that continues of the checks that end its lists) with no write of memory
// after it, and the name only where a read past the loop takes it.
// cleanup_vars keeps such a name where its value holds too (the write in
// the loop): the value isn't written out twice.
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
#include "simplify/internal.hpp"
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
        S::run_flags() = S::RunFlags{};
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

// a random world: calldata of words (small ones often: lengths that pass
// the checks)
struct World final : exec::SimpleHost {
    explicit World(u64 seed) {
        calldata.resize(4 + 32 * 6);
        for (usize i = 0; i < calldata.size(); ++i) {
            const u64 r = mix(seed * 1315423911u + i);
            calldata[i] = (i >= 4 && (i - 4) % 32 < 31 && (seed % 3) != 0) ? 0 : u8(r);
        }
        call_env.caller = Word256::of(0x1234);
        call_env.address = Word256::of(0x5678);
    }
};

std::string show(const exec::Outcome& o) {
    std::string s = exec::status_name(o.status);
    s += " data " + std::to_string(o.data.size());
    if (!o.note.empty()) s += " (" + o.note + ")";
    return s;
}

// t and u (a function's traces) run the same on n worlds: their ends, their effects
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

// the trace's variables installed in the algebra, as simplify_trace does
struct Vars {
    explicit Vars(Value trace, std::vector<Value> small = {}) {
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
        alg::set_variables(pairs, small);
    }
    ~Vars() { alg::clear_variables(); }
    Vars(const Vars&) = delete;
    Vars& operator=(const Vars&) = delete;
};

// the memory pass on the trace, checked by execution (the length at
// calldata 4 a small word: checked below 256 before any position reads it)
Value mems(const std::string& text) {
    Value t = V(text);
    Vars vars(t, {V("(calldataload 4)")});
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

// the lines (or nodes) of op in v, its nested lists searched
void nodes_of(Value v, Op op, std::vector<Value>& out) {
    if (!(v.is_expr() || v.is_list())) return;
    if (v.is_expr() && v.op() == op) out.push_back(v);
    for (Value a : v.args()) nodes_of(a, op, out);
}

// the last line of a trace
Value last(Value t) { return t.is_list() && t.size() > 0 ? t[t.size() - 1] : Value(); }

// the return's word, where it is a name: that name (NIL otherwise)
Value returned_name(Value t) {
    const Value r = last(t);
    if (!r.is(Op::RETURN) || r.size() < 1 || !r[0].is(Op::SIZED, 2) || !r[0][1].is_name()) return Value();
    return r[0][1];
}

// the n >= 2 and n <= 255 checks of getAmountsIn's path (n = cd[4])
const std::string kChecks =
    "(if (lt (calldataload 4) 2) {(revert None)} {}) (if (gt (calldataload 4) 255) {(revert None)} {}) ";
// amounts[n - 1] = cd[36] (amounts' words from 192 on)
const std::string kFirst = "(setmem (range (add 160 (mul 32 (calldataload 4))) 32) (sized 32 (calldataload 36))) ";
// the loop: i from n - 1 down to 1, amounts[i - 1] = amounts[i] * 3 + 1
// (BODY: the lines before the write)
std::string loop(const std::string& before = "", const std::string& after = "") {
    return "(while loop1 {" + before +
           "(setmem (range (add 160 (mul 32 loop1)) 32) (sized 32 (add 1 (mul 3 (mem (range (add 192 (mul 32 loop1)) 32)))))) " +
           after + "(continue loopid1 [(setvar loop1 (add -1 loop1))])} loopid1 [(setvar loop1 (add -1 (calldataload 4)))]) ";
}

}  // namespace

TEST_CASE("r6 last writes: the word a loop's last iteration writes is known past the loop (getAmountsIn's amounts[0])") {
    Fixture fx;
    // amounts[0], at 192, read past the loop: the name set before the
    // write in the loop - the line before the write is that name's SETVAR
    Value u = mems("{" + kChecks + kFirst + loop() + "(return (mem (range 192 32)))}");
    const Value name = returned_name(u);
    REQUIRE_MESSAGE(!name.nil(), dump_trace(u));
    std::vector<Value> sets, writes;
    nodes_of(u, Op::SETVAR, sets);
    nodes_of(u, Op::SETMEM, writes);
    bool set = false, written = false;
    for (Value s : sets) set = set || (s[0] == name && has_op(s[1], Op::MEM));
    for (Value w : writes) written = written || w[1] == name;
    CHECK_MESSAGE(set, dump_trace(u));
    CHECK_MESSAGE(written, dump_trace(u));
    // the name is kept by cleanup_vars where its value holds (the write in
    // the loop reads it, the value not written out twice)
    const Value v = S::cleanup_vars(u);
    std::vector<Value> writes2;
    nodes_of(v, Op::SETMEM, writes2);
    bool still = false;
    for (Value w : writes2) still = still || w[1] == name;
    CHECK_MESSAGE(still, dump_trace(v));
    CHECK_MESSAGE(returned_name(v) == name, dump_trace(v));
    CHECK(same_runs(u, v));
}

TEST_CASE("r6 last writes: not where the loop may not run, a write past it, a continue before it") {
    Fixture fx;
    // no n >= 2 check: the loop may not run (n = 1), amounts[0] is then
    // what was there before - unknown
    Value u = mems("{(if (gt (calldataload 4) 255) {(revert None)} {}) (if (iszero (calldataload 4)) {(revert None)} {}) " +
                   kFirst + loop() + "(return (mem (range 192 32)))}");
    CHECK_MESSAGE(has_op(last(u), Op::MEM), dump_trace(u));
    // a write of memory after it in the iteration (one that may meet it)
    u = mems("{" + kChecks + kFirst + loop("", "(setmem (range (mul 32 (calldataload 68)) 32) (sized 32 5)) ") +
             "(return (mem (range 192 32)))}");
    CHECK_MESSAGE(has_op(last(u), Op::MEM), dump_trace(u));
    // a CONTINUE before it: an iteration may skip the write
    u = mems("{" + kChecks + kFirst +
             loop("(if (eq loop1 (calldataload 68)) {(continue loopid1 [(setvar loop1 (add -1 loop1))])} {}) ") +
             "(return (mem (range 192 32)))}");
    CHECK_MESSAGE(has_op(last(u), Op::MEM), dump_trace(u));
    // a read of another word (amounts[1], the iteration before's): raw
    u = mems("{" + kChecks + kFirst + loop() + "(return (mem (range 224 32)))}");
    CHECK_MESSAGE(has_op(last(u), Op::MEM), dump_trace(u));
}

TEST_CASE("r6 last writes: the write past checks that end the body's lists, a value the loop leaves") {
    Fixture fx;
    // the body as the VM leaves it: the write in the branch that goes on of
    // a check (its other branch reverts), the CONTINUE after it there
    const std::string nested =
        "(while loop1 {(if (gt (mem (range (add 192 (mul 32 loop1)) 32)) 1000000) "
        "{(setmem (range (add 160 (mul 32 loop1)) 32) (sized 32 (add 1 (mul 3 (mem (range (add 192 (mul 32 loop1)) 32)))))) "
        "(continue loopid1 [(setvar loop1 (add -1 loop1))])} {(revert None)})} "
        "loopid1 [(setvar loop1 (add -1 (calldataload 4)))]) ";
    Value u = mems("{" + kChecks + kFirst + nested + "(return (mem (range 192 32)))}");
    CHECK_MESSAGE(!returned_name(u).nil(), dump_trace(u));
    // a value no iteration changes: itself, no name
    const std::string zero =
        "(while loop1 {(setmem (range (add 160 (mul 32 loop1)) 32) (sized 32 (calldataload 100))) "
        "(continue loopid1 [(setvar loop1 (add -1 loop1))])} loopid1 [(setvar loop1 (add -1 (calldataload 4)))]) ";
    u = mems("{" + kChecks + kFirst + zero + "(return (mem (range 192 32)))}");
    CHECK_MESSAGE(last(u) == V("(return (sized 32 (calldataload 100)))"), dump_trace(u));
    // a loop going up (getAmountsOut): i from 0 below n - 1, amounts[i + 1]
    // = f(amounts[i]) - amounts[n - 1] at 160 + 32 n past it
    const std::string up =
        "(setmem (range 192 32) (sized 32 (calldataload 36))) "
        "(while (lt loop1 (add -1 (calldataload 4))) {(setmem (range (add 224 (mul 32 loop1)) 32) "
        "(sized 32 (add 7 (mem (range (add 192 (mul 32 loop1)) 32))))) "
        "(continue loopid1 [(setvar loop1 (add 1 loop1))])} loopid1 [(setvar loop1 0)]) ";
    u = mems("{" + kChecks + up + "(return (mem (range (add 160 (mul 32 (calldataload 4))) 32)))}");
    CHECK_MESSAGE(!returned_name(u).nil(), dump_trace(u));
}
