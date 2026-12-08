// Round 6 (package 35): a word of memory holding a slot's value that a line
// stores anew - the raw_log count regressions of the strict baselines in
// aave311 StableDebtToken's mint (`log Mint(... avgStableRate=uint128(...
// _72 * mem[352] ...))`).
//
// The struct of memory keeps the old averageStableRate (mem[352] =
// averageStableRate), the store of the slot comes, the event reads the word:
// it holds the value of before the store. The variable that read the word
// (`_81 = mem[352]`) is put in its place by the first cleanup_vars (no write
// of the word between), before the memory pass knows the word holds the
// slot's value; past the store, no name held it. The memory pass now sets a
// variable to the word's value right before a line that surely stores the
// slot (a store of it, a loop that stores it) - a word some line reads, no
// name holding it already - and the reads past the line get that name.
// Each memory pass is checked by running the trace before and after in the
// trace machine on random worlds.
#include <doctest/doctest.h>

#include <algorithm>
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
bool same_runs(Value t, Value u, int n = 32) {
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
        if (a.status != b.status || a.data != b.data || w1.effects != w2.effects) {
            MESSAGE("world " << s << ": " << show(a) << " vs " << show(b));
            return false;
        }
    }
    return true;
}

// the trace's variables installed in the algebra, as simplify_trace does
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

// the memory pass on the trace, checked by execution: what it made
Value mems(const std::string& text) {
    Value t = V(text);
    Vars vars(t);
    Value u = simplify::cleanup_mems(t);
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

// the last line of a trace
Value last(Value t) { return t.is_list() && t.size() > 0 ? t[t.size() - 1] : Value(); }

// the SETVARs of the trace's top level setting a name to v
int setvars_to(Value t, Value v) {
    int n = 0;
    for (Value l : t.args()) n += l.is(Op::SETVAR, 2) && l[1] == v;
    return n;
}

}  // namespace

TEST_CASE("r6 state words: a word holding a slot's value, read past the slot's store, is a variable set before it") {
    Fixture fx;
    // StableDebtToken's mint: mem[352] = averageStableRate, the rate stored
    // anew from it, the event's data the word - the old rate
    const Value rate = V("(storage 128 0 58)");
    Value u = mems("{(setmem (range 352 32) (sized 32 (storage 128 0 58))) "
                   "(store 128 0 58 (mask_shl 128 0 0 (add 1 (mem (range 352 32))))) "
                   "(log1 (data (sized 32 (mem (range 352 32)))) 7)}");
    CHECK_MESSAGE(!has_op(last(u), Op::MEM), dump_trace(u));
    CHECK_MESSAGE(setvars_to(u, rate) == 1, dump_trace(u));
    // the name is set right before the store
    bool before = false;
    for (u32 i = 0; i + 1 < u.size(); ++i)
        before = before || (u[i].is(Op::SETVAR, 2) && u[i][1] == rate && u[i + 1].is(Op::STORE));
    CHECK_MESSAGE(before, dump_trace(u));
    // ... not where no line reads the word after: no name made
    u = mems("{(setmem (range 352 32) (sized 32 (storage 128 0 58))) "
             "(store 128 0 58 (add 1 (storage 128 0 58))) (stop)}");
    CHECK_MESSAGE(setvars_to(u, rate) == 0, dump_trace(u));
    // ... nor where the store doesn't change it (another slot): the slot's read
    u = mems("{(setmem (range 352 32) (sized 32 (storage 128 0 58))) "
             "(store 256 0 59 (calldataload 4)) "
             "(log1 (data (sized 32 (mem (range 352 32)))) 7)}");
    CHECK_MESSAGE(setvars_to(u, rate) == 0, dump_trace(u));
    CHECK_MESSAGE(last(u) == V("(log1 (data (sized 32 (storage 128 0 58))) 7)"), dump_trace(u));
    // ... nor where a store may write it (another key's element of the
    // mapping it is an element of): unknown as before
    const Value elem = V("(storage 256 0 (sha3 (data (sized 32 caller) (sized 32 4))))");
    u = mems("{(setmem (range 352 32) (sized 32 (storage 256 0 (sha3 (data (sized 32 caller) (sized 32 4)))))) "
             "(store 256 0 (sha3 (data (sized 32 (calldataload 4)) (sized 32 4))) 5) "
             "(log1 (data (sized 32 (mem (range 352 32)))) 7)}");
    CHECK_MESSAGE(setvars_to(u, elem) == 0, dump_trace(u));
    CHECK_MESSAGE(has_op(last(u), Op::MEM), dump_trace(u));
}

TEST_CASE("r6 state words: a word holding a slot's value past a loop that stores the slot is a variable set before the loop") {
    Fixture fx;
    const Value rate = V("(storage 128 0 58)");
    const Value u = mems("{(setmem (range 352 32) (sized 32 (storage 128 0 58))) "
                         "(while (lt loop0 3) {(store 128 0 58 loop0) (continue loopid1 [(setvar loop0 (add 1 loop0))])} "
                         "loopid1 [(setvar loop0 0)]) "
                         "(log1 (data (sized 32 (mem (range 352 32)))) 7)}");
    CHECK_MESSAGE(!has_op(last(u), Op::MEM), dump_trace(u));
    CHECK_MESSAGE(setvars_to(u, rate) == 1, dump_trace(u));
    // the name set right before the loop
    bool before = false;
    for (u32 i = 0; i + 1 < u.size(); ++i)
        before = before || (u[i].is(Op::SETVAR, 2) && u[i][1] == rate && u[i + 1].is(Op::WHILE));
    CHECK_MESSAGE(before, dump_trace(u));
}
