// Round 6 (package 42): a mapping's slot past the stores into another
// mapping, and a word holding a slot's value past a call - the raw_log
// count regression of c00645's increase_amount (`log Deposit(... uint8
// indexed action=mem[160], ...)`, where the old texts printed a name).
//
// increase_amount keeps the lock's old end in a struct of memory (mem[160]
// = locked__end[caller].field_256: the slot sha3(caller, 4) + 1), runs the
// checkpoint - a loop of stores into point_history (sha3(u, 6) + k) and
// stor9 (sha3(t, 9)), the stores into user_point_history (sha3(caller, 7) +
// 3 i + k) -, transfers the tokens (a call), then logs the word. The stores
// into the other mappings may write any hashed slot for the effects
// (slots_may_alias: two hashes' slots never decided), so the word was
// forgotten at the loop; a call may write every slot, and the snapshot
// variables (package 35) were made only for a line that surely stores the
// word's slot. Now two slots of hashes of bytes that surely differ (of
// different lengths, or with different numbers at the same place: the
// mapping's own slot hashed with each key), each plus what it adds, are
// never the same slot - the hashes don't collide, and no offset reaches the
// distance between two hashes, as a hash's slot plus an offset is no small
// slot (the rule already used) -, and a line that may write any slot (a
// call) gets the snapshots a store of the slot gets: a variable set to the
// word's value right before it, which the reads past it get.
//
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

TEST_CASE("r6 call snapshots: two slots of hashes of bytes that surely differ never alias") {
    Fixture fx;
    auto alias = [](const char* a, const char* b) { return simplify::storage_may_alias(V(a), V(b)); };
    // locked__end[caller].field_256 and point_history[u]'s fields: the
    // mappings' slots 4 and 6 hashed with the keys
    CHECK(alias("(storage 256 0 (add 1 (sha3 (data (sized 32 caller) (sized 32 4)))))",
                "(storage 256 0 (sha3 (data (sized 32 (calldataload 4)) (sized 32 6))))") == Tri::False);
    CHECK(alias("(storage 256 0 (add 1 (sha3 (data (sized 32 caller) (sized 32 4)))))",
                "(storage 256 0 (add 2 (sha3 (data (sized 32 (calldataload 4)) (sized 32 6)))))") == Tri::False);
    // ... an element of a mapping's fixed array at an index (sha3(caller, 7)
    // + 3 i + 3)
    CHECK(alias("(storage 256 0 (add 1 (sha3 (data (sized 32 caller) (sized 32 4)))))",
                "(storage 256 0 (add 3 (mul 3 (calldataload 36)) (sha3 (data (sized 32 caller) (sized 32 7)))))") ==
          Tri::False);
    // ... a dynamic array's element (the hash of one word) and a mapping's
    CHECK(alias("(storage 256 0 (add (calldataload 36) (sha3 (data (sized 32 5)))))",
                "(storage 256 0 (sha3 (data (sized 32 caller) (sized 32 5))))") == Tri::False);
    // not two keys of one mapping (they may be the same key), nor two
    // elements of one array
    CHECK(alias("(storage 256 0 (sha3 (data (sized 32 caller) (sized 32 4))))",
                "(storage 256 0 (sha3 (data (sized 32 (calldataload 4)) (sized 32 4))))") == Tri::None);
    CHECK(alias("(storage 256 0 (add (calldataload 4) (sha3 (data (sized 32 5)))))",
                "(storage 256 0 (add (calldataload 36) (sha3 (data (sized 32 5)))))") == Tri::None);
    // nor the keys of a mapping of mappings hashed again (the outer keys
    // may differ or not)
    CHECK(alias("(storage 256 0 (sha3 (data (sized 32 caller) (sized 32 (sha3 (data (sized 32 (calldataload 4)) (sized 32 3)))))))",
                "(storage 256 0 (sha3 (data (sized 32 caller) (sized 32 (sha3 (data (sized 32 (calldataload 36)) (sized 32 3)))))))") ==
          Tri::None);
}

TEST_CASE("r6 call snapshots: a word holding a slot's value past another mapping's stores and a call") {
    Fixture fx;
    const std::string lock = "(storage 256 0 (add 1 (sha3 (data (sized 32 caller) (sized 32 4)))))";
    const Value end = V(lock);
    // the stores into another mapping: the word is the slot's value past them
    Value u = mems("{(setmem (range 160 32) (sized 32 " + lock + ")) "
                   "(store 256 0 (sha3 (data (sized 32 (calldataload 4)) (sized 32 6))) 5) "
                   "(store 256 0 (add 2 (sha3 (data (sized 32 (calldataload 4)) (sized 32 6)))) 7) "
                   "(log1 (data (sized 32 (mem (range 160 32)))) 7)}");
    CHECK_MESSAGE(last(u) == V("(log1 (data (sized 32 " + lock + ")) 7)"), dump_trace(u));
    // a call between: the old value - a variable set right before the call
    u = mems("{(setmem (range 160 32) (sized 32 " + lock + ")) "
             "(call 1 (gas 1) 0xbeef 0 (sized 4 0x23b872dd) (sized 32 caller)) "
             "(log1 (data (sized 32 (mem (range 160 32)))) 7)}");
    CHECK_MESSAGE(!has_op(last(u), Op::MEM), dump_trace(u));
    CHECK_MESSAGE(setvars_to(u, end) == 1, dump_trace(u));
    bool before = false;
    for (u32 i = 0; i + 1 < u.size(); ++i)
        before = before || (u[i].is(Op::SETVAR, 2) && u[i][1] == end && u[i + 1].is(Op::CALL));
    CHECK_MESSAGE(before, dump_trace(u));
    // ... no name where no line reads the word past the call
    u = mems("{(setmem (range 160 32) (sized 32 " + lock + ")) "
             "(call 1 (gas 1) 0xbeef 0 (sized 4 0x23b872dd) (sized 32 caller)) (stop)}");
    CHECK_MESSAGE(setvars_to(u, end) == 0, dump_trace(u));
}

// (r6 44) The substitution of the trace's variables keeps a variable set to a
// read of a mapping's slot past a store into another mapping's slot - the two
// told apart by their hashes' bytes alone (hashed_apart) -, as before the
// rule above: the variable names the value as read before the stores
// (c00799's `_59 = stor10[_param1][_param2].length`, read four times in a
// storage range's slot and length past the stores of the array's elements;
// c00678's buffer bases past other mappings' stores - long lines when the
// reads are written out). A store of a small slot, or of the slot a constant
// apart, decides as before.
TEST_CASE("r6 call snapshots: a variable of a mapping's slot stays its name past another mapping's stores") {
    Fixture fx;
    const std::string len = "(storage 256 0 (sha3 (data (sized 32 caller) (sized 32 4))))";
    auto vars_of = [&](const std::string& between) {
        const std::string t = "{(setvar tmp1 " + len + ") " + between + " (return (data (sized 32 tmp1)))}";
        Value u = V(t);
        {
            Vars vars(u);
            u = simplify::cleanup_vars(u);
        }
        CHECK_MESSAGE(same_runs(V(t), u), t << "\n->\n" << dump_trace(u));
        return u;
    };
    // a store into another mapping between: the variable stays
    Value u = vars_of("(store 256 0 (sha3 (data (sized 32 caller) (sized 32 6))) 5)");
    CHECK_MESSAGE((u.size() == 3 && u[0].is(Op::SETVAR, 2) && !has_op(last(u), Op::STORAGE)), dump_trace(u));
    // ... the same with the store into an element of a dynamic array (the
    // hash of one word plus an index)
    u = vars_of("(store 256 0 (add (calldataload 4) (sha3 (data (sized 32 9)))) 5)");
    CHECK_MESSAGE((u.size() == 3 && u[0].is(Op::SETVAR, 2) && !has_op(last(u), Op::STORAGE)), dump_trace(u));
    // a store of a small slot between: the read is written where it is used
    u = vars_of("(store 256 0 3 5)");
    CHECK_MESSAGE((u.size() == 2 && !u[0].is(Op::SETVAR) && has_op(last(u), Op::STORAGE)), dump_trace(u));
    // the memory pass and the conditions know the slot unchanged past the
    // other mapping's store (slots_may_alias): the storage read moves past it
    CHECK(simplify::storage_may_alias(V(len), V("(storage 256 0 (sha3 (data (sized 32 caller) (sized 32 6))))")) == Tri::False);
}
