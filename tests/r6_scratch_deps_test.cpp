// Round 6, package 39: a variable set to a hash of scratch words (`mem[0] =
// k; mem[32] = slot; _h = sha3(mem[0 len 64])`, a mapping's slot) is put
// where it is read (cleanup_vars) only while the memory pass can read the
// words there: while nothing changes what the values written to them read,
// and not past an IF whose paths wrote them with other values. cleanup_vars
// proved the words themselves unchanged (with the floors) and put the hash
// past a write that may change the memory a word's value read (`mem[0] =
// mem[p]`), or past a join of paths that wrote different keys: the memory
// pass, whose piece of mem[0] is that value, can't read the word there -
// `stor[k][concat(mem[0])]` (aave311_SupplyLogic 34 lines, BorrowLogic,
// LiquidationLogic, c00986, c00792...). The entries of cleanup_vars'
// environment now carry the values written to the words they read (deps).
// Each pass checked by running the trace before and after it in the trace
// machine.
#include <doctest/doctest.h>

#include <algorithm>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "algebra/ranges.hpp"
#include "core/budget.hpp"
#include "core/context.hpp"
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

struct World final : exec::SimpleHost {
    explicit World(u64 seed) {
        calldata.resize(4 + 1024);
        for (usize i = 0; i < calldata.size(); ++i) calldata[i] = u8(mix(seed * 1315423911u + i));
    }
};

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

// t and u run the same in n worlds: their ends, their data, their effects
bool same_runs(Value t, Value u, int n = 32) {
    FunctionInfo fn;
    fn.kind = FunctionInfo::Kind::Selector;
    exec::Program p;
    exec::Machine m(p);
    for (int s = 0; s < n; ++s) {
        World w1{u64(s)}, w2{u64(s)};
        exec::Outcome a = m.run(w1, fn, t);
        exec::Outcome b = m.run(w2, fn, u);
        if (a.status == exec::Status::Bug || b.status == exec::Status::Bug) return false;
        if (a.status != b.status || a.data != b.data || w1.effects != w2.effects) return false;
    }
    return true;
}

bool has_node(Value v, Value x) {
    if (v == x) return true;
    if (!(v.is_expr() || v.is_list())) return false;
    for (Value a : v.children())
        if (has_node(a, x)) return true;
    return false;
}

// the stores of the trace (STORE lines anywhere in it)
void stores(Value v, std::vector<Value>& out) {
    if (!(v.is_expr() || v.is_list())) return;
    if (v.is(Op::STORE)) {
        out.push_back(v);
        return;
    }
    for (Value a : v.children()) stores(a, out);
}

// a store's slot reads the scratch words (memory at [0, 64))
bool slot_reads_scratch(Value trace) {
    std::vector<Value> ss;
    stores(trace, ss);
    for (Value s : ss)
        for (i64 a : {0, 32})
            if (has_node(s, mk(Op::MEM, mk(Op::RANGE, Value::small(a), Value::small(32)))) ||
                has_node(s, mk(Op::MEM, mk(Op::RANGE, Value::small(0), Value::small(64)))))
                return true;
    return false;
}

// cleanup_vars on the trace (checked by execution)
Value vars_pass(Value t) {
    Vars vars(t);
    const Value u = simplify::cleanup_vars(t);
    CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
    return u;
}

// the whole simplifier on the trace (checked by execution)
Value simplified(Value t) {
    const Value u = simplify::simplify_trace(t);
    CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
    return u;
}

// the key read from a buffer (mem[512]) into the scratch word, the slot 5,
// the hash; then `between`; then the one store at the hash
std::string keyed(const std::string& between) {
    return "{(setmem (range 0 1024) (calldata_bytes 4 1024))"
           " (setmem (range 0 32) (mem (range 512 32)))"
           " (setmem (range 32 32) (sized 32 5))"
           " (setvar tmp1 (sha3 (mem (range 0 64))))"
           " " + between + " (store 256 0 tmp1 1) (stop)}";
}

}  // namespace

TEST_CASE("r6 scratch deps: a hash of scratch words not put past a line that changes what their values read") {
    Fixture fx;
    // a write somewhere in [448, 608): it leaves the scratch words, it may
    // change mem[512], the key's word - the hash stays its variable (fails
    // without the deps: the store's slot is sha3(mem[0 len 64]))
    const Value a = vars_pass(V(keyed("(setmem (range (add 448 (mask_shl 7 0 0 (calldataload 4))) 32) (sized 32 7))")));
    CHECK_MESSAGE(!slot_reads_scratch(a), dump_trace(a));
    // a write that leaves both: the hash put where it is read, as before
    const Value b = vars_pass(V(keyed("(setmem (range 640 32) (sized 32 7))")));
    CHECK_MESSAGE(slot_reads_scratch(b), dump_trace(b));
    // the whole simplifier: the key read where it was written, never raw
    // scratch memory in the slot
    const Value c = simplified(V(keyed("(setmem (range (add 448 (mask_shl 7 0 0 (calldataload 4))) 32) (sized 32 7))")));
    CHECK_MESSAGE(!slot_reads_scratch(c), dump_trace(c));
}

TEST_CASE("r6 scratch deps: a hash of scratch words the paths wrote differently not put past their join") {
    Fixture fx;
    // each branch hashes its own key (`_4 = _2` and `_4 = _3`, both
    // sha3(mem[0 len 64]) as values): no value both say after the IF -
    // fails without the deps (the store's slot sha3(mem[0 len 64]), which
    // the memory pass can't read past the join)
    const std::string two =
        "{(setmem (range 0 1024) (calldata_bytes 4 1024))"
        " (if (lt (calldataload 4) (calldataload 36))"
        " {(setmem (range 0 32) (sized 32 (calldataload 68))) (setmem (range 32 32) (sized 32 5))"
        " (setvar tmp2 (sha3 (mem (range 0 64)))) (setvar tmp4 tmp2)}"
        " {(setmem (range 0 32) (sized 32 (calldataload 100))) (setmem (range 32 32) (sized 32 5))"
        " (setvar tmp3 (sha3 (mem (range 0 64)))) (setvar tmp4 tmp3)})"
        " (store 256 0 tmp4 1) (stop)}";
    const Value a = vars_pass(V(two));
    CHECK_MESSAGE(!slot_reads_scratch(a), dump_trace(a));
    const Value b = simplified(V(two));
    CHECK_MESSAGE(!slot_reads_scratch(b), dump_trace(b));
    // the same key on both paths: the hash both say, put after the IF
    const std::string same =
        "{(setmem (range 0 1024) (calldata_bytes 4 1024))"
        " (if (lt (calldataload 4) (calldataload 36))"
        " {(setmem (range 0 32) (sized 32 (calldataload 68))) (setmem (range 32 32) (sized 32 5))"
        " (setvar tmp2 (sha3 (mem (range 0 64)))) (setvar tmp4 tmp2) (setmem (range 600 32) (sized 32 1))}"
        " {(setmem (range 0 32) (sized 32 (calldataload 68))) (setmem (range 32 32) (sized 32 5))"
        " (setvar tmp3 (sha3 (mem (range 0 64)))) (setvar tmp4 tmp3) (setmem (range 600 32) (sized 32 2))})"
        " (store 256 0 tmp4 1) (stop)}";
    const Value c = vars_pass(V(same));
    CHECK_MESSAGE(slot_reads_scratch(c), dump_trace(c));
}
