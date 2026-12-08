// Round 6, package 34: the names of a line's storage keys (name_values,
// vars.cpp slot_keys) where the memory pass now reads the key's data as
// calldata - review c00753's `stor10[sha3(_param1, 64, len, data, padding)]`,
// the hash of a param and a string the code holds in `_34`, written out in
// 61 lines where the old text read `stor10[_4]` (the hash then read raw
// memory, and the rounds left its variable):
//
//  - a hash whose ends rank below the constant slot beside it (a word of
//    calldata, no word: storage/analyse.cpp OrderFinder reads the constant
//    as the slot) is a key, whatever may_be_slot says of its param;
//  - the keys of the storage reads in a slot's words - a key read from
//    storage, `stor9[stor10[k][i]]`; a slot past a hash, `sha3(sha3(x, 9) +
//    2)` - are named as the slot's own;
// (and a long line's names never take the sign x >>' 255 of an absolute
// value or the sum that adds it - the printer's abs(x) would print as xor
// arithmetic, c00788's `_99 = -_856 + address(...) >>' 255`: held by
// tests/readability/expect/34_long_keys.txt on c00788's text, the case the
// key names made.)
//
// Each case is run before and after in the trace machine.
#include <doctest/doctest.h>

#include <optional>
#include <string>
#include <vector>

#include "core/budget.hpp"
#include "core/context.hpp"
#include "core/dump.hpp"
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

// calldata of random words (small ones often), storage from the slot
struct World final : exec::SimpleHost {
    explicit World(u64 seed) {
        calldata.resize(4 + 32 * 8);
        for (usize i = 0; i < calldata.size(); ++i) {
            const u64 r = mix(seed * 1315423911u + i);
            calldata[i] = (i >= 4 && (i - 4) % 32 < 30 && (seed & 1)) ? 0 : u8(r);
        }
        call_env.caller = Word256::of(0x1234);
        call_env.address = Word256::of(0x5678);
    }
};

bool same_runs(Value t, Value u, int n = 48) {
    FunctionInfo fn;
    fn.kind = FunctionInfo::Kind::Selector;
    exec::Program p;
    exec::Machine m(p);
    for (int s = 0; s < n; ++s) {
        World w1{u64(s)}, w2{u64(s)};
        exec::Outcome a = m.run(w1, fn, t);
        exec::Outcome b = m.run(w2, fn, u);
        if (a.status == exec::Status::Bug || b.status == exec::Status::Bug) return false;
        if (a.status == exec::Status::Exhausted || b.status == exec::Status::Exhausted) continue;
        if (a.status != b.status || a.data != b.data || w1.effects != w2.effects) return false;
    }
    return true;
}

// the trace after name_values, run in the trace machine before and after
Value named(const std::string& text) {
    Value t = V(text.c_str());
    Value u = S::name_values(t);
    CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
    return u;
}

// the lines (or nodes) of op in v, its nested lists searched
void nodes_of(Value v, Op op, std::vector<Value>& out) {
    if (!(v.is_expr() || v.is_list())) return;
    if (v.is_expr() && v.op() == op) out.push_back(v);
    for (Value a : v.args()) nodes_of(a, op, out);
}

// the times part is in v, each place counted
usize count_of(Value v, Value part) {
    if (v == part) return 1;
    if (!(v.is_expr() || v.is_list())) return 0;
    usize n = 0;
    for (Value a : v.args()) n += count_of(a, part);
    return n;
}

std::vector<Value> stores_of(Value u) {
    std::vector<Value> stores;
    nodes_of(u, Op::STORE, stores);
    return stores;
}

// c00753's key: the hash of a param, 64, and a few bytes of data - its first
// word a word of calldata (a param: may_be_slot's slot where a mapping hashes
// its slot first), its last no word
const char* const kKey = "(sha3 (sized 32 (calldataload 4)) (sized 32 64) (sized 32 (calldataload 36)) (sized 4 (calldataload 68)))";

}  // namespace

TEST_CASE("r6 keys: a hash beside a constant slot whose ends rank below it is a key the variable holding it stands for (c00753)") {
    Fixture fx;
    const std::string k = kKey;
    SUBCASE("stor10[k], k held by the code's own variable: stor10[tmp7]") {
        const std::string slot = "(sha3 (sized 32 " + k + ") (sized 32 10))";
        Value u = named("{(setvar tmp7 " + k + ") (store 256 0 " + slot + " (add 1 (storage 256 0 " + slot +
                        "))) (return (sized 32 tmp7))}");
        const auto stores = stores_of(u);
        REQUIRE(stores.size() == 1);
        CHECK_MESSAGE(stores[0][2] == V("(sha3 (sized 32 tmp7) (sized 32 10))"), dump_trace(u));
        CHECK_MESSAGE(count_of(stores[0], V(k.c_str())) == 0, dump_trace(u));
    }
    SUBCASE("the other end no constant: the order isn't decided by it - the hash is left") {
        // (sha3(k, cd[132]): either end may be the slot for the storage's
        // forms - k's param where the slot comes first)
        const std::string slot = "(sha3 (sized 32 " + k + ") (sized 32 (calldataload 132)))";
        Value u = named("{(setvar tmp7 " + k + ") (store 256 0 " + slot + " 1) (return (sized 32 tmp7))}");
        const auto stores = stores_of(u);
        REQUIRE(stores.size() == 1);
        CHECK_MESSAGE(count_of(stores[0], V("tmp7")) == 0, dump_trace(u));
        CHECK_MESSAGE(count_of(stores[0], V(k.c_str())) == 1, dump_trace(u));
    }
    SUBCASE("a hash with a constant end of its own may be a slot: left (the c00168 guard)") {
        // sha3(sha3(cd[4], 5), 11): the inner hash ranks 2 - a mapping's
        // element where the slot comes last, the outer's slot then
        const std::string inner = "(sha3 (sized 32 (calldataload 4)) (sized 32 5))";
        const std::string slot = "(sha3 (sized 32 " + inner + ") (sized 32 11))";
        Value u = named("{(setvar tmp7 " + inner + ") (store 256 0 " + slot + " 1) (return (sized 32 tmp7))}");
        const auto stores = stores_of(u);
        REQUIRE(stores.size() == 1);
        CHECK_MESSAGE(count_of(stores[0], V("tmp7")) == 0, dump_trace(u));
    }
}

TEST_CASE("r6 keys: the keys of the storage reads in a slot's words are named as the slot's own (c00753's stor9[stor10[k][i]])") {
    Fixture fx;
    const std::string k = kKey;
    // stor10[k][cd[100]]: the element cd[100] of the array at sha3(k, 10)
    const std::string elem = "(storage 256 0 (add (sha3 (sized 32 (sha3 (sized 32 " + k + ") (sized 32 10)))) (calldataload 100)))";
    const std::string elem_named =
        "(storage 256 0 (add (sha3 (sized 32 (sha3 (sized 32 tmp7) (sized 32 10)))) (calldataload 100)))";
    SUBCASE("a key read from storage: stor9[stor10[k][i]]") {
        const std::string slot = "(sha3 (sized 32 " + elem + ") (sized 32 9))";
        Value u = named("{(setvar tmp7 " + k + ") (store 256 0 " + slot + " (add 1 (storage 256 0 " + slot +
                        "))) (return (sized 32 tmp7))}");
        const auto stores = stores_of(u);
        REQUIRE(stores.size() == 1);
        const std::string want = "(sha3 (sized 32 " + elem_named + ") (sized 32 9))";
        CHECK_MESSAGE(stores[0][2] == V(want.c_str()), dump_trace(u));
        CHECK_MESSAGE(count_of(stores[0], V(k.c_str())) == 0, dump_trace(u));
    }
    SUBCASE("a slot past a hash: stor[sha3(sha3(stor10[k][i], 9) + 2)]") {
        const std::string slot = "(sha3 (sized 32 (add (sha3 (sized 32 " + elem + ") (sized 32 9)) 2)))";
        Value u = named("{(setvar tmp7 " + k + ") (store 256 0 " + slot + " (add 1 (storage 256 0 " + slot +
                        "))) (return (sized 32 tmp7))}");
        const auto stores = stores_of(u);
        REQUIRE(stores.size() == 1);
        CHECK_MESSAGE(count_of(stores[0][2], V("tmp7")) == 1, dump_trace(u));
        CHECK_MESSAGE(count_of(stores[0], V(k.c_str())) == 0, dump_trace(u));
    }
}

TEST_CASE("r6 selects: `if c: v = t else: v = 0` whose fold `v = c and t` would print long stays the if (c00985's saturating subtractions)") {
    Fixture fx;
    // (short_circuits, python logical: `c and t` is c where it is 0, t where
    // it isn't; c00985: `_263 = _38 > SafeMath.sub(_40, d) and _38 - _40 +
    // d`, d 120 characters, 307 in all)
    auto sum = [](int from, int n) {
        std::string s = "(add";
        for (int i = 0; i < n; ++i) s += " (calldataload " + std::to_string(4 + 32 * (from + i)) + ")";
        return s + ")";
    };
    auto folded = [](const std::string& c, const std::string& t) {
        const std::string text = "{(if " + c + " {(setvar tmp5 " + t + ")} {(setvar tmp5 0)}) (return (sized 32 tmp5))}";
        Value in = V(text.c_str());
        Value u = S::short_circuits(in);
        CHECK_MESSAGE(same_runs(in, u), dump_trace(in) << "\n->\n" << dump_trace(u));
        return u;
    };
    SUBCASE("long: the if stays, its condition and its value a line each") {
        const std::string c = "(gt " + sum(0, 14) + " 1000)", t = sum(14, 14);
        Value u = folded(c, t);
        CHECK_MESSAGE(u[0].is(Op::IF, 3), dump_trace(u));
    }
    SUBCASE("short: folded") {
        Value u = folded("(gt (calldataload 4) 5)", "(add (calldataload 4) -5)");
        CHECK_MESSAGE(u[0] == V("(setvar tmp5 (land (gt (calldataload 4) 5) (add (calldataload 4) -5)))"), dump_trace(u));
    }
    SUBCASE("a truth value, however long: folded (a conjunction)") {
        const std::string c = "(gt " + sum(0, 14) + " 1000)", t = "(lt " + sum(14, 14) + " 7)";
        Value u = folded(c, t);
        CHECK_MESSAGE(u[0].is(Op::SETVAR, 2), dump_trace(u));
        CHECK_MESSAGE(u[0][1].is(Op::LAND, 2), dump_trace(u));
    }
    SUBCASE("a long select that reads memory: folded (the reads the memory pass left raw in one line, not two)") {
        const std::string c = "(gt (add " + sum(0, 14) + " (mem (range 128 32))) 1000)", t = "(add " + sum(14, 14) + " (mem (range 128 32)))";
        Value u = folded(c, t);
        CHECK_MESSAGE(u[0].is(Op::SETVAR, 2), dump_trace(u));
    }
}
