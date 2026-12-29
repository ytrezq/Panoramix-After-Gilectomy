// Round 6, package 37: a sum named through names (name_values, vars.cpp
// as_named). The free memory pointer after each call that returns data is
// the pointer before it plus the call's rounded return size: review c00794's
// `_441 = _380 + ceil32(_31) + ceil32(_35) + ceil32(_36) + ceil32(rds)`,
// then `_495 = _380 + ... + ceil32(_39) + ceil32(rds)`, `_555 = ...`, each
// written out with one more rounded term (16 lines of four rounded lengths
// or more where the round's start had 8), and c00688's (18 -> 21). The name
// of a sum is made from the line that reads it, written with the names
// before it (`_441`'s value reads `_380`), so the next sum holds `_441`'s
// terms only once `_380` is put in it: the names are put again on the sum
// they make, and the sum reads the latest name of the chain,
// `_441 + ceil32(rds)`.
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

// calldata of small words: the lengths and the base of the sums
struct World final : exec::SimpleHost {
    explicit World(u64 seed) {
        calldata.resize(4 + 32 * 8);
        for (usize i = 4; i < calldata.size(); ++i)
            calldata[i] = (i - 4) % 32 == 31 ? u8(mix(seed * 1315423911u + i) % 200) : 0;
        call_env.caller = Word256::of(0x1234);
        call_env.address = Word256::of(0x5678);
    }
};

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
        if (a.status == exec::Status::Exhausted || b.status == exec::Status::Exhausted) continue;
        if (a.status != b.status || a.data != b.data || w1.effects != w2.effects) return false;
    }
    return true;
}

Value named(const std::string& text) {
    Value t = V(text.c_str());
    Value u = S::name_values(t);
    CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
    return u;
}

void nodes_of(Value v, Op op, std::vector<Value>& out) {
    if (!(v.is_expr() || v.is_list())) return;
    if (v.is_expr() && v.op() == op) out.push_back(v);
    for (Value a : v.args()) nodes_of(a, op, out);
}

usize count_of(Value v, Value part) {
    if (v == part) return 1;
    if (!(v.is_expr() || v.is_list())) return 0;
    usize n = 0;
    for (Value a : v.args()) n += count_of(a, part);
    return n;
}

// the rounded terms (ceil32: a mask clearing the low 5 bits) of v
usize rounded_of(Value v) {
    if (!(v.is_expr() || v.is_list())) return 0;
    usize n = v.is(Op::MASK_SHL, 4) && v[1] == Value::small(5);
    for (Value a : v.args()) n += rounded_of(a);
    return n;
}

std::string ceil32(int at) { return "(mask_shl 251 5 0 (add 31 (calldataload " + std::to_string(at) + ")))"; }

// the base p (a word of calldata) and the rounded lengths of the first n
// buffers past it, as one sum
std::string chain(int n) {
    std::string s = "(calldataload 228)";
    for (int i = 0; i < n; ++i) s += " " + ceil32(4 + 32 * i);
    return s;
}

std::string write(int off, int n, int v) {
    return "(setmem (range (add " + std::to_string(off) + " " + chain(n) + ") 32) (sized 32 " + std::to_string(v) + "))";
}

}  // namespace

TEST_CASE("r6 named chains: a sum reads the latest name of the chain it holds (c00794's free pointer after each call)") {
    Fixture fx;
    // three buffers' writes, each past one or two more rounded lengths: the
    // first sum gets a name (three terms, two rounded: long_sum), the second
    // holds it - its name `n1 + ceil32(c) + ceil32(d)` -, the third holds the
    // second's terms through the first's name: `n2 + ceil32(e)`, not `n1 +
    // ceil32(c) + ceil32(d) + ceil32(e)` written out again
    const std::string text = "{" + write(64, 2, 1) + " " + write(96, 2, 2) + " " + write(64, 4, 3) + " " + write(96, 4, 4) +
                             " " + write(64, 5, 5) + " " + write(96, 5, 6) + " (return (sized 32 (mem (range (add 96 " +
                             chain(5) + ") 32))))}";
    Value u = named(text);
    std::vector<Value> sets;
    nodes_of(u, Op::SETVAR, sets);
    REQUIRE_MESSAGE(sets.size() >= 2, dump_trace(u));
    for (Value s : sets) CHECK_MESSAGE(rounded_of(s[1]) <= 2, dump_trace(u));
    // each length rounded once in the whole trace: ceil32(c) and ceil32(d)
    // in the second name's value alone
    CHECK_MESSAGE(count_of(u, V(ceil32(68).c_str())) == 1, dump_trace(u));
    CHECK_MESSAGE(count_of(u, V(ceil32(100).c_str())) == 1, dump_trace(u));
    CHECK_MESSAGE(rounded_of(u) == 5, dump_trace(u));
    // the last writes read the second name (through a third, `n2 +
    // ceil32(e)`, or as it)
    std::vector<Value> mems;
    nodes_of(u, Op::SETMEM, mems);
    REQUIRE(mems.size() == 6);
    CHECK_MESSAGE(count_of(u, sets[1][0]) >= 3, dump_trace(u));
}

TEST_CASE("r6 named chains: a sum that holds a chain's terms negated reads minus its name (c00662's log length)") {
    Fixture fx;
    // `x + 96 - (p + ceil32(a) + ceil32(b) + ceil32(c) + ceil32(d))`: the
    // second name's terms, through the first's, each with the opposite
    // coefficient - `x + 96 - n2`
    std::string neg = "(add 96 (calldataload 196) (mul -1 (calldataload 228))";
    for (int at : {4, 36, 68, 100}) neg += " (mul -1 " + ceil32(at) + ")";
    neg += ")";
    const std::string text = "{" + write(64, 2, 1) + " " + write(96, 2, 2) + " " + write(64, 4, 3) + " " + write(96, 4, 4) +
                             " (setmem (range 0 32) (sized 32 " + neg + ")) (return (sized 32 (mem (range 0 32))))}";
    Value u = named(text);
    std::vector<Value> sets, mems;
    nodes_of(u, Op::SETVAR, sets);
    nodes_of(u, Op::SETMEM, mems);
    REQUIRE(mems.size() == 5);
    REQUIRE_MESSAGE(sets.size() == 2, dump_trace(u));
    CHECK_MESSAGE(rounded_of(mems[4]) == 0, dump_trace(u));
    CHECK_MESSAGE(count_of(mems[4], sets[1][0]) == 1, dump_trace(u));
}

TEST_CASE("r6 named chains: a sum that holds no name's terms is left as it is") {
    Fixture fx;
    // (the third sum misses the first name's ceil32(b): no name stands in it)
    const std::string other = "(add 64 (calldataload 228) " + ceil32(4) + " " + ceil32(68) + " " + ceil32(100) + ")";
    const std::string text = "{" + write(64, 2, 1) + " " + write(96, 2, 2) + " (setmem (range " + other +
                             " 32) (sized 32 3)) (return (sized 32 (mem (range " + other + " 32))))}";
    Value u = named(text);
    std::vector<Value> mems;
    nodes_of(u, Op::SETMEM, mems);
    REQUIRE(mems.size() == 3);
    CHECK_MESSAGE(count_of(u, V(ceil32(36).c_str())) == 1, dump_trace(u));
}

// (r12) The lengths of the chain read at places that names hold: `_x = p + o +
// ...` named by the line that checks `cd[_x + 36]`, then the bases of the
// allocations made with `ceil32(cd[_x + 36])`. The next base holds the terms of
// the one before once its lengths are written so: it reads that name (c00114:
// `_139 = _58 + ceil32(cd[_57 + 36]) + ... + ceil32(cd[_138 + 36])`, the whole sum
// again at each allocation where `_134 + ceil32(cd[_138 + 36])` stands now).
TEST_CASE("r6 named chains: a chain whose lengths are read at a place with a name of its own") {
    Fixture fx;
    const std::string place = "(calldataload 4) (calldataload 36) (calldataload 68) (calldataload 100) (calldataload 132)",
                      first = "(mask_shl 251 5 0 (add 31 (mask_shl 8 0 0 (calldataload (add -616 " + place + ")))))";
    const auto sum = [&](int k, int more) {
        return "(add " + std::to_string(k) + " " + first + " " + ceil32(164) + " " + ceil32(196) + (more ? " " + ceil32(228) : "") + ")";
    };
    const auto put = [&](const std::string& at, int v) {
        return " (setmem (range " + at + " 32) (sized 32 " + std::to_string(v) + "))";
    };
    const std::string text = "{(require (lt (calldataload (add -616 " + place + ")) 1000))" + put(sum(128, 0), 1) + put(sum(160, 0), 2) +
                             put(sum(192, 1), 3) + put(sum(224, 1), 4) + " (return (sized 32 (mem (range " + sum(160, 0) + " 32))))}";
    Value u = named(text);
    std::vector<Value> sets;
    nodes_of(u, Op::SETVAR, sets);
    REQUIRE_MESSAGE(sets.size() == 3, dump_trace(u));
    // the place, the first base (three lengths), the second: the first and one more
    CHECK_MESSAGE(rounded_of(sets[1][1]) == 3, dump_trace(u));
    CHECK_MESSAGE(rounded_of(sets[2][1]) == 1, dump_trace(u));
    CHECK_MESSAGE(count_of(sets[2][1], sets[1][0]) == 1, dump_trace(u));
}

// (r12) A loop's variable past its loop - how many digits a number's text has -
// is a length as any other: part of the base of what is past those bytes
// (reads_loop_var). In its loop it is the counter, read beside the base.
TEST_CASE("r6 named chains: a loop's variable in the base of what is past its bytes") {
    Fixture fx;
    const std::string up = "(mask_shl 251 5 0 (add 31 loop4097))";
    const auto put = [&](int k, int v) {
        return " (setmem (range (add " + std::to_string(k) + " (calldataload 4) " + up + " " + ceil32(68) + ") 32) (sized 32 " +
               std::to_string(v) + "))";
    };
    const std::string text = "{(while loop4098 {(setmem (range (add 512 (calldataload 4) loop4097 " + ceil32(68) + " " + ceil32(100) +
                             ") 32) (sized 32 loop4098)) (setmem (range (add 1024 (calldataload 4) loop4097 " + ceil32(68) + " " + ceil32(100) +
                             ") 32) (sized 32 loop4097)) (continue loopid1 {(setvar loop4097 (add 1 loop4097)) (setvar loop4098 (div loop4098 10))})}"
                             " loopid1 {(setvar loop4097 0) (setvar loop4098 (calldataload 36))})" +
                             put(128, 1) + put(160, 2) + put(192, 3) + " (return (sized 32 (mem (range 512 32))))}";
    Value u = named(text);
    std::vector<Value> mems, sets;
    nodes_of(u, Op::SETMEM, mems);
    REQUIRE_MESSAGE(mems.size() == 5, dump_trace(u));
    // (in the loop: the counter beside the name; past it: the name alone)
    for (int k : {0, 1}) CHECK_MESSAGE(count_of(mems[usize(k)][0], V("loop4097")) == 1, dump_trace(u));
    for (int k : {2, 3, 4}) {
        CHECK_MESSAGE(count_of(mems[usize(k)][0], V("loop4097")) == 0, dump_trace(u));
        CHECK_MESSAGE(rounded_of(mems[usize(k)][0]) == 0, dump_trace(u));
    }
}
